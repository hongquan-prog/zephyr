/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>

#include "intc_gic_common_priv.h"
#include "intc_gicv3_priv.h"
#include "intc_gicv3_virt_priv.h"

BUILD_ASSERT(sizeof(struct gicv3_state) <= sizeof(((struct gicv3_virt_state *)NULL)->opaque));
BUILD_ASSERT(sizeof(struct gicv3_cpu_state) <=
	     sizeof(((struct gicv3_virt_cpu_state *)NULL)->opaque));
BUILD_ASSERT(sizeof(struct gicv3_host_state) <=
	     sizeof(((struct gicv3_virt_cpuif_host_state *)NULL)->opaque));

bool gicv3_any_resident(const struct gicv3_state *gic)
{
	for (uint32_t cpu = 0U; (size_t)cpu < gic->cpu_count; cpu++) {
		if (gicv3_cpu_data(gic, cpu)->cpuif.resident) {
			return true;
		}
	}
	return false;
}

static void bank_reset(struct gicv3_irq_bank *bank)
{
	memset(bank, 0, sizeof(*bank));
	memset(bank->priority, GICV3_VIRT_DEFAULT_PRIORITY, sizeof(bank->priority));
}

static void spi_reset_locked(struct gicv3_state *gic)
{
	for (size_t word = 0U; word < GICV3_VIRT_MAX_SPI_WORDS; word++) {
		gic->spi_enable[word] = 0U;
		gic->spi_pending[word] = 0U;
		gic->spi_level[word] = 0U;
		gic->spi_active[word] = 0U;
		gic->spi_phys_active[word] = 0U;
	}
	for (uint32_t intid = GICV3_VIRT_SPI_BASE;
	     intid < GICV3_VIRT_MAX_INTID; intid++) {
		/*
		 * An owned SPI keeps the immutable physical trigger mode that
		 * ownership_configure_locked() validated.
		 */
		if (!gicv3_spi_owned(gic, intid)) {
			gic->spi_config[intid] = 0U;
		}
		gic->spi_priority[intid] = gicv3_spi_accessible(gic, intid) ?
					   gic->spi_init_priority[intid] : (uint8_t)0U;
		/*
		 * Advance every hardware delivery in flight so a stale list
		 * register can never settle a post-reset acknowledgment.
		 */
		gic->spi_hw_gen[intid]++;
	}
}

static void spi_route_reset_locked(struct gicv3_state *gic, uint32_t boot_cpu)
{
	uint64_t affinity = ((size_t)boot_cpu < gic->cpu_count) ?
			    gicv3_cpu_data(gic, boot_cpu)->affinity : 0ULL;

	for (uint32_t intid = GICV3_VIRT_SPI_BASE;
	     intid < GICV3_VIRT_MAX_INTID; intid++) {
		gic->spi_route[intid] = affinity;
	}
}

static bool intid_in_list(const uint32_t *list, size_t count, uint32_t intid)
{
	for (size_t i = 0U; i < count; i++) {
		if (list[i] == intid) {
			return true;
		}
	}
	return false;
}

static bool spi_pending_lr_any(const struct gicv3_state *gic, uint32_t intid)
{
	for (uint32_t index = 0U; (size_t)index < gic->cpu_count; index++) {
		const struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;

		/*
		 * A resident local vCPU is inspected through the live hardware
		 * list registers; its saved copy is only a load-time snapshot.
		 */
		if (gicv3_cpuif_irq_is_pending_lr(state, intid)) {
			return true;
		}
	}
	return false;
}

static int cpu_reset_check_other_cpus_locked(const struct gicv3_state *gic,
					     uint32_t skip, uint32_t intid)
{
	for (uint32_t index = 0U; (size_t)index < gic->cpu_count; index++) {
		const struct gicv3_cpuif_state *state;
		bool active = false;
		int ret;

		if (index == skip) {
			continue;
		}
		state = &gicv3_cpu_data(gic, index)->cpuif;
		ret = gicv3_cpuif_irq_is_active_lr(state, intid, &active);
		if (ret != 0) {
			return ret;
		}
	}
	return 0;
}

static int cpu_reset_locked(struct gicv3_state *gic, uint32_t index, bool preserve_spis)
{
	struct gicv3_cpu_state *cpu = gicv3_cpu_data(gic, index);
	struct gicv3_cpuif_state *state = &cpu->cpuif;
	uint32_t retired[GICV3_VIRT_MAX_LRS];
	size_t retired_count = 0U;
	uint32_t maintenance_irq = state->maintenance_irq;
	int ret;

	if (state->resident) {
		return -EBUSY;
	}
	/*
	 * Capture hardware-backed SPIs delivered to this vCPU before the CPU
	 * interface state is wiped.  Their physical active state has no other
	 * owner once the list registers are gone.
	 */
	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t lr = state->ich_lr_el2[slot];
		uint32_t intid = gicv3_lr_vintid(lr);

		if (((lr & ICH_LR_EL2_HW) == 0ULL) ||
		    ((lr & ICH_LR_EL2_STATE_MASK) == 0ULL) ||
		    !gicv3_intid_is_spi(intid) ||
		    (state->lr_hw_gen[slot] != gic->spi_hw_gen[intid]) ||
		    intid_in_list(retired, retired_count, intid)) {
			continue;
		}
		retired[retired_count++] = intid;
	}
	/*
	 * Retiring a physical delivery needs the list registers of every other
	 * vCPU interface.  A vCPU resident on another PE makes them unreadable
	 * (-EBUSY); reject the reset before any state is wiped so the cleanup
	 * record is not lost.
	 */
	for (size_t i = 0U; i < retired_count; i++) {
		ret = cpu_reset_check_other_cpus_locked(gic, index, retired[i]);
		if (ret != 0) {
			return ret;
		}
	}
	/* A single-CPU reset must leave shared pending deliveries in the distributor. */
	if (preserve_spis) {
		for (size_t slot = 0U; slot < state->lr_count; slot++) {
			uint64_t lr = state->ich_lr_el2[slot];
			uint32_t irq = gicv3_lr_vintid(lr);

			if (((lr & ICH_LR_EL2_HW) == 0ULL) &&
			    ((lr & ICH_LR_EL2_STATE_PENDING) != 0ULL) &&
			    ((state->level_lrs & gicv3_bit32((uint32_t)slot)) == 0U) &&
			    gicv3_intid_is_spi(irq)) {
				gic->spi_pending[gicv3_spi_word(irq)] |= gicv3_spi_mask(irq);
			}
		}
	}
	cpu->gicr_ctlr = 0U;
	cpu->gicr_waker = 0U;
	bank_reset(&cpu->private);
	cpu->private.config[0] = 0xaaaaaaaaU;
	ret = gicv3_cpuif_state_init(state, maintenance_irq);
	for (size_t i = 0U; i < retired_count; i++) {
		uint32_t intid = retired[i];
		size_t word = gicv3_spi_word(intid);
		uint32_t mask = gicv3_spi_mask(intid);
		bool active = true;
		int active_ret;

		/*
		 * The wiped list registers no longer show this vCPU as active.
		 * Retire the physical delivery only when no other CPU, no
		 * shadow pending bit and no pending list register still owns it.
		 */
		active_ret = gicv3_irq_is_active_locked(gic, index, intid, &active);
		if (active_ret == 0 && !active &&
		    (gic->spi_pending[word] & mask) == 0U &&
		    !spi_pending_lr_any(gic, intid)) {
			gicv3_spi_physical_deactivate_locked(gic, intid);
		}
	}
	if (ret == 0 && gic->configured) {
		state->ich_hcr_el2 |= ICH_HCR_EL2_TC_BIT;
	}
	return ret;
}

/* The physical distributor is shared by every VM vGIC instance. */
static k_spinlock_key_t phys_lock(void)
{
	return arm_gic_dist_cfg_lock();
}
static void phys_unlock(k_spinlock_key_t key)
{
	arm_gic_dist_cfg_unlock(key);
}

#if defined(CONFIG_GIC_V3_VIRT_TEST_HOOKS)
/*
 * Test hook: observe writes to the physical distributor without changing
 * production behaviour.  A test provides a strong definition that records the
 * offset; the default implementation does nothing.
 */
__weak void gicv3_dist_write_hook(uint32_t offset, uint32_t value)
{
	ARG_UNUSED(offset);
	ARG_UNUSED(value);
}
#endif /* CONFIG_GIC_V3_VIRT_TEST_HOOKS */

static inline mem_addr_t gicd_reg_addr(uint32_t offset)
{
	return (mem_addr_t)GIC_DIST_BASE + (mem_addr_t)offset;
}

