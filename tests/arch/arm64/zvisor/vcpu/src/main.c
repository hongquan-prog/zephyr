/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/toolchain.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/esr.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>
#include "zvisor/switch.h"

extern void arm64_test_guest_hvc(void);
extern void arm64_test_guest_dabt(void);
extern void arm64_test_guest_wfi(void);
extern void arm64_test_guest_icc(void);
extern void arm64_test_guest_gic_unmask(void);
extern void arm64_test_guest_gic_disable(void);
extern void arm64_test_guest_work(void);
extern void arm64_test_guest_el0_aarch32(void);
extern void arm64_test_guest_zero(void);
struct host_register_state {
	uint64_t daif;
	uint64_t hcr;
	uint64_t vtcr;
	uint64_t vttbr;
	uint64_t cptr;
	uint64_t mdcr;
	uint64_t cntvoff;
	uint64_t cntv_ctl;
	uint64_t cntv_cval;
	uint64_t cnthctl;
	uint64_t vmpidr;
	uint64_t vpidr;
	uint64_t icc_sre;
	uint64_t ich_hcr;
	uint64_t sctlr;
	uint64_t tcr;
	uint64_t ttbr0;
	uint64_t ttbr1;
	uint64_t tpidr_el0;
	uint64_t tpidr_el1;
	uint64_t tpidrro_el0;
	uint64_t sp_el0;
};

#define TEST_STAGE2_MAX_TABLES 4U

ARM64_STAGE2_DEFINE(stage2, TEST_STAGE2_MAX_TABLES);
static struct arm64_vcpu_context ctx;
static struct arm64_vcpu_gic guest_gic;
static struct arm64_vcpu_gic_exit last_gic_exit;

static atomic_t host_timeout_seen;

static void host_timeout_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	atomic_set(&host_timeout_seen, 1);
}

K_TIMER_DEFINE(host_timeout, host_timeout_expiry, NULL);
static void host_registers_save(struct host_register_state *state)
{
	*state = (struct host_register_state) {
		.daif = read_daif(),
		.hcr = read_hcr_el2(),
		.vtcr = read_vtcr_el2(),
		.vttbr = read_vttbr_el2(),
		.cptr = read_cptr_el2(),
		.mdcr = read_sysreg(mdcr_el2),
		.cntvoff = read_cntvoff_el2(),
		.cntv_ctl = read_cntv_ctl_el0(),
		.cntv_cval = read_cntv_cval_el0(),
		.cnthctl = read_cnthctl_el2(),
		.vmpidr = read_vmpidr_el2(),
		.vpidr = read_sysreg(vpidr_el2),
		.icc_sre = read_sysreg(ICC_SRE_EL2),
		.ich_hcr = read_sysreg(ICH_HCR_EL2),
		.sctlr = read_sctlr_el1(),
		.tcr = read_tcr_el1(),
		.ttbr0 = read_ttbr0_el1(),
		.ttbr1 = read_sysreg(ttbr1_el1),
		.tpidr_el0 = read_sysreg(tpidr_el0),
		.tpidr_el1 = read_sysreg(tpidr_el1),
		.tpidrro_el0 = read_tpidrro_el0(),
		.sp_el0 = read_sp_el0(),
	};
}

static void host_registers_assert_restored(
	const struct host_register_state *state)
{
	zassert_equal(read_daif(), state->daif);
	zassert_equal(read_hcr_el2(), state->hcr);
	zassert_equal(read_vtcr_el2(), state->vtcr);
	zassert_equal(read_vttbr_el2(), state->vttbr);
	zassert_equal(read_cptr_el2(), state->cptr);
	zassert_equal(read_sysreg(mdcr_el2), state->mdcr);
	zassert_equal(read_cntvoff_el2(), state->cntvoff);
	zassert_equal(read_cntv_ctl_el0(), state->cntv_ctl);
	zassert_equal(read_cntv_cval_el0(), state->cntv_cval);
	zassert_equal(read_cnthctl_el2(), state->cnthctl);
	zassert_equal(read_vmpidr_el2(), state->vmpidr);
	zassert_equal(read_sysreg(vpidr_el2), state->vpidr);
	zassert_equal(read_sysreg(ICC_SRE_EL2), state->icc_sre);
	zassert_equal(read_sysreg(ICH_HCR_EL2), state->ich_hcr);
	zassert_equal(read_sctlr_el1(), state->sctlr);
	zassert_equal(read_tcr_el1(), state->tcr);
	zassert_equal(read_ttbr0_el1(), state->ttbr0);
	zassert_equal(read_sysreg(ttbr1_el1), state->ttbr1);
	zassert_equal(read_sysreg(tpidr_el0), state->tpidr_el0);
	zassert_equal(read_sysreg(tpidr_el1), state->tpidr_el1);
	zassert_equal(read_tpidrro_el0(), state->tpidrro_el0);
	zassert_equal(read_sp_el0(), state->sp_el0);
}

