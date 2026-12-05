/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/toolchain.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>

#include "switch.h"

#define SPSR_M_AARCH32_BIT	BIT64(4)

struct el2_host_state {
	uint64_t hcr;
	uint64_t vtcr;
	uint64_t vttbr;
	uint64_t cptr;
	uint64_t mdcr;
	uint64_t cntvoff;
	uint64_t cnthctl;
	uint64_t cnthp_ctl;
	uint64_t vmpidr;
	uint64_t vpidr;
	uint64_t icc_sre;
	uint64_t ich_hcr;
};

struct timer_state {
	uint64_t cntv_ctl;
	uint64_t cntv_cval;
};

/*
 * Static capabilities sampled once per logical CPU. Indexed by ctx->lcpu only
 * after the caller is confirmed to run on that CPU with IRQs masked, so the
 * Guest hot path never re-reads ID_AA64PFR0_EL1 or ICC_SRE_EL2.
 */
struct arm64_vcpu_cpu_caps {
	bool initialized;
	bool gic_traps_supported;
	bool sve_implemented;
};

static struct arm64_vcpu_cpu_caps arm64_vcpu_cpu_caps[CONFIG_MP_MAX_NUM_CPUS];

extern int arm64_vcpu_run(struct arm64_vcpu_context *ctx,
			  struct z_arm64_fp_context *host_fp_context);

static bool guest_pstate_valid(uint64_t pstate)
{
	uint64_t mode;

	if ((pstate & SPSR_M_AARCH32_BIT) != 0U) {
		return false;
	}

	mode = pstate & SPSR_MODE_MASK;
	return mode == SPSR_MODE_EL0T ||
	       mode == SPSR_MODE_EL1T ||
	       mode == SPSR_MODE_EL1H;
}

static uint64_t guest_hcr(bool native_wfi)
{
	/*
	 * Construct the Guest HCR_EL2 explicitly so unknown firmware or
	 * extension bits (such as NV/NV1/NV2 or EnSCXT) are never inherited.
	 * HCD stays clear for HVC; API/APK stay clear so PAC traps without
	 * Guest key state.
	 */
	uint64_t hcr = HCR_VM_BIT | HCR_SWIO_BIT | HCR_PTW_BIT |
		       HCR_FMO_BIT | HCR_IMO_BIT | HCR_AMO_BIT |
		       HCR_TWE_BIT | HCR_TID3_BIT | HCR_TSC_BIT |
		       HCR_TIDCP_BIT | HCR_TACR_BIT | HCR_TSW_BIT |
		       HCR_RW_BIT;

	if (!native_wfi) {
		hcr |= HCR_TWI_BIT;
	}

	return hcr;
}

static uint64_t guest_mdcr(uint64_t host_mdcr)
{
	/*
	 * Preserve the Host's legal HPMN value rather than writing 0, which is
	 * CONSTRAINED UNPREDICTABLE on PMUv3 CPUs without FEAT_HPMN0.
	 */
	host_mdcr &= ~(MDCR_EL2_HPME_BIT |
		       MDCR_EL2_E2PB_MASK | MDCR_EL2_E2TB_MASK |
		       MDCR_EL2_MTPME_BIT | MDCR_EL2_TDE_BIT);

	return host_mdcr | MDCR_EL2_TPMCR_BIT | MDCR_EL2_TPM_BIT |
	       MDCR_EL2_TDA_BIT | MDCR_EL2_TDOSA_BIT | MDCR_EL2_TDRA_BIT |
	       MDCR_EL2_TPMS_BIT | MDCR_EL2_TTRF_BIT | MDCR_EL2_TDCC_BIT;
}

static bool gicv3_cpuif_traps_supported(void)
{
	uint64_t features = read_id_aa64pfr0_el1();

	return ((features >> ID_AA64PFR0_GIC_SHIFT) &
		ID_AA64PFR0_GIC_MASK) != 0U;
}