static inline uint32_t gicd_spi_reg_offset(uint32_t base, size_t word)
{
	return base + (((uint32_t)word + 1U) * 4U);
}

static inline mem_addr_t gicd_irouter_addr(uint32_t intid)
{
	return (mem_addr_t)GIC_DIST_BASE + (mem_addr_t)GIC_DIST_IROUTER +
	       ((mem_addr_t)intid * (mem_addr_t)8U);
}

static void gicd_write(uint32_t offset, uint32_t value)
{
#if defined(CONFIG_GIC_V3_VIRT_TEST_HOOKS)
	gicv3_dist_write_hook(offset, value);
#endif
	sys_write32(value, gicd_reg_addr(offset));
}

static uint32_t gicd_read(uint32_t offset)
{
	return sys_read32(gicd_reg_addr(offset));
}

static void gicd_wait_rwp(void)
{
	while ((gicd_read(0U) & gicv3_bit32((uint32_t)GICD_CTLR_RWP)) != 0U) {
		;
	}
}

static void spi_phys_set_enable_locked(uint32_t intid, bool enable)
{
	uint32_t mask = gicv3_spi_mask(intid);
	size_t word = gicv3_spi_word(intid);

	if (enable) {
		gicd_write(gicd_spi_reg_offset(GICV3_VIRT_GICD_ISENABLER, word), mask);
	} else {
		gicd_write(gicd_spi_reg_offset(GICV3_VIRT_GICD_ICENABLER, word), mask);
	}
}

static void spi_phys_clear_locked(uint32_t intid)
{
	uint32_t mask = gicv3_spi_mask(intid);
	size_t word = gicv3_spi_word(intid);

	gicd_write(gicd_spi_reg_offset(GICV3_VIRT_GICD_ICPENDR, word), mask);
	gicd_write(gicd_spi_reg_offset(GICV3_VIRT_GICD_ICACTIVER, word), mask);
}

void gicv3_spi_physical_write_bits_locked(const struct gicv3_state *gic,
					  size_t word, uint32_t offset,
					  uint32_t mask)
{
	k_spinlock_key_t key;
	uint32_t owned;

	if (!gic->physical) {
		return;
	}
	owned = mask & gic->spi_owned[word];
	if (owned == 0U) {
		return;
	}
	key = phys_lock();
	gicd_write(gicd_spi_reg_offset(offset, word), owned);
	phys_unlock(key);
}

uint32_t gicv3_spi_physical_read_bits_locked(const struct gicv3_state *gic,
					     size_t word, uint32_t offset)
{
	k_spinlock_key_t key;
	uint32_t value;

	if (!gic->physical) {
		return 0U;
	}
	key = phys_lock();
	value = gicd_read(gicd_spi_reg_offset(offset, word));
	phys_unlock(key);
	return value & gic->spi_owned[word];
}

static void phys_save_one_locked(struct gicv3_state *gic, uint32_t intid)
{
	struct gicv3_phys_saved *saved;
	size_t word = gicv3_spi_word(intid);
	uint32_t mask = gicv3_spi_mask(intid);

	for (size_t i = 0U; i < gic->phys_saved_count; i++) {
		if (gic->phys_saved[i].valid &&
		    (gic->phys_saved[i].intid == intid)) {
			return;
		}
	}
	if (gic->phys_saved_count >= ARRAY_SIZE(gic->phys_saved)) {
		return;
	}
	saved = &gic->phys_saved[gic->phys_saved_count++];
	saved->intid = intid;
	saved->group = sys_read32(gicd_reg_addr(
		gicd_spi_reg_offset(GICV3_VIRT_GICD_IGROUPR, word)));
	saved->groupmod = sys_read32(gicd_reg_addr(
		gicd_spi_reg_offset(GICV3_VIRT_GICD_IGROUPMODR, word)));
	saved->icfgr = sys_read32(gicd_reg_addr(
		GICV3_VIRT_GICD_ICFGR + ((intid / 16U) * 4U)));
	saved->route = sys_read64(gicd_irouter_addr(intid));
	saved->priority = sys_read8(gicd_reg_addr(
		GICV3_VIRT_GICD_IPRIORITYR + intid));
	saved->enabled =
		(sys_read32(gicd_reg_addr(
			gicd_spi_reg_offset(GICV3_VIRT_GICD_ISENABLER, word))) &
		 mask) != 0U;
	saved->valid = true;
}

static void phys_restore_one_locked(const struct gicv3_phys_saved *saved)
{
	uint32_t intid = saved->intid;
	size_t word = gicv3_spi_word(intid);
	uint32_t mask = gicv3_spi_mask(intid);
	uint32_t shift = (intid % 16U) * 2U;
	uint32_t igroupr_off = gicd_spi_reg_offset(GICV3_VIRT_GICD_IGROUPR, word);
	uint32_t igroupmodr_off = gicd_spi_reg_offset(GICV3_VIRT_GICD_IGROUPMODR, word);
	uint32_t icfgr_off = GICV3_VIRT_GICD_ICFGR + ((intid / 16U) * 4U);
	uint32_t value;

	spi_phys_set_enable_locked(intid, false);
	gicd_wait_rwp();
	spi_phys_clear_locked(intid);

	value = sys_read32(gicd_reg_addr(igroupr_off));
	value = (value & ~mask) | (saved->group & mask);
	sys_write32(value, gicd_reg_addr(igroupr_off));
	value = sys_read32(gicd_reg_addr(igroupmodr_off));
	value = (value & ~mask) | (saved->groupmod & mask);
	sys_write32(value, gicd_reg_addr(igroupmodr_off));
	value = sys_read32(gicd_reg_addr(icfgr_off));
	value &= ~(3U << shift);
	value |= (saved->icfgr & (3U << shift));
	sys_write32(value, gicd_reg_addr(icfgr_off));
	sys_write8(saved->priority,
		   gicd_reg_addr(GICV3_VIRT_GICD_IPRIORITYR + intid));
	sys_write64(saved->route, gicd_irouter_addr(intid));
	if (saved->enabled) {
		spi_phys_set_enable_locked(intid, true);
	}
}

uint64_t gicv3_affinity_to_irouter(uint64_t affinity)
{
	return affinity & (GENMASK64(39, 32) | GENMASK64(23, 0));
}

uint64_t gicv3_irouter_to_affinity(uint64_t route)
{
	return route & (GENMASK64(39, 32) | GENMASK64(23, 0));
}

size_t gicv3_virt_spi_route_enabled(uint64_t affinity,
				    gicv3_virt_spi_select_t select,
				    void *user_data)
{
	uint32_t lines = (gicd_read(GICV3_VIRT_GICD_TYPER) &
			  GICD_TYPER_ITLINESNUM_MASK) + 1U;
	uint32_t end = MIN(lines * 32U, GICV3_VIRT_MAX_ASSIGNED_INTID);
	uint64_t target = gicv3_affinity_to_irouter(affinity);
	k_spinlock_key_t key;
	size_t moved = 0U;

	if (select == NULL) {
		return 0U;
	}
	key = phys_lock();
	for (uint32_t base = GICV3_VIRT_SPI_BASE; base < end; base += 32U) {
		uint32_t enabled = gicd_read(gicd_spi_reg_offset(
			GICV3_VIRT_GICD_ISENABLER, gicv3_spi_word(base)));

		while (enabled != 0U) {
			uint32_t intid = base + (uint32_t)find_lsb_set(enabled) - 1U;
			uint64_t route;

			enabled &= enabled - 1U;
			if (intid >= end) {
				break;
			}
			route = sys_read64(gicd_irouter_addr(intid));
			if (route == target || !select(intid, route, user_data)) {
				continue;
			}
			spi_phys_set_enable_locked(intid, false);
			gicd_wait_rwp();
			sys_write64(target, gicd_irouter_addr(intid));
			spi_phys_set_enable_locked(intid, true);
			moved++;
		}
	}
	phys_unlock(key);
	return moved;
}

int32_t gicv3_affinity_to_vcpu_locked(const struct gicv3_state *gic,
				      uint64_t route)
{
	uint32_t aff0 = (uint32_t)(route & 0xffULL);
	uint32_t aff1 = (uint32_t)((route >> 8U) & 0xffULL);
	uint32_t aff2 = (uint32_t)((route >> 16U) & 0xffULL);
	uint32_t aff3 = (uint32_t)((route >> 32U) & 0xffULL);

	for (uint32_t index = 0U; (size_t)index < gic->cpu_count; index++) {
		uint64_t affinity = gicv3_cpu_data(gic, index)->affinity;

		if (((uint32_t)(affinity & 0xffULL) == aff0) &&
		    ((uint32_t)((affinity >> 8U) & 0xffULL) == aff1) &&
		    ((uint32_t)((affinity >> 16U) & 0xffULL) == aff2) &&
		    ((uint32_t)((affinity >> 32U) & 0xffULL) == aff3)) {
			return (int32_t)index;
		}
	}
	return -1;
}