static uintptr_t guest_page(void)
{
	return ROUND_DOWN((uintptr_t)arm64_test_guest_hvc,
			  CONFIG_MMU_PAGE_SIZE);
}

#if defined(CONFIG_SMP) && defined(CONFIG_SCHED_CPU_MASK)
struct vcpu_pin_req {
	struct k_work work;
	struct k_sem done;
	k_tid_t thread;
	int err;
};

static void vcpu_pin_work_handler(struct k_work *work)
{
	struct vcpu_pin_req *req =
		CONTAINER_OF(work, struct vcpu_pin_req, work);
	int ret;

	do {
		ret = k_thread_cpu_pin(req->thread, 0);
		if (ret == -EINVAL) {
			k_sleep(K_MSEC(1));
		}
	} while (ret == -EINVAL);

	req->err = ret;
	k_sem_give(&req->done);
}

static void vcpu_pin_cpu0(void)
{
	static struct vcpu_pin_req req;
	struct k_work_sync sync;

	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		/* PIN_ONLY threads default to logical CPU 0 and assert if repinned runnable. */
		zassert_equal(arch_curr_cpu()->id, 0U);
		return;
	}

	req.thread = k_current_get();
	req.err = -EAGAIN;
	k_sem_init(&req.done, 0U, 1U);
	k_work_init(&req.work, vcpu_pin_work_handler);
	zassert_true(k_work_submit(&req.work) >= 0);
	zassert_ok(k_sem_take(&req.done, K_FOREVER));
	(void)k_work_flush(&req.work, &sync);
	zassert_ok(req.err);
	zassert_equal(arch_curr_cpu()->id, 0U);
}
#endif

static void vcpu_before(void *fixture)
{
	struct arm64_stage2_region code = {
		.gpa = guest_page(),
		.hpa = guest_page(),
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ | ARM64_STAGE2_EXEC,
	};

	ARG_UNUSED(fixture);
#if defined(CONFIG_SMP) && defined(CONFIG_SCHED_CPU_MASK)
	vcpu_pin_cpu0();
#endif
	BUILD_ASSERT(CONFIG_KERNEL_VM_OFFSET == 0,
		     "the QEMU synthetic Guest expects an identity boot mapping");
	arm64_stage2_clear(&stage2);
	zassert_equal(GET_EL(read_currentel()), MODE_EL2);
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_ok(arm64_stage2_map(&stage2, &code));
	zassert_ok(arm64_stage2_finish(&stage2));
}

static void vcpu_after(void *fixture)
{
	ARG_UNUSED(fixture);
	arm64_stage2_clear(&stage2);
}

static void vcpu_reset(uintptr_t entry)
{
	zassert_ok(arm64_vcpu_init(&ctx, &stage2, 0U, 0U, entry));
	guest_gic = (struct arm64_vcpu_gic){0};
	last_gic_exit = (struct arm64_vcpu_gic_exit){0};
}

static void vcpu_set_gic(struct gicv3_virt_state *state, uint32_t cpu)
{
	guest_gic = (struct arm64_vcpu_gic){
		.state = state,
		.cpu = cpu,
	};
}

static void vcpu_enter_until_sync(void)
{
	const struct arm64_vcpu_gic *gic = guest_gic.state != NULL ? &guest_gic : NULL;
	unsigned int attempts = 0U;
	int ret;

	last_gic_exit = (struct arm64_vcpu_gic_exit){0};
	do {
		struct arm64_vcpu_gic_exit step_exit;

		zassert_true(attempts++ < 16U, "Guest did not reach a synchronous exit");
		ret = arm64_vcpu_enter(&ctx, gic, &step_exit);
		zassert_true(ret == 0 || ret == 1, "Guest entry failed: %d", ret);
		last_gic_exit.cleared_ppis |= step_exit.cleared_ppis;
		last_gic_exit.released_spis |= step_exit.released_spis;
	} while (ret == 1 || ctx.exit.type == ARM64_VCPU_EXIT_IRQ);
}

