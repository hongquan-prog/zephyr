/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/irq.h>
#include <zephyr/sys/barrier.h>

#include "intc_gicv3_virt_priv.h"

#if defined(CONFIG_DCACHE_LINE_SIZE) && (CONFIG_DCACHE_LINE_SIZE > 0)
#define GICV3_PE_STATE_ALIGN CONFIG_DCACHE_LINE_SIZE
#else
#define GICV3_PE_STATE_ALIGN __alignof__(atomic_ptr_t)
#endif

/*
 * Virtual CPU interface properties of a physical PE.  ICH_VTR_EL2 is fixed
 * for a PE, so it is sampled on the first load there.  The caps fields are
 * accessed only from their own PE with local interrupts locked; keeping each
 * PE in its own cache line avoids false sharing on concurrent residency CAS.
 */
struct gicv3_pe_caps {
	uint32_t ctlr_caps;
	uint8_t lr_count;
	uint8_t apr_count;
	uint8_t pre_bits;
	bool valid;
};

struct gicv3_pe_state {
	/* Only one virtual CPU interface may drive a physical PE at a time. */
	atomic_ptr_t resident;
	struct gicv3_pe_caps caps;
} __aligned(GICV3_PE_STATE_ALIGN);

static struct gicv3_pe_state gicv3_pe_states[CONFIG_MP_MAX_NUM_CPUS];

/*
 * ICH_LRn_EL2 and the ICC_*_EL1 CPU interface registers are banked per PE.
 * ARMv8 provides no cross-PE read or write path for them, and a Guest
 * acknowledgment (PENDING -> ACTIVE) happens in hardware without an EL2
 * trap. A vCPU resident on another PE is therefore observed only through
 * the shadow distributor state, and interrupt injection never synchronously
 * waits for that PE: it would deadlock against a remote PE holding its IRQ
 * lock inside save_released(). When the remote vCPU exits residency,
 * save_released() reads the live registers back and coalesces unacknowledged
 * pending entries.
 */

static uint64_t lr_read(size_t index);

uint64_t gicv3_virt_cpuif_lr_read(size_t index)
{
	return lr_read(index);
}

static uint64_t lr_read(size_t index)
{
	switch (index) {
	case 0U: return read_sysreg(ICH_LR0_EL2);
	case 1U: return read_sysreg(ICH_LR1_EL2);
	case 2U: return read_sysreg(ICH_LR2_EL2);
	case 3U: return read_sysreg(ICH_LR3_EL2);
	case 4U: return read_sysreg(ICH_LR4_EL2);
	case 5U: return read_sysreg(ICH_LR5_EL2);
	case 6U: return read_sysreg(ICH_LR6_EL2);
	case 7U: return read_sysreg(ICH_LR7_EL2);
	case 8U: return read_sysreg(ICH_LR8_EL2);
	case 9U: return read_sysreg(ICH_LR9_EL2);
	case 10U: return read_sysreg(ICH_LR10_EL2);
	case 11U: return read_sysreg(ICH_LR11_EL2);
	case 12U: return read_sysreg(ICH_LR12_EL2);
	case 13U: return read_sysreg(ICH_LR13_EL2);
	case 14U: return read_sysreg(ICH_LR14_EL2);
	case 15U: return read_sysreg(ICH_LR15_EL2);
	default: return 0ULL;
	}
}

static void lr_write(size_t index, uint64_t value)
{
	switch (index) {
	case 0U:
		write_sysreg(value, ICH_LR0_EL2);
		break;
	case 1U:
		write_sysreg(value, ICH_LR1_EL2);
		break;
	case 2U:
		write_sysreg(value, ICH_LR2_EL2);
		break;
	case 3U:
		write_sysreg(value, ICH_LR3_EL2);
		break;
	case 4U:
		write_sysreg(value, ICH_LR4_EL2);
		break;
	case 5U:
		write_sysreg(value, ICH_LR5_EL2);
		break;
	case 6U:
		write_sysreg(value, ICH_LR6_EL2);
		break;
	case 7U:
		write_sysreg(value, ICH_LR7_EL2);
		break;
	case 8U:
		write_sysreg(value, ICH_LR8_EL2);
		break;
	case 9U:
		write_sysreg(value, ICH_LR9_EL2);
		break;
	case 10U:
		write_sysreg(value, ICH_LR10_EL2);
		break;
	case 11U:
		write_sysreg(value, ICH_LR11_EL2);
		break;
	case 12U:
		write_sysreg(value, ICH_LR12_EL2);
		break;
	case 13U:
		write_sysreg(value, ICH_LR13_EL2);
		break;
	case 14U:
		write_sysreg(value, ICH_LR14_EL2);
		break;
	case 15U:
		write_sysreg(value, ICH_LR15_EL2);
		break;
	default:
		break;
	}
}

static uint64_t ap0r_read(size_t index)
{
	switch (index) {
	case 0U: return read_sysreg(ICH_AP0R0_EL2);
	case 1U: return read_sysreg(ICH_AP0R1_EL2);
	case 2U: return read_sysreg(ICH_AP0R2_EL2);
	case 3U: return read_sysreg(ICH_AP0R3_EL2);
	default: return 0ULL;
	}
}

static void ap0r_write(size_t index, uint64_t value)
{
	switch (index) {
	case 0U:
		write_sysreg(value, ICH_AP0R0_EL2);
		break;
	case 1U:
		write_sysreg(value, ICH_AP0R1_EL2);
		break;
	case 2U:
		write_sysreg(value, ICH_AP0R2_EL2);
		break;
	case 3U:
		write_sysreg(value, ICH_AP0R3_EL2);
		break;
	default:
		break;
	}
}

static uint64_t ap1r_read(size_t index)
{
	switch (index) {
	case 0U: return read_sysreg(ICH_AP1R0_EL2);
	case 1U: return read_sysreg(ICH_AP1R1_EL2);
	case 2U: return read_sysreg(ICH_AP1R2_EL2);
	case 3U: return read_sysreg(ICH_AP1R3_EL2);
	default: return 0ULL;
	}
}

static void ap1r_write(size_t index, uint64_t value)
{
	switch (index) {
	case 0U:
		write_sysreg(value, ICH_AP1R0_EL2);
		break;
	case 1U:
		write_sysreg(value, ICH_AP1R1_EL2);
		break;
	case 2U:
		write_sysreg(value, ICH_AP1R2_EL2);
		break;
	case 3U:
		write_sysreg(value, ICH_AP1R3_EL2);
		break;
	default:
		break;
	}
}

static int cpuif_counts_from_vtr(uint64_t vtr, uint8_t *lr_count,
				 uint8_t *apr_count)
{
	uint32_t listregs = (uint32_t)FIELD_GET(ICH_VTR_EL2_LISTREGS_MASK, vtr) + 1U;
	uint32_t prebits = (uint32_t)FIELD_GET(ICH_VTR_EL2_PREBITS_MASK, vtr) + 1U;
	uint32_t apr_shift = (prebits > 5U) ? (prebits - 5U) : 0U;
	uint32_t lr_clamped = MIN(listregs, GICV3_VIRT_MAX_LRS);
	uint32_t apr_clamped = MIN(1U << apr_shift, GICV3_VIRT_MAX_APRS);

	*lr_count = (uint8_t)lr_clamped;
	*apr_count = (uint8_t)apr_clamped;
	return ((*lr_count == 0U) || (*apr_count == 0U)) ? -ENODEV : 0;
}

static int cpuif_counts(uint8_t *lr_count, uint8_t *apr_count)
{
	if (GET_EL(read_currentel()) != (uint64_t)MODE_EL2) {
		return -ENOTSUP;
	}

	return cpuif_counts_from_vtr(read_sysreg(ICH_VTR_EL2), lr_count,
				     apr_count);
}