static void spi_phys_configure_locked(struct gicv3_state *gic,
				      uint32_t intid)
{
	size_t word;
	uint32_t mask;
	uint32_t shift;
	uint32_t cfg;
	uint32_t group;
	uint32_t groupmod;
	uint32_t igroupr_off;
	uint32_t igroupmodr_off;
	uint32_t icfgr_off;
	int32_t cpu;

	if (!gic->physical || !gicv3_spi_owned(gic, intid)) {
		return;
	}

	word = gicv3_spi_word(intid);
	mask = gicv3_spi_mask(intid);
	igroupr_off = gicd_spi_reg_offset(GICV3_VIRT_GICD_IGROUPR, word);
	igroupmodr_off = gicd_spi_reg_offset(GICV3_VIRT_GICD_IGROUPMODR, word);
	icfgr_off = GICV3_VIRT_GICD_ICFGR + ((intid / 16U) * 4U);

	group = sys_read32(gicd_reg_addr(igroupr_off));
	groupmod = sys_read32(gicd_reg_addr(igroupmodr_off));

	group = (group & ~mask) | mask;
	groupmod &= ~mask;
	sys_write32(group, gicd_reg_addr(igroupr_off));
	sys_write32(groupmod, gicd_reg_addr(igroupmodr_off));
	/* Keep physical SPI priority at the Host-validated value for ISR isolation. */
	sys_write8(gic->spi_init_priority[intid],
		   gicd_reg_addr(GICV3_VIRT_GICD_IPRIORITYR + intid));
	shift = (intid % 16U) * 2U;
	cfg = sys_read32(gicd_reg_addr(icfgr_off));
	cfg &= ~(3U << shift);
	cfg |= ((uint32_t)gic->spi_config[intid] & 3U) << shift;
	sys_write32(cfg, gicd_reg_addr(icfgr_off));

	cpu = gicv3_affinity_to_vcpu_locked(gic, gic->spi_route[intid]);
	if (cpu >= 0) {
		sys_write64(gicv3_affinity_to_irouter(
				    gic->phys_affinity[cpu]),
			    gicd_irouter_addr(intid));
	}
}

void gicv3_spi_physical_configure_locked(struct gicv3_state *gic,
					 uint32_t intid)
{
	k_spinlock_key_t key;

	if (!gic->physical || !gicv3_spi_owned(gic, intid)) {
		return;
	}
	key = phys_lock();
	spi_phys_configure_locked(gic, intid);
	phys_unlock(key);
}

static bool spi_phys_should_enable_locked(const struct gicv3_state *gic,
					  uint32_t intid)
{
	return gic->lifecycle &&
	       ((gic->gicd_ctlr & GICV3_VIRT_DISTRIBUTOR_ENABLE) != 0U) &&
	       ((gic->spi_enable[gicv3_spi_word(intid)] &
		 gicv3_spi_mask(intid)) != 0U);
}

void gicv3_spi_physical_sync_locked(struct gicv3_state *gic)
{
	k_spinlock_key_t key;

	if (!gic->physical) {
		return;
	}
	key = phys_lock();
	for (uint32_t intid = GICV3_VIRT_SPI_BASE;
	     intid < GICV3_VIRT_MAX_INTID; intid++) {
		if (!gicv3_spi_owned(gic, intid)) {
			continue;
		}
		spi_phys_set_enable_locked(intid,
					   spi_phys_should_enable_locked(gic, intid));
	}
	gicd_wait_rwp();
	phys_unlock(key);
}

void gicv3_spi_physical_disable_all_locked(struct gicv3_state *gic)
{
	k_spinlock_key_t key;

	if (!gic->physical) {
		return;
	}
	key = phys_lock();
	for (uint32_t intid = GICV3_VIRT_SPI_BASE;
	     intid < GICV3_VIRT_MAX_INTID; intid++) {
		if (gicv3_spi_owned(gic, intid)) {
			spi_phys_set_enable_locked(intid, false);
		}
	}
	gicd_wait_rwp();
	phys_unlock(key);
}

void gicv3_spi_physical_deactivate_locked(struct gicv3_state *gic,
					  uint32_t intid)
{
	size_t word;
	uint32_t mask;

	if (!gicv3_intid_is_spi(intid)) {
		return;
	}
	word = gicv3_spi_word(intid);
	mask = gicv3_spi_mask(intid);
	if ((gic->spi_phys_active[word] & mask) == 0U) {
		return;
	}
	if (gic->physical) {
		if ((read_sysreg(ICC_CTLR_EL1) &
		     ICC_CTLR_EL1_EOI_MODE) != 0ULL) {
			/*
			 * With split EOI, ICC_DIR is the only deactivation.  An
			 * extra GICD_ICACTIVER write could clear an instance that
			 * another CPU acknowledged after ICC_DIR.
			 */
			write_sysreg((uint64_t)intid, ICC_DIR_EL1);
		} else {
			gicv3_spi_physical_write_bits_locked(
				gic, word, GICV3_VIRT_GICD_ICACTIVER, mask);
		}
		barrier_dsync_fence_full();
		barrier_isync_fence_full();
	}
	gic->spi_phys_active[word] &= ~mask;
}

