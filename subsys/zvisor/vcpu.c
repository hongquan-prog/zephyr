/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>

#include <zephyr/logging/log.h>

#include "zvisor_priv.h"

LOG_MODULE_REGISTER(zvisor_vcpu, CONFIG_ZVISOR_VCPU_LOG_LEVEL);

const struct zvisor_vcpu *zvisor_vcpu_get_by_id(const struct zvisor_vm *vm,
						 uint64_t id)
{
	if (vm == NULL) {
		return NULL;
	}
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		if (vm->config->vcpus[i].config->id == id) {
			return &vm->config->vcpus[i];
		}
	}
	return NULL;
}

size_t zvisor_vcpu_index_get(const struct zvisor_vcpu *vcpu)
{
	return (size_t)(vcpu - vcpu->vm->config->vcpus);
}

struct zvisor_vcpu_arch *zvisor_vcpu_arch_data_get(const struct zvisor_vcpu *vcpu)
{
	__ASSERT_NO_MSG(vcpu != NULL && vcpu->data != NULL);
	return vcpu->data->arch;
}

void zvisor_vcpu_arch_data_set(const struct zvisor_vcpu *vcpu,
			       struct zvisor_vcpu_arch *arch)
{
	__ASSERT_NO_MSG(vcpu != NULL && vcpu->data != NULL && arch != NULL);
	__ASSERT_NO_MSG(vcpu->data->arch == NULL || vcpu->data->arch == arch);
	vcpu->data->arch = arch;
}

unsigned int zvisor_vcpu_lcpu_get(const struct zvisor_vcpu *vcpu)
{
	__ASSERT_NO_MSG(vcpu != NULL && vcpu->data != NULL);
	return vcpu->data->lcpu;
}

static void vcpu_status_fill_locked(const struct zvisor_vm_data *vm_data,
				    const struct zvisor_vcpu_data *vcpu_data,
				    struct zvisor_vcpu_status *status)
{
	status->online = (vcpu_data->state == ZVISOR_VCPU_RUNNING);
	status->starting = vcpu_data->starting;
	status->vm_running = (vm_data->state == ZVISOR_VM_RUNNING);
	status->vm_stopping = vm_data->stop_requested;
	status->vm_fault_pending = vm_data->fault_pending;
}

int zvisor_vm_vcpu_status_foreach(const struct zvisor_vm *vm,
				  zvisor_vcpu_status_cb_t cb,
				  void *user_data)
{
	struct zvisor_vm_data *vm_data;
	k_spinlock_key_t key;

	if (vm == NULL || cb == NULL) {
		return -EINVAL;
	}
	vm_data = vm->data;
	key = k_spin_lock(&vm_data->lock);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		const struct zvisor_vcpu *vcpu = &vm->config->vcpus[i];
		struct zvisor_vcpu_status status;

		vcpu_status_fill_locked(vm_data, vcpu->data, &status);
		if (!cb(vcpu, &status, user_data)) {
			break;
		}
	}
	k_spin_unlock(&vm_data->lock, key);
	return 0;
}

void zvisor_vcpu_init(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_data *data = vcpu->data;
	k_spinlock_key_t key;

	data->lcpu = ZVISOR_LCPU_NONE;
	key = k_spin_lock(&vcpu->vm->data->lock);
	data->starting = false;
	data->executing = false;
	data->stop_requested = false;
	data->state = ZVISOR_VCPU_OFFLINE;
	data->boot = (struct zvisor_vcpu_boot){0};
	k_spin_unlock(&vcpu->vm->data->lock, key);
	zvisor_arch_vcpu_init(vcpu);
}

void zvisor_vcpu_reset(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_data *data = vcpu->data;
	k_spinlock_key_t key = k_spin_lock(&vcpu->vm->data->lock);

	data->state = ZVISOR_VCPU_OFFLINE;
	data->boot = (struct zvisor_vcpu_boot){0};
	data->starting = false;
	data->executing = false;
	data->stop_requested = false;
	k_spin_unlock(&vcpu->vm->data->lock, key);
}

enum zvisor_vcpu_state zvisor_vcpu_state_get(const struct zvisor_vcpu *vcpu)
{
	k_spinlock_key_t key = k_spin_lock(&vcpu->vm->data->lock);
	enum zvisor_vcpu_state state = vcpu->data->state;

	k_spin_unlock(&vcpu->vm->data->lock, key);
	return state;
}

bool zvisor_vcpu_is_active(const struct zvisor_vcpu *vcpu)
{
	k_spinlock_key_t key = k_spin_lock(&vcpu->vm->data->lock);
	bool active = !vcpu->data->stop_requested &&
		      vcpu->data->state != ZVISOR_VCPU_OFFLINE;

	k_spin_unlock(&vcpu->vm->data->lock, key);
	return active;
}