ZTEST(arm64_vcpu, test_zero_entry_executes_at_el1)
{
	const struct arm64_stage2_region code = {
		.gpa = 0U,
		.hpa = (uintptr_t)arm64_test_guest_zero,
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ | ARM64_STAGE2_EXEC,
	};

	zassert_true(IS_ALIGNED(code.hpa, CONFIG_MMU_PAGE_SIZE));
	arm64_stage2_clear(&stage2);
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_ok(arm64_stage2_map(&stage2, &code));
	zassert_ok(arm64_stage2_finish(&stage2));
	vcpu_reset(0U);
	vcpu_enter_until_sync();
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_HVC64);
	zassert_equal(ctx.regs[0], 0x5aU);
	zassert_equal(ctx.pc, 8U);
}

ZTEST(arm64_vcpu, test_host_timer_preempts_guest_work)
{
	const uint64_t start = read_cntpct_el0();
	const uint64_t limit = read_cntfrq_el0() * 2U;
	bool interrupted = false;
	bool timed_out = false;
	int ret = 0;

	vcpu_reset((uintptr_t)arm64_test_guest_work);
	atomic_clear(&host_timeout_seen);
	k_timer_start(&host_timeout, K_MSEC(10), K_NO_WAIT);
	for (;;) {
		ret = arm64_vcpu_enter(&ctx, NULL, NULL);
		if (ret != 0) {
			break;
		}
		if (ctx.exit.type != ARM64_VCPU_EXIT_IRQ) {
			break;
		}
		interrupted |= atomic_get(&host_timeout_seen) != 0;
		if ((read_cntpct_el0() - start) >= limit) {
			timed_out = true;
			break;
		}
	}
	k_timer_stop(&host_timeout);
	zassert_ok(ret);
	zassert_false(timed_out, "Host IRQ loop timed out at PC 0x%llx", ctx.pc);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_HVC64);
	zassert_true(interrupted, "Host timeout waited for Guest completion");
}

ZTEST(arm64_vcpu, test_hvc_exit_preserves_host_context)
{
	struct host_register_state host;
	uint64_t original_hcr;
	bool hcr_restored;
	bool exited_sync = false;
	int ret = 0;

	vcpu_reset((uintptr_t)arm64_test_guest_hvc);
	/* A firmware-provided HCD must not turn the Guest HVC into UNDEFINED. */
	original_hcr = read_hcr_el2();
	write_hcr_el2(original_hcr | HCR_HCD_BIT);
	barrier_isync_fence_full();
	host_registers_save(&host);
	for (unsigned int attempts = 0U; attempts < 16U; attempts++) {
		ret = arm64_vcpu_enter(&ctx, NULL, NULL);
		if (ret != 0) {
			break;
		}
		if (ctx.exit.type != ARM64_VCPU_EXIT_IRQ) {
			exited_sync = true;
			break;
		}
	}
	hcr_restored = read_hcr_el2() == host.hcr;
	write_hcr_el2(original_hcr);
	barrier_isync_fence_full();
	host.hcr = original_hcr;
	zassert_ok(ret);
	zassert_true(exited_sync, "Guest did not reach a synchronous exit");
	host_registers_assert_restored(&host);
	zassert_true(hcr_restored);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_HVC64);
	zassert_equal(ctx.regs[0], 0x5aU);
	/* ELR_EL2 advances past the HVC; the stub first initializes x0. */
	zassert_equal(ctx.pc, (uintptr_t)arm64_test_guest_hvc + 8U);
}

ZTEST(arm64_vcpu, test_stage2_data_abort_exits_to_el2)
{
	struct host_register_state host;

	vcpu_reset((uintptr_t)arm64_test_guest_dabt);
	host_registers_save(&host);
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_DABT_LOWER);
	zassert_equal(ctx.exit.far, 0xdead0000U);
}

ZTEST(arm64_vcpu, test_aarch32_el0_exit_is_safe)
{
	struct host_register_state host;

	vcpu_reset((uintptr_t)arm64_test_guest_el0_aarch32);
	host_registers_save(&host);
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_DABT_LOWER);
	zassert_equal(ctx.exit.far, 0xdead0000U);
}

