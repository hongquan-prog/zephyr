/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <string.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/esr.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/arch/arm64/timer.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/drivers/timer/arm_arch_timer.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>

#include <kernel_arch_interface.h>
#include <ksched.h>
#include <mmu.h>

#include <zephyr/zvisor/internal/arch.h>
#include <zephyr/zvisor/internal/vaddr.h>
#include <zephyr/zvisor/internal/vcpu.h>
#include <zephyr/zvisor/internal/vdev.h>
#include <zephyr/zvisor/internal/vm.h>
#include <zephyr/zvisor_generated.h>
#include "arm64.h"
#include "virq.h"
#include "vtimer.h"

LOG_MODULE_REGISTER(zvisor_arm64, CONFIG_ZVISOR_ARM64_LOG_LEVEL);

/* Host interrupt dispatch entry implemented in isr_wrapper.S. */
extern void z_arm64_irq_dispatch(uint32_t intid);

BUILD_ASSERT(CONFIG_ZVISOR_ARM64_STAGE2_MAX_TABLES >= ARM64_STAGE2_ROOT_TABLES,
	     "CONFIG_ZVISOR_ARM64_STAGE2_MAX_TABLES is smaller than ARM64_STAGE2_ROOT_TABLES");
BUILD_ASSERT(IS_ENABLED(CONFIG_ARM64_VTIMER),
	     "ZVisor ARM64 requires CONFIG_ARM64_VTIMER");
BUILD_ASSERT(ZVISOR_GENERATED_MAX_VCPUS_PER_VM <= GICV3_VIRT_MAX_VCPUS,
	     "VM vCPUs exceed GICV3_VIRT_MAX_VCPUS");
BUILD_ASSERT(ZVISOR_GENERATED_MAX_VIRQ_PER_VM <= GICV3_VIRT_VIRTUAL_SPI_MAX,
	     "VM emulated device IRQs exceed GICV3_VIRT_VIRTUAL_SPI_MAX");
BUILD_ASSERT(ZVISOR_GENERATED_MAX_PASSTHROUGH_PER_VM <= GICV3_VIRT_MAX_OWNED_SPIS,
	     "VM passthrough IRQs exceed GICV3_VIRT_MAX_OWNED_SPIS");

#define ARM64_STAGE2_VM_STRIDE \
	ROUND_UP((size_t)CONFIG_ZVISOR_ARM64_STAGE2_MAX_TABLES, \
		 (size_t)ARM64_STAGE2_ROOT_TABLES)
#define ARM64_STAGE2_STORAGE_TABLES \
	((size_t)ZVISOR_STORAGE_VM_COUNT * ARM64_STAGE2_VM_STRIDE)

static size_t arm64_vcpu_base(const struct zvisor_vm *vm)
{
	size_t base = 0U;

	STRUCT_SECTION_FOREACH(zvisor_vm, other) {
		if (other == vm) {
			break;
		}
		if (other->config != NULL) {
			base += other->config->vcpu_count;
		}
	}
	return base;
}

struct zvisor_vm_arch *zvisor_arm64_vm_arch(const struct zvisor_vm *vm)
{
	static struct zvisor_vm_arch arm64_vm_arch[ZVISOR_STORAGE_VM_COUNT];
	static struct gicv3_virt_cpu_state arm64_gic_cpus[ZVISOR_STORAGE_VCPU_COUNT];
	static uint64_t arm64_stage2_tables[ARM64_STAGE2_STORAGE_TABLES][ARM64_STAGE2_XLAT_ENTRIES]
		__aligned(ARM64_STAGE2_ROOT_ALIGN);
	struct zvisor_vm_arch *arch = zvisor_vm_arch_data_get(vm);

	if (arch == NULL) {
		size_t index = zvisor_vm_index_get(vm);
		size_t vcpu_base;
		size_t stage2_offset;

		__ASSERT_NO_MSG(index < ARRAY_SIZE(arm64_vm_arch));
		vcpu_base = arm64_vcpu_base(vm);
		stage2_offset = index * ARM64_STAGE2_VM_STRIDE;
		__ASSERT_NO_MSG(vcpu_base + vm->config->vcpu_count <=
				ARRAY_SIZE(arm64_gic_cpus));
		arch = &arm64_vm_arch[index];
		arch->stage2.tables = &arm64_stage2_tables[stage2_offset];
		arch->stage2.table_cap = CONFIG_ZVISOR_ARM64_STAGE2_MAX_TABLES;
		arch->vgic.cpus = &arm64_gic_cpus[vcpu_base];
		(void)k_mutex_init(&arch->vgic.sync_lock);
		(void)k_condvar_init(&arch->vgic.sync_cond);
		(void)atomic_clear(&arch->vgic.sync_waiters);
		arch->vgic.sync_owner = -1;
		zvisor_vm_arch_data_set(vm, arch);
	}
	return arch;
}

struct zvisor_vcpu_arch *zvisor_arm64_vcpu_arch(const struct zvisor_vcpu *vcpu)
{
	static struct zvisor_vcpu_arch arm64_vcpu_arch[ZVISOR_STORAGE_VCPU_COUNT];
	struct zvisor_vcpu_arch *arch = zvisor_vcpu_arch_data_get(vcpu);

	if (arch == NULL) {
		size_t slot = arm64_vcpu_base(vcpu->vm) + zvisor_vcpu_index_get(vcpu);

		__ASSERT_NO_MSG(slot < ARRAY_SIZE(arm64_vcpu_arch));
		arch = &arm64_vcpu_arch[slot];
		zvisor_vcpu_arch_data_set(vcpu, arch);
	}
	return arch;
}

#define ARM64_GIC_V3_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(arm_gic_v3)
BUILD_ASSERT(DT_NODE_EXISTS(ARM64_GIC_V3_NODE) &&
	     DT_IRQ_HAS_IDX(ARM64_GIC_V3_NODE, 0),
	     "Host GICv3 devicetree node must declare its maintenance IRQ");
#define ARM64_GIC_MAINTENANCE_IRQ DT_IRQN(ARM64_GIC_V3_NODE)
#define ARM64_GIC_SPI_BASE 32U
#define ARM64_CTR_IMINLINE_MASK GENMASK64(3, 0)
#define ARM64_CTR_DMINLINE_MASK GENMASK64(19, 16)
#define ARM64_CTR_L1IP_MASK GENMASK64(15, 14)
#define ARM64_CTR_L1IP_PIPT 3U

enum arm64_dev_irq_flag {
	ARM64_DEV_IRQ_FLAG_PENDING = 0,
	ARM64_DEV_IRQ_FLAG_SYNCING = 1,
};

struct arm64_gic_cpu_state {
	bool initialized;
	bool maint_irq_enabled;
	bool vtimer_irq_enabled;
};

static struct arm64_gic_cpu_state arm64_gic_cpu_states[CONFIG_MP_MAX_NUM_CPUS];

/* Keep a far-future Guest deadline representable by the kernel timer. */
#ifdef CONFIG_TIMEOUT_64BIT
#define ARM64_WAKE_TIMER_MAX_NS                                                                    \
	((uint64_t)MAX(CONFIG_SYS_CLOCK_MAX_TIMEOUT_DAYS, 1) * 24ULL * 60ULL * 60ULL * NSEC_PER_SEC)
#else
#define ARM64_WAKE_TIMER_MAX_NS k_ticks_to_ns_floor64(INT32_MAX)
#endif

static uint64_t arm64_wake_timer_freq;

