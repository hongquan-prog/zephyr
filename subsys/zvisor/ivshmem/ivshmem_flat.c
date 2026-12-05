/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/arch.h>
#include <zephyr/zvisor/internal/vdev.h>
#include <zephyr/zvisor/internal/vm.h>
#include <zephyr/zvisor_generated.h>

LOG_MODULE_REGISTER(zvisor_ivshmem, CONFIG_ZVISOR_IVSHMEM_LOG_LEVEL);

#define IVSHMEM_FLAT_COMPAT "qemu,ivshmem-flat"

#define IVSHMEM_FLAT_REG_INTMASK   0x00U
#define IVSHMEM_FLAT_REG_INTSTATUS 0x04U
#define IVSHMEM_FLAT_REG_IVPOS     0x08U
#define IVSHMEM_FLAT_REG_DOORBELL  0x0cU

#define IVSHMEM_FLAT_DOORBELL_VECTOR_MASK GENMASK(15, 0)
#define IVSHMEM_FLAT_DOORBELL_PEER_MASK   GENMASK(31, 16)

#define IVSHMEM_FLAT_SLOTS MAX(ZVISOR_GENERATED_IVSHMEM_FLAT_COUNT, 1)

struct ivshmem_flat_instance {
	bool in_use;
	const struct zvisor_vm *vm;
	const struct zvisor_vdev *vdev;
	uint16_t peer_id;
	uint32_t group_id;
	atomic_t doorbell_pending;
};

static struct k_spinlock ivshmem_lock;
static struct ivshmem_flat_instance ivshmem_instances[IVSHMEM_FLAT_SLOTS];

static int ivshmem_flat_create(const struct zvisor_vm *vm,
			       const struct zvisor_vdev *vdev,
			       void **instance)
{
	struct ivshmem_flat_instance *slot = NULL;
	k_spinlock_key_t key;

	if (instance == NULL) {
		return -EINVAL;
	}
	*instance = NULL;

	if (vm == NULL || vm->config == NULL || vdev == NULL ||
	    vdev->config == NULL || vm->config->id > UINT16_MAX) {
		return -EINVAL;
	}
	if (vdev->config->irq != 0U && !vdev->config->irq_edge) {
		return -EINVAL;
	}
	if (vm->config->vaddr != NULL && vm->config->vaddr->config != NULL) {
		const struct zvisor_vaddr_config *vaddr = vm->config->vaddr->config;

		for (size_t i = 0U; i < vaddr->region_count; i++) {
			const struct zvisor_vaddr_region *region = &vaddr->regions[i];

			if (region->type == ZVISOR_REGION_MMIO_EMULATED &&
			    region->vdev_window != NULL &&
			    region->vdev_window->vdev == vdev &&
			    (region->guest.base % (uint64_t)CONFIG_ZVISOR_REGION_ALIGNMENT) !=
				    0ULL) {
				return -EINVAL;
			}
		}
	}

	key = k_spin_lock(&ivshmem_lock);
	for (size_t i = 0U; i < ARRAY_SIZE(ivshmem_instances); i++) {
		if (!ivshmem_instances[i].in_use) {
			slot = &ivshmem_instances[i];
			slot->in_use = true;
			slot->vm = vm;
			slot->vdev = vdev;
			slot->peer_id = (uint16_t)vm->config->id;
			slot->group_id = vdev->config->group_id;
			(void)atomic_set(&slot->doorbell_pending, 0);
			break;
		}
	}
	k_spin_unlock(&ivshmem_lock, key);

	if (slot == NULL) {
		return -ENOSPC;
	}

	*instance = slot;
	return 0;
}

static void ivshmem_flat_reset(void *instance)
{
	struct ivshmem_flat_instance *inst = instance;
	k_spinlock_key_t key;

	if (inst == NULL) {
		return;
	}

	key = k_spin_lock(&ivshmem_lock);
	(void)atomic_set(&inst->doorbell_pending, 0);
	k_spin_unlock(&ivshmem_lock, key);
}

static void ivshmem_flat_destroy(void *instance)
{
	struct ivshmem_flat_instance *inst = instance;
	k_spinlock_key_t key;

	if (inst == NULL) {
		return;
	}

	key = k_spin_lock(&ivshmem_lock);
	inst->in_use = false;
	inst->vm = NULL;
	inst->vdev = NULL;
	inst->peer_id = 0U;
	inst->group_id = 0U;
	(void)atomic_set(&inst->doorbell_pending, 0);
	k_spin_unlock(&ivshmem_lock, key);
}