static void el2_state_save(struct el2_host_state *state)
{
	state->hcr = read_hcr_el2();
	state->vtcr = read_vtcr_el2();
	state->vttbr = read_vttbr_el2();
	state->cptr = read_cptr_el2();
	state->mdcr = read_sysreg(mdcr_el2);
	state->cntvoff = read_cntvoff_el2();
	state->cnthctl = read_cnthctl_el2();
	state->cnthp_ctl = read_cnthp_ctl_el2();
	state->vmpidr = read_vmpidr_el2();
	state->vpidr = read_sysreg(vpidr_el2);
	state->icc_sre = read_sysreg(ICC_SRE_EL2);
	state->ich_hcr = read_sysreg(ICH_HCR_EL2);
}

static void el2_state_restore(const struct el2_host_state *state)
{
	/* Disable Stage-2 before returning the Host translation controls. */
	write_hcr_el2(state->hcr);
	barrier_isync_fence_full();
	write_vtcr_el2(state->vtcr);
	write_vttbr_el2(state->vttbr);
	write_cptr_el2(state->cptr);
	write_sysreg(state->mdcr, mdcr_el2);
	write_cntvoff_el2(state->cntvoff);
	write_cnthctl_el2(state->cnthctl);
	write_cnthp_ctl_el2(state->cnthp_ctl);
	write_vmpidr_el2(state->vmpidr);
	write_sysreg(state->vpidr, vpidr_el2);
	write_sysreg(state->icc_sre, ICC_SRE_EL2);
	write_sysreg(state->ich_hcr, ICH_HCR_EL2);
	barrier_dsync_fence_full();
	barrier_isync_fence_full();
}

static void timer_state_save(struct timer_state *state)
{
	state->cntv_ctl = read_cntv_ctl_el0();
	state->cntv_cval = read_cntv_cval_el0();
}

static void timer_state_restore(const struct timer_state *state)
{
	write_cntv_ctl_el0(0U);
	write_cntv_cval_el0(state->cntv_cval);
	write_cntv_ctl_el0(state->cntv_ctl);
	barrier_isync_fence_full();
}

static void guest_timer_save(struct arm64_vcpu_context *ctx)
{
	ctx->vtimer.cntv_ctl = read_cntv_ctl_el0();
	ctx->vtimer.cntv_cval = read_cntv_cval_el0();
	ctx->vtimer.cntvoff = read_cntvoff_el2();
}

static void guest_timer_restore(const struct arm64_vcpu_context *ctx)
{
	const struct timer_state state = {
		.cntv_ctl = ctx->vtimer.cntv_ctl,
		.cntv_cval = ctx->vtimer.cntv_cval,
	};

	write_cntvoff_el2(ctx->vtimer.cntvoff);
	timer_state_restore(&state);
}

static void el1_state_save(struct arm64_el1_sysregs *state)
{
	state->sctlr_el1 = read_sctlr_el1();
	state->tcr_el1 = read_tcr_el1();
	state->ttbr0_el1 = read_ttbr0_el1();
	state->ttbr1_el1 = read_sysreg(ttbr1_el1);
	state->mair_el1 = read_mair_el1();
	state->amair_el1 = read_sysreg(amair_el1);
	state->vbar_el1 = read_vbar_el1();
	state->cpacr_el1 = read_cpacr_el1();
	state->contextidr_el1 = read_sysreg(contextidr_el1);
	state->csselr_el1 = read_csselr_el1();
	state->sp_el0 = read_sp_el0();
	state->sp_el1 = read_sysreg(sp_el1);
	state->elr_el1 = read_elr_el1();
	state->spsr_el1 = read_spsr_el1();
	state->esr_el1 = read_esr_el1();
	state->far_el1 = read_far_el1();
	state->afsr0_el1 = read_sysreg(afsr0_el1);
	state->afsr1_el1 = read_sysreg(afsr1_el1);
	state->par_el1 = read_par_el1();
	state->cntkctl_el1 = read_sysreg(cntkctl_el1);
}