static int ownership_configure_locked(struct gicv3_state *gic,
				      const struct gicv3_virt_config *config,
				      uint32_t boot_cpu)
{
	uint32_t owned[GICV3_VIRT_MAX_SPI_WORDS] = {0};
	uint32_t vspi[GICV3_VIRT_MAX_SPI_WORDS] = {0};
	uint8_t icfgr_modes[GICV3_VIRT_MAX_OWNED_SPIS] = {0};
	int ret = 0;

	if (gicv3_any_resident(gic)) {
		return -EBUSY;
	}
	if (config->affinity_count > gic->cpu_count ||
	    config->spi_count > GICV3_VIRT_MAX_OWNED_SPIS) {
		return -EINVAL;
	}
	/*
	 * Programming the physical distributor requires one complete MPIDR
	 * affinity per vCPU.  Missing entries would route an SPI to the
	 * affinity-zero PE instead of the vCPU that owns it.
	 */
	if (config->apply_physical) {
		if ((config->phys_affinities == NULL) ||
		    (config->affinity_count != gic->cpu_count)) {
			return -EINVAL;
		}
	}
	if (config->phys_affinities != NULL) {
		for (size_t i = 0U; i < config->affinity_count; i++) {
			if ((config->phys_affinities[i] &
			     ~(GENMASK64(39, 32) | GENMASK64(23, 0))) != 0ULL) {
				return -EINVAL;
			}
			/* Host IPIs use a 16-bit target list without range selection. */
			if ((config->phys_affinities[i] & GENMASK64(7, 4)) != 0ULL) {
				return -ENOTSUP;
			}
		}
	}

	/* Validate the complete assignment before changing any live state. */
	for (size_t i = 0U; i < config->spi_count; i++) {
		const struct gicv3_virt_spi_owner *owner = &config->spis[i];
		size_t word;
		uint32_t mask;

		if (!gicv3_intid_is_spi(owner->host_irq) ||
		    (owner->guest_irq != owner->host_irq)) {
			return -EINVAL;
		}
		word = gicv3_spi_word(owner->host_irq);
		mask = gicv3_spi_mask(owner->host_irq);
		if (((owned[word] & mask) != 0U) || ((vspi[word] & mask) != 0U)) {
			return -EINVAL;
		}
		owned[word] |= mask;
		if (config->apply_physical) {
			k_spinlock_key_t key = phys_lock();
			uint32_t shift = (owner->host_irq % 16U) * 2U;
			uint32_t icfgr = gicd_read(GICV3_VIRT_GICD_ICFGR +
						   ((owner->host_irq / 16U) * 4U));

			phys_unlock(key);
			/*
			 * A level passthrough SPI keeps its physical trigger
			 * mode for the lifetime of the ownership.
			 */
			icfgr_modes[i] = (uint8_t)((icfgr >> shift) & 3U);
			if (icfgr_modes[i] != 0U) {
				return -EINVAL;
			}
		}
	}

	for (size_t i = 0U; i < config->vspi_count; i++) {
		uint32_t intid = config->vspis[i].intid;
		size_t word;
		uint32_t mask;

		if (!gicv3_intid_is_spi(intid)) {
			return -EINVAL;
		}
		word = gicv3_spi_word(intid);
		mask = gicv3_spi_mask(intid);
		if (((owned[word] & mask) != 0U) || ((vspi[word] & mask) != 0U)) {
			return -EINVAL;
		}
		vspi[word] |= mask;
	}

	/*
	 * An owned SPI exposes the validated physical trigger mode, or the
	 * level-triggered default when no physical distributor is programmed.
	 */
	for (size_t i = 0U; i < config->spi_count; i++) {
		gic->spi_config[config->spis[i].host_irq] = icfgr_modes[i];
	}

	/*
	 * Release the previous ownership before installing the new one.
	 * Restore the physical state saved when each SPI was taken over, so
	 * the state is not orphaned and destroy() cannot restore it twice.
	 */
	if (gic->physical) {
		k_spinlock_key_t phys_key;

		gicv3_spi_physical_disable_all_locked(gic);
		phys_key = phys_lock();
		for (uint32_t intid = GICV3_VIRT_SPI_BASE;
		     intid < GICV3_VIRT_MAX_INTID; intid++) {
			if (gicv3_spi_owned(gic, intid)) {
				spi_phys_clear_locked(intid);
			}
		}
		gicd_wait_rwp();
		phys_unlock(phys_key);

		phys_key = phys_lock();
		for (size_t i = 0U; i < gic->phys_saved_count; i++) {
			if (gic->phys_saved[i].valid) {
				phys_restore_one_locked(&gic->phys_saved[i]);
			}
		}
		gicd_wait_rwp();
		phys_unlock(phys_key);
		memset(gic->phys_saved, 0, sizeof(gic->phys_saved));
		gic->phys_saved_count = 0U;
	}

	if (config->apply_physical) {
		k_spinlock_key_t phys_key = phys_lock();

		for (size_t i = 0U; i < config->spi_count; i++) {
			phys_save_one_locked(gic, config->spis[i].host_irq);
		}
		phys_unlock(phys_key);
	}
	memcpy(gic->spi_owned, owned, sizeof(owned));
	memcpy(gic->vspi_mask, vspi, sizeof(vspi));
	memset(gic->phys_affinity, 0, sizeof(gic->phys_affinity));
	for (size_t i = 0U; i < config->affinity_count; i++) {
		gic->phys_affinity[i] = config->phys_affinities[i];
	}
	for (uint32_t intid = GICV3_VIRT_SPI_BASE;
	     intid < GICV3_VIRT_MAX_INTID; intid++) {
		gic->spi_init_priority[intid] = gicv3_spi_accessible(gic, intid) ?
						(uint8_t)GICV3_VIRT_DEFAULT_PRIORITY :
						(uint8_t)0U;
	}
	for (size_t i = 0U; i < config->vspi_count; i++) {
		gic->spi_init_priority[config->vspis[i].intid] =
			config->vspis[i].priority & gic->prio_mask;
	}
	for (size_t i = 0U; i < config->spi_count; i++) {
		gic->spi_init_priority[config->spis[i].host_irq] =
			config->spis[i].priority & gic->prio_mask;
	}

	gic->physical = config->apply_physical;
	gic->configured = true;
	gic->route_cb = config->route_cb;
	gic->route_user_data = config->user_data;
	gic->boot_cpu = (uint8_t)boot_cpu;
	gic->lifecycle = false;
	gic->gicd_ctlr = 0U;
	spi_reset_locked(gic);
	spi_route_reset_locked(gic, boot_cpu);
	if (gic->route_cb != NULL) {
		for (size_t i = 0U; i < config->spi_count; i++) {
			gic->route_cb(config->spis[i].host_irq, boot_cpu,
				      gic->route_user_data);
		}
	}

	if (gic->physical) {
		k_spinlock_key_t phys_key = phys_lock();

		for (uint32_t intid = GICV3_VIRT_SPI_BASE;
		     intid < GICV3_VIRT_MAX_INTID; intid++) {
			if (gicv3_spi_owned(gic, intid)) {
				spi_phys_set_enable_locked(intid, false);
			}
		}
		gicd_wait_rwp();
		for (uint32_t intid = GICV3_VIRT_SPI_BASE;
		     intid < GICV3_VIRT_MAX_INTID; intid++) {
			if (!gicv3_spi_owned(gic, intid)) {
				continue;
			}
			spi_phys_clear_locked(intid);
			spi_phys_configure_locked(gic, intid);
		}
		gicd_wait_rwp();
		phys_unlock(phys_key);
	}
	for (size_t i = 0U; i < gic->cpu_count; i++) {
		int reset_ret = cpu_reset_locked(gic, (uint32_t)i, false);

		/*
		 * Every virtual CPU interface must drop the list registers of
		 * the previous ownership.  Keep resetting the remaining CPUs
		 * and report the first failure.
		 */
		if ((reset_ret != 0) && (ret == 0)) {
			ret = reset_ret;
		}
	}
	return ret;
}

static void default_ownership_locked(struct gicv3_state *gic)
{
	memset(gic->spi_owned, 0, sizeof(gic->spi_owned));
	memset(gic->vspi_mask, 0, sizeof(gic->vspi_mask));
	memset(gic->spi_init_priority, 0, sizeof(gic->spi_init_priority));
	/* Preserve the pre-ownership driver contract for standalone users. */
	for (uint32_t intid = GICV3_VIRT_SPI_BASE;
	     intid < GICV3_VIRT_IRQ_COUNT; intid++) {
		gic->vspi_mask[gicv3_spi_word(intid)] |= gicv3_spi_mask(intid);
		gic->spi_init_priority[intid] = GICV3_VIRT_DEFAULT_PRIORITY;
	}
	for (size_t i = 0U; i < gic->cpu_count; i++) {
		gic->phys_affinity[i] = gicv3_cpu_data(gic, (uint32_t)i)->affinity;
	}
	gic->physical = false;
	gic->configured = false;
	gic->route_cb = NULL;
	gic->route_user_data = NULL;
	gic->lifecycle = true;
}

int gicv3_virt_init(struct gicv3_virt_state *gic,
		    struct gicv3_virt_cpu_state *cpus, size_t cpu_count,
		    const uint64_t *affinities, uint32_t maintenance_irq,
		    uint64_t deliverable_irqs)
{
	struct gicv3_state *state;
	int ret;

	if ((gic == NULL) || (cpus == NULL) || (affinities == NULL) ||
	    (cpu_count == 0U) || (cpu_count > 64U) || (deliverable_irqs == 0ULL)) {
		return -EINVAL;
	}
	for (size_t i = 0U; i < cpu_count; i++) {
		if ((affinities[i] & ~(GENMASK64(39, 32) | GENMASK64(23, 0))) != 0ULL) {
			return -EINVAL;
		}
		/*
		 * The emulated GICD_TYPER does not advertise RSS, so the
		 * Guest can only select Aff0 0..15.
		 */
		if ((affinities[i] & GENMASK64(7, 4)) != 0ULL) {
			return -EINVAL;
		}
		for (size_t j = 0U; j < i; j++) {
			if (affinities[i] == affinities[j]) {
				return -EINVAL;
			}
		}
	}
	memset(gic, 0, sizeof(*gic));
	memset(cpus, 0, sizeof(*cpus) * cpu_count);
	state = gicv3_data(gic);
	state->cpus = cpus;
	state->cpu_count = cpu_count;
	state->sync_owner = -1;
	state->boot_cpu = 0U;
	state->deliverable_irqs = deliverable_irqs;
	for (size_t i = 0U; i < cpu_count; i++) {
		struct gicv3_cpu_state *cpu = gicv3_cpu_data(state, (uint32_t)i);

		cpu->affinity = affinities[i];
		cpu->cpuif.maintenance_irq = maintenance_irq;
		ret = cpu_reset_locked(state, (uint32_t)i, false);
		if (ret != 0) {
			return ret;
		}
	}
	state->prio_mask = gicv3_cpu_data(state, 0U)->cpuif.prio_mask;
	default_ownership_locked(state);
	spi_reset_locked(state);
	spi_route_reset_locked(state, 0U);
	return 0;
}

int gicv3_virt_configure(struct gicv3_virt_state *gic,
			 const struct gicv3_virt_config *config,
			 uint32_t boot_cpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret;

	if ((gic == NULL) || (config == NULL) ||
	    (gicv3_data(gic)->cpus == NULL) ||
	    (gicv3_data(gic)->cpu_count == 0U) ||
	    ((size_t)boot_cpu >= gicv3_data(gic)->cpu_count) ||
	    (config->spi_count > (size_t)GICV3_VIRT_MAX_SPI_COUNT) ||
	    (config->vspi_count > (size_t)GICV3_VIRT_VIRTUAL_SPI_MAX) ||
	    ((config->spi_count != 0U) && (config->spis == NULL)) ||
	    ((config->vspi_count != 0U) && (config->vspis == NULL)) ||
	    ((config->affinity_count != 0U) && (config->phys_affinities == NULL))) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_any_resident(state) || (state->sync_owner != -1)) {
		ret = -EBUSY;
		goto out;
	}
	ret = ownership_configure_locked(state, config, boot_cpu);