static uint32_t vtr_ctlr_caps(uint64_t vtr)
{
	uint32_t pribits = (uint32_t)FIELD_GET(ICH_VTR_EL2_PRIBITS_MASK, vtr);
	uint32_t idbits = (uint32_t)FIELD_GET(ICH_VTR_EL2_IDBITS_MASK, vtr);
	uint32_t caps = (pribits << ICC_CTLR_EL1_PRIBITS_SHIFT) |
			(idbits << ICC_CTLR_EL1_IDBITS_SHIFT);

	if ((vtr & ICH_VTR_EL2_SEIS_BIT) != 0ULL) {
		caps |= gicv3_bit32(ICC_CTLR_EL1_SEIS_SHIFT);
	}
	if ((vtr & ICH_VTR_EL2_A3V_BIT) != 0ULL) {
		caps |= gicv3_bit32(ICC_CTLR_EL1_A3V_SHIFT);
	}
	return caps;
}

static int pe_caps_sample(struct gicv3_pe_caps *caps)
{
	uint64_t vtr;
	int ret;

	if (caps->valid) {
		return 0;
	}
	if (GET_EL(read_currentel()) != (uint64_t)MODE_EL2) {
		return -ENOTSUP;
	}
	vtr = read_sysreg(ICH_VTR_EL2);
	ret = cpuif_counts_from_vtr(vtr, &caps->lr_count, &caps->apr_count);
	if (ret != 0) {
		return ret;
	}
	caps->ctlr_caps = vtr_ctlr_caps(vtr);
	caps->pre_bits = (uint8_t)(FIELD_GET(ICH_VTR_EL2_PREBITS_MASK, vtr) + 1ULL);
	caps->valid = true;
	return 0;
}

static void pe_maintenance_enable(uint32_t irq)
{
	if (irq_is_enabled(irq) == 0) {
		irq_enable(irq);
	}
}

/*
 * Encode the caller's host-state pointer as an opaque identity token so
 * save_released() can verify the matching load() frame without retaining
 * a dereferenceable pointer across residency.
 */
static inline uintptr_t
host_cookie_encode(const struct gicv3_virt_cpuif_host_state *host)
{
	return (uintptr_t)host;
}

static inline bool
host_cookie_matches(const struct gicv3_cpuif_state *state,
		    const struct gicv3_virt_cpuif_host_state *host)
{
	return state->host_cookie == host_cookie_encode(host);
}

static void cpuif_release_resident(struct gicv3_cpuif_state *state)
{
	(void)atomic_ptr_cas(&gicv3_pe_states[state->resident_cpu].resident,
			     state, NULL);
	state->resident_cpu = 0U;
}

static uint32_t min_bpr0(const struct gicv3_cpuif_state *state)
{
	return (state->pre_bits < 7U) ? (7U - state->pre_bits) : 0U;
}

static uint32_t min_bpr1(const struct gicv3_cpuif_state *state)
{
	return MIN(min_bpr0(state) + 1U, 7U);
}

int gicv3_cpuif_state_init(struct gicv3_cpuif_state *state,
			   uint32_t maintenance_irq)
{
	uint64_t vtr;
	uint32_t prebits;
	uint32_t pribits;
	int ret;

	if ((state == NULL) ||
	    (maintenance_irq < (uint32_t)GIC_PPI_INT_BASE) ||
	    (maintenance_irq >= (uint32_t)GIC_SPI_INT_BASE)) {
		return -EINVAL;
	}

	memset(state, 0, sizeof(*state));
	ret = cpuif_counts(&state->lr_count, &state->apr_count);
	if (ret != 0) {
		return ret;
	}

	state->icc_sre_el1 = GICV3_VIRT_ICC_SRE_DEFAULT;
	/*
	 * PRIbits, IDbits, SEIS and A3V describe the virtual CPU interface and
	 * are read-only for the Guest.  Derive them from the hardware virtual
	 * type register so the emulated value matches the implemented one.
	 */
	vtr = read_sysreg(ICH_VTR_EL2);
	state->icc_ctlr_el1 = vtr_ctlr_caps(vtr);
	/* PREbits describes how the saved active priorities are encoded and
	 * belongs to the vCPU, not to whichever PE reads it later.
	 */
	prebits = (uint32_t)FIELD_GET(ICH_VTR_EL2_PREBITS_MASK, vtr) + 1U;
	state->pre_bits = (uint8_t)prebits;
	pribits = (uint32_t)FIELD_GET(ICH_VTR_EL2_PRIBITS_MASK, vtr) + 1U;
	state->prio_mask = (pribits < 8U) ? (uint8_t)(0xffU << (8U - pribits)) : 0xffU;
	/*
	 * Standalone gicv3_virt_init() keeps ICH_HCR_EL2.TC clear so EL1
	 * callers without common-register trap handlers keep direct hardware
	 * PMR, RPR and CTLR access. gicv3_virt_configure() sets TC so VM
	 * vCPUs trap and emulate the common CPU interface registers.
	 */
	state->ich_hcr_el2 = ICH_HCR_EL2_EN_BIT;
	state->ich_vmcr_el2 = FIELD_PREP(ICH_VMCR_EL2_VPMR_MASK,
					 GICV3_VIRT_IDLE_PRIORITY & state->prio_mask) |
			      FIELD_PREP(ICH_VMCR_EL2_VBPR0_MASK, min_bpr0(state)) |
			      FIELD_PREP(ICH_VMCR_EL2_VBPR1_MASK, min_bpr1(state));
	state->maintenance_irq = maintenance_irq;

	return 0;
}

static void read_host(struct gicv3_host_state *host)
{
	host->icc_sre_el1 = read_sysreg(ICC_SRE_EL1);
	host->icc_sre_el2 = read_sysreg(ICC_SRE_EL2);
	host->icc_ctlr_el1 = read_sysreg(ICC_CTLR_EL1);
	host->icc_pmr_el1 = read_sysreg(ICC_PMR_EL1);
	host->ich_hcr_el2 = read_sysreg(ICH_HCR_EL2);
	host->ich_vmcr_el2 = read_sysreg(ICH_VMCR_EL2);
	for (size_t index = 0U; index < (size_t)host->apr_count; index++) {
		host->ich_ap0r_el2[index] = ap0r_read(index);
		host->ich_ap1r_el2[index] = ap1r_read(index);
	}
	for (size_t index = 0U; index < (size_t)host->lr_count; index++) {
		host->ich_lr_el2[index] = lr_read(index);
	}
}

static uint64_t guest_vmcr(const struct gicv3_cpuif_state *state)
{
	/* VPMR is the virtual priority mask; physical ICC_PMR stays Host-owned. */
	return state->ich_vmcr_el2 & ~ICH_VMCR_EL2_VEOIMODE;
}

static void write_guest(const struct gicv3_cpuif_state *state,
			uint64_t host_sre_el2)
{
	bool trap_common = (state->ich_hcr_el2 & ICH_HCR_EL2_TC_BIT) != 0ULL;
	uint64_t sre_el2 = (host_sre_el2 & ~ICC_SRE_ELx_EN_BIT) |
			   ICC_SRE_ELx_SRE_BIT;

	write_sysreg(0ULL, ICH_HCR_EL2);
	barrier_isync_fence_full();
	if (!trap_common) {
		write_sysreg(state->icc_sre_el1, ICC_SRE_EL1);
		sre_el2 |= ICC_SRE_ELx_EN_BIT;
	}
	/*
	 * With TC set, leaving EL1 access enabled would let a Guest write reach
	 * ICC_SRE_EL1 before the trap handler can emulate it.  Clearing Enable
	 * keeps the common registers owned by EL2; ICC_SRE_EL1 itself survives
	 * in the virtual CPU interface state.
	 */
	write_sysreg(sre_el2, ICC_SRE_EL2);
	write_sysreg(guest_vmcr(state), ICH_VMCR_EL2);
	for (size_t index = 0U; index < (size_t)state->apr_count; index++) {
		ap0r_write(index, state->ich_ap0r_el2[index]);
		ap1r_write(index, state->ich_ap1r_el2[index]);
	}
	for (size_t index = 0U; index < (size_t)state->lr_count; index++) {
		lr_write(index, state->ich_lr_el2[index]);
	}
	write_sysreg(state->ich_hcr_el2, ICH_HCR_EL2);
	barrier_isync_fence_full();
}