static uint64_t arm64_wake_timer_ticks_to_ns(uint64_t ticks)
{
	uint64_t seconds;
	uint64_t remainder;

	if (arm64_wake_timer_freq == 0U) {
		return ARM64_WAKE_TIMER_MAX_NS;
	}
	seconds = ticks / arm64_wake_timer_freq;
	remainder = ticks % arm64_wake_timer_freq;
	if (seconds >= ARM64_WAKE_TIMER_MAX_NS / NSEC_PER_SEC) {
		return ARM64_WAKE_TIMER_MAX_NS;
	}
	if (remainder > UINT64_MAX / NSEC_PER_SEC) {
		return MIN(seconds * NSEC_PER_SEC +
			   DIV_ROUND_UP(remainder, arm64_wake_timer_freq / NSEC_PER_SEC),
			   ARM64_WAKE_TIMER_MAX_NS);
	}
	return MIN(seconds * NSEC_PER_SEC +
		   DIV_ROUND_UP(remainder * NSEC_PER_SEC, arm64_wake_timer_freq),
		   ARM64_WAKE_TIMER_MAX_NS);
}

static uint64_t arm64_wake_timer_remaining_ns(const struct zvisor_vcpu_arch *arch)
{
	uint64_t now = arm_arch_timer_count() - arch->wake.offset;

	/* ARMv8-A virtual timer compare uses an unsigned 64-bit threshold. */
	if (now >= arch->wake.deadline) {
		return 0U;
	}
	return arm64_wake_timer_ticks_to_ns(arch->wake.deadline - now);
}

static void arm64_wake_timer_fire(const struct zvisor_vcpu *vcpu,
				  struct zvisor_vcpu_arch *arch)
{
	arch->wake.armed = false;
	arm64_vtimer_set_pending(&arch->vtimer);
	(void)gicv3_virt_set_ppi_level(&zvisor_arm64_vm_arch(vcpu->vm)->vgic.state,
				       zvisor_vcpu_index_get(vcpu),
				       ARM_TIMER_VIRTUAL_IRQ, true);
	zvisor_vcpu_wake(vcpu);
}

static void arm64_wake_timer_expiry(struct k_timer *timer)
{
	const struct zvisor_vcpu *vcpu = k_timer_user_data_get(timer);
	struct zvisor_vcpu_arch *arch = zvisor_arm64_vcpu_arch(vcpu);
	k_spinlock_key_t key;
	uint64_t remaining_ns;

	key = k_spin_lock(&arch->wake.lock);
	if (arch->wake.stopped || !arch->wake.armed) {
		k_spin_unlock(&arch->wake.lock, key);
		return;
	}
	remaining_ns = arm64_wake_timer_remaining_ns(arch);
	/* Cancellation and quiescence serialize with injection and rearming. */
	if (remaining_ns == 0U) {
		arm64_wake_timer_fire(vcpu, arch);
	} else {
		k_timer_start(timer, K_NSEC(remaining_ns), K_NO_WAIT);
	}
	k_spin_unlock(&arch->wake.lock, key);
}

static void arm64_wake_timer_cancel(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_arch *arch = zvisor_arm64_vcpu_arch(vcpu);
	k_spinlock_key_t key;

	key = k_spin_lock(&arch->wake.lock);
	arch->wake.armed = false;
	k_timer_stop(&arch->wake.timer);
	k_spin_unlock(&arch->wake.lock, key);
}

static void arm64_wake_timer_reset(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_arch *arch = zvisor_arm64_vcpu_arch(vcpu);
	k_spinlock_key_t key;

	key = k_spin_lock(&arch->wake.lock);
	arch->wake.armed = false;
	arch->wake.stopped = false;
	arch->wake.deadline = UINT64_MAX;
	arch->wake.offset = 0U;
	k_timer_stop(&arch->wake.timer);
	k_spin_unlock(&arch->wake.lock, key);
}

static int arm64_wake_timer_quiesce(const struct zvisor_vcpu *vcpu,
				    k_timepoint_t deadline)
{
	struct zvisor_vcpu_arch *arch = zvisor_arm64_vcpu_arch(vcpu);
	k_spinlock_key_t key;

	ARG_UNUSED(deadline);

	/*
	 * arm64_wake_timer_expiry() runs its entire body under wake.lock
	 * and exits immediately once wake.stopped is set, so acquiring
	 * the lock and stopping the timer here guarantees quiescence.
	 */
	key = k_spin_lock(&arch->wake.lock);
	arch->wake.stopped = true;
	arch->wake.armed = false;
	k_timer_stop(&arch->wake.timer);
	k_spin_unlock(&arch->wake.lock, key);
	return 0;
}

static void arm64_wake_timer_program(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_arch *arch = zvisor_arm64_vcpu_arch(vcpu);
	const uint64_t cntv_ctl = arch->ctx.vtimer.cntv_ctl;
	const bool enabled =
		(cntv_ctl & (CNTV_CTL_ENABLE_BIT | CNTV_CTL_IMASK_BIT)) ==
		CNTV_CTL_ENABLE_BIT && arch->ctx.vtimer.cntv_cval != UINT64_MAX;
	k_spinlock_key_t key;

	key = k_spin_lock(&arch->wake.lock);
	k_timer_stop(&arch->wake.timer);
	arch->wake.stopped = false;
	arch->wake.armed = false;
	arch->wake.deadline = arch->ctx.vtimer.cntv_cval;
	arch->wake.offset = arch->ctx.vtimer.cntvoff;
	if (enabled) {
		uint64_t remaining_ns = arm64_wake_timer_remaining_ns(arch);

		if (remaining_ns == 0U) {
			arm64_wake_timer_fire(vcpu, arch);
		} else {
			arch->wake.armed = true;
			k_timer_start(&arch->wake.timer, K_NSEC(remaining_ns), K_NO_WAIT);
		}
	}
	k_spin_unlock(&arch->wake.lock, key);
}

/*
 * Prepare a vCPU for a Guest idle wait.  The wake timer is armed first, then
 * the vGIC is re-sampled: an interrupt that became pending before this point
 * must turn the wait into an immediate re-entry instead of a lost wakeup.
 */
static void arm64_wait_prepare(const struct zvisor_vcpu *vcpu, uint32_t index,
			       enum zvisor_exit_reason *reason)
{
	struct zvisor_vm_arch *arch = zvisor_arm64_vm_arch(vcpu->vm);

	arm64_wake_timer_program(vcpu);
	if ((arch->dev_irq.has_irqs && atomic_get(&arch->dev_irq.flags) != 0) ||
	    gicv3_virt_cpu_has_pending(&arch->vgic.state, index)) {
		*reason = ZVISOR_EXIT_IRQ;
	}
}

static void arm64_gic_maintenance_isr(const void *arg)
{
	/*
	 * The interrupted vCPU exits to Host context and refills its saved LRs
	 * on the next entry.  Keep the PPI enabled so the next completion can
	 * report progress as well.
	 */
	ARG_UNUSED(arg);
}

static bool arm64_drop_acknowledged_irq(uint32_t intid)
{
	write_sysreg(intid, ICC_EOIR1_EL1);
	write_sysreg(intid, ICC_DIR_EL1);
	return true;
}

static void arm64_dispatch_routed_irq(const struct zvisor_vm *vm, uint32_t irq_id,
				      uint32_t vcpu)
{
	uint32_t routed_vcpu = vcpu;
	int ret;

	ret = gicv3_virt_phy_irq_enter_routed(&zvisor_arm64_vm_arch(vm)->vgic.state,
					      irq_id, &routed_vcpu);
	if (ret == 0 && routed_vcpu < vm->config->vcpu_count) {
		/* EOImode=1: drop priority, leave the physical EOI to the Guest. */
		write_sysreg(irq_id, ICC_EOIR1_EL1);
		zvisor_vcpu_wake(&vm->config->vcpus[routed_vcpu]);
	} else {
		write_sysreg(irq_id, ICC_EOIR1_EL1);
		write_sysreg(irq_id, ICC_DIR_EL1);
	}
}