out:
	k_spin_unlock(&state->lock, key);
	return ret;
}

int gicv3_virt_start(struct gicv3_virt_state *gic)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || (gicv3_data(gic)->cpus == NULL)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	state->lifecycle = true;
	gicv3_spi_physical_sync_locked(state);
	k_spin_unlock(&state->lock, key);
	return 0;
}

int gicv3_virt_stop(struct gicv3_virt_state *gic)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || (gicv3_data(gic)->cpus == NULL)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	state->lifecycle = false;
	gicv3_spi_physical_disable_all_locked(state);
	k_spin_unlock(&state->lock, key);
	return 0;
}

int gicv3_virt_destroy(struct gicv3_virt_state *gic)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || (gicv3_data(gic)->cpus == NULL)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_any_resident(state) || (state->sync_owner != -1)) {
		k_spin_unlock(&state->lock, key);
		return -EBUSY;
	}
	state->lifecycle = false;
	state->gicd_ctlr = 0U;
	gicv3_spi_physical_disable_all_locked(state);
	if (state->physical) {
		k_spinlock_key_t phys_key = phys_lock();

		for (uint32_t intid = GICV3_VIRT_SPI_BASE;
		     intid < GICV3_VIRT_MAX_INTID; intid++) {
			if (gicv3_spi_owned(state, intid)) {
				spi_phys_clear_locked(intid);
			}
		}
		for (size_t i = 0U; i < state->phys_saved_count; i++) {
			if (state->phys_saved[i].valid) {
				phys_restore_one_locked(&state->phys_saved[i]);
			}
		}
		gicd_wait_rwp();
		phys_unlock(phys_key);
		memset(state->phys_saved, 0, sizeof(state->phys_saved));
		state->phys_saved_count = 0U;
	}
	memset(state->spi_owned, 0, sizeof(state->spi_owned));
	memset(state->vspi_mask, 0, sizeof(state->vspi_mask));
	memset(state->spi_route, 0, sizeof(state->spi_route));
	memset(state->phys_affinity, 0, sizeof(state->phys_affinity));
	state->route_cb = NULL;
	state->route_user_data = NULL;
	state->physical = false;
	state->configured = false;
	spi_reset_locked(state);
	for (size_t i = 0U; i < state->cpu_count; i++) {
		(void)cpu_reset_locked(state, (uint32_t)i, false);
	}
	k_spin_unlock(&state->lock, key);
	return 0;
}

int gicv3_virt_reset(struct gicv3_virt_state *gic)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret = 0;

	if ((gic == NULL) || (gicv3_data(gic)->cpus == NULL) ||
	    (gicv3_data(gic)->cpu_count == 0U)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_any_resident(state) || (state->sync_owner != -1)) {
		ret = -EBUSY;
		goto out;
	}
	state->gicd_ctlr = 0U;
	state->sync_owner = -1;
	state->lifecycle = false;
	gicv3_spi_physical_disable_all_locked(state);
	if (state->physical) {
		k_spinlock_key_t phys_key = phys_lock();

		for (uint32_t intid = GICV3_VIRT_SPI_BASE;
		     intid < GICV3_VIRT_MAX_INTID; intid++) {
			if (gicv3_spi_owned(state, intid)) {
				spi_phys_clear_locked(intid);
			}
		}
		gicd_wait_rwp();
		phys_unlock(phys_key);
	}
	if (!state->configured) {
		default_ownership_locked(state);
	}
	spi_reset_locked(state);
	spi_route_reset_locked(state, state->boot_cpu);
	if (state->configured && (state->route_cb != NULL)) {
		for (uint32_t intid = GICV3_VIRT_SPI_BASE;
		     intid < GICV3_VIRT_MAX_INTID; intid++) {
			if (gicv3_spi_owned(state, intid)) {
				state->route_cb(intid, state->boot_cpu,
						state->route_user_data);
			}
		}
	}
	if (state->physical) {
		k_spinlock_key_t phys_key = phys_lock();

		for (uint32_t intid = GICV3_VIRT_SPI_BASE;
		     intid < GICV3_VIRT_MAX_INTID; intid++) {
			if (gicv3_spi_owned(state, intid)) {
				spi_phys_configure_locked(state, intid);
			}
		}
		phys_unlock(phys_key);
	}
	for (size_t i = 0U; i < state->cpu_count; i++) {
		ret = cpu_reset_locked(state, (uint32_t)i, false);
		if (ret != 0) {
			goto out;
		}
	}
out:
	k_spin_unlock(&state->lock, key);
	return ret;
}

int gicv3_virt_cpu_reset(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (state->sync_owner != -1) {
		ret = -EBUSY;
	} else {
		ret = cpu_reset_locked(state, cpu, true);
	}
	k_spin_unlock(&state->lock, key);
	return ret;
}

int gicv3_virt_sync_begin(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret = -EAGAIN;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if ((state->sync_owner != -1) && (state->sync_owner != (int32_t)cpu)) {
		ret = -EBUSY;
	} else {
		state->sync_owner = (int32_t)cpu;
		if (!gicv3_any_resident(state)) {
			ret = 0;
		}
	}
	k_spin_unlock(&state->lock, key);
	return ret;
}

void gicv3_virt_sync_end(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_state *state = gicv3_data(gic);
	k_spinlock_key_t key = k_spin_lock(&state->lock);

	if (state->sync_owner == (int32_t)cpu) {
		state->sync_owner = -1;
	}
	k_spin_unlock(&state->lock, key);
}

void gicv3_virt_set_ppi_pending(struct gicv3_virt_state *gic,
				uint32_t cpu, uint32_t irq)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || (irq >= GICV3_VIRT_PPI_COUNT) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_irq_is_deliverable(state, irq)) {
		struct gicv3_cpu_state *cpu_state = gicv3_cpu_data(state, cpu);

		/*
		 * A re-arm cancels a pending save_released() cancellation.
		 * This must happen even when the live list register below
		 * already owns the delivery and returns early.
		 */
		if (cpu_state->cpuif.resident) {
			cpu_state->cpuif.cancelled_ppis &= ~gicv3_bit32(irq);
		}
		/*
		 * A saved list register that already carries the pending
		 * instance owns the delivery.  Promote it to software-owned
		 * state instead of recording a duplicate shadow bit that would
		 * be delivered again after the first completion.
		 */
		if (gicv3_promote_pending_lr_locked(state, cpu, irq)) {
			k_spin_unlock(&state->lock, key);
			return;
		}
		cpu_state->private.pending |= gicv3_bit32(irq);
	}
	k_spin_unlock(&state->lock, key);
}

/*
 * Retract the level-backed pending half of the saved list registers of one
 * vCPU.  A software-pending instance keeps the pending bit so the interrupt
 * remains deliverable through the distributor shadow state.
 */
static void level_lr_clear_locked(struct gicv3_state *gic, uint32_t cpu,
				  uint32_t irq)
{
	struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, cpu)->cpuif;
	bool software_pending =
		(irq < GICV3_VIRT_PPI_COUNT) ?
			((gicv3_cpu_data(gic, cpu)->private.pending &
			  gicv3_bit32(irq)) != 0U) :
			((gic->spi_pending[gicv3_spi_word(irq)] &
			  gicv3_spi_mask(irq)) != 0U);
	bool kept_pending = false;

	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t *lr = &state->ich_lr_el2[slot];

		if (((state->level_lrs & gicv3_bit32((uint32_t)slot)) == 0U) ||
		    !gicv3_lr_matches_irq(*lr, irq)) {
			continue;
		}
		state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
		if (!software_pending) {
			*lr &= ~ICH_LR_EL2_STATE_PENDING;
		} else if ((*lr & ICH_LR_EL2_STATE_PENDING) != 0ULL) {
			/* The saved LR still owns a pending instance, so the
			 * duplicate software bit can be dropped below.
			 */
			kept_pending = true;
		} else {
			/* Software-pending already inactive in LR. */
		}
		if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
			*lr = 0ULL;
			state->lr_hw_gen[slot] = 0U;
		}
	}

	if (kept_pending) {
		/*
		 * The saved LR now carries the only remaining pending
		 * instance.  Drop the duplicate software bit so completing
		 * the LR cannot queue a second delivery.
		 */
		if (irq < GICV3_VIRT_PPI_COUNT) {
			gicv3_cpu_data(gic, cpu)->private.pending &= ~gicv3_bit32(irq);
		} else {
			gic->spi_pending[gicv3_spi_word(irq)] &=
				~gicv3_spi_mask(irq);
		}
	}
}