static void read_guest(struct gicv3_cpuif_state *state)
{
	state->ich_misr_el2 = read_sysreg(ICH_MISR_EL2);
	write_sysreg(0ULL, ICH_HCR_EL2);
	barrier_isync_fence_full();
	if ((state->ich_hcr_el2 & ICH_HCR_EL2_TC_BIT) == 0ULL) {
		state->icc_sre_el1 = read_sysreg(ICC_SRE_EL1);
	}
	state->ich_vmcr_el2 = read_sysreg(ICH_VMCR_EL2);
	for (size_t index = 0U; index < (size_t)state->apr_count; index++) {
		state->ich_ap0r_el2[index] = ap0r_read(index);
		state->ich_ap1r_el2[index] = ap1r_read(index);
	}
	for (size_t index = 0U; index < (size_t)state->lr_count; index++) {
		state->ich_lr_el2[index] = lr_read(index);
	}
}

static void restore_host(const struct gicv3_host_state *host)
{
	write_sysreg(host->ich_vmcr_el2, ICH_VMCR_EL2);
	write_sysreg(host->icc_pmr_el1, ICC_PMR_EL1);
	for (size_t index = 0U; index < (size_t)host->apr_count; index++) {
		ap0r_write(index, host->ich_ap0r_el2[index]);
		ap1r_write(index, host->ich_ap1r_el2[index]);
	}
	for (size_t index = 0U; index < (size_t)host->lr_count; index++) {
		lr_write(index, host->ich_lr_el2[index]);
	}
	write_sysreg(host->icc_sre_el1, ICC_SRE_EL1);
	write_sysreg(host->icc_sre_el2, ICC_SRE_EL2);
	write_sysreg(host->icc_ctlr_el1, ICC_CTLR_EL1);
	write_sysreg(host->ich_hcr_el2, ICH_HCR_EL2);
	barrier_isync_fence_full();
}

int gicv3_cpuif_irq_is_active_lr(const struct gicv3_cpuif_state *state,
				 uint32_t intid, bool *active)
{
	if ((state == NULL) || (active == NULL)) {
		return -EINVAL;
	}

	/*
	 * ICH_LRn_EL2 is banked per PE and has no cross-PE read access. A
	 * remote resident vCPU owns the live registers; its saved copy is
	 * only a load-time snapshot, so the caller cannot observe the real
	 * active state.
	 */
	if (state->resident && (state->resident_mpidr != read_mpidr_el1())) {
		return -EBUSY;
	}

	*active = false;
	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t lr = state->resident ? lr_read(slot) : state->ich_lr_el2[slot];

		if (gicv3_lr_matches_irq(lr, intid) &&
		    ((lr & ICH_LR_EL2_STATE_ACTIVE) != 0ULL)) {
			*active = true;
			break;
		}
	}

	return 0;
}

bool gicv3_cpuif_irq_is_pending_lr(const struct gicv3_cpuif_state *state,
				   uint32_t intid)
{
	if (!state->resident) {
		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t lr = state->ich_lr_el2[slot];

			if (gicv3_lr_matches_irq(lr, intid) &&
			    ((lr & ICH_LR_EL2_STATE_PENDING) != 0ULL)) {
				return true;
			}
		}
		return false;
	}

	/*
	 * A remote resident PE owns the live list registers; the shadow is a
	 * load-time snapshot that the Guest may already have acknowledged and
	 * completed.  Report no pending entry so a new edge is not dropped.
	 */
	if (state->resident_mpidr != read_mpidr_el1()) {
		return false;
	}

	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t lr = lr_read(slot);

		if (gicv3_lr_matches_irq(lr, intid) &&
		    ((lr & ICH_LR_EL2_STATE_PENDING) != 0ULL)) {
			return true;
		}
	}
	return false;
}

static bool irq_loaded_any(const struct gicv3_state *gic, uint32_t cpu,
			   uint32_t irq, uint64_t states)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	for (uint32_t index = first; index < end; index++) {
		const struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < state->lr_count; slot++) {
			uint64_t lr = state->ich_lr_el2[slot];

			if (((lr & states) != 0ULL) && (gicv3_lr_vintid(lr) == irq)) {
				return true;
			}
		}
	}
	return false;
}

static bool irq_is_accessible(const struct gicv3_state *gic, uint32_t irq)
{
	if (irq < GICV3_VIRT_PPI_COUNT) {
		return gicv3_irq_is_deliverable(gic, irq);
	}
	return gicv3_spi_accessible(gic, irq);
}

static bool irq_bank_enabled(const struct gicv3_state *gic, uint32_t cpu,
			     uint32_t irq)
{
	if (irq < 32U) {
		return (gicv3_cpu_data(gic, cpu)->private.enable &
			gicv3_bit32(irq)) != 0U;
	}
	return (gic->spi_enable[gicv3_spi_word(irq)] &
		gicv3_spi_mask(irq)) != 0U;
}

static bool irq_is_pending(const struct gicv3_state *gic, uint32_t cpu,
			   uint32_t irq)
{
	if (irq < 32U) {
		return ((gicv3_cpu_data(gic, cpu)->private.pending |
			 gicv3_cpu_data(gic, cpu)->private.level) &
			gicv3_bit32(irq)) != 0U;
	}
	if (gicv3_spi_is_edge(gic, irq)) {
		/*
		 * Edge-triggered SPIs pend only through the latched software
		 * bit (and saved LRs); the held line level must not make them
		 * pending again after completion or an explicit ICPENDR.
		 */
		return (gic->spi_pending[gicv3_spi_word(irq)] &
			gicv3_spi_mask(irq)) != 0U;
	}
	return ((gic->spi_pending[gicv3_spi_word(irq)] |
		 gic->spi_level[gicv3_spi_word(irq)]) &
		gicv3_spi_mask(irq)) != 0U;
}

static bool irq_is_level(const struct gicv3_state *gic, uint32_t cpu,
			 uint32_t irq)
{
	if (irq < 32U) {
		return (gicv3_cpu_data(gic, cpu)->private.level &
			gicv3_bit32(irq)) != 0U;
	}
	return !gicv3_spi_is_edge(gic, irq) &&
	       ((gic->spi_level[gicv3_spi_word(irq)] &
		 gicv3_spi_mask(irq)) != 0U);
}

static bool irq_has_software_pending(const struct gicv3_state *gic,
				     uint32_t cpu, uint32_t irq)
{
	if (irq < 32U) {
		return (gicv3_cpu_data(gic, cpu)->private.pending &
			gicv3_bit32(irq)) != 0U;
	}
	return (gic->spi_pending[gicv3_spi_word(irq)] &
		gicv3_spi_mask(irq)) != 0U;
}

static uint8_t irq_priority(const struct gicv3_state *gic, uint32_t cpu,
			    uint32_t irq)
{
	if (irq < 32U) {
		return gicv3_cpu_data(gic, cpu)->private.priority[irq];
	}
	return gic->spi_priority[irq];
}

static void irq_clear_pending(struct gicv3_state *gic, uint32_t cpu,
			      uint32_t irq)
{
	if (irq < 32U) {
		gicv3_cpu_data(gic, cpu)->private.pending &= ~gicv3_bit32(irq);
	} else {
		gic->spi_pending[gicv3_spi_word(irq)] &= ~gicv3_spi_mask(irq);
	}
}

static void irq_clear_software_active(struct gicv3_state *gic, uint32_t cpu,
				      uint32_t irq)
{
	if (irq < 32U) {
		gicv3_cpu_data(gic, cpu)->private.active &= ~gicv3_bit32(irq);
	} else {
		gic->spi_active[gicv3_spi_word(irq)] &= ~gicv3_spi_mask(irq);
	}
}

static void irq_set_software_active(struct gicv3_state *gic, uint32_t cpu,
				    uint32_t irq)
{
	if (irq < 32U) {
		gicv3_cpu_data(gic, cpu)->private.active |= gicv3_bit32(irq);
	} else if (gicv3_intid_is_spi(irq)) {
		gic->spi_active[gicv3_spi_word(irq)] |= gicv3_spi_mask(irq);
	} else {
		/* Unused INTID range. */
	}
}