ZTEST(arm64_vcpu, test_rejects_invalid_guest_pstate)
{
	const uint64_t invalid_modes[] = {
		SPSR_MODE_EL2T,
		SPSR_MODE_EL2H,
		BIT64(4) | 0x0ULL, /* AArch32 USR */
		BIT64(4) | 0x3ULL, /* AArch32 SVC */
	};

	for (size_t index = 0U; index < ARRAY_SIZE(invalid_modes); index++) {
		vcpu_reset((uintptr_t)arm64_test_guest_hvc);
		ctx.pstate = SPSR_DAIF_MASK | invalid_modes[index];
		zassert_equal(arm64_vcpu_enter(&ctx, NULL, NULL), -EINVAL,
			      "Accepted invalid guest pstate 0x%llx",
			      ctx.pstate);
	}
}

ZTEST(arm64_vcpu, test_stage2_denies_instruction_fetch)
{
	struct arm64_stage2_region code = {
		.gpa = guest_page(),
		.hpa = guest_page(),
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ,
	};
	const uint64_t modes[] = {SPSR_MODE_EL1H, MODE_EL0};

	for (unsigned int device = 0U; device < 2U; device++) {
		arm64_stage2_clear(&stage2);
		zassert_ok(arm64_stage2_begin(&stage2, 1U));
		zassert_ok(arm64_stage2_map(&stage2, &code));
		zassert_ok(arm64_stage2_finish(&stage2));
		for (size_t index = 0U; index < ARRAY_SIZE(modes); index++) {
			vcpu_reset((uintptr_t)arm64_test_guest_hvc);
			ctx.pstate = SPSR_DAIF_MASK | modes[index];
			vcpu_enter_until_sync();
			zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
			zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_IABT_LOWER,
				      "Fetch permitted at mode %llu, flags 0x%x, ESR 0x%llx",
				      modes[index], code.flags, ctx.exit.esr);
			/* A level-three permission fault, at the first instruction. */
			zassert_equal(GET_ESR_ISS(ctx.exit.esr) & 0x3fU, 0xfU);
			zassert_equal(ctx.pc, (uintptr_t)arm64_test_guest_hvc);
		}
		code.flags |= ARM64_STAGE2_DEVICE;
	}
}

ZTEST(arm64_vcpu, test_wfi_exit_preserves_guest_registers)
{
	struct host_register_state host;

	vcpu_reset((uintptr_t)arm64_test_guest_wfi);
	host_registers_save(&host);
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_WFX);
	zassert_equal(ctx.regs[0], 0x3cU);
}

ZTEST(arm64_vcpu, test_gic_cpuif_access_exits_without_virtual_gic)
{
	struct host_register_state host;

	vcpu_reset((uintptr_t)arm64_test_guest_icc);
	host_registers_save(&host);
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_SYS64);
}

static void gic_pending_irq_unmask(bool group_enabled)
{
	static struct gicv3_virt_state gic;
	static struct gicv3_virt_cpu_state gic_cpus[1];
	const uint64_t affinities[] = {0U};
	struct host_register_state host;
	const uint32_t irq = 27U;

	zassert_ok(gicv3_virt_init(&gic, gic_cpus, 1U, affinities, 25U, BIT(irq)));
	/* Enable Group 1 in GICD_CTLR and the timer PPI in GICR_ISENABLER0. */
	zassert_true(gicv3_virt_gicd_mmio_write(&gic, 0U, 4U, 2U));
	zassert_true(gicv3_virt_gicr_mmio_write(
		&gic, GICV3_VIRT_GICR_SGI_BASE + 0x100U, 4U, BIT(irq), NULL));
	vcpu_reset((uintptr_t)arm64_test_guest_gic_unmask);
	vcpu_set_gic(&gic, 0U);
	ctx.regs[0] = group_enabled ? 1U : 0U;
	ctx.regs[1] = group_enabled ? 0U : 0xffU;

	/* The Guest first masks interrupts using either IGRPEN1 or PMR. */
	host_registers_save(&host);
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_HVC64);
	gicv3_virt_set_ppi_pending(&gic, 0U, irq);

	/* Unmasking must expose the PPI without another Host entry/exit. */
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_HVC64);
	zassert_equal(ctx.regs[2], 1023U, "IRQ acknowledged while masked");
	zassert_equal(ctx.regs[3], irq, "pending IRQ hidden after unmasking");
}

ZTEST(arm64_vcpu, test_gic_group_unmask_exposes_pending_irq)
{
	gic_pending_irq_unmask(false);
}

ZTEST(arm64_vcpu, test_gic_priority_unmask_exposes_pending_irq)
{
	gic_pending_irq_unmask(true);
}

static void gic_guest_exit(uint64_t ec)
{
	vcpu_enter_until_sync();
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ec);
}