int gicv3_virt_set_ppi_level(struct gicv3_virt_state *gic, uint32_t cpu,
			     uint32_t irq, bool asserted)
{
	struct gicv3_irq_bank *bank;
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret = 0;

	if ((gic == NULL) || (irq >= GICV3_VIRT_PPI_COUNT) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (!gicv3_irq_is_deliverable(state, irq)) {
		ret = -EINVAL;
		goto out;
	}
	bank = &gicv3_cpu_data(state, cpu)->private;
	if (asserted) {
		bank->level |= gicv3_bit32(irq);
	} else {
		bank->level &= ~gicv3_bit32(irq);
		/*
		 * A deasserted level must not fall back to a software-pending
		 * instance, so drop the level-backed list register entries.
		 * While the vCPU is resident the LRs are live in hardware and
		 * are read back by save_released(); keep level_lrs so a dropped
		 * unacknowledged LR is not promoted to software pending.
		 */
		if (gicv3_cpu_data(state, cpu)->cpuif.resident) {
			goto out;
		}
		level_lr_clear_locked(state, cpu, irq);
	}
out:
	k_spin_unlock(&state->lock, key);
	return ret;
}

void gicv3_virt_clear_ppi_pending(struct gicv3_virt_state *gic,
				  uint32_t cpu, uint32_t irq)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || (irq >= GICV3_VIRT_PPI_COUNT) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_irq_is_deliverable(state, irq)) {
		gicv3_clear_pending_locked(state, cpu, irq);
	}
	k_spin_unlock(&state->lock, key);
}

uint64_t gicv3_virt_send_sgi(struct gicv3_virt_state *gic, uint32_t source,
			     uint64_t value)
{
	struct gicv3_state *state = gicv3_data(gic);
	k_spinlock_key_t key;
	uint64_t targets = 0ULL;
	uint32_t irq = (uint32_t)((value >> 24U) & 0xfULL);
	uint64_t affinity = (((value >> 16U) & 0xffULL) << 8U) |
			    (((value >> 32U) & 0xffULL) << 16U) |
			    (((value >> 48U) & 0xffULL) << 32U);
	uint32_t range = (uint32_t)((value >> 44U) & 0xfULL);

	if (!gicv3_irq_is_deliverable(state, irq)) {
		return 0ULL;
	}

	key = k_spin_lock(&state->lock);
	for (uint32_t index = 0U; (size_t)index < state->cpu_count; index++) {
		struct gicv3_cpu_state *cpu = gicv3_cpu_data(state, index);
		uint32_t aff0 = (uint32_t)(cpu->affinity & 0xffULL);
		bool selected;

		if ((value & BIT64(40)) != 0ULL) {
			selected = (index != source);
		} else {
			selected = ((cpu->affinity & ~0xffULL) == affinity) &&
				   ((aff0 / 16U) == range) &&
				   ((value & BIT64(aff0 % 16U)) != 0ULL);
		}
		if (selected) {
			/* Coalesce with an already pending saved or live LR. */
			if (!gicv3_promote_pending_lr_locked(state, index, irq)) {
				cpu->private.pending |= gicv3_bit32(irq);
			}
			/* A re-arm cancels a pending save_released() cancellation. */
			if (cpu->cpuif.resident) {
				cpu->cpuif.cancelled_ppis &= ~gicv3_bit32(irq);
			}
			targets |= BIT64(index);
		}
	}
	k_spin_unlock(&state->lock, key);
	return targets;
}

int gicv3_virt_irq_set_level(struct gicv3_virt_state *gic,
			     uint32_t irq, bool asserted)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	size_t word;
	uint32_t mask;
	bool was_asserted;

	if ((gic == NULL) || !gicv3_intid_is_spi(irq)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (!gicv3_spi_virtual(state, irq)) {
		k_spin_unlock(&state->lock, key);
		return -EINVAL;
	}
	word = gicv3_spi_word(irq);
	mask = gicv3_spi_mask(irq);
	was_asserted = (state->spi_level[word] & mask) != 0U;
	if (asserted) {
		state->spi_level[word] |= mask;
		if (gicv3_spi_is_edge(state, irq) && !was_asserted &&
		    !spi_pending_lr_any(state, irq)) {
			/*
			 * Latch the rising edge.  A pending saved LR already
			 * owns the delivery, so coalesce instead of queueing a
			 * duplicate that would fire again after completion.
			 */
			state->spi_pending[word] |= mask;
		}
	} else {
		state->spi_level[word] &= ~mask;
		if (!gicv3_spi_is_edge(state, irq)) {
			/*
			 * A deasserted level SPI must not keep a phantom
			 * pending instance in the saved list registers of an
			 * idle vCPU.  A resident vCPU retracts it when
			 * save_released() reads the live list registers back.
			 */
			for (uint32_t cpu = 0U; (size_t)cpu < state->cpu_count; cpu++) {
				if (!gicv3_cpu_data(state, cpu)->cpuif.resident) {
					level_lr_clear_locked(state, cpu, irq);
				}
			}
		}
	}
	k_spin_unlock(&state->lock, key);
	return 0;
}

int gicv3_virt_irq_set_pending(struct gicv3_virt_state *gic, uint32_t irq)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || !gicv3_intid_is_spi(irq)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (!gicv3_spi_virtual(state, irq)) {
		k_spin_unlock(&state->lock, key);
		return -EINVAL;
	}
	/*
	 * A software-pending instance does not depend on the trigger mode, so
	 * it is neither dropped by a level deassert nor by the Guest changing
	 * GICD_ICFGR.  A list register that is already pending owns the
	 * delivery: make it software-owned instead of queueing a duplicate.
	 */
	if (!gicv3_promote_pending_lr_locked(state, 0U, irq)) {
		state->spi_pending[gicv3_spi_word(irq)] |= gicv3_spi_mask(irq);
	}
	k_spin_unlock(&state->lock, key);
	return 0;
}

bool gicv3_virt_irq_owned(struct gicv3_virt_state *gic, uint32_t intid)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	bool owned;

	if (gic == NULL) {
		return false;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	owned = gicv3_spi_owned(state, intid);
	k_spin_unlock(&state->lock, key);
	return owned;
}

int gicv3_virt_irq_vcpu(struct gicv3_virt_state *gic, uint32_t intid)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int32_t vcpu = -1;

	if ((gic == NULL) || !gicv3_intid_is_spi(intid)) {
		return -1;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_spi_accessible(state, intid)) {
		vcpu = gicv3_affinity_to_vcpu_locked(state, state->spi_route[intid]);
	}
	k_spin_unlock(&state->lock, key);
	return (int)vcpu;
}

static int phy_irq_enter_locked(struct gicv3_state *gic, uint32_t intid)
{
	size_t word;
	uint32_t mask;

	if (!gicv3_spi_owned(gic, intid)) {
		return -EINVAL;
	}
	if (!gic->lifecycle) {
		return -EAGAIN;
	}
	word = gicv3_spi_word(intid);
	mask = gicv3_spi_mask(intid);
	gic->spi_pending[word] |= mask;
	gic->spi_phys_active[word] |= mask;
	/*
	 * A new hardware delivery invalidates the completion of every list
	 * register that recorded the previous one.
	 */
	gic->spi_hw_gen[intid]++;
	return 0;
}