static void el1_state_restore(const struct arm64_el1_sysregs *state)
{
	uint64_t sctlr_disabled = state->sctlr_el1 &
				  ~(SCTLR_M_BIT | SCTLR_C_BIT | SCTLR_I_BIT);

	write_sctlr_el1(sctlr_disabled);
	barrier_isync_fence_full();
	write_tcr_el1(state->tcr_el1);
	write_ttbr0_el1(state->ttbr0_el1);
	write_sysreg(state->ttbr1_el1, ttbr1_el1);
	write_mair_el1(state->mair_el1);
	write_sysreg(state->amair_el1, amair_el1);
	write_vbar_el1(state->vbar_el1);
	write_cpacr_el1(state->cpacr_el1);
	write_sysreg(state->contextidr_el1, contextidr_el1);
	write_csselr_el1(state->csselr_el1);
	write_sp_el0(state->sp_el0);
	write_sysreg(state->sp_el1, sp_el1);
	write_elr_el1(state->elr_el1);
	write_spsr_el1(state->spsr_el1);
	write_esr_el1(state->esr_el1);
	write_far_el1(state->far_el1);
	write_sysreg(state->afsr0_el1, afsr0_el1);
	write_sysreg(state->afsr1_el1, afsr1_el1);
	write_par_el1(state->par_el1);
	write_sysreg(state->cntkctl_el1, cntkctl_el1);
	barrier_dsync_fence_full();
	write_sctlr_el1(state->sctlr_el1);
	barrier_isync_fence_full();
}

static void guest_el2_activate(const struct arm64_vcpu_context *ctx,
			       const struct arm64_vcpu_gic *gic,
			       struct el2_host_state *host,
			       uint64_t vtcr, uint64_t vttbr,
			       bool sve_implemented)
{
	uint64_t guest_cptr = host->cptr;
	uint64_t midr = read_sysreg(midr_el1);

	/*
	 * The foundation vCPU context does not include trace unit state, so
	 * trap its system registers instead of letting the Guest reconfigure
	 * physical tracing for the Host.
	 */
	guest_cptr |= CPTR_TTA_BIT;

	/* Translation registers must be complete before HCR_EL2.VM is set. */
	write_vtcr_el2(vtcr);
	write_vttbr_el2(vttbr);
	/*
	 * CPTR_EL2.TFP traps FP/SIMD accesses at EL2 as well as lower ELs when
	 * HCR_EL2.E2H is clear, so leave the Host setting active while EL2 C
	 * code runs. The assembly entry trampoline enables CPTR_EL2.TFP right
	 * before ERET and switches FP/SIMD state lazily on the first trap.
	 */
	if (sve_implemented) {
		/* Guest SVE state is not part of the foundation vCPU context. */
		guest_cptr |= CPTR_EL2_TZ_BIT;
	}
	write_cptr_el2(guest_cptr);
	write_sysreg(guest_mdcr(host->mdcr), mdcr_el2);
	/* EL1 boot protocols permit reading the physical counter, not its timer. */
	write_cnthctl_el2(CNTHCTL_EL2_EL1PCTEN);
	if (ctx->native_wfi && IS_ENABLED(CONFIG_SMP) &&
	    ctx->lcpu != z_arm64_el2_timer_cpu_get()) {
		/*
		 * Mask the Host EL2 physical timer on dedicated vCPU cores so
		 * Host ticks cannot spuriously wake a Guest executing native
		 * WFI. If this core currently holds an unmasked Host compare
		 * deadline, keep it masked on exit and hand sys_clock rearming
		 * to the timer CPU via SGI. The timer CPU never masks its own
		 * compare interrupt here.
		 */
		if ((host->cnthp_ctl &
		     (CNTV_CTL_ENABLE_BIT | CNTV_CTL_IMASK_BIT)) ==
		    CNTV_CTL_ENABLE_BIT) {
			host->cnthp_ctl |= CNTV_CTL_IMASK_BIT;
			write_cnthp_ctl_el2(host->cnthp_ctl);
			z_arm64_el2_timer_handoff();
		} else {
			write_cnthp_ctl_el2(host->cnthp_ctl |
					    CNTV_CTL_IMASK_BIT);
		}
	}
	write_vmpidr_el2(ctx->vmpidr);
	write_sysreg(midr, vpidr_el2);
	if (gic == NULL || gic->state == NULL) {
		/* Trap every EL1 ICC system register without a virtual GIC. */
		write_sysreg(host->icc_sre & ~ICC_SRE_ELx_EN_BIT,
			     ICC_SRE_EL2);
		write_sysreg(ICH_HCR_EL2_TC_BIT | ICH_HCR_EL2_TALL0_BIT |
			     ICH_HCR_EL2_TALL1_BIT, ICH_HCR_EL2);
	}
	barrier_dsync_fence_full();
	write_hcr_el2(guest_hcr(ctx->native_wfi));
	barrier_isync_fence_full();
}