static bool irq_routed_here(const struct gicv3_state *gic, uint32_t cpu,
			    uint32_t irq)
{
	if (irq < 32U) {
		return true;
	}
	if (!gicv3_spi_accessible(gic, irq)) {
		return false;
	}
	return gic->spi_route[irq] == gicv3_cpu_data(gic, cpu)->affinity;
}

static bool irq_has_priority_over(const struct gicv3_state *gic, uint32_t cpu,
				  uint32_t irq, uint32_t selected,
				  uint8_t selected_priority)
{
	uint8_t priority = irq_priority(gic, cpu, irq);

	return (priority < selected_priority) ||
	       ((priority == selected_priority) && (irq < selected));
}

static uint64_t make_software_lr(const struct gicv3_state *gic, uint32_t cpu,
				 uint32_t irq, uint64_t state_bits)
{
	return (uint64_t)irq |
	       ((uint64_t)irq_priority(gic, cpu, irq) << ICH_LR_EL2_PRIORITY_SHIFT) |
	       ICH_LR_EL2_EOI | ICH_LR_EL2_GROUP1 | state_bits;
}

static uint64_t make_hardware_lr(const struct gicv3_state *gic, uint32_t cpu,
				 uint32_t irq, uint64_t state_bits)
{
	return (uint64_t)irq |
	       ((uint64_t)irq_priority(gic, cpu, irq) << ICH_LR_EL2_PRIORITY_SHIFT) |
	       (((uint64_t)irq << 32U) & ICH_LR_EL2_PINTID_MASK) |
	       ICH_LR_EL2_GROUP1 | ICH_LR_EL2_HW | state_bits;
}

static bool spi_phys_backed(const struct gicv3_state *gic, uint32_t irq)
{
	return gicv3_intid_is_spi(irq) && gicv3_spi_owned(gic, irq) &&
	       ((gic->spi_phys_active[gicv3_spi_word(irq)] &
		 gicv3_spi_mask(irq)) != 0U);
}

static void irq_set_pending(struct gicv3_state *gic, uint32_t cpu,
			    uint32_t irq);

/*
 * Move every pending list-register entry back to the shadow distributor.
 * Software-pending entries keep a shadow bit so they can be re-injected;
 * level-backed entries stay asserted through their level input.
 */
void gicv3_unqueue_cpu_pending_locked(struct gicv3_state *gic, uint32_t cpu)
{
	struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, cpu)->cpuif;

	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t *lr = &state->ich_lr_el2[slot];
		uint32_t irq = gicv3_lr_vintid(*lr);
		uint32_t slot_bit = gicv3_bit32((uint32_t)slot);

		if ((*lr & ICH_LR_EL2_STATE_PENDING) == 0ULL) {
			continue;
		}
		if ((state->level_lrs & slot_bit) == 0U) {
			irq_set_pending(gic, cpu, irq);
		}
		state->level_lrs &= ~slot_bit;
		*lr &= ~ICH_LR_EL2_STATE_PENDING;
		if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
			*lr = 0ULL;
			state->lr_hw_gen[slot] = 0U;
		}
	}
}

enum gicv3_irq_scan_mode {
	/* Accessible INTIDs with software active state. */
	GICV3_IRQ_SCAN_ACTIVE,
	/* Accessible, enabled pending INTIDs without software active state. */
	GICV3_IRQ_SCAN_INJECTABLE,
};

/*
 * Return the INTIDs of one scan word that can satisfy @p mode.  The pending
 * scans are a superset for edge SPIs, whose held level does not make them
 * pending, so callers confirm each INTID with irq_is_pending().
 */
static uint32_t irq_scan_word(const struct gicv3_state *gic, uint32_t cpu,
			      size_t word, enum gicv3_irq_scan_mode mode)
{
	uint32_t accessible;
	uint32_t enable;
	uint32_t pending;
	uint32_t active;

	if (word == 0U) {
		const struct gicv3_irq_bank *bank = &gicv3_cpu_data(gic, cpu)->private;

		accessible = gicv3_deliverable_bank_mask(gic);
		enable = bank->enable;
		pending = bank->pending | bank->level;
		active = bank->active;
	} else {
		size_t spi = word - 1U;

		accessible = gic->spi_owned[spi] | gic->vspi_mask[spi];
		if (spi == gicv3_spi_word(GICV3_VIRT_MAX_ASSIGNED_INTID)) {
			/* INTIDs from GICV3_VIRT_MAX_ASSIGNED_INTID are reserved. */
			accessible &= gicv3_spi_mask(GICV3_VIRT_MAX_ASSIGNED_INTID) - 1U;
		}
		if (accessible == 0U) {
			return 0U;
		}
		enable = gic->spi_enable[spi];
		pending = gic->spi_pending[spi] | gic->spi_level[spi];
		active = gic->spi_active[spi];
	}

	if (mode == GICV3_IRQ_SCAN_ACTIVE) {
		return accessible & active;
	}
	return pending & accessible & enable & ~active;
}

/* Pop the lowest INTID from a scan word mask. */
static uint32_t irq_scan_next(uint32_t *bits, size_t word)
{
	uint32_t bit = (uint32_t)find_lsb_set(*bits) - 1U;

	*bits &= *bits - 1U;
	return ((uint32_t)word * GICV3_VIRT_PPI_COUNT) + bit;
}

/*
 * Move software active state into free LRs, so the Guest deactivates it
 * through its CPU interface.  A pending instance waits behind the active one
 * in the same LR until the Guest deactivates it.  Injection never sets active
 * for a normally pending interrupt: only the Guest acknowledgment does that.
 */
static void inject_software_active(struct gicv3_state *gic, uint32_t index)
{
	struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, index)->cpuif;

	for (size_t word = 0U; word < GICV3_VIRT_IRQ_WORDS; word++) {
		uint32_t bits = irq_scan_word(gic, index, word, GICV3_IRQ_SCAN_ACTIVE);

		while (bits != 0U) {
			uint32_t irq = irq_scan_next(&bits, word);
			bool phys;
			uint64_t lr;
			size_t slot;
			uint32_t slot_bit;

			if (irq_loaded_any(gic, index, irq, ICH_LR_EL2_STATE_MASK) ||
			    !irq_routed_here(gic, index, irq)) {
				continue;
			}
			for (slot = 0U; slot < (size_t)state->lr_count; slot++) {
				if ((state->ich_lr_el2[slot] & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					break;
				}
			}
			if (slot == (size_t)state->lr_count) {
				return;
			}

			phys = spi_phys_backed(gic, irq);
			slot_bit = gicv3_bit32((uint32_t)slot);
			lr = phys ? make_hardware_lr(gic, index, irq,
						     ICH_LR_EL2_STATE_ACTIVE) :
				    make_software_lr(gic, index, irq,
						     ICH_LR_EL2_STATE_ACTIVE);
			state->level_lrs &= ~slot_bit;
			if (!phys && irq_bank_enabled(gic, index, irq) &&
			    irq_is_pending(gic, index, irq)) {
				lr |= ICH_LR_EL2_STATE_PENDING;
				if (!irq_has_software_pending(gic, index, irq) &&
				    irq_is_level(gic, index, irq)) {
					state->level_lrs |= slot_bit;
				}
				irq_clear_pending(gic, index, irq);
			}
			state->ich_lr_el2[slot] = lr;
			state->restored_lrs |= slot_bit;
			state->lr_hw_gen[slot] = phys ? gic->spi_hw_gen[irq] : 0U;
			irq_clear_software_active(gic, index, irq);
		}
	}
}

/*
 * Select the highest-priority pending INTID routed to the vCPU and not yet
 * loaded in any LR; equal priorities favor the lowest INTID.
 */