bool zvisor_arm64_irq_enter(uint32_t irq_id)
{
	const struct zvisor_vm *vm = NULL;
	uint8_t vcpu = 0U;

	if (!zvisor_irq_route_reserved(irq_id)) {
		return false;
	}
	if (!zvisor_irq_route_claim(irq_id, &vm, &vcpu)) {
		return arm64_drop_acknowledged_irq(irq_id);
	}
	arm64_dispatch_routed_irq(vm, irq_id, vcpu);
	zvisor_irq_route_release(vm);
	return true;
}

static void arm64_gic_ppi_set_enabled(uint32_t irq, bool *cached, bool enable)
{
	if (*cached == enable) {
		return;
	}
	if (enable) {
		irq_enable(irq);
	} else {
		irq_disable(irq);
	}
	*cached = enable;
}

static void arm64_gic_cpu_prepare(uint32_t cpu)
{
	struct arm64_gic_cpu_state *cpu_state;

	if ((size_t)cpu >= ARRAY_SIZE(arm64_gic_cpu_states)) {
		return;
	}
	cpu_state = &arm64_gic_cpu_states[cpu];
	if (cpu_state->initialized) {
		return;
	}
	/* PPI priorities and enables are banked per redistributor. */
	arm_gic_irq_set_priority(ARM64_GIC_MAINTENANCE_IRQ, 0xa0U, 0U);
	arm_gic_irq_set_priority(ARM_TIMER_VIRTUAL_IRQ,
				 ARM_TIMER_VIRTUAL_PRIO,
				 ARM_TIMER_VIRTUAL_FLAGS);
	cpu_state->maint_irq_enabled = irq_is_enabled(ARM64_GIC_MAINTENANCE_IRQ) != 0;
	cpu_state->vtimer_irq_enabled = irq_is_enabled(ARM_TIMER_VIRTUAL_IRQ) != 0;
	cpu_state->initialized = true;
}

static void arm64_gic_host_irq_init(void)
{
	unsigned int key = arch_irq_lock();
	uint32_t cpu = arch_curr_cpu()->id;

	IRQ_CONNECT(ARM64_GIC_MAINTENANCE_IRQ, 0xa0U, arm64_gic_maintenance_isr, NULL, 0U);
	if ((size_t)cpu < ARRAY_SIZE(arm64_gic_cpu_states)) {
		struct arm64_gic_cpu_state *cpu_state = &arm64_gic_cpu_states[cpu];

		arm64_gic_cpu_prepare(cpu);
		arm64_gic_ppi_set_enabled(ARM64_GIC_MAINTENANCE_IRQ,
					  &cpu_state->maint_irq_enabled, false);
	} else {
		irq_disable(ARM64_GIC_MAINTENANCE_IRQ);
	}
	arch_irq_unlock(key);
}

void zvisor_arch_secondary_cpu_init(void)
{
	arm64_gic_cpu_prepare(arch_curr_cpu()->id);
}

static void arm64_gic_guest_irq_prepare(const struct zvisor_vcpu *vcpu)
{
	uint32_t cpu = arch_curr_cpu()->id;
	bool timer_in_flight =
		arm64_vtimer_pending(&zvisor_arm64_vcpu_arch(vcpu)->vtimer);

	if ((size_t)cpu < ARRAY_SIZE(arm64_gic_cpu_states)) {
		struct arm64_gic_cpu_state *cpu_state = &arm64_gic_cpu_states[cpu];

		if (!cpu_state->initialized) {
			arm64_gic_cpu_prepare(cpu);
		}
		arm64_gic_ppi_set_enabled(ARM64_GIC_MAINTENANCE_IRQ,
					  &cpu_state->maint_irq_enabled, true);
		arm64_gic_ppi_set_enabled(ARM_TIMER_VIRTUAL_IRQ,
					  &cpu_state->vtimer_irq_enabled,
					  !timer_in_flight);
		return;
	}

	irq_enable(ARM64_GIC_MAINTENANCE_IRQ);
	if (timer_in_flight) {
		irq_disable(ARM_TIMER_VIRTUAL_IRQ);
	} else {
		irq_enable(ARM_TIMER_VIRTUAL_IRQ);
	}
}

static int vm_arch_release(const struct zvisor_vm *vm)
{
	struct zvisor_vm_arch *arch = zvisor_arm64_vm_arch(vm);
	int ret;

	(void)zvisor_vgic_stop(vm);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		struct zvisor_vcpu_arch *vcpu_arch =
			zvisor_arm64_vcpu_arch(&vm->config->vcpus[i]);

		ret = arm64_wake_timer_quiesce(
			&vm->config->vcpus[i],
			sys_timepoint_calc(K_MSEC(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS)));
		if (ret != 0) {
			return ret;
		}
		arm64_vtimer_reset(&vcpu_arch->vtimer);
		vcpu_arch->ctx.lcpu = ZVISOR_LCPU_NONE;
		vcpu_arch->gic = (struct arm64_vcpu_gic){0};
	}
	zvisor_vgic_release(vm);
	ret = gicv3_virt_destroy(&arch->vgic.state);
	if (ret == -EINVAL) {
		ret = 0;
	}
	arm64_stage2_clear(&arch->stage2);
	return ret;
}

static uint32_t arm64_region_flags(const struct zvisor_vaddr_region *region)
{
	uint32_t flags = 0U;

	if (region->type != ZVISOR_REGION_RAM) {
		flags |= ARM64_STAGE2_DEVICE;
	}
	if ((region->guest.perm & ZVISOR_REGION_PERM_READ) != 0U) {
		flags |= ARM64_STAGE2_READ;
	}
	if ((region->guest.perm & ZVISOR_REGION_PERM_WRITE) != 0U) {
		flags |= ARM64_STAGE2_WRITE;
	}
	if ((region->guest.perm & ZVISOR_REGION_PERM_EXEC) != 0U) {
		flags |= ARM64_STAGE2_EXEC;
	}
	return flags;
}

static int map_region(struct arm64_stage2 *stage2, const struct zvisor_vaddr_region *region)
{
	struct arm64_stage2_region stage2_region = {
		.gpa = region->guest.base,
		.hpa = region->host.base,
		.size = region->guest.size,
		.flags = arm64_region_flags(region),
	};

	return arm64_stage2_map(stage2, &stage2_region);
}

int zvisor_arch_vm_map(const struct zvisor_vm *vm, const struct zvisor_vaddr_region *regions,
		       size_t count)
{
	struct arm64_stage2 *stage2;
	int ret;

	if (vm == NULL || regions == NULL || count == 0U) {
		return -EINVAL;
	}
	stage2 = &zvisor_arm64_vm_arch(vm)->stage2;
	if (stage2->vmid != 0U) {
		return -EALREADY;
	}
	ret = arm64_stage2_begin(stage2,
				 (uint16_t)(zvisor_vm_index_get(vm) + 1U));
	if (ret != 0) {
		return ret;
	}
	for (size_t i = 0U; i < count; i++) {
		const struct zvisor_vaddr_region *region = &regions[i];

		if (region->type == ZVISOR_REGION_MMIO_EMULATED) {
			if (region->vdev_window == NULL || region->host.size != 0U) {
				ret = -EINVAL;
				break;
			}
			if (region->guest.size == 0U ||
			    region->guest.base > UINT64_MAX - (region->guest.size - 1ULL) ||
			    (((region->guest.base + region->guest.size - 1ULL) >>
			      (CONFIG_ARM64_PA_BITS - 1U)) > 1ULL)) {
				ret = -ERANGE;
				break;
			}
			continue;
		}
		if ((region->type != ZVISOR_REGION_RAM &&
		     region->type != ZVISOR_REGION_MMIO_PASSTHROUGH) ||
		    region->vdev_window != NULL || region->host.size == 0U ||
		    region->guest.size > region->host.size) {
			ret = -EINVAL;
			break;
		}
		ret = map_region(stage2, region);
		if (ret != 0) {
			if (ret == -ENOSPC) {
				LOG_ERR("VM %u hit CONFIG_ZVISOR_ARM64_STAGE2_MAX_TABLES (%d)",
					vm->config->id, CONFIG_ZVISOR_ARM64_STAGE2_MAX_TABLES);
			}
			break;
		}
	}
	if (ret == 0) {
		ret = arm64_stage2_finish(stage2);
	}
	if (ret != 0) {
		arm64_stage2_clear(stage2);
	}
	return ret;
}

