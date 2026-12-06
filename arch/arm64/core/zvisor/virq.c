/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/arch.h>

#if defined(CONFIG_ZVISOR_ARM64)
#include "arm64.h"
#endif

#include "virq.h"

/*
 * Packed 63-bit route descriptor stored atomically per physical INTID. Bit 63
 * stays zero so every packed value is non-negative in signed atomic_val_t.
 */
#define ROUTE_VALID_BIT    BIT64(0)
#define ROUTE_VCPU_SHIFT   8U
#define ROUTE_VCPU_MASK    GENMASK64(15, 8)
#define ROUTE_VM_IDX_SHIFT 16U
#define ROUTE_VM_IDX_MASK  GENMASK64(31, 16)
#define ROUTE_SEQ_SHIFT    32U
#define ROUTE_SEQ_VAL_MASK BIT64_MASK(31)

BUILD_ASSERT(sizeof(atomic_val_t) >= sizeof(uint64_t));
BUILD_ASSERT(ZVISOR_STORAGE_VM_COUNT <= ((size_t)UINT16_MAX + 1U));

static struct k_spinlock route_lock;
static atomic_t route_entries[ZVISOR_MAX_INTID];
static atomic_t route_reserved[(ZVISOR_MAX_INTID + 31U) / 32U];
static atomic_t route_refs[ZVISOR_STORAGE_VM_COUNT];
static struct k_sem route_idle[ZVISOR_STORAGE_VM_COUNT];

static int vgic_route_init(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(route_idle); i++) {
		(void)k_sem_init(&route_idle[i], 0, 1);
	}
	return 0;
}