int arm64_vcpu_init(struct arm64_vcpu_context *ctx,
		    const struct arm64_stage2 *stage2,
		    unsigned int lcpu, uint64_t vmpidr,
		    uint64_t entry_gpa)
{
	if (ctx == NULL || stage2 == NULL || !stage2->finished) {
		return -EINVAL;
	}

	if (lcpu >= CONFIG_MP_MAX_NUM_CPUS) {
		return -ERANGE;
	}

	(void)memset(ctx, 0, sizeof(*ctx));
	ctx->stage2 = stage2;
	ctx->vmpidr = vmpidr;
	ctx->lcpu = lcpu;
	ctx->pc = entry_gpa;
	ctx->pstate = SPSR_DAIF_MASK | SPSR_MODE_EL1H;
	ctx->vtimer.cntv_cval = UINT64_MAX;
	ctx->el1.sctlr_el1 = SCTLR_EL1_RES1;

	return 0;
}

int arm64_vcpu_enter(struct arm64_vcpu_context *ctx,
		     const struct arm64_vcpu_gic *gic,
		     struct arm64_vcpu_gic_exit *gic_exit)
{
	/*
	 * Saved Host GICv3 CPU-interface state per logical CPU while that CPU
	 * runs a vCPU. Indexed by ctx->lcpu only after confirming
	 * non-ISR execution on that CPU with IRQs masked, keeping the 256-byte
	 * state off the thread stack.
	 */
	static struct gicv3_virt_cpuif_host_state arm64_host_gic[CONFIG_MP_MAX_NUM_CPUS];
	struct arm64_vcpu_cpu_caps *caps;
	struct el2_host_state host_el2;
	struct arm64_el1_sysregs host_el1;
	struct timer_state host_timer;
	struct z_arm64_fp_context host_fp;
	struct gicv3_virt_cpuif_host_state *host_gic;
	unsigned int lock_key;
	bool has_gic = (gic != NULL && gic->state != NULL);
	bool gic_loaded = false;
	bool host_el1_restored = false;
	uint32_t cleared_ppis = 0U;
	uint64_t released_spis = 0U;
	uint64_t guest_tpidr_el0;
	uint64_t guest_tpidr_el1;
	uint64_t guest_tpidrro;
	uint64_t vtcr;
	uint64_t vttbr;
	int ret;

	if (gic_exit != NULL) {
		*gic_exit = (struct arm64_vcpu_gic_exit){0};
	}

	if (ctx == NULL || ctx->stage2 == NULL || !ctx->stage2->finished ||
	    !guest_pstate_valid(ctx->pstate)) {
		return -EINVAL;
	}

	if (ctx->lcpu >= CONFIG_MP_MAX_NUM_CPUS) {
		return -ERANGE;
	}

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	ret = arm64_stage2_context_get(ctx->stage2, &vtcr, &vttbr);
	if (ret != 0) {
		return ret;
	}

	lock_key = arch_irq_lock();
	/* IRQs are disabled: the thread can no longer migrate to another CPU. */
	if (arch_curr_cpu()->id != ctx->lcpu) {
		arch_irq_unlock(lock_key);
		return -EXDEV;
	}
	caps = &arm64_vcpu_cpu_caps[ctx->lcpu];
	/*
	 * Sample static capabilities once on the assigned CPU. The EL2 check
	 * leaves initialized clear on failure so a later entry re-verifies it.
	 */
	if (!caps->initialized) {
		if (GET_EL(read_currentel()) != MODE_EL2) {
			arch_irq_unlock(lock_key);
			return -ENOTSUP;
		}
		caps->gic_traps_supported = gicv3_cpuif_traps_supported();
		caps->sve_implemented = is_sve_implemented();
		caps->initialized = true;
	}
	if (!caps->gic_traps_supported) {
		arch_irq_unlock(lock_key);
		return -ENOTSUP;
	}
	host_gic = &arm64_host_gic[ctx->lcpu];
	gic_loaded = false;
	host_el1_restored = false;
	/*
	 * arch_irq_lock() masked IRQs and arch_irq_unlock() restores the full
	 * DAIF value it captured, so one DAIFSet masks all four exception
	 * classes.
	 */
	__asm__ volatile("msr DAIFSet, %0"
			 :: "i" (DAIFSET_DBG_BIT | DAIFSET_ABT_BIT |
				  DAIFSET_IRQ_BIT | DAIFSET_FIQ_BIT) : "memory");