/* Cache maintenance instructions consume virtual addresses as integer operands. */
static inline uintptr_t arm64_va_to_uintptr(const void *address)
{
	return (uintptr_t)address;
}

static int arm64_cache_sync(void *address, size_t size)
{
	uint64_t ctr = read_sysreg(ctr_el0);
	size_t dcache_line_size = (size_t)4U << FIELD_GET(ARM64_CTR_DMINLINE_MASK, ctr);
	size_t icache_line_size = (size_t)4U << FIELD_GET(ARM64_CTR_IMINLINE_MASK, ctr);
	uintptr_t start = arm64_va_to_uintptr(address);
	uintptr_t current;
	uintptr_t end;

	if (size > UINTPTR_MAX - start) {
		return -ERANGE;
	}

	end = start + size;
	if (end > UINTPTR_MAX - (MAX(dcache_line_size, icache_line_size) - 1U)) {
		return -ERANGE;
	}

	/* Cache API support does not control the Host or Guest hardware caches. */
	for (current = ROUND_DOWN(start, dcache_line_size);
	     current < end; current += dcache_line_size) {
		__asm__ volatile("dc cvac, %0" :: "r"(current) : "memory");
	}
	barrier_dsync_fence_full();

	if (FIELD_GET(ARM64_CTR_L1IP_MASK, ctr) == ARM64_CTR_L1IP_PIPT) {
		for (current = ROUND_DOWN(start, icache_line_size);
		     current < end; current += icache_line_size) {
			__asm__ volatile("ic ivau, %0" :: "r"(current) : "memory");
		}
	} else {
		/*
		 * A virtually indexed instruction cache does not key on the
		 * temporary Host mapping, so invalidate it for all PEs and
		 * instruction sets instead of by address.
		 */
		__asm__ volatile("ic ialluis" : : : "memory");
	}

	barrier_dsync_fence_full();
	barrier_isync_fence_full();
	return 0;
}

/* Boot-mapped physical addresses require a uintptr_t cast for kernel VA translation. */
static inline void *arm64_hpa_to_va(uint64_t hpa)
{
	if (hpa > UINTPTR_MAX) {
		return NULL;
	}

	return K_MEM_BOOT_PHYS_TO_VIRT((uintptr_t)hpa);
}

#ifdef CONFIG_MMU
/*
 * Bounded window used to reach VM reservations that are outside the boot
 * mappings. Mapping the whole reservation at once can exhaust the kernel
 * virtual address space, so each chunk is mapped with k_mem_map_phys_guard()
 * and unmapped immediately after cache maintenance.
 */
#define ARM64_RAM_WINDOW_SIZE (16U * CONFIG_MMU_PAGE_SIZE)

/* k_mem_map_phys_guard() accepts host physical addresses as uintptr_t. */
static inline uintptr_t arm64_hpa_to_uintptr(uint64_t hpa)
{
	return (uintptr_t)hpa;
}

/* Linker symbols bound boot-mapped RAM in host physical address space. */
static inline uintptr_t arm64_boot_virt_to_phys(void *virt)
{
	return K_MEM_BOOT_VIRT_TO_PHYS(virt);
}

static int arm64_ram_fill_window(uint64_t destination_hpa, const void *source,
				 size_t size)
{
	static K_MUTEX_DEFINE(arm64_ram_window_lock);
	size_t page_size = CONFIG_MMU_PAGE_SIZE;
	uintptr_t address = arm64_hpa_to_uintptr(destination_hpa);
	size_t done = 0U;
	int ret = 0;

	(void)k_mutex_lock(&arm64_ram_window_lock, K_FOREVER);
	while (done < size) {
		uintptr_t current = address + done;
		size_t page_offset = current & (page_size - 1U);
		uintptr_t page = current - page_offset;
		size_t chunk = MIN(size - done,
				   ARM64_RAM_WINDOW_SIZE - page_offset);
		size_t mapped = ROUND_UP(page_offset + chunk, page_size);
		uint8_t *window;

		if (mapped == 0U || page > UINTPTR_MAX - (mapped - 1U)) {
			ret = -ERANGE;
			break;
		}
		window = k_mem_map_phys_guard(page, mapped,
					      K_MEM_CACHE_WB | K_MEM_PERM_RW |
					      K_MEM_MAP_UNINIT,
					      false);
		if (window == NULL) {
			ret = -ENOMEM;
			break;
		}
		if (source == NULL) {
			(void)memset(window + page_offset, 0, chunk);
		} else {
			(void)memcpy(window + page_offset,
				     (const uint8_t *)source + done, chunk);
		}
		ret = arm64_cache_sync(window + page_offset, chunk);
		k_mem_unmap_phys_guard(window, mapped, false);
		if (ret != 0) {
			break;
		}
		done += chunk;
	}
	(void)k_mutex_unlock(&arm64_ram_window_lock);

	return ret != 0 ? ret : (done == size ? 0 : -EIO);
}
#endif /* CONFIG_MMU */

static int arm64_ram_fill(uint64_t destination_hpa, const void *source,
			  size_t size)
{
#ifdef CONFIG_MMU
	const uintptr_t boot_ram_start =
		arm64_boot_virt_to_phys(_image_ram_start);
	const uintptr_t boot_ram_end =
		arm64_boot_virt_to_phys(_image_ram_end);
#endif
	void *destination;
	int ret;

	if (destination_hpa > UINTPTR_MAX || size > UINTPTR_MAX - destination_hpa) {
		return -ERANGE;
	}
	destination = arm64_hpa_to_va(destination_hpa);

#ifdef CONFIG_MMU
	/* Only the RAM covered by the Zephyr image is boot-mapped. */
	if (destination_hpa < boot_ram_start ||
	    destination_hpa + size > boot_ram_end) {
		return arm64_ram_fill_window(destination_hpa, source, size);
	}
#endif
	if (destination == NULL) {
		return -ERANGE;
	}

	if (source == NULL) {
		(void)memset(destination, 0, size);
	} else {
		(void)memcpy(destination, source, size);
	}
	ret = arm64_cache_sync(destination, size);
	return ret;
}

int zvisor_arch_payload_copy(uint64_t destination_hpa, const void *source,
			size_t size)
{
	if (source == NULL || size == 0U) {
		return -EINVAL;
	}
	return arm64_ram_fill(destination_hpa, source, size);
}

int zvisor_arch_ram_clear(uint64_t destination_hpa, size_t size)
{
	if (size == 0U) {
		return -EINVAL;
	}
	return arm64_ram_fill(destination_hpa, NULL, size);
}