static uint32_t select_pending(const struct gicv3_state *gic, uint32_t index)
{
	uint32_t selected = GICV3_VIRT_MAX_INTID;
	uint8_t selected_priority = GICV3_VIRT_IDLE_PRIORITY;

	for (size_t word = 0U; word < GICV3_VIRT_IRQ_WORDS; word++) {
		uint32_t bits = irq_scan_word(gic, index, word,
					      GICV3_IRQ_SCAN_INJECTABLE);

		while (bits != 0U) {
			uint32_t irq = irq_scan_next(&bits, word);

			if (!irq_has_priority_over(gic, index, irq, selected,
						   selected_priority) ||
			    !irq_is_pending(gic, index, irq) ||
			    !irq_routed_here(gic, index, irq) ||
			    irq_loaded_any(gic, index, irq, ICH_LR_EL2_STATE_MASK)) {
				continue;
			}
			selected = irq;
			selected_priority = irq_priority(gic, index, irq);
		}
	}
	return selected;
}

static uint8_t running_priority(const struct gicv3_cpuif_state *state);

static bool irq_has_software_active(const struct gicv3_state *gic, uint32_t index)
{
	for (size_t word = 0U; word < GICV3_VIRT_IRQ_WORDS; word++) {
		uint32_t bits = irq_scan_word(gic, index, word, GICV3_IRQ_SCAN_ACTIVE);

		while (bits != 0U) {
			uint32_t irq = irq_scan_next(&bits, word);

			if (irq_routed_here(gic, index, irq) &&
			    !irq_loaded_any(gic, index, irq, ICH_LR_EL2_STATE_MASK)) {
				return true;
			}
		}
	}
	return false;
}

static size_t spill_software_active_lr(struct gicv3_state *gic, uint32_t index)
{
	struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, index)->cpuif;
	size_t victim = (size_t)state->lr_count;
	uint8_t victim_prio = 0U;

	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t lr = state->ich_lr_el2[slot];
		uint8_t prio;

		/* Guest-acknowledged entries must stay resident for the matching EOI. */
		if (((state->restored_lrs & gicv3_bit32((uint32_t)slot)) == 0U) ||
		    ((lr & ICH_LR_EL2_STATE_MASK) != ICH_LR_EL2_STATE_ACTIVE) ||
		    ((lr & ICH_LR_EL2_HW) != 0ULL)) {
			continue;
		}
		prio = (uint8_t)(lr >> ICH_LR_EL2_PRIORITY_SHIFT);
		if ((victim == (size_t)state->lr_count) || (prio >= victim_prio)) {
			victim = slot;
			victim_prio = prio;
		}
	}

	if (victim < (size_t)state->lr_count) {
		uint32_t evicted_irq = gicv3_lr_vintid(state->ich_lr_el2[victim]);

		irq_set_software_active(gic, index, evicted_irq);
		state->ich_lr_el2[victim] = 0ULL;
		state->level_lrs &= ~gicv3_bit32((uint32_t)victim);
		state->lr_hw_gen[victim] = 0U;
	}
	return victim;
}

static void inject_pending(struct gicv3_state *gic, uint32_t index)
{
	struct gicv3_cpu_state *cpu = gicv3_cpu_data(gic, index);
	struct gicv3_cpuif_state *state = &cpu->cpuif;
	uint8_t run_prio;
	bool deliverable;

	deliverable = gic->lifecycle &&
		      ((gic->gicd_ctlr & GICV3_VIRT_DISTRIBUTOR_ENABLE) != 0U) &&
		      ((cpu->gicr_waker &
			(gicv3_bit32(1U) | gicv3_bit32(2U))) == 0U);

	/*
	 * A disabled distributor group must retract every saved pending
	 * delivery, including the pending half of an ACTIVE|PENDING entry.
	 * Re-injection after the group is enabled restores it from the
	 * shadow state.
	 */
	if (!deliverable) {
		gicv3_unqueue_cpu_pending_locked(gic, index);
		state->ich_hcr_el2 &= ~(ICH_HCR_EL2_UIE_BIT |
					ICH_HCR_EL2_LRENPIE_BIT |
					ICH_HCR_EL2_NPIE_BIT);
		return;
	}

	/*
	 * A pending instance of an INTID the Guest still holds active waits
	 * behind it in the same LR until the Guest deactivates it.
	 */
	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t lr = state->ich_lr_el2[slot];
		uint32_t irq = gicv3_lr_vintid(lr);
		uint32_t slot_bit = gicv3_bit32((uint32_t)slot);

		if (((lr & ICH_LR_EL2_STATE_MASK) != ICH_LR_EL2_STATE_ACTIVE) ||
		    ((lr & ICH_LR_EL2_HW) != 0ULL)) {
			continue;
		}
		if (!spi_phys_backed(gic, irq) && irq_is_accessible(gic, irq) &&
		    irq_bank_enabled(gic, index, irq) &&
		    irq_is_pending(gic, index, irq) &&
		    irq_routed_here(gic, index, irq)) {
			state->ich_lr_el2[slot] |= ICH_LR_EL2_STATE_PENDING;
			if (!irq_has_software_pending(gic, index, irq) &&
			    irq_is_level(gic, index, irq)) {
				state->level_lrs |= slot_bit;
			} else {
				state->level_lrs &= ~slot_bit;
			}
			irq_clear_pending(gic, index, irq);
		}
	}

	/*
	 * Inject deliverable pending interrupts before software-active-only
	 * state, spilling an active-only software LR back to the distributor
	 * shadow when needed so restored active state cannot starve delivery.
	 */
	run_prio = running_priority(state);
	for (size_t injected = 0U; injected < (size_t)state->lr_count; injected++) {
		uint32_t selected = select_pending(gic, index);
		size_t slot;
		bool selected_phys;
		uint32_t slot_bit;

		if (selected == GICV3_VIRT_MAX_INTID) {
			break;
		}
		for (slot = 0U; slot < (size_t)state->lr_count; slot++) {
			if ((state->ich_lr_el2[slot] & ICH_LR_EL2_STATE_MASK) == 0ULL) {
				break;
			}
		}
		if (slot == (size_t)state->lr_count) {
			if (irq_priority(gic, index, selected) >= run_prio) {
				break;
			}
			slot = spill_software_active_lr(gic, index);
			if (slot == (size_t)state->lr_count) {
				break;
			}
		}
		slot_bit = gicv3_bit32((uint32_t)slot);
		state->restored_lrs &= ~slot_bit;
		selected_phys = spi_phys_backed(gic, selected);
		if (selected_phys) {
			state->ich_lr_el2[slot] = make_hardware_lr(
				gic, index, selected, ICH_LR_EL2_STATE_PENDING);
			state->lr_hw_gen[slot] = gic->spi_hw_gen[selected];
		} else {
			state->ich_lr_el2[slot] = make_software_lr(
				gic, index, selected, ICH_LR_EL2_STATE_PENDING);
			state->lr_hw_gen[slot] = 0U;
		}
		if (!irq_has_software_pending(gic, index, selected) &&
		    irq_is_level(gic, index, selected)) {
			state->level_lrs |= slot_bit;
		} else {
			state->level_lrs &= ~slot_bit;
		}
		irq_clear_pending(gic, index, selected);
	}

	inject_software_active(gic, index);

	/*
	 * Request underflow maintenance only when real LR overflow remains and
	 * at least two LRs are valid (GICv3 asserts ICH_MISR_EL2.U immediately
	 * when UIE=1 with 0 or 1 valid LRs, which would livelock). Enable
	 * LRENPIE whenever overflow remains, without asserting NPIE.
	 */
	{
		size_t valid_lrs = 0U;
		bool has_overflow;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			if ((state->ich_lr_el2[slot] & ICH_LR_EL2_STATE_MASK) != 0ULL) {
				valid_lrs++;
			}
		}

		has_overflow = (select_pending(gic, index) != GICV3_VIRT_MAX_INTID) ||
			       irq_has_software_active(gic, index);

		state->ich_hcr_el2 &= ~(ICH_HCR_EL2_UIE_BIT |
					ICH_HCR_EL2_LRENPIE_BIT |
					ICH_HCR_EL2_NPIE_BIT);
		if (has_overflow) {
			state->ich_hcr_el2 |= ICH_HCR_EL2_LRENPIE_BIT;
			if (valid_lrs >= 2U) {
				state->ich_hcr_el2 |= ICH_HCR_EL2_UIE_BIT;
			}
		}
	}
}