	el2_state_save(&host_el2);
	el1_state_save(&host_el1);
	host_el1.tpidr_el0 = read_sysreg(tpidr_el0);
	host_el1.tpidr_el1 = read_sysreg(tpidr_el1);
	host_el1.tpidrro_el0 = read_tpidrro_el0();
	timer_state_save(&host_timer);

	if (has_gic) {
		ret = gicv3_virt_cpuif_load(gic->state, gic->cpu, host_gic);
		if (ret != 0) {
			goto restore_host;
		}
		gic_loaded = true;
	}

	guest_el2_activate(ctx, gic, &host_el2, vtcr, vttbr,
			   caps->sve_implemented);
	el1_state_restore(&ctx->el1);
	guest_timer_restore(ctx);
	/*
	 * The Guest thread pointer registers are live only across the assembly
	 * trampoline: instrumentation hooks in C resolve the current CPU and
	 * thread through them.
	 */
	__asm__ volatile("msr tpidr_el0, %0\n\t"
			 "msr tpidr_el1, %1\n\t"
			 "msr tpidrro_el0, %2\n\t"
			 "isb"
			 : : "r"(ctx->el1.tpidr_el0),
			     "r"(ctx->el1.tpidr_el1),
			     "r"(ctx->el1.tpidrro_el0) : "memory");
	ret = arm64_vcpu_run(ctx, &host_fp);
	__asm__ volatile("mrs %0, tpidr_el0\n\t"
			 "mrs %1, tpidr_el1\n\t"
			 "mrs %2, tpidrro_el0"
			 : "=r"(guest_tpidr_el0), "=r"(guest_tpidr_el1),
			   "=r"(guest_tpidrro) : : "memory");
	ctx->el1.tpidr_el0 = guest_tpidr_el0;
	ctx->el1.tpidr_el1 = guest_tpidr_el1;
	ctx->el1.tpidrro_el0 = guest_tpidrro;
	__asm__ volatile("msr tpidr_el0, %0\n\t"
			 "msr tpidr_el1, %1\n\t"
			 "msr tpidrro_el0, %2\n\t"
			 "isb"
			 : : "r"(host_el1.tpidr_el0),
			     "r"(host_el1.tpidr_el1),
			     "r"(host_el1.tpidrro_el0) : "memory");
	guest_timer_save(ctx);
	el1_state_save(&ctx->el1);
	/* Restore Host EL1 before callbacks use the current CPU. */
	el1_state_restore(&host_el1);
	host_el1_restored = true;
	if (gic_loaded) {
		int gic_ret = gicv3_virt_cpuif_save_released(
			gic->state, gic->cpu, host_gic,
			&cleared_ppis, &released_spis);

		__ASSERT(gic_ret == 0, "failed to save vGIC CPU interface");
		if (ret == 0) {
			ret = gic_ret;
		}
		if (gic_exit != NULL) {
			gic_exit->cleared_ppis = cleared_ppis;
			gic_exit->released_spis = released_spis;
		}
	}

restore_host:
	el2_state_restore(&host_el2);
	timer_state_restore(&host_timer);
	if (!host_el1_restored) {
		el1_state_restore(&host_el1);
	}
	if (ret == 0) {
		int gic_sysreg = arm64_gic_sysreg_handle(ctx, gic);

		if (gic_sysreg > 0) {
			/*
			 * The trapped instruction was emulated. Return to the
			 * caller so it can publish the released CPU interface
			 * before re-entering the vCPU.
			 */
			ret = 1;
		} else if (gic_sysreg < 0) {
			ret = gic_sysreg;
		} else {
			/* Not a GIC CPU interface system register trap. */
		}
	}
	arch_irq_unlock(lock_key);

	return ret;
}