void zvisor_arch_vm_dev_irq_notify(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key;

	if (vm == NULL || vm->data == NULL) {
		return;
	}

	/* VM creation binds and initializes the architecture state before READY. */
	key = k_spin_lock(&vm->data->lock);
	if (vm->data->state >= ZVISOR_VM_READY) {
		struct zvisor_vm_arch *arch = zvisor_vm_arch_data_get(vm);

		if (arch != NULL && arch->dev_irq.has_irqs) {
			atomic_set_bit(&arch->dev_irq.flags,
				       ARM64_DEV_IRQ_FLAG_PENDING);
		}
	}
	k_spin_unlock(&vm->data->lock, key);
}

static int update_device_irqs(const struct zvisor_vm *vm,
			      const struct zvisor_vcpu *current)
{
	struct zvisor_vm_arch *arch = zvisor_arm64_vm_arch(vm);
	uint64_t configured = 0U;
	uint64_t levels = 0U;
	uint64_t latched = 0U;
	uint64_t asserted;
	int ret = 0;

	if (!arch->dev_irq.has_irqs ||
	    atomic_get(&arch->dev_irq.flags) == 0) {
		return 0;
	}
	/*
	 * Sampling and committing must be one transaction: two vCPUs that
	 * interleave the two steps would publish levels in the wrong order.
	 */
	(void)k_mutex_lock(&arch->dev_irq.lock, K_FOREVER);
	/*
	 * Publish SYNCING before clearing PENDING in the same atomic word so
	 * another vCPU never observes flags == 0 while levels are being
	 * committed or a new notification races with completion.
	 */
	atomic_set_bit(&arch->dev_irq.flags, ARM64_DEV_IRQ_FLAG_SYNCING);
	if (!atomic_test_and_clear_bit(&arch->dev_irq.flags,
				       ARM64_DEV_IRQ_FLAG_PENDING)) {
		goto out;
	}
	/* Devices may share a level: aggregate every source before updating. */
	for (size_t i = 0U; i < vm->config->vdev_count; i++) {
		const struct zvisor_vdev *vdev = &vm->config->vdevs[i];
		const struct zvisor_vdev_api *api = zvisor_vdev_api(vdev);
		uint32_t irq = vdev->config->irq;

		if (irq == 0U) {
			continue;
		}
		if (irq < ARM64_GIC_SPI_BASE || irq >= GICV3_VIRT_IRQ_COUNT) {
			ret = -EINVAL;
			goto out;
		}
		if (vdev->config->irq_edge) {
			if (api->irq_pending(vdev->data->instance)) {
				latched |= BIT64(irq);
			}
			continue;
		}
		configured |= BIT64(irq);
		if (api->irq_pending(vdev->data->instance)) {
			levels |= BIT64(irq);
		}
	}
	for (uint32_t irq = ARM64_GIC_SPI_BASE; irq < GICV3_VIRT_IRQ_COUNT; irq++) {
		if ((latched & BIT64(irq)) != 0U) {
			/*
			 * Latch the edge as pending: until the Guest writes
			 * GICD_ICFGR the SPI is level-sensitive, and a level
			 * pulse would be dropped on its falling half.
			 */
			ret = gicv3_virt_irq_set_pending(&arch->vgic.state, irq);
			if (ret != 0) {
				goto out;
			}
			continue;
		}
		if ((configured & BIT64(irq)) == 0U) {
			continue;
		}
		ret = gicv3_virt_irq_set_level(&arch->vgic.state, irq,
			(levels & BIT64(irq)) != 0U);
		if (ret != 0) {
			goto out;
		}
	}
	asserted = (levels & ~arch->dev_irq.levels) | latched;

	arch->dev_irq.levels = levels;
	if (asserted != 0U) {
		for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
			if (&vm->config->vcpus[i] != current) {
				zvisor_vcpu_wake(&vm->config->vcpus[i]);
			}
		}
	}
out:
	if (ret != 0) {
		atomic_set_bit(&arch->dev_irq.flags, ARM64_DEV_IRQ_FLAG_PENDING);
	}
	atomic_clear_bit(&arch->dev_irq.flags, ARM64_DEV_IRQ_FLAG_SYNCING);
	(void)k_mutex_unlock(&arch->dev_irq.lock);
	return ret;
}

int zvisor_arch_cpu_phys_to_logical(uint64_t phys, unsigned int *cpu)
{
	return arch_cpu_phys_to_logical(phys, cpu);
}

#define ARM64_GICD_IROUTER_IRM BIT64(31)

BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS <= 32, "CPU policy masks hold at most 32 CPUs");

static const uint64_t arm64_cpu_ids[] = {
	DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_PATH(cpus), DT_REG_ADDR, (,))
};

static bool arm64_passthrough_irq(uint32_t intid)
{
	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		for (size_t i = 0U; i < vm->config->passthrough_count; i++) {
			if (vm->config->passthroughs[i].host_irq == intid) {
				return true;
			}
		}
	}
	return zvisor_irq_route_reserved(intid);
}

/* Move a Host SPI unless it targets a Host service CPU or a foreign PE. */
static bool arm64_host_spi_select(uint32_t intid, uint64_t route, void *user_data)
{
	const uint32_t *service = user_data;
	unsigned int cpu;

	if (arm64_passthrough_irq(intid)) {
		return false;
	}
	if ((route & ARM64_GICD_IROUTER_IRM) != 0ULL) {
		return true;
	}
	if (arch_cpu_phys_to_logical(route & MPIDR_AFF_MASK, &cpu) != 0) {
		return false;
	}
	return (*service & BIT(cpu)) == 0U;
}

int zvisor_arch_cpu_policy_init(uint32_t online, uint32_t guest_mask, unsigned int timer_cpu)
{
	uint32_t service = online & ~guest_mask;
	uint64_t affinity = UINT64_MAX;
	size_t moved;

	if (timer_cpu >= CONFIG_MP_MAX_NUM_CPUS || (online & BIT(timer_cpu)) == 0U ||
	    (guest_mask & ~online) != 0U) {
		return -EINVAL;
	}
	if (service == 0U) {
		/* The timer CPU also runs a Guest and keeps the EL2 services. */
		service = BIT(timer_cpu);
	} else if ((service & BIT(timer_cpu)) == 0U) {
		return -EINVAL;
	}
	z_arm64_el2_timer_cpu_set(timer_cpu);
	if (online == BIT(timer_cpu) || guest_mask == 0U) {
		return 0;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(arm64_cpu_ids); i++) {
		unsigned int cpu;

		if (arch_cpu_phys_to_logical(arm64_cpu_ids[i], &cpu) == 0 &&
		    cpu == timer_cpu) {
			affinity = arm64_cpu_ids[i];
			break;
		}
	}
	if (affinity == UINT64_MAX) {
		return -ENOENT;
	}
	moved = gicv3_virt_spi_route_enabled(affinity, arm64_host_spi_select, &service);
	LOG_DBG("timer CPU %u, Guest CPUs %#x, %zu Host SPIs moved",
		timer_cpu, guest_mask, moved);
	return 0;
}

void zvisor_arch_vcpu_init(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_arch *arch = zvisor_arm64_vcpu_arch(vcpu);

	if (!arch->wake.ready) {
		k_timer_init(&arch->wake.timer, arm64_wake_timer_expiry, NULL);
		k_timer_user_data_set(&arch->wake.timer, (void *)vcpu);
		arch->wake.ready = true;
	}
	arch->ctx.lcpu = ZVISOR_LCPU_NONE;
	arch->wake.deadline = UINT64_MAX;
	arch->wake.offset = 0U;
	arch->wake.armed = false;
	arch->wake.stopped = false;
}