static uint8_t running_priority(const struct gicv3_cpuif_state *state)
{
	size_t apr_count = MIN((size_t)state->apr_count,
			       (size_t)GICV3_VIRT_MAX_APRS);
	uint32_t pre_bits = (uint32_t)state->pre_bits;
	uint32_t shift = (pre_bits < 8U) ? (8U - pre_bits) : 0U;

	for (size_t index = 0U; index < apr_count; index++) {
		uint32_t active = (uint32_t)(state->ich_ap0r_el2[index] |
					     state->ich_ap1r_el2[index]);

		if (active != 0U) {
			uint32_t bit = (uint32_t)find_lsb_set(active) - 1U;

			return (uint8_t)((((uint32_t)index * 32U) + bit) << shift);
		}
	}
	return GICV3_VIRT_IDLE_PRIORITY;
}

int gicv3_virt_sysreg_read(struct gicv3_virt_state *gic, uint32_t cpu,
			   enum gicv3_virt_sysreg reg, uint64_t *value)
{
	struct gicv3_state *gic_state;
	struct gicv3_cpuif_state *state;
	k_spinlock_key_t key;
	int ret = 0;

	if ((gic == NULL) || (value == NULL) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	gic_state = gicv3_data(gic);
	state = &gicv3_cpu_data(gic_state, cpu)->cpuif;
	key = k_spin_lock(&gic_state->lock);
	if (state->resident) {
		/*
		 * The live CPU interface may already have changed ICC_PMR,
		 * ICC_RPR and the active priorities.  A shadow read would return
		 * stale values; the caller must save the vCPU first.
		 */
		k_spin_unlock(&gic_state->lock, key);
		return -EBUSY;
	}
	switch (reg) {
	case GICV3_VIRT_SYSREG_ICC_SRE:
		*value = state->icc_sre_el1;
		break;
	case GICV3_VIRT_SYSREG_ICC_CTLR:
		/*
		 * CBPR is the only writable control bit; it aliases
		 * ICH_VMCR_EL2.VCBPR so the Guest observes the grouping mode
		 * actually loaded into the hardware.
		 */
		*value = state->icc_ctlr_el1;
		if ((state->ich_vmcr_el2 & ICH_VMCR_EL2_VCBPR) != 0ULL) {
			*value |= ICC_CTLR_EL1_CBPR;
		}
		break;
	case GICV3_VIRT_SYSREG_ICC_PMR:
		*value = FIELD_GET(ICH_VMCR_EL2_VPMR_MASK,
				   state->ich_vmcr_el2);
		break;
	case GICV3_VIRT_SYSREG_ICC_RPR:
		*value = running_priority(state);
		break;
	case GICV3_VIRT_SYSREG_ICC_BPR0:
		*value = FIELD_GET(ICH_VMCR_EL2_VBPR0_MASK,
				   state->ich_vmcr_el2);
		break;
	case GICV3_VIRT_SYSREG_ICC_BPR1:
		if ((state->ich_vmcr_el2 & ICH_VMCR_EL2_VCBPR) != 0ULL) {
			uint32_t bpr0 = (uint32_t)FIELD_GET(
				ICH_VMCR_EL2_VBPR0_MASK, state->ich_vmcr_el2);

			/* With CBPR set, BPR1 is BPR0 + 1, clamped to 7. */
			*value = MIN(bpr0 + 1U, 7U);
		} else {
			*value = FIELD_GET(ICH_VMCR_EL2_VBPR1_MASK,
					   state->ich_vmcr_el2);
		}
		break;
	case GICV3_VIRT_SYSREG_ICC_IGRPEN0:
		*value = 0ULL;
		break;
	case GICV3_VIRT_SYSREG_ICC_IGRPEN1:
		*value = FIELD_GET(ICH_VMCR_EL2_VENG1,
				   state->ich_vmcr_el2);
		break;
	case GICV3_VIRT_SYSREG_ICC_AP0R0:
		*value = state->ich_ap0r_el2[0];
		break;
	case GICV3_VIRT_SYSREG_ICC_AP0R1:
		*value = state->ich_ap0r_el2[1];
		break;
	case GICV3_VIRT_SYSREG_ICC_AP0R2:
		*value = state->ich_ap0r_el2[2];
		break;
	case GICV3_VIRT_SYSREG_ICC_AP0R3:
		*value = state->ich_ap0r_el2[3];
		break;
	case GICV3_VIRT_SYSREG_ICC_AP1R0:
		*value = state->ich_ap1r_el2[0];
		break;
	case GICV3_VIRT_SYSREG_ICC_AP1R1:
		*value = state->ich_ap1r_el2[1];
		break;
	case GICV3_VIRT_SYSREG_ICC_AP1R2:
		*value = state->ich_ap1r_el2[2];
		break;
	case GICV3_VIRT_SYSREG_ICC_AP1R3:
		*value = state->ich_ap1r_el2[3];
		break;
	case GICV3_VIRT_SYSREG_ICC_DIR:
		*value = 0ULL;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	k_spin_unlock(&gic_state->lock, key);
	return ret;
}

int gicv3_virt_sysreg_write(struct gicv3_virt_state *gic, uint32_t cpu,
			    enum gicv3_virt_sysreg reg, uint64_t value)
{
	struct gicv3_state *gic_state;
	struct gicv3_cpuif_state *state;
	k_spinlock_key_t key;
	int ret = 0;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	gic_state = gicv3_data(gic);
	state = &gicv3_cpu_data(gic_state, cpu)->cpuif;
	key = k_spin_lock(&gic_state->lock);
	if (state->resident) {
		/* A standalone write would only update the shadow copy, which
		 * the next save would overwrite with the live hardware value.
		 */
		k_spin_unlock(&gic_state->lock, key);
		return -EBUSY;
	}
	switch (reg) {
	case GICV3_VIRT_SYSREG_ICC_SRE:
		state->icc_sre_el1 = (value & GICV3_VIRT_ICC_SRE_DEFAULT) |
				     ICC_SRE_ELx_SRE_BIT;
		break;
	case GICV3_VIRT_SYSREG_ICC_CTLR:
		/*
		 * EOImode and the capability fields are read-only.  CBPR is
		 * kept in ICH_VMCR_EL2.VCBPR so write_guest() programs the
		 * grouping mode the Guest selected.
		 */
		state->ich_vmcr_el2 &= ~ICH_VMCR_EL2_VCBPR;
		if ((value & ICC_CTLR_EL1_CBPR) != 0ULL) {
			state->ich_vmcr_el2 |= ICH_VMCR_EL2_VCBPR;
		}
		break;
	case GICV3_VIRT_SYSREG_ICC_PMR:
		state->ich_vmcr_el2 &= ~ICH_VMCR_EL2_VPMR_MASK;
		state->ich_vmcr_el2 |=
			FIELD_PREP(ICH_VMCR_EL2_VPMR_MASK, (uint8_t)value & state->prio_mask);
		break;
	case GICV3_VIRT_SYSREG_ICC_RPR:
	case GICV3_VIRT_SYSREG_ICC_IGRPEN0:
	case GICV3_VIRT_SYSREG_ICC_DIR:
		/* Read-only or part of the fixed Group 0 profile. */
		break;
	case GICV3_VIRT_SYSREG_ICC_BPR0:
		state->ich_vmcr_el2 &= ~ICH_VMCR_EL2_VBPR0_MASK;
		state->ich_vmcr_el2 |=
			FIELD_PREP(ICH_VMCR_EL2_VBPR0_MASK, CLAMP(value, min_bpr0(state), 7U));
		break;
	case GICV3_VIRT_SYSREG_ICC_BPR1:
		/* BPR1 is WI while CBPR makes it alias BPR0 + 1. */
		if ((state->ich_vmcr_el2 & ICH_VMCR_EL2_VCBPR) != 0ULL) {
			break;
		}
		state->ich_vmcr_el2 &= ~ICH_VMCR_EL2_VBPR1_MASK;
		state->ich_vmcr_el2 |=
			FIELD_PREP(ICH_VMCR_EL2_VBPR1_MASK, CLAMP(value, min_bpr1(state), 7U));
		break;
	case GICV3_VIRT_SYSREG_ICC_IGRPEN1:
		state->ich_vmcr_el2 &= ~ICH_VMCR_EL2_VENG1;
		if ((value & 1ULL) != 0ULL) {
			state->ich_vmcr_el2 |= ICH_VMCR_EL2_VENG1;
		}
		break;
	case GICV3_VIRT_SYSREG_ICC_AP0R0:
		state->ich_ap0r_el2[0] = value & 0xffffffffULL;
		break;
	case GICV3_VIRT_SYSREG_ICC_AP0R1:
		state->ich_ap0r_el2[1] = value & 0xffffffffULL;
		break;
	case GICV3_VIRT_SYSREG_ICC_AP0R2:
		state->ich_ap0r_el2[2] = value & 0xffffffffULL;
		break;
	case GICV3_VIRT_SYSREG_ICC_AP0R3:
		state->ich_ap0r_el2[3] = value & 0xffffffffULL;
		break;
	case GICV3_VIRT_SYSREG_ICC_AP1R0:
		state->ich_ap1r_el2[0] = value & 0xffffffffULL;
		break;
	case GICV3_VIRT_SYSREG_ICC_AP1R1:
		state->ich_ap1r_el2[1] = value & 0xffffffffULL;
		break;
	case GICV3_VIRT_SYSREG_ICC_AP1R2:
		state->ich_ap1r_el2[2] = value & 0xffffffffULL;
		break;
	case GICV3_VIRT_SYSREG_ICC_AP1R3:
		state->ich_ap1r_el2[3] = value & 0xffffffffULL;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	k_spin_unlock(&gic_state->lock, key);
	return ret;
}

static uint8_t preemption_limit(const struct gicv3_cpuif_state *state)
{
	uint64_t vmcr = state->ich_vmcr_el2;
	uint8_t pmr = FIELD_GET(ICH_VMCR_EL2_VPMR_MASK, vmcr);
	uint8_t running = running_priority(state);
	uint32_t subbits;

	if (running == GICV3_VIRT_IDLE_PRIORITY) {
		return pmr;
	}
	/* Non-secure BPR1 counts subpriority bits. BPR0 encodes one fewer. */
	subbits = ((vmcr & ICH_VMCR_EL2_VCBPR) != 0ULL) ?
		  FIELD_GET(ICH_VMCR_EL2_VBPR0_MASK, vmcr) + 1U :
		  FIELD_GET(ICH_VMCR_EL2_VBPR1_MASK, vmcr);
	return MIN(pmr, running & ~(BIT(subbits) - 1U));
}

bool gicv3_virt_cpu_has_pending(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_cpu_state *cpu_state;
	struct gicv3_cpuif_state *state;
	struct gicv3_state *gic_state;
	k_spinlock_key_t key;
	uint8_t limit;
	uint32_t selected;
	bool pending = false;

	/*
	 * This looks at the saved shadow list registers and the virtual
	 * distributor state. A resident vCPU must be saved first for the
	 * shadow to match the hardware list registers.
	 */
	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return false;
	}

	gic_state = gicv3_data(gic);
	key = k_spin_lock(&gic_state->lock);
	if (!gic_state->lifecycle ||
	    ((gic_state->gicd_ctlr & GICV3_VIRT_DISTRIBUTOR_ENABLE) == 0U)) {
		goto out;
	}
	cpu_state = gicv3_cpu_data(gic_state, cpu);
	if ((cpu_state->gicr_waker & (gicv3_bit32(1U) | gicv3_bit32(2U))) != 0U) {
		goto out;
	}

	state = &cpu_state->cpuif;
	if ((state->ich_vmcr_el2 & ICH_VMCR_EL2_VENG1) == 0ULL) {
		goto out;
	}
	/*
	 * An interrupt the virtual priority mask blocks cannot wake the vCPU:
	 * counting it would make WFI and PSCI CPU_SUSPEND return at once and
	 * spin until the Guest raises VPMR.
	 */
	limit = preemption_limit(state);
	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t lr = state->ich_lr_el2[slot];
		uint8_t priority = (uint8_t)(lr >> ICH_LR_EL2_PRIORITY_SHIFT);
		uint32_t irq = gicv3_lr_vintid(lr);

		if (((lr & ICH_LR_EL2_STATE_MASK) != ICH_LR_EL2_STATE_PENDING) ||
		    (priority >= limit) || !irq_is_accessible(gic_state, irq) ||
		    !irq_bank_enabled(gic_state, cpu, irq) ||
		    !irq_routed_here(gic_state, cpu, irq)) {
			continue;
		}
		if (((irq_scan_word(gic_state, cpu, irq / 32U, GICV3_IRQ_SCAN_ACTIVE) &
		      gicv3_bit32(irq % 32U)) == 0U) &&
		    !irq_loaded_any(gic_state, cpu, irq, ICH_LR_EL2_STATE_ACTIVE)) {
			pending = true;
			goto out;
		}
	}
	selected = select_pending(gic_state, cpu);
	pending = (selected != GICV3_VIRT_MAX_INTID) &&
		  (irq_priority(gic_state, cpu, selected) < limit);
out:
	k_spin_unlock(&gic_state->lock, key);
	return pending;
}

int gicv3_virt_cpuif_load(
	struct gicv3_virt_state *gic, uint32_t cpu,
	struct gicv3_virt_cpuif_host_state *host)
{
	struct gicv3_host_state *host_state;
	struct gicv3_state *gic_state;
	struct gicv3_cpuif_state *state;
	struct gicv3_pe_state *pe;
	k_spinlock_key_t key;
	uint64_t mpidr;
	uint32_t phys_cpu;
	int ret;