static bool ivshmem_flat_irq_pending(void *instance)
{
	struct ivshmem_flat_instance *inst = instance;

	if (inst == NULL) {
		return false;
	}

	return atomic_cas(&inst->doorbell_pending, 1, 0);
}

static void ivshmem_flat_ring_doorbell(const struct ivshmem_flat_instance *src,
				       uint16_t target_peer)
{
	struct ivshmem_flat_instance *target = NULL;
	const struct zvisor_vm *target_vm = NULL;
	bool admitted = false;
	k_spinlock_key_t key;

	key = k_spin_lock(&ivshmem_lock);
	for (size_t i = 0U; i < ARRAY_SIZE(ivshmem_instances); i++) {
		struct ivshmem_flat_instance *cand = &ivshmem_instances[i];

		if (!cand->in_use || cand->group_id != src->group_id ||
		    cand->peer_id != target_peer) {
			continue;
		}
		if (cand->vdev->config->irq != 0U) {
			target = cand;
			target_vm = cand->vm;
			admitted = zvisor_vm_operation_begin(target_vm);
		}
		break;
	}
	k_spin_unlock(&ivshmem_lock, key);

	if (!admitted) {
		LOG_DBG("vm%" PRIu16 " group %" PRIu32 " doorbell to peer %" PRIu16 " dropped",
			src->peer_id, src->group_id, target_peer);
		return;
	}

	if (atomic_cas(&target->doorbell_pending, 0, 1)) {
		zvisor_vm_wake(target_vm);
	}
	zvisor_vm_operation_end(target_vm);
}

static int ivshmem_flat_read(void *instance, const struct zvisor_vcpu *vcpu,
			     uint32_t reg_index, uint64_t offset, size_t width,
			     uint64_t *value)
{
	const struct ivshmem_flat_instance *inst = instance;

	ARG_UNUSED(vcpu);

	if (inst == NULL || value == NULL) {
		return -EINVAL;
	}
	if (reg_index != 0U) {
		return -ENOTSUP;
	}
	if (width != sizeof(uint32_t) || (offset & 3U) != 0U) {
		return -EACCES;
	}

	switch (offset) {
	case IVSHMEM_FLAT_REG_IVPOS:
		*value = (uint64_t)inst->peer_id;
		break;
	case IVSHMEM_FLAT_REG_INTMASK:
	case IVSHMEM_FLAT_REG_INTSTATUS:
	case IVSHMEM_FLAT_REG_DOORBELL:
	default:
		*value = 0U;
		break;
	}

	return 0;
}

static int ivshmem_flat_write(void *instance, const struct zvisor_vcpu *vcpu,
			      uint32_t reg_index, uint64_t offset, size_t width,
			      uint64_t value)
{
	const struct ivshmem_flat_instance *inst = instance;

	ARG_UNUSED(vcpu);

	if (inst == NULL) {
		return -EINVAL;
	}
	if (reg_index != 0U) {
		return -ENOTSUP;
	}
	if (width != sizeof(uint32_t) || (offset & 3U) != 0U) {
		return -EACCES;
	}

	if (offset == IVSHMEM_FLAT_REG_DOORBELL) {
		uint32_t reg_val = (uint32_t)value;
		uint16_t target_peer =
			(uint16_t)FIELD_GET(IVSHMEM_FLAT_DOORBELL_PEER_MASK, reg_val);
		uint16_t vector =
			(uint16_t)FIELD_GET(IVSHMEM_FLAT_DOORBELL_VECTOR_MASK, reg_val);

		if (vector == 0U) {
			ivshmem_flat_ring_doorbell(inst, target_peer);
		} else {
			LOG_DBG("vm%" PRIu16 " ignored doorbell vector %" PRIu16,
				inst->peer_id, vector);
		}
	}

	return 0;
}

static const struct zvisor_vdev_api ivshmem_flat_api = {
	.compatible = IVSHMEM_FLAT_COMPAT,
	.create = ivshmem_flat_create,
	.reset = ivshmem_flat_reset,
	.destroy = ivshmem_flat_destroy,
	.irq_pending = ivshmem_flat_irq_pending,
	.read = ivshmem_flat_read,
	.write = ivshmem_flat_write,
};

ZVISOR_VDEV_BACKEND_DEFINE(zvisor_ivshmem_flat, IVSHMEM_FLAT_COMPAT,
			   &ivshmem_flat_api);