int zvisor_arch_vcpu_reset(const struct zvisor_vcpu *vcpu,
			   const struct zvisor_vcpu_boot *boot)
{
	struct zvisor_vm_arch *vm_arch;
	struct zvisor_vcpu_arch *arch;
	uint32_t index;
	int ret;

	if (vcpu == NULL || boot == NULL ||
	    !zvisor_arm64_vm_arch(vcpu->vm)->stage2.finished) {
		return -EINVAL;
	}
	vm_arch = zvisor_arm64_vm_arch(vcpu->vm);
	arch = zvisor_arm64_vcpu_arch(vcpu);
	index = zvisor_vcpu_index_get(vcpu);
	arm64_wake_timer_reset(vcpu);
	arm64_vtimer_reset(&arch->vtimer);
	/*
	 * Wait for any concurrent GIC MMIO sync window to finish so PSCI
	 * CPU_ON does not fail spuriously while another vCPU accesses GICD/GICR.
	 */
	(void)k_mutex_lock(&vm_arch->vgic.sync_lock, K_FOREVER);
	for (;;) {
		ret = gicv3_virt_cpu_reset(&vm_arch->vgic.state, index);
		if (ret != -EBUSY || vm_arch->vgic.sync_owner == -1) {
			break;
		}
		(void)k_condvar_wait(&vm_arch->vgic.sync_cond,
				     &vm_arch->vgic.sync_lock, K_FOREVER);
	}
	(void)k_mutex_unlock(&vm_arch->vgic.sync_lock);
	if (ret != 0) {
		return ret;
	}
	ret = arm64_vcpu_init(&arch->ctx, &vm_arch->stage2,
			      zvisor_vcpu_lcpu_get(vcpu),
			      vcpu->config->id, boot->entry_gpa);
	if (ret == 0) {
		(void)memcpy(arch->ctx.regs, boot->args, sizeof(boot->args));
		/* The timer CPU keeps WFI trapped and its Host compare interrupt live. */
		arch->ctx.native_wfi = IS_ENABLED(CONFIG_ZVISOR_ARM64_NATIVE_WFI) &&
				       arch->ctx.lcpu != z_arm64_el2_timer_cpu_get();
		arch->gic = (struct arm64_vcpu_gic){
			.state = &vm_arch->vgic.state,
			.cpu = index,
		};
		arch->boot_cntp_disarm = true;
	}
	return ret;
}

int zvisor_arch_vm_create(const struct zvisor_vm *vm)
{
	const struct zvisor_vm_config *config = vm->config;
	struct zvisor_vm_arch *arch = zvisor_arm64_vm_arch(vm);
	struct gicv3_virt_spi_owner owners[ZVISOR_STORAGE_MAX_PASSTHROUGH_PER_VM];
	struct gicv3_virt_vspi vspis[ZVISOR_STORAGE_MAX_VIRQ_PER_VM];
	struct gicv3_virt_config vgic = {
		.spis = owners,
		.vspis = vspis,
		.apply_physical = true,
		.route_cb = zvisor_vgic_route_update,
		.user_data = (void *)vm,
	};
	uint64_t affinities[ZVISOR_STORAGE_MAX_VCPUS_PER_VM];
	uint64_t phys_affinities[ZVISOR_STORAGE_MAX_VCPUS_PER_VM];
	size_t vspi_count = 0U;
	uint32_t boot_cpu = 0U;
	uint32_t maintenance_irq = (uint32_t)ARM64_GIC_MAINTENANCE_IRQ;
	uint64_t timer_irq_mask = GENMASK64(63, 32) | GENMASK64(15, 0) |
				  BIT64(ARM_TIMER_VIRTUAL_IRQ);
	int ret;

	if (arch->stage2.vmid == 0U || !arch->stage2.finished) {
		return -EINVAL;
	}
	__ASSERT_NO_MSG(config->passthrough_count <= ARRAY_SIZE(owners));
	__ASSERT_NO_MSG(config->vcpu_count <= ARRAY_SIZE(phys_affinities));
	arch->dev_irq.levels = 0U;
	arch->vgic.active = false;
	for (size_t i = 0U; i < config->vcpu_count; i++) {
		const struct zvisor_vcpu *vcpu = &config->vcpus[i];

		arm64_wake_timer_reset(vcpu);
		arm64_vtimer_reset(&zvisor_arm64_vcpu_arch(vcpu)->vtimer);
		affinities[i] = vcpu->config->id;
		phys_affinities[i] = vcpu->config->pcpu;
		if (vcpu == config->boot.vcpu) {
			boot_cpu = (uint32_t)i;
		}
	}
	for (size_t i = 0U; i < config->passthrough_count; i++) {
		const struct zvisor_passthrough *irq = &config->passthroughs[i];

		owners[i].host_irq = irq->host_irq;
		owners[i].guest_irq = irq->guest_irq;
		owners[i].priority = irq->priority;
	}
	for (size_t i = 0U; i < config->vdev_count; i++) {
		const struct zvisor_vdev *vdev = &config->vdevs[i];
		uint32_t irq = vdev->config->irq;

		if (irq == 0U) {
			continue;
		}
		if (irq < ARM64_GIC_SPI_BASE || irq >= GICV3_VIRT_IRQ_COUNT) {
			return -EINVAL;
		}
		__ASSERT_NO_MSG(vspi_count < ARRAY_SIZE(vspis));
		vspis[vspi_count].intid = irq;
		vspis[vspi_count].priority = vdev->config->irq_priority;
		vspi_count++;
	}
	arch->dev_irq.has_irqs = vspi_count != 0U;
	(void)atomic_set(&arch->dev_irq.flags, BIT(ARM64_DEV_IRQ_FLAG_PENDING));
	vgic.spi_count = config->passthrough_count;
	vgic.vspi_count = vspi_count;
	vgic.phys_affinities = phys_affinities;
	vgic.affinity_count = config->vcpu_count;

	ret = 0;
	for (size_t i = 0U; i < config->passthrough_count; i++) {
		ret = zvisor_irq_route_register(vm,
						config->passthroughs[i].host_irq,
						(uint8_t)boot_cpu);
		if (ret != 0) {
			break;
		}
	}
	if (ret == 0) {
		(void)k_mutex_init(&arch->dev_irq.lock);
		(void)atomic_clear(&arch->vgic.sync_waiters);
		arch->vgic.sync_owner = -1;
		ret = gicv3_virt_init(&arch->vgic.state, arch->vgic.cpus,
				      config->vcpu_count, affinities,
				      maintenance_irq, timer_irq_mask);
	}
	if (ret == 0) {
		ret = gicv3_virt_configure(&arch->vgic.state, &vgic, boot_cpu);
	}
	if (ret == 0) {
		ret = update_device_irqs(vm, NULL);
	}
	if (ret == 0) {
		ret = zvisor_vgic_start(vm);
	}
	if (ret != 0) {
		zvisor_vgic_release(vm);
		(void)gicv3_virt_destroy(&arch->vgic.state);
	}
	return ret;
}

int zvisor_arch_vm_stop_timeout(const struct zvisor_vm *vm,
				k_timepoint_t deadline)
{
	int ret;

	if (!zvisor_arm64_vm_arch(vm)->stage2.finished) {
		return -EINVAL;
	}
	ret = zvisor_vgic_stop_timeout(vm, deadline);
	if (ret != 0) {
		return ret;
	}
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		ret = arm64_wake_timer_quiesce(&vm->config->vcpus[i], deadline);
		if (ret != 0) {
			return ret;
		}
	}
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		struct zvisor_vcpu_arch *arch = zvisor_arm64_vcpu_arch(&vm->config->vcpus[i]);

		(void)memset(&arch->ctx, 0, sizeof(arch->ctx));
		arch->ctx.lcpu = ZVISOR_LCPU_NONE;
		arch->gic = (struct arm64_vcpu_gic){0};
		arch->boot_cntp_disarm = false;
		arm64_vtimer_reset(&arch->vtimer);
	}
	return 0;
}