	if ((gic == NULL) || (host == NULL) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}

	gic_state = gicv3_data(gic);
	state = &gicv3_cpu_data(gic_state, cpu)->cpuif;
	host_state = gicv3_cpuif_host_data(host);
	key = k_spin_lock(&gic_state->lock);

	if (gic_state->sync_owner >= 0) {
		ret = -EAGAIN;
		goto out;
	}
	phys_cpu = (uint32_t)arch_curr_cpu()->id;
	if ((size_t)phys_cpu >= ARRAY_SIZE(gicv3_pe_states)) {
		ret = -ENODEV;
		goto out;
	}
	pe = &gicv3_pe_states[phys_cpu];
	ret = pe_caps_sample(&pe->caps);
	if (ret != 0) {
		goto out;
	}
	if ((state->lr_count != pe->caps.lr_count) ||
	    (state->apr_count != pe->caps.apr_count) ||
	    (pe->caps.ctlr_caps != state->icc_ctlr_el1) ||
	    (pe->caps.pre_bits != state->pre_bits)) {
		ret = -EXDEV;
		goto out;
	}
	if (state->resident) {
		ret = -EBUSY;
		goto out;
	}
	/*
	 * The ICH/ICC register set belongs to the physical PE, not to a
	 * virtual CPU interface.  Claim the PE globally so two independent
	 * vGIC instances cannot overwrite each other's Guest context.
	 */
	if (!atomic_ptr_cas(&pe->resident, NULL, state)) {
		ret = -EBUSY;
		goto out;
	}
	state->resident_cpu = phys_cpu;

	/*
	 * Another vCPU of this instance already driving the PE is rejected
	 * above by the global claim; keep the MPIDR check as a safeguard for
	 * the state after a failed earlier load.
	 */
	mpidr = read_mpidr_el1();
	for (uint32_t index = 0U; (size_t)index < gic_state->cpu_count; index++) {
		const struct gicv3_cpuif_state *other =
			&gicv3_cpu_data(gic_state, index)->cpuif;

		if ((index != cpu) && other->resident &&
		    (other->resident_mpidr == mpidr)) {
			cpuif_release_resident(state);
			ret = -EBUSY;
			goto out;
		}
	}