int gicv3_virt_phy_irq_enter(struct gicv3_virt_state *gic, uint32_t intid,
			     uint32_t vcpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret;

	if ((gic == NULL) || !gicv3_intid_is_spi(intid) ||
	    ((size_t)vcpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	/*
	 * The Guest IROUTER decides the receiver.  Reject a target that does
	 * not match it before recording the acknowledgment, otherwise the
	 * caller would wake a vCPU that the interrupt never reaches.
	 */
	if (gicv3_affinity_to_vcpu_locked(state, state->spi_route[intid]) !=
	    (int32_t)vcpu) {
		ret = -EINVAL;
	} else {
		ret = phy_irq_enter_locked(state, intid);
	}
	k_spin_unlock(&state->lock, key);
	return ret;
}

int gicv3_virt_phy_irq_enter_routed(struct gicv3_virt_state *gic,
				    uint32_t intid, uint32_t *target_vcpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret;
	int32_t vcpu;

	if ((gic == NULL) || (target_vcpu == NULL) || !gicv3_intid_is_spi(intid)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	vcpu = gicv3_affinity_to_vcpu_locked(state, state->spi_route[intid]);
	if (vcpu < 0) {
		ret = -EINVAL;
	} else {
		ret = phy_irq_enter_locked(state, intid);
		if (ret == 0) {
			*target_vcpu = (uint32_t)vcpu;
		}
	}
	k_spin_unlock(&state->lock, key);
	return ret;
}

int gicv3_irq_is_active_locked(const struct gicv3_state *gic,
			       uint32_t cpu, uint32_t irq, bool *active)
{
	uint32_t first;
	uint32_t end;

	if (active == NULL) {
		return -EINVAL;
	}
	*active = false;
	first = (irq < 32U) ? cpu : 0U;
	end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	if (irq < 32U) {
		if ((gicv3_cpu_data(gic, cpu)->private.active &
		     gicv3_bit32(irq)) != 0U) {
			*active = true;
			return 0;
		}
	} else if (gicv3_intid_is_spi(irq) &&
		   ((gic->spi_active[gicv3_spi_word(irq)] &
		     gicv3_spi_mask(irq)) != 0U)) {
		*active = true;
		return 0;
	}
	/* Unassigned INTIDs have no shadow active state. */
	for (uint32_t index = first; index < end; index++) {
		const struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, index)->cpuif;
		bool lr_active = false;
		int ret;

		/*
		 * A resident local PE has newer live list registers than the
		 * shadow copy. A remote resident PE owns its own registers,
		 * which cannot be read from here; gicv3_cpuif_irq_is_active_lr()
		 * reports that the state is not observable.
		 */
		ret = gicv3_cpuif_irq_is_active_lr(state, irq, &lr_active);
		if (ret != 0) {
			return ret;
		}
		if (lr_active) {
			*active = true;
			return 0;
		}
	}
	return 0;
}

#if defined(CONFIG_GIC_V3_VIRT_TEST_HOOKS)
void gicv3_virt_test_set_residency(struct gicv3_virt_state *gic, uint32_t cpu,
				   bool resident, uint64_t mpidr)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return;
	}

	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	gicv3_cpu_data(state, cpu)->cpuif.resident = resident;
	gicv3_cpu_data(state, cpu)->cpuif.resident_mpidr = resident ? mpidr : 0ULL;
	k_spin_unlock(&state->lock, key);
}

#endif /* CONFIG_GIC_V3_VIRT_TEST_HOOKS */

int gicv3_virt_irq_is_active(struct gicv3_virt_state *gic,
			     uint32_t cpu, uint32_t intid, bool *active)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret;

	if ((gic == NULL) || (active == NULL) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count) ||
	    (intid >= GICV3_VIRT_MAX_INTID)) {
		return -EINVAL;
	}

	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	ret = gicv3_irq_is_active_locked(state, cpu, intid, active);
	k_spin_unlock(&state->lock, key);

	return ret;
}

static void clear_lr_state(struct gicv3_state *gic, uint32_t cpu,
			   uint32_t irq, uint64_t mask)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];

			if (gicv3_lr_matches_irq(*lr, irq)) {
				*lr &= ~mask;
				if ((mask & ICH_LR_EL2_STATE_PENDING) != 0ULL) {
					state->level_lrs &=
						~gicv3_bit32((uint32_t)slot);
				}
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
					state->lr_hw_gen[slot] = 0U;
				}
			}
		}
	}
}

bool gicv3_promote_pending_lr_locked(struct gicv3_state *gic, uint32_t cpu,
				     uint32_t irq)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;
	bool promoted = false;

	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;
		bool live = state->resident &&
			    (state->resident_mpidr == read_mpidr_el1());

		/*
		 * ICH_LRn_EL2 is PE-private. A vCPU resident on another PE
		 * cannot be inspected here; its pending state is left to the
		 * software bank and coalesced by save_released() when it
		 * exits residency.
		 */
		if (state->resident && !live) {
			continue;
		}

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *saved = &state->ich_lr_el2[slot];
			uint64_t lr = live ? gicv3_virt_cpuif_lr_read(slot) : *saved;

			if (!gicv3_lr_matches_irq(lr, irq) ||
			    ((lr & ICH_LR_EL2_STATE_PENDING) == 0ULL)) {
				continue;
			}
			/*
			 * The list register already owns a pending instance.
			 * Make it software-owned so a level deassert cannot
			 * drop it, and let the caller omit the duplicate
			 * shadow bit.
			 */
			state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
			promoted = true;
		}
	}
	return promoted;
}

uint32_t gicv3_promote_pending_word_locked(struct gicv3_state *gic, uint32_t cpu,
					   uint32_t base_irq, uint32_t mask)
{
	uint32_t first = (base_irq < 32U) ? cpu : 0U;
	uint32_t end = (base_irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;
	uint32_t promoted = 0U;

	if (mask == 0U) {
		return 0U;
	}
	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t lr = state->ich_lr_el2[slot];
			uint32_t irq;
			uint32_t bit_mask;

			if ((lr & ICH_LR_EL2_STATE_PENDING) == 0ULL) {
				continue;
			}
			irq = gicv3_lr_vintid(lr);
			if ((irq < base_irq) || (irq >= (base_irq + 32U))) {
				continue;
			}
			bit_mask = gicv3_bit32(irq - base_irq);
			if ((mask & bit_mask) == 0U) {
				continue;
			}
			state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
			promoted |= bit_mask;
		}
	}
	return promoted;
}

void gicv3_unqueue_pending_word_locked(struct gicv3_state *gic, uint32_t cpu,
				       uint32_t base_irq, uint32_t mask)
{
	uint32_t first = (base_irq < 32U) ? cpu : 0U;
	uint32_t end = (base_irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	if (mask == 0U) {
		return;
	}
	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];
			uint32_t irq;
			uint32_t bit_mask;
			uint32_t slot_bit = gicv3_bit32((uint32_t)slot);

			if ((*lr & ICH_LR_EL2_STATE_PENDING) == 0ULL) {
				continue;
			}
			irq = gicv3_lr_vintid(*lr);
			if ((irq < base_irq) || (irq >= (base_irq + 32U))) {
				continue;
			}
			bit_mask = gicv3_bit32(irq - base_irq);
			if ((mask & bit_mask) == 0U) {
				continue;
			}
			if ((state->level_lrs & slot_bit) == 0U) {
				if (irq < 32U) {
					gicv3_cpu_data(gic, index)->private.pending |=
						gicv3_bit32(irq);
				} else if (gicv3_intid_is_spi(irq)) {
					gic->spi_pending[gicv3_spi_word(irq)] |=
						gicv3_spi_mask(irq);
				} else {
					/* Unused INTID range. */
				}
			}
			state->level_lrs &= ~slot_bit;
			*lr &= ~ICH_LR_EL2_STATE_PENDING;
			if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
				*lr = 0ULL;
				state->lr_hw_gen[slot] = 0U;
			}
		}
	}
}

void gicv3_unqueue_pending_lr_locked(struct gicv3_state *gic, uint32_t cpu,
				     uint32_t irq)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];

			if (gicv3_lr_matches_irq(*lr, irq) &&
			    ((*lr & ICH_LR_EL2_STATE_PENDING) != 0ULL)) {
				if ((state->level_lrs &
				     gicv3_bit32((uint32_t)slot)) == 0U) {
					if (irq < 32U) {
						gicv3_cpu_data(gic, index)->private.pending |=
							gicv3_bit32(irq);
					} else if (gicv3_intid_is_spi(irq)) {
						gic->spi_pending[gicv3_spi_word(irq)] |=
							gicv3_spi_mask(irq);
					} else {
						/* Unused INTID range. */
					}
				}
				state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
				*lr &= ~ICH_LR_EL2_STATE_PENDING;
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
					state->lr_hw_gen[slot] = 0U;
				}
			}
		}
	}
}

void gicv3_clear_pending_locked(struct gicv3_state *gic, uint32_t cpu, uint32_t irq)
{
	if (irq < 32U) {
		struct gicv3_cpu_state *state = gicv3_cpu_data(gic, cpu);

		state->private.pending &= ~gicv3_bit32(irq);
		/*
		 * While resident, the live hardware LR still reports pending.
		 * Remember the cancellation so save_released() can drop it
		 * instead of resurrecting the interrupt from the hardware copy.
		 */
		if (state->cpuif.resident) {
			state->cpuif.cancelled_ppis |= gicv3_bit32(irq);
		}
	} else if (gicv3_intid_is_spi(irq)) {
		size_t word = gicv3_spi_word(irq);
		uint32_t mask = gicv3_spi_mask(irq);
		bool active = true;
		int active_ret;

		active_ret = gicv3_irq_is_active_locked(gic, cpu, irq, &active);
		gic->spi_pending[word] &= ~mask;
		if ((active_ret == 0) && !active &&
		    ((gic->spi_phys_active[word] & mask) != 0U)) {
			/*
			 * The Host acknowledged an interrupt whose delivery is
			 * being cancelled before any Guest active state exists.
			 * Complete the physical deactivation.  If a saved LR is
			 * still active, the Guest owns completion and must EOI.
			 */
			gicv3_spi_physical_deactivate_locked(gic, irq);
		}
	} else {
		/* Unused INTID range. */
	}
	clear_lr_state(gic, cpu, irq, ICH_LR_EL2_STATE_PENDING);
}