int zvisor_vcpu_power_on(const struct zvisor_vcpu *vcpu,
			 const struct zvisor_vcpu_boot *boot)
{
	struct zvisor_vcpu_boot prepared = {0};
	const struct zvisor_vaddr_region *region;
	const struct zvisor_vm *vm;
	k_spinlock_key_t key;
	uint64_t offset;
	int ret;

	if (vcpu == NULL || boot == NULL) {
		return -EINVAL;
	}
	vm = vcpu->vm;
	ret = zvisor_vaddr_lookup(vm->config->vaddr, boot->entry_gpa,
					&region, &offset);
	if (ret != 0 || region->type != ZVISOR_REGION_RAM ||
	    region->shareable || (region->guest.perm & ZVISOR_REGION_PERM_EXEC) == 0U ||
	    offset >= region->guest.size ||
	    zvisor_arch_vcpu_entry_validate(boot->entry_gpa,
					     region->guest.size - offset) != 0) {
		LOG_DBG("vm%" PRIu32 " vcpu%" PRIu64 " pcpu%u: CPU_ON rejected entry=%#" PRIx64
			" ret=%d",
			vm->config->id, vcpu->config->id, vcpu->data->lcpu,
			boot->entry_gpa, -EFAULT);
		return -EFAULT;
	}

	if (!zvisor_vm_operation_begin(vm)) {
		return -ECANCELED;
	}

	key = k_spin_lock(&vm->data->lock);
	ret = 0;
	if (vm->data->state != ZVISOR_VM_RUNNING ||
	    vm->data->stop_requested || vm->data->fault_pending) {
		ret = -ECANCELED;
	}
	for (size_t i = 0U; ret == 0 && i < vm->config->vcpu_count; i++) {
		if (vm->config->vcpus[i].data->stop_requested) {
			ret = -ECANCELED;
		}
	}
	if (ret == 0) {
		if (vcpu->data->starting) {
			ret = -EINPROGRESS;
		} else if (vcpu->data->state != ZVISOR_VCPU_OFFLINE) {
			ret = -EALREADY;
		} else {
			vcpu->data->boot = *boot;
			prepared = *boot;
			vcpu->data->starting = true;
		}
	}
	k_spin_unlock(&vm->data->lock, key);
	if (ret == 0) {
		ret = zvisor_arch_vcpu_reset(vcpu, &prepared);
		key = k_spin_lock(&vm->data->lock);
		if (ret == 0 &&
		    (vm->data->state != ZVISOR_VM_RUNNING ||
		     vm->data->stop_requested ||
		     vm->data->fault_pending ||
		     vcpu->data->stop_requested)) {
			ret = -ECANCELED;
		}
		if (ret == 0) {
			vcpu->data->state = ZVISOR_VCPU_RUNNING;
		} else {
			vcpu->data->state = ZVISOR_VCPU_OFFLINE;
		}
		vcpu->data->starting = false;
		k_spin_unlock(&vm->data->lock, key);
	}
	LOG_DBG("vm%" PRIu32 " vcpu%" PRIu64 " pcpu%u: CPU_ON entry=%#" PRIx64 " ret=%d",
		vm->config->id, vcpu->config->id, vcpu->data->lcpu,
		boot->entry_gpa, ret);
	if (ret == 0) {
		zvisor_vcpu_wake(vcpu);
	}
	zvisor_vm_operation_end(vm);
	return ret;
}

static void vcpu_power_off_locked(const struct zvisor_vcpu *vcpu)
{
	vcpu->data->state = ZVISOR_VCPU_OFFLINE;
	vcpu->data->starting = false;
}

int zvisor_vcpu_run(const struct zvisor_vcpu *vcpu, enum zvisor_exit_reason *reason)
{
	struct zvisor_vcpu_data *data;
	k_spinlock_key_t key;
	unsigned int irq_key;
	int ret = 0;
	bool log_cpu_off = false;

	if (vcpu == NULL || reason == NULL) {
		return -EINVAL;
	}
	data = vcpu->data;

	irq_key = irq_lock();
	if (!zvisor_vm_operation_begin(vcpu->vm)) {
		irq_unlock(irq_key);
		return -ECANCELED;
	}
	key = k_spin_lock(&vcpu->vm->data->lock);
	if (vcpu->vm->data->state != ZVISOR_VM_RUNNING ||
	    vcpu->vm->data->stop_requested ||
	    vcpu->vm->data->fault_pending || data->stop_requested) {
		ret = -ECANCELED;
	} else if (data->executing) {
		ret = -EBUSY;
	} else if (data->starting || data->state != ZVISOR_VCPU_RUNNING) {
		ret = -EAGAIN;
	} else {
		ret = 0;
	}
	if (ret != 0) {
		k_spin_unlock(&vcpu->vm->data->lock, key);
		zvisor_vm_operation_end(vcpu->vm);
		irq_unlock(irq_key);
		return ret;
	}
	data->executing = true;
	k_spin_unlock(&vcpu->vm->data->lock, key);
	irq_unlock(irq_key);

	ret = zvisor_vcpu_is_stopping(vcpu) ? -ECANCELED :
		zvisor_arch_vcpu_run(vcpu, reason);
	irq_key = irq_lock();
	key = k_spin_lock(&vcpu->vm->data->lock);
	data->executing = false;
	if (ret == 0 && *reason == ZVISOR_EXIT_CPU_OFF) {
		vcpu_power_off_locked(vcpu);
		log_cpu_off = true;
	}
	k_spin_unlock(&vcpu->vm->data->lock, key);
	zvisor_vm_operation_end(vcpu->vm);
	irq_unlock(irq_key);
	if (log_cpu_off) {
		LOG_DBG("vm%" PRIu32 " vcpu%" PRIu64 " pcpu%u: power OFF", vcpu->vm->config->id,
			vcpu->config->id, vcpu->data->lcpu);
	}
	return ret;
}

void zvisor_vcpu_stop_request(const struct zvisor_vcpu *vcpu)
{
	k_spinlock_key_t key = k_spin_lock(&vcpu->vm->data->lock);

	vcpu->data->stop_requested = true;
	k_spin_unlock(&vcpu->vm->data->lock, key);
	zvisor_arch_vm_stop_notify(vcpu->vm);
}

void zvisor_vcpu_thread_exit(const struct zvisor_vcpu *vcpu)
{
	zvisor_vcpu_stop_request(vcpu);
}