	state->cancelled_ppis = 0U;
	inject_pending(gic_state, cpu);
	memset(host, 0, sizeof(*host));
	host_state->lr_count = pe->caps.lr_count;
	host_state->apr_count = pe->caps.apr_count;
	read_host(host_state);
	memcpy(state->loaded_lr_el2, state->ich_lr_el2,
	       sizeof(state->loaded_lr_el2));
	pe_maintenance_enable(state->maintenance_irq);
	write_guest(state, host_state->icc_sre_el2);
	state->resident_mpidr = mpidr;
	state->host_cookie = host_cookie_encode(host);
	state->resident = true;
	ret = 0;

out:
	k_spin_unlock(&gic_state->lock, key);
	return ret;
}

static void irq_set_pending(struct gicv3_state *gic, uint32_t cpu,
			    uint32_t irq)
{
	if (irq < 32U) {
		gicv3_cpu_data(gic, cpu)->private.pending |= gicv3_bit32(irq);
	} else if (gicv3_intid_is_spi(irq)) {
		gic->spi_pending[gicv3_spi_word(irq)] |= gicv3_spi_mask(irq);
	} else {
		/* Unused INTID range. */
	}
}

int gicv3_virt_cpuif_save_released(
	struct gicv3_virt_state *gic, uint32_t cpu,
	const struct gicv3_virt_cpuif_host_state *host,
	uint32_t *cleared_ppis, uint64_t *released_spis)
{
	const struct gicv3_host_state *host_state;
	struct gicv3_state *gic_state;
	struct gicv3_cpuif_state *state;
	k_spinlock_key_t key;
	uint32_t cleared = 0U;
	uint64_t released = 0ULL;

	if (released_spis != NULL) {
		*released_spis = 0ULL;
	}

	if ((gic == NULL) || (host == NULL) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}

	gic_state = gicv3_data(gic);
	state = &gicv3_cpu_data(gic_state, cpu)->cpuif;
	host_state = gicv3_cpuif_host_data_const(host);
	key = k_spin_lock(&gic_state->lock);
	if ((state->lr_count != host_state->lr_count) ||
	    (state->apr_count != host_state->apr_count) || !state->resident ||
	    (state->resident_cpu != (uint32_t)arch_curr_cpu()->id) ||
	    (state->resident_mpidr != read_mpidr_el1()) ||
	    !host_cookie_matches(state, host)) {
		k_spin_unlock(&gic_state->lock, key);
		return -EINVAL;
	}

	read_guest(state);
	/*
	 * The live list registers now belong to the Host again.  Retire the
	 * residency before restore_host() overwrites them so the completion
	 * handling below inspects the Guest snapshot captured by read_guest()
	 * instead of a Host list register that may carry the same INTID.
	 */
	state->resident = false;
	state->resident_mpidr = 0ULL;
	cpuif_release_resident(state);
	restore_host(host_state);
	for (size_t index = 0U; index < (size_t)state->lr_count; index++) {
		uint64_t loaded = state->loaded_lr_el2[index];
		uint64_t current = state->ich_lr_el2[index];
		uint32_t irq = gicv3_lr_vintid((current != 0ULL) ? current : loaded);
		uint32_t index_bit = gicv3_bit32((uint32_t)index);
		bool hw = (loaded & ICH_LR_EL2_HW) != 0ULL;
		bool hw_current = (irq < GICV3_VIRT_MAX_INTID) &&
				  (state->lr_hw_gen[index] == gic_state->spi_hw_gen[irq]);
		bool loaded_pending = (loaded & ICH_LR_EL2_STATE_PENDING) != 0ULL;
		bool loaded_active = (loaded & ICH_LR_EL2_STATE_ACTIVE) != 0ULL;
		bool current_pending = (current & ICH_LR_EL2_STATE_PENDING) != 0ULL;
		bool current_active = (current & ICH_LR_EL2_STATE_ACTIVE) != 0ULL;

		/* A pending LR may have been acknowledged and reactivated in hardware. */
		if (loaded_pending || !current_active) {
			state->restored_lrs &= ~index_bit;
		}

		/*
		 * A remote setter cannot see the live LR. Keep one software latch,
		 * even when the line backing the original delivery has gone low.
		 */
		if (current_pending && !hw && irq_has_software_pending(gic_state, cpu, irq)) {
			irq_clear_pending(gic_state, cpu, irq);
			state->level_lrs &= ~index_bit;
			if (irq < GICV3_VIRT_PPI_COUNT) {
				state->cancelled_ppis &= ~gicv3_bit32(irq);
			}
		}

		/*
		 * The Guest did not acknowledge a pending LR.  Put the pending
		 * state back into the shadow bank and remove it from the saved
		 * LR, so the next refill can choose a different LR or target.
		 * Level-backed pending stays asserted through its level bit.
		 */
		if (current_pending) {
			bool level_backed = (state->level_lrs & index_bit) != 0U;
			bool drop_pending = false;

			/*
			 * A level line deasserted while the vCPU was resident must
			 * not leave a phantom pending instance behind, including
			 * when the Guest had already acknowledged the delivery.
			 */
			if (level_backed && !irq_is_level(gic_state, cpu, irq)) {
				state->level_lrs &= ~index_bit;
				drop_pending = true;
			} else if (!level_backed && (irq < GICV3_VIRT_PPI_COUNT) &&
				   ((state->cancelled_ppis & gicv3_bit32(irq)) != 0U)) {
				/* A re-arm would have cleared the cancellation above. */
				drop_pending = true;
			} else {
				/* Keep software-pending LR state as-is. */
			}

			/*
			 * Pending behind active stays in the same LR so EOI can fall
			 * back to it.  A lone pending LR is saved into the shadow bank
			 * and re-injected by the next refill.
			 */
			if (!current_active && !level_backed && !drop_pending) {
				irq_set_pending(gic_state, cpu, irq);
			}
			if (!current_active || drop_pending) {
				state->ich_lr_el2[index] &=
					~ICH_LR_EL2_STATE_PENDING;
			}
		}

		if (loaded_active && !current_active) {
			irq_clear_software_active(gic_state, cpu, irq);
		}

		/* The Guest can acknowledge and EOI a pending LR in one residency. */
		if ((loaded_active || loaded_pending) && !current_active && !current_pending &&
		    gicv3_intid_is_spi(irq)) {
			/*
			 * Only the completed hardware ACK generation owns the physical
			 * active bit. An unrelated resident PE may have unreadable LRs.
			 */
			if (hw && hw_current && !irq_has_software_pending(gic_state, cpu, irq) &&
			    !irq_loaded_any(gic_state, cpu, irq, ICH_LR_EL2_STATE_PENDING)) {
				gic_state->spi_phys_active[gicv3_spi_word(irq)] &=
					~gicv3_spi_mask(irq);
			}
		}
		if (gicv3_intid_is_spi(irq) && !current_active &&
		    (loaded_active || (loaded_pending && !current_pending))) {
			released |= BIT64((irq < 64U) ? irq : (irq % 32U));
		}
		/*
		 * A level-backed PPI remains asserted in the shadow bank until
		 * its line is deasserted.  Reporting it as cleared would reset
		 * the line source and retrigger injection while the Guest is
		 * still servicing the active interrupt.
		 */
		if ((irq < GICV3_VIRT_PPI_COUNT) && loaded_pending &&
		    !current_pending && !irq_is_level(gic_state, cpu, irq) &&
		    ((gicv3_cpu_data(gic_state, cpu)->private.pending &
		      gicv3_bit32(irq)) == 0U)) {
			cleared |= gicv3_bit32(irq);
		}

		if ((state->ich_lr_el2[index] & ICH_LR_EL2_STATE_MASK) == 0ULL) {
			state->level_lrs &= ~index_bit;
			state->ich_lr_el2[index] = 0ULL;
			state->lr_hw_gen[index] = 0U;
		}
	}

	state->host_cookie = 0U;
	state->cancelled_ppis = 0U;
	if (released_spis != NULL) {
		*released_spis = released;
	}
	k_spin_unlock(&gic_state->lock, key);

	if (cleared_ppis != NULL) {
		*cleared_ppis = cleared;
	}
	return 0;
}

int gicv3_virt_cpuif_save(
	struct gicv3_virt_state *gic, uint32_t cpu,
	const struct gicv3_virt_cpuif_host_state *host,
	uint32_t *cleared_ppis)
{
	return gicv3_virt_cpuif_save_released(gic, cpu, host,
					      cleared_ppis, NULL);
}