void gicv3_clear_pending_word_locked(struct gicv3_state *gic, uint32_t cpu,
				     uint32_t base_irq, uint32_t mask)
{
	if (mask == 0U) {
		return;
	}
	if (base_irq < 32U) {
		struct gicv3_cpu_state *cpu_state = gicv3_cpu_data(gic, cpu);
		struct gicv3_cpuif_state *state = &cpu_state->cpuif;

		cpu_state->private.pending &= ~mask;
		if (state->resident) {
			state->cancelled_ppis |= mask;
		}
		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];
			uint32_t irq;

			if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
				continue;
			}
			irq = gicv3_lr_vintid(*lr);
			if ((irq < 32U) && ((mask & gicv3_bit32(irq)) != 0U)) {
				*lr &= ~ICH_LR_EL2_STATE_PENDING;
				state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
					state->lr_hw_gen[slot] = 0U;
				}
			}
		}
	} else if (gicv3_intid_is_spi(base_irq)) {
		size_t word = gicv3_spi_word(base_irq);
		uint32_t active_mask = gic->spi_active[word];
		uint32_t deactivate;

		for (uint32_t index = 0U; (size_t)index < gic->cpu_count; index++) {
			struct gicv3_cpuif_state *state =
				&gicv3_cpu_data(gic, index)->cpuif;

			for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
				uint64_t *lr = &state->ich_lr_el2[slot];
				uint32_t irq;
				uint32_t bit_mask;

				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					continue;
				}
				irq = gicv3_lr_vintid(*lr);
				if ((irq < base_irq) || (irq >= (base_irq + 32U))) {
					continue;
				}
				bit_mask = gicv3_bit32(irq - base_irq);
				if ((mask & bit_mask) == 0U) {
					continue;
				}
				if ((*lr & ICH_LR_EL2_STATE_ACTIVE) != 0ULL) {
					active_mask |= bit_mask;
				}
				*lr &= ~ICH_LR_EL2_STATE_PENDING;
				state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
					state->lr_hw_gen[slot] = 0U;
				}
			}
		}
		gic->spi_pending[word] &= ~mask;
		deactivate = mask & ~active_mask & gic->spi_phys_active[word];
		while (deactivate != 0U) {
			uint32_t bit = (uint32_t)find_lsb_set(deactivate) - 1U;

			deactivate &= deactivate - 1U;
			gicv3_spi_physical_deactivate_locked(gic, base_irq + bit);
		}
	} else {
		/* Unused INTID range. */
	}
}

void gicv3_clear_active_word_locked(struct gicv3_state *gic, uint32_t cpu,
				    uint32_t base_irq, uint32_t mask)
{
	if (mask == 0U) {
		return;
	}
	if (base_irq < 32U) {
		struct gicv3_cpu_state *cpu_state = gicv3_cpu_data(gic, cpu);
		struct gicv3_cpuif_state *state = &cpu_state->cpuif;

		cpu_state->private.active &= ~mask;
		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];
			uint32_t irq;

			if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
				continue;
			}
			irq = gicv3_lr_vintid(*lr);
			if ((irq < 32U) && ((mask & gicv3_bit32(irq)) != 0U)) {
				*lr &= ~ICH_LR_EL2_STATE_ACTIVE;
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
					state->lr_hw_gen[slot] = 0U;
				}
			}
		}
	} else if (gicv3_intid_is_spi(base_irq)) {
		size_t word = gicv3_spi_word(base_irq);
		uint32_t pending_mask = gic->spi_pending[word];
		uint32_t deactivate;

		for (uint32_t index = 0U; (size_t)index < gic->cpu_count; index++) {
			struct gicv3_cpuif_state *state =
				&gicv3_cpu_data(gic, index)->cpuif;

			for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
				uint64_t *lr = &state->ich_lr_el2[slot];
				uint32_t irq;
				uint32_t bit_mask;

				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					continue;
				}
				irq = gicv3_lr_vintid(*lr);
				if ((irq < base_irq) || (irq >= (base_irq + 32U))) {
					continue;
				}
				bit_mask = gicv3_bit32(irq - base_irq);
				if ((mask & bit_mask) == 0U) {
					continue;
				}
				*lr &= ~ICH_LR_EL2_STATE_ACTIVE;
				if ((*lr & ICH_LR_EL2_STATE_PENDING) != 0ULL) {
					pending_mask |= bit_mask;
				}
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
					state->lr_hw_gen[slot] = 0U;
				}
			}
		}
		gic->spi_active[word] &= ~mask;
		deactivate = mask & ~pending_mask & gic->spi_phys_active[word];
		while (deactivate != 0U) {
			uint32_t bit = (uint32_t)find_lsb_set(deactivate) - 1U;

			deactivate &= deactivate - 1U;
			gicv3_spi_physical_deactivate_locked(gic, base_irq + bit);
		}
	} else {
		/* Unused INTID range. */
	}
}

uint64_t gicv3_access_mask(size_t size)
{
	return (size == sizeof(uint64_t)) ? UINT64_MAX :
		(BIT64(size * (size_t)8U) - 1ULL);
}

bool gicv3_mmio_access_size_valid(size_t size)
{
	return (size == sizeof(uint8_t)) || (size == sizeof(uint16_t)) ||
	       (size == sizeof(uint32_t)) || (size == sizeof(uint64_t));
}

bool gicv3_reg_word(uint32_t offset, uint32_t base, size_t count,
		    size_t size, size_t *index)
{
	uint32_t relative;

	if ((size != sizeof(uint32_t)) || (offset < base)) {
		return false;
	}

	relative = offset - base;
	if ((relative % (uint32_t)sizeof(uint32_t)) != 0U) {
		return false;
	}

	*index = (size_t)relative / sizeof(uint32_t);
	return *index < count;
}

bool gicv3_priority_read(const uint8_t *priority, size_t count,
			 uint32_t offset, size_t size, uint64_t *value)
{
	uint32_t relative;
	uint64_t data = 0ULL;

	if (!gicv3_mmio_access_size_valid(size) ||
	    (offset < GICV3_VIRT_GICD_IPRIORITYR)) {
		return false;
	}

	relative = offset - GICV3_VIRT_GICD_IPRIORITYR;
	if (((size_t)relative >= count) || (size > (count - (size_t)relative))) {
		return false;
	}

	for (size_t index = 0U; index < size; index++) {
		data |= (uint64_t)priority[(size_t)relative + index] <<
			((uint32_t)index * 8U);
	}
	*value = data;

	return true;
}

bool gicv3_priority_write(uint8_t *priority, size_t count,
			  uint32_t offset, size_t size, uint64_t value,
			  uint8_t prio_mask)
{
	uint32_t relative;

	if (!gicv3_mmio_access_size_valid(size) ||
	    (offset < GICV3_VIRT_GICD_IPRIORITYR)) {
		return false;
	}

	relative = offset - GICV3_VIRT_GICD_IPRIORITYR;
	if (((size_t)relative >= count) || (size > (count - (size_t)relative))) {
		return false;
	}

	for (size_t index = 0U; index < size; index++) {
		priority[(size_t)relative + index] =
			(uint8_t)(value >> ((uint32_t)index * 8U)) & prio_mask;
	}

	return true;
}

bool gicv3_id_read(uint32_t offset, uint8_t pidr0, uint64_t *value)
{
	static const uint8_t ids[] = {
		0x44U, 0x00U, 0x00U, 0x00U,
		0x92U, 0xb4U, 0x0bU, 0x00U,
		0x0dU, 0xf0U, 0x05U, 0xb1U,
	};
	size_t index;

	if ((offset < GICV3_VIRT_ID_BASE) ||
	    (offset > GICV3_VIRT_ID_LAST) || ((offset & 0x3U) != 0U)) {
		return false;
	}

	index = ((size_t)offset - (size_t)GICV3_VIRT_ID_BASE) / sizeof(uint32_t);
	*value = ids[index];
	if (index == (size_t)GICV3_VIRT_ID_PIDR0_INDEX) {
		*value = pidr0;
	} else if (index == (size_t)GICV3_VIRT_ID_PIDR2_INDEX) {
		*value |= (uint64_t)GICV3_VIRT_ARCH_REVISION << 4U;
	} else {
		/* Keep fixed ID value from table. */
	}

	return true;
}