int zvisor_arch_vm_stop(const struct zvisor_vm *vm)
{
	return zvisor_arch_vm_stop_timeout(
		vm, sys_timepoint_calc(K_MSEC(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS)));
}

void zvisor_arch_vm_stop_notify(const struct zvisor_vm *vm)
{
	struct zvisor_vm_arch *arch;

	if (vm == NULL || vm->data == NULL) {
		return;
	}
	arch = zvisor_vm_arch_data_get(vm);
	if (arch == NULL) {
		return;
	}
	(void)k_mutex_lock(&arch->vgic.sync_lock, K_FOREVER);
	(void)k_condvar_broadcast(&arch->vgic.sync_cond);
	(void)k_mutex_unlock(&arch->vgic.sync_lock);
}

int zvisor_arch_vm_destroy(const struct zvisor_vm *vm)
{
	int ret = vm_arch_release(vm);

	return ret;
}

int zvisor_arch_vm_reset(const struct zvisor_vm *vm)
{
	struct zvisor_vm_arch *arch = zvisor_arm64_vm_arch(vm);
	int ret = zvisor_arch_vm_stop(vm);

	if (ret != 0) {
		return ret;
	}
	arch->dev_irq.levels = 0U;
	(void)atomic_set(&arch->dev_irq.flags, BIT(ARM64_DEV_IRQ_FLAG_PENDING));
	arch->vgic.sync_owner = -1;
	(void)atomic_clear(&arch->vgic.sync_waiters);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		const struct zvisor_vcpu *vcpu = &vm->config->vcpus[i];

		arm64_wake_timer_reset(vcpu);
		arm64_vtimer_reset(&zvisor_arm64_vcpu_arch(vcpu)->vtimer);
	}
	return gicv3_virt_reset(&arch->vgic.state);
}

static bool arm64_vgic_handle_irq(uint32_t intid)
{
	const struct zvisor_vm *vm = NULL;
	uint8_t vcpu = 0U;

	/*
	 * A Host PPI/SGI acknowledged by IAR has no Guest route.  Run its
	 * handler directly: re-pending it through the Distributor would not
	 * work for local INTIDs either.
	 */
	if (intid < ARM64_GIC_SPI_BASE) {
		z_arm64_irq_dispatch(intid);
		return true;
	}
	/* Only the special and spurious INTIDs 1020..1023 are left alone. */
	if (intid >= 1020U && intid <= 1023U) {
		return false;
	}
	if (!zvisor_irq_route_claim(intid, &vm, &vcpu)) {
		if (zvisor_irq_route_reserved(intid)) {
			return arm64_drop_acknowledged_irq(intid);
		}
		/*
		 * A Host SPI, ESPI or LPI acknowledged above 1023 is dispatched
		 * in place.  The Distributor cannot re-pend an LPI, so the old
		 * EOI + DIR + ISPENDR sequence dropped it.
		 */
		z_arm64_irq_dispatch(intid);
		return true;
	}
	arm64_dispatch_routed_irq(vm, intid, vcpu);
	zvisor_irq_route_release(vm);
	return true;
}

static bool arm64_vgic_guest_irq_exit(void)
{
	const struct zvisor_vm *held_vm = NULL;
	unsigned int irq_key;
	uint32_t hppir;
	uint8_t held_vcpu = 0U;
	bool handled = false;
	bool held;
	uint32_t iar;

	/*
	 * Keep interrupts masked from the HPPIR sample through the route
	 * release.  An abort IPI or a preemption in between would leak the
	 * route reference or lose the EOI of an acknowledged interrupt.
	 */
	irq_key = arch_irq_lock();
	hppir = (uint32_t)(read_sysreg(ICC_HPPIR1_EL1) & 0xffffffULL);
	if (hppir < ARM64_GIC_SPI_BASE || hppir >= 1020U) {
		/*
		 * Special, spurious and Host-owned INTIDs have no Guest route
		 * to pin, so the Host ISR path completes them.
		 */
		goto out;
	}

	/*
	 * Pin the route selected by HPPIR before acknowledging.  IAR can then
	 * legitimately return a higher-priority INTID; that acknowledgment must
	 * still be dispatched exactly once instead of being left to the Host ISR.
	 */
	held = zvisor_irq_route_claim(hppir, &held_vm, &held_vcpu);
	if (!held) {
		goto out;
	}
	iar = (uint32_t)(read_sysreg(ICC_IAR1_EL1) & 0xffffffULL);
	if (iar == hppir) {
		arm64_dispatch_routed_irq(held_vm, iar, held_vcpu);
		zvisor_irq_route_release(held_vm);
		handled = true;
		goto out;
	}
	zvisor_irq_route_release(held_vm);
	if (iar < ARM64_GIC_SPI_BASE) {
		/*
		 * A higher-priority Host PPI/SGI won the IAR race.  Dispatch it
		 * now instead of leaving it active and re-pending it.
		 */
		z_arm64_irq_dispatch(iar);
		handled = true;
		goto out;
	}
	handled = arm64_vgic_handle_irq(iar);
out:
	arch_irq_unlock(irq_key);
	return handled;
}

static void arm64_gic_timer_line(const struct zvisor_vcpu *vcpu, bool pending)
{
	struct zvisor_vm_arch *arch = zvisor_arm64_vm_arch(vcpu->vm);

	(void)gicv3_virt_set_ppi_level(&arch->vgic.state, zvisor_vcpu_index_get(vcpu),
				       ARM_TIMER_VIRTUAL_IRQ, pending);
}

int zvisor_arch_vcpu_run(const struct zvisor_vcpu *vcpu,
			 enum zvisor_exit_reason *reason)
{
	enum zvisor_arm64_mmio_result mmio_result = ZVISOR_ARM64_MMIO_SKIPPED;
	const struct zvisor_vm *vm;
	struct zvisor_vm_arch *vm_arch;
	struct zvisor_vcpu_arch *arch;
	struct arm64_vcpu_context *ctx;
	unsigned int lock_key;
	uint32_t index;
	uint32_t ipi_retries = 0U;
	int ret;