SYS_INIT(vgic_route_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

static inline uint8_t route_vcpu(uint64_t entry)
{
	return (uint8_t)((entry & ROUTE_VCPU_MASK) >> ROUTE_VCPU_SHIFT);
}

static inline uint16_t route_vm_idx(uint64_t entry)
{
	return (uint16_t)((entry & ROUTE_VM_IDX_MASK) >> ROUTE_VM_IDX_SHIFT);
}

static inline uint64_t route_seq(uint64_t entry)
{
	return (entry >> ROUTE_SEQ_SHIFT) & ROUTE_SEQ_VAL_MASK;
}

static inline uint64_t route_seq_next(uint64_t entry)
{
	return (route_seq(entry) + 1ULL) & ROUTE_SEQ_VAL_MASK;
}

static inline uint64_t route_pack(bool valid, uint8_t vcpu, uint16_t vm_index,
				  uint64_t seq)
{
	uint64_t entry = ((seq & ROUTE_SEQ_VAL_MASK) << ROUTE_SEQ_SHIFT);

	if (valid) {
		entry |= ROUTE_VALID_BIT |
			 (((uint64_t)vcpu) << ROUTE_VCPU_SHIFT) |
			 (((uint64_t)vm_index) << ROUTE_VM_IDX_SHIFT);
	}
	return entry;
}

static const struct zvisor_vm *route_vm_by_index(uint16_t index)
{
	const struct zvisor_vm *vm = NULL;
	size_t count = 0U;

	STRUCT_SECTION_COUNT(zvisor_vm, &count);
	if ((size_t)index < count && (size_t)index < ARRAY_SIZE(route_refs)) {
		STRUCT_SECTION_GET(zvisor_vm, index, &vm);
	}
	return vm;
}

static void route_clear_if_vm_locked(uint32_t intid, uint16_t vm_index)
{
	for (;;) {
		uint64_t cur = (uint64_t)atomic_get(&route_entries[intid]);
		uint64_t next;

		if ((cur & ROUTE_VALID_BIT) == 0U ||
		    route_vm_idx(cur) != vm_index) {
			break;
		}
		next = route_pack(false, 0U, 0U, route_seq_next(cur));
		if (atomic_cas(&route_entries[intid], (atomic_val_t)cur,
			       (atomic_val_t)next)) {
			break;
		}
	}
}

int zvisor_irq_route_register(const struct zvisor_vm *vm, uint32_t intid,
			      uint8_t vcpu)
{
	k_spinlock_key_t key;
	uint16_t vm_index;
	uint64_t cur;
	int ret = 0;

	if (vm == NULL || intid < 32U || intid >= ZVISOR_MAX_INTID ||
	    vcpu >= vm->config->vcpu_count) {
		return -EINVAL;
	}
	vm_index = (uint16_t)zvisor_vm_index_get(vm);
	__ASSERT_NO_MSG(vm_index < ZVISOR_STORAGE_VM_COUNT);

	key = k_spin_lock(&route_lock);
	(void)atomic_or(&route_reserved[intid / 32U],
			(atomic_val_t)BIT(intid % 32U));
	cur = (uint64_t)atomic_get(&route_entries[intid]);
	if ((cur & ROUTE_VALID_BIT) != 0U) {
		ret = (route_vm_idx(cur) == vm_index &&
		       route_vcpu(cur) == vcpu) ? -EALREADY : -EBUSY;
	} else {
		uint64_t next = route_pack(true, vcpu, vm_index,
					   route_seq_next(cur));

		(void)atomic_set(&route_entries[intid], (atomic_val_t)next);
	}
	k_spin_unlock(&route_lock, key);
	return ret;
}

void zvisor_vgic_route_update(uint32_t intid, uint32_t vcpu, void *user_data)
{
	const struct zvisor_vm *vm = user_data;
	uint16_t vm_index;

	if (vm == NULL || intid < 32U || intid >= ZVISOR_MAX_INTID ||
	    vcpu >= vm->config->vcpu_count || vcpu > UINT8_MAX) {
		return;
	}
	vm_index = (uint16_t)zvisor_vm_index_get(vm);
	__ASSERT_NO_MSG(vm_index < ZVISOR_STORAGE_VM_COUNT);
	for (;;) {
		uint64_t cur = (uint64_t)atomic_get(&route_entries[intid]);
		uint64_t next;

		if ((cur & ROUTE_VALID_BIT) == 0U ||
		    route_vm_idx(cur) != vm_index) {
			break;
		}
		next = route_pack(true, (uint8_t)vcpu, vm_index,
				  route_seq(cur));
		if (next == cur ||
		    atomic_cas(&route_entries[intid], (atomic_val_t)cur,
			       (atomic_val_t)next)) {
			break;
		}
	}
}

void zvisor_irq_route_remove(const struct zvisor_vm *vm, uint32_t intid)
{
	k_spinlock_key_t key;
	uint16_t vm_index;

	if (vm == NULL || intid < 32U || intid >= ZVISOR_MAX_INTID) {
		return;
	}
	vm_index = (uint16_t)zvisor_vm_index_get(vm);
	__ASSERT_NO_MSG(vm_index < ZVISOR_STORAGE_VM_COUNT);
	key = k_spin_lock(&route_lock);
	route_clear_if_vm_locked(intid, vm_index);
	k_spin_unlock(&route_lock, key);
}

void zvisor_irq_route_remove_all(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key;
	uint16_t vm_index;

	if (vm == NULL) {
		return;
	}
	vm_index = (uint16_t)zvisor_vm_index_get(vm);
	__ASSERT_NO_MSG(vm_index < ZVISOR_STORAGE_VM_COUNT);
	key = k_spin_lock(&route_lock);
	for (uint32_t intid = 32U; intid < ZVISOR_MAX_INTID; intid++) {
		route_clear_if_vm_locked(intid, vm_index);
	}
	k_spin_unlock(&route_lock, key);
}

static void route_refs_drop_index(size_t index)
{
	if (index < ARRAY_SIZE(route_refs) &&
	    atomic_dec(&route_refs[index]) == 1) {
		k_sem_give(&route_idle[index]);
	}
}

static void route_refs_drop(const struct zvisor_vm *vm)
{
	route_refs_drop_index(zvisor_vm_index_get(vm));
}

bool zvisor_irq_route_claim(uint32_t intid, const struct zvisor_vm **vm,
			    uint8_t *vcpu)
{
	const struct zvisor_vm *target;
	uint64_t confirm;
	uint64_t entry;
	uint16_t index;

	if (vm == NULL || vcpu == NULL || intid < 32U ||
	    intid >= ZVISOR_MAX_INTID) {
		return false;
	}
	entry = (uint64_t)atomic_get(&route_entries[intid]);
	if ((entry & ROUTE_VALID_BIT) == 0U) {
		return false;
	}
	index = route_vm_idx(entry);
	target = route_vm_by_index(index);
	if (target == NULL) {
		return false;
	}

	/*
	 * SEQ_CST increment before re-reading the route descriptor orders this
	 * claim with route_clear_if_vm_locked() + zvisor_irq_route_quiesce().
	 */
	(void)atomic_inc(&route_refs[index]);
	confirm = (uint64_t)atomic_get(&route_entries[intid]);
	if ((confirm & ROUTE_VALID_BIT) == 0U ||
	    route_vm_idx(confirm) != index ||
	    route_seq(confirm) != route_seq(entry)) {
		route_refs_drop_index(index);
		return false;
	}
	if (!zvisor_vm_operation_begin(target)) {
		route_refs_drop_index(index);
		return false;
	}
	*vm = target;
	*vcpu = route_vcpu(confirm);
	return true;
}

bool zvisor_irq_route_reserved(uint32_t intid)
{
	uintptr_t word;

	if (intid < 32U || intid >= ZVISOR_MAX_INTID) {
		return false;
	}
	word = (uintptr_t)atomic_get(&route_reserved[intid / 32U]);
	return (word & (uintptr_t)BIT(intid % 32U)) != 0U;
}

void zvisor_irq_route_release(const struct zvisor_vm *vm)
{
	if (vm == NULL) {
		return;
	}
	zvisor_vm_operation_end(vm);
	route_refs_drop(vm);
}

int zvisor_irq_route_quiesce_timeout(const struct zvisor_vm *vm,
				     k_timepoint_t deadline)
{
	uint16_t index;

	if (vm == NULL) {
		return 0;
	}
	index = (uint16_t)zvisor_vm_index_get(vm);
	__ASSERT_NO_MSG(index < ZVISOR_STORAGE_VM_COUNT);
	while (atomic_get(&route_refs[index]) != 0) {
		if (sys_timepoint_expired(deadline)) {
			return -ETIMEDOUT;
		}
		(void)k_sem_take(&route_idle[index],
				 sys_timepoint_timeout(deadline));
	}
	return 0;
}

void zvisor_irq_route_quiesce(const struct zvisor_vm *vm)
{
	(void)zvisor_irq_route_quiesce_timeout(vm,
					       sys_timepoint_calc(K_FOREVER));
}

#if defined(CONFIG_ZVISOR_ARM64)
int zvisor_vgic_start(const struct zvisor_vm *vm)
{
	int ret;

	if (vm == NULL) {
		return -EINVAL;
	}
	ret = gicv3_virt_start(&zvisor_arm64_vm_arch(vm)->vgic.state);
	if (ret == 0) {
		zvisor_arm64_vm_arch(vm)->vgic.active = true;
	}
	return ret;
}

int zvisor_vgic_stop_timeout(const struct zvisor_vm *vm, k_timepoint_t deadline)
{
	int ret;
	int quiesce_ret;

	if (vm == NULL) {
		return -EINVAL;
	}
	/*
	 * Disable physical delivery and drain in-flight handlers while
	 * retaining the static routes.  A CPU can have acknowledged an INTID
	 * before it observes the disable; keeping the route lets that
	 * acknowledgment be handled as a dropped delivery instead of falling
	 * through to an unconnected Host handler.
	 */
	ret = gicv3_virt_stop(&zvisor_arm64_vm_arch(vm)->vgic.state);
	zvisor_arm64_vm_arch(vm)->vgic.active = false;
	quiesce_ret = zvisor_irq_route_quiesce_timeout(vm, deadline);
	if (ret != 0) {
		return ret;
	}
	return quiesce_ret;
}

int zvisor_vgic_stop(const struct zvisor_vm *vm)
{
	return zvisor_vgic_stop_timeout(vm, sys_timepoint_calc(K_FOREVER));
}

void zvisor_vgic_release(const struct zvisor_vm *vm)
{
	if (vm == NULL) {
		return;
	}
	(void)zvisor_vgic_stop(vm);
	zvisor_irq_route_remove_all(vm);
	zvisor_irq_route_quiesce(vm);
}

int zvisor_vgic_ensure_started(const struct zvisor_vm *vm)
{
	if (vm == NULL) {
		return -EINVAL;
	}
	if (!zvisor_arm64_vm_arch(vm)->vgic.active &&
	    zvisor_vm_state_get(vm) == ZVISOR_VM_RUNNING) {
		return zvisor_vgic_start(vm);
	}
	return 0;
}
#else
int zvisor_vgic_start(const struct zvisor_vm *vm)
{
	ARG_UNUSED(vm);
	return -ENOTSUP;
}

int zvisor_vgic_stop_timeout(const struct zvisor_vm *vm, k_timepoint_t deadline)
{
	if (vm == NULL) {
		return -EINVAL;
	}
	return zvisor_irq_route_quiesce_timeout(vm, deadline);
}

int zvisor_vgic_stop(const struct zvisor_vm *vm)
{
	return zvisor_vgic_stop_timeout(vm, sys_timepoint_calc(K_FOREVER));
}

int zvisor_vgic_ensure_started(const struct zvisor_vm *vm)
{
	ARG_UNUSED(vm);
	return -ENOTSUP;
}

void zvisor_vgic_release(const struct zvisor_vm *vm)
{
	if (vm != NULL) {
		(void)zvisor_vgic_stop(vm);
		zvisor_irq_route_remove_all(vm);
		zvisor_irq_route_quiesce(vm);
	}
}
#endif