ZTEST(arm64_vcpu, test_gic_disable_retains_pending_irq)
{
	const uintptr_t gicr_gpa = 0x10000000U;
	const uint32_t irq = 27U;
	static struct gicv3_virt_state gic;
	static struct gicv3_virt_cpu_state gic_cpus[1];
	const uint64_t affinities[] = {0U};
	uint64_t pending;
	uint64_t value;

	zassert_ok(gicv3_virt_init(&gic, gic_cpus, 1U, affinities, 25U, BIT(irq)));
	zassert_true(gicv3_virt_gicd_mmio_write(&gic, 0U, 4U, 2U));
	zassert_true(gicv3_virt_gicr_mmio_write(
		&gic, GICV3_VIRT_GICR_SGI_BASE + 0x100U, 4U, BIT(irq), NULL));
	vcpu_reset((uintptr_t)arm64_test_guest_gic_disable);
	vcpu_set_gic(&gic, 0U);
	gic_guest_exit(ARM64_ESR_EC_HVC64);
	ctx.regs[0] = BIT(irq);
	ctx.regs[1] = gicr_gpa + GICV3_VIRT_GICR_SGI_BASE + 0x180U;
	ctx.regs[6] = gicr_gpa;
	gicv3_virt_set_ppi_pending(&gic, 0U, irq);

	/* DAIF.I holds the PPI pending until the Guest's disable write traps. */
	gic_guest_exit(ARM64_ESR_EC_DABT_LOWER);
	zassert_equal(ctx.exit.far, ctx.regs[1]);
	zassert_equal(last_gic_exit.cleared_ppis, 0U);
	zassert_true(gicv3_virt_gicr_mmio_write(
		&gic, ctx.exit.far - gicr_gpa, 4U, ctx.regs[0], NULL));
	zassert_true(gicv3_virt_gicr_mmio_read(
		&gic, GICV3_VIRT_GICR_SGI_BASE + 0x200U, 4U, &pending));
	ctx.pc += 4U;

	/* Complete the Guest's RWP read after the disable, as irq_disable() does. */
	gic_guest_exit(ARM64_ESR_EC_DABT_LOWER);
	zassert_equal(ctx.exit.far, gicr_gpa);
	zassert_true(gicv3_virt_gicr_mmio_read(&gic, 0U, 4U, &value));
	zassert_equal(value & BIT(3), 0U);
	ctx.regs[4] = value;
	ctx.pc += 4U;
	gic_guest_exit(ARM64_ESR_EC_HVC64);

	/* Re-enable without raising a second event, then acknowledge the first. */
	gic_guest_exit(ARM64_ESR_EC_DABT_LOWER);
	zassert_equal(ctx.exit.far, gicr_gpa + GICV3_VIRT_GICR_SGI_BASE + 0x100U);
	zassert_true(gicv3_virt_gicr_mmio_write(
		&gic, ctx.exit.far - gicr_gpa, 4U, ctx.regs[0], NULL));
	ctx.pc += 4U;
	gic_guest_exit(ARM64_ESR_EC_HVC64);
	zassert_equal(ctx.regs[2], 1023U,
		      "Disabled IAR=%llu, re-enabled IAR=%llu, pending=0x%llx",
		      ctx.regs[2], ctx.regs[3], pending);
	zassert_equal(pending & BIT(irq), BIT(irq));
	zassert_equal(ctx.regs[3], irq);
	zassert_equal(last_gic_exit.cleared_ppis, BIT(irq));
	bool active = false;

	zassert_ok(gicv3_virt_irq_is_active(&gic, 0U, irq, &active));
	zassert_true(active);

	/* Saving pending work must neither discard active state nor duplicate it. */
	gic_guest_exit(ARM64_ESR_EC_HVC64);
	zassert_ok(gicv3_virt_irq_is_active(&gic, 0U, irq, &active));
	zassert_false(active);
	gic_guest_exit(ARM64_ESR_EC_HVC64);
	zassert_equal(ctx.regs[5], 1023U);
}

#if CONFIG_MP_MAX_NUM_CPUS > 1
ZTEST(arm64_vcpu, test_rejects_wrong_logical_cpu)
{
	vcpu_reset((uintptr_t)arm64_test_guest_hvc);
	ctx.lcpu = (arch_curr_cpu()->id + 1U) % CONFIG_MP_MAX_NUM_CPUS;
	zassert_equal(arm64_vcpu_enter(&ctx, NULL, NULL), -EXDEV);
}
#endif

ZTEST_SUITE(arm64_vcpu, NULL, NULL, vcpu_before, vcpu_after, NULL);