	if (vcpu == NULL || reason == NULL ||
	    !zvisor_arm64_vm_arch(vcpu->vm)->stage2.finished) {
		return -EINVAL;
	}
	/*
	 * Exceptions nested deeper than the bounded per-CPU FP/SIMD slots
	 * cannot preserve the interrupted state.
	 */
	__ASSERT(arch_curr_cpu()->arch.nested_fp_overflow == 0U,
		 "nested exception FP/SIMD slots exhausted");
	vm = vcpu->vm;
	vm_arch = zvisor_arm64_vm_arch(vm);
	arch = zvisor_arm64_vcpu_arch(vcpu);
	ctx = &arch->ctx;
	index = zvisor_vcpu_index_get(vcpu);
	arm64_wake_timer_cancel(vcpu);
	ret = zvisor_vgic_ensure_started(vm);
	if (ret != 0) {
		return ret;
	}
	for (;;) {
		struct arm64_vcpu_gic_exit gic_exit;
		uint32_t exception;

		if (!zvisor_arch_vcpu_entry_allowed(vcpu)) {
			*reason = ZVISOR_EXIT_IRQ;
			return 0;
		}
		ret = update_device_irqs(vm, vcpu);
		if (ret != 0) {
			return ret;
		}
		/*
		 * Check with IRQs masked so a lifecycle IPI cannot be consumed
		 * between the check and Guest entry.
		 */
		lock_key = arch_irq_lock();
		if (!zvisor_arch_vcpu_entry_allowed(vcpu)) {
			arch_irq_unlock(lock_key);
			*reason = ZVISOR_EXIT_IRQ;
			return 0;
		}
		if (zvisor_arch_vcpu_ipi_clear(vcpu) && ipi_retries < 2U) {
			/* The IPI may have been consumed before the device and
			 * vGIC state was sampled. Re-sample the pending state
			 * up to a small bound so repeated cross-CPU wakeups
			 * cannot starve Guest entry.
			 */
			ipi_retries++;
			arch_irq_unlock(lock_key);
			continue;
		}
		ipi_retries = 0U;
		arm64_gic_guest_irq_prepare(vcpu);
		ret = arm64_vcpu_enter(ctx, &arch->gic, &gic_exit);
		arch_irq_unlock(lock_key);
		/*
		 * The CPU interface state is released now. Wake MMIO waiters
		 * before any retry or wait so a vCPU that emulated a trapped
		 * system register cannot starve the GIC synchronization owner.
		 */
		if (ret == -EAGAIN) {
			/*
			 * Another CPU owns the GIC sync view. Wake any MMIO
			 * waiter for our released CPU interface, then wait for
			 * its release instead of retrying in a busy loop.
			 */
			(void)k_mutex_lock(&vm_arch->vgic.sync_lock, K_FOREVER);
			if (atomic_get(&vm_arch->vgic.sync_waiters) != 0) {
				(void)k_condvar_broadcast(&vm_arch->vgic.sync_cond);
			}
			while (vm_arch->vgic.sync_owner >= 0 &&
			       !zvisor_arch_vcpu_stop_requested(vcpu)) {
				(void)k_condvar_wait(&vm_arch->vgic.sync_cond,
						     &vm_arch->vgic.sync_lock,
						     K_FOREVER);
			}
			(void)k_mutex_unlock(&vm_arch->vgic.sync_lock);
			continue;
		}
		if (atomic_get(&vm_arch->vgic.sync_waiters) != 0) {
			(void)k_mutex_lock(&vm_arch->vgic.sync_lock, K_FOREVER);
			(void)k_condvar_broadcast(&vm_arch->vgic.sync_cond);
			(void)k_mutex_unlock(&vm_arch->vgic.sync_lock);
		}
		if (ret < 0) {
			return ret;
		}
		if (gic_exit.released_spis != 0U) {
			for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
				if (&vm->config->vcpus[i] != vcpu) {
					zvisor_vcpu_wake(&vm->config->vcpus[i]);
				}
			}
		}
		/*
		 * Publish a timer line change made by CNTV_CTL even when the
		 * exit was an emulated system register that re-enters at once.
		 */
		switch (arm64_vtimer_sync(&arch->vtimer, ctx->vtimer.cntv_ctl)) {
		case ARM64_VTIMER_LINE_ASSERT:
			arm64_gic_timer_line(vcpu, true);
			break;
		case ARM64_VTIMER_LINE_DEASSERT:
			arm64_gic_timer_line(vcpu, false);
			break;
		case ARM64_VTIMER_LINE_UNCHANGED:
		default:
			break;
		}
		if (ret > 0) {
			/* A trapped system register was emulated: re-enter. */
			continue;
		}
		if (ctx->exit.type == ARM64_VCPU_EXIT_IRQ) {
			bool handled = arm64_vgic_guest_irq_exit();

			if (handled) {
				/*
				 * A Host ISR may have woken a higher-priority
				 * thread on this CPU. Re-evaluate scheduling
				 * before re-entering the Guest.
				 */
				z_reschedule_unlocked();
				continue;
			}
			/* Leave Host-owned interrupts pending for the ISR path. */
			*reason = ZVISOR_EXIT_IRQ;
			return 0;
		}

		exception = GET_ESR_EC(ctx->exit.esr);
		if (ctx->exit.type == ARM64_VCPU_EXIT_SYNC &&
		    exception == ARM64_ESR_EC_SYS64) {
			uint64_t wake_cpus;

			ret = zvisor_arm64_sysreg_handle(ctx, &arch->gic,
							 &wake_cpus);
			if (ret == -ENOTSUP && arch->boot_cntp_disarm) {
				ret = zvisor_arm64_bootstrap_timer_exit(
					ctx, &arch->boot_cntp_disarm);
			}
			if (ret != 0) {
				LOG_ERR("VM %u vCPU %" PRIu64 " SYS64: ESR %#" PRIx64
					" PC %#" PRIx64,
					vm->config->id, ctx->vmpidr, ctx->exit.esr,
					ctx->pc);
				return ret;
			}
			for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
				if ((wake_cpus & BIT64(i)) != 0ULL) {
					zvisor_vcpu_wake(&vm->config->vcpus[i]);
				}
			}
			continue;
		}
		if (ctx->exit.type == ARM64_VCPU_EXIT_SYNC &&
		    (exception == ARM64_ESR_EC_HVC64 || exception == ARM64_ESR_EC_SMC64)) {
			ret = zvisor_arm64_psci_handle(vcpu, reason);
			if (ret != 0) {
				if (ret > 0 && *reason == ZVISOR_EXIT_WAIT) {
					arm64_wait_prepare(vcpu, index, reason);
				}
				return ret > 0 ? 0 : ret;
			}
			continue;
		}

		mmio_result = zvisor_arm64_mmio_handle(vcpu);
		if (mmio_result != ZVISOR_ARM64_MMIO_HANDLED) {
			if (mmio_result == ZVISOR_ARM64_MMIO_FAILED &&
			    zvisor_arch_vcpu_stop_requested(vcpu)) {
				*reason = ZVISOR_EXIT_IRQ;
				return 0;
			}
			break;
		}
		if (vm_arch->dev_irq.has_irqs) {
			atomic_set_bit(&vm_arch->dev_irq.flags,
				       ARM64_DEV_IRQ_FLAG_PENDING);
		}
	}

	ret = zvisor_arm64_trap_decode(ctx, mmio_result, reason);
	if (ret != 0 || *reason == ZVISOR_EXIT_ARCH_FAULT ||
	    *reason == ZVISOR_EXIT_ADDRESS_FAULT || *reason == ZVISOR_EXIT_UNHANDLED_MMIO) {
		LOG_ERR("vm%u vcpu%" PRIu64 " pcpu%u: Guest fault reason=%u pc=%#" PRIx64
			" esr=%#" PRIx64 " far=%#" PRIx64 " decode=%d",
			vm->config->id, ctx->vmpidr, ctx->lcpu, (uint32_t)*reason,
			ctx->pc, ctx->exit.esr, ctx->exit.far, ret);
	}
	if (ret == 0 && *reason == ZVISOR_EXIT_WAIT) {
		arm64_wait_prepare(vcpu, index, reason);
	}
	return ret;
}

int zvisor_arch_init(void)
{
	if (GET_EL(read_currentel()) != MODE_EL2) {
		return -ENOTSUP;
	}

	arm64_wake_timer_freq = read_cntfrq_el0();
	if (arm64_wake_timer_freq == 0U) {
		return -ENOTSUP;
	}
	arm64_gic_host_irq_init();
	return 0;
}

const char *zvisor_arch_name_get(void)
{
	return "arm64-el2";
}

int zvisor_arch_vcpu_entry_validate(uint64_t entry_gpa, uint64_t available)
{
	if ((entry_gpa & 3ULL) != 0ULL || available < 4ULL) {
		return -EINVAL;
	}
	return 0;
}
