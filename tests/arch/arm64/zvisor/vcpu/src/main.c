/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/cache.h>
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
#include "zvisor/vtimer.h"

#if defined(CONFIG_ZVISOR_ARM64)
#include "guest_layout.h"
#include "zvisor/arm64.h"
static bool boot_cntp_disarm;
#endif

extern void arm64_test_guest_hvc(void);
extern void arm64_test_guest_dabt(void);
extern void arm64_test_guest_wfi(void);
extern void arm64_test_guest_icc(void);
extern void arm64_test_guest_gic_unmask(void);
extern void arm64_test_guest_timer_bootstrap(void);
extern void arm64_test_guest_gic_disable(void);
extern void arm64_test_guest_sgi(void);
extern void arm64_test_guest_icc_common(void);
extern void arm64_test_guest_work(void);
extern void arm64_test_guest_el0_aarch32(void);
extern void arm64_test_guest_fp(void);
extern void arm64_test_guest_zero(void);
#if defined(CONFIG_ZVISOR_ARM64)
extern const uint8_t zvisor_payload_zephyr_guest_start[];
extern const uint8_t zvisor_payload_zephyr_guest_end[];
extern const uint8_t zvisor_payload_zephyr_guest_entry_gpa[];

/* Extracted from the Guest image info header at build time. */
#define ZVISOR_TEST_GUEST_ENTRY_GPA \
	((uint64_t)(uintptr_t)zvisor_payload_zephyr_guest_entry_gpa)

#endif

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

/* Matches the layout used by the FP/SIMD helpers in guest.S. */
struct arm64_test_fp_state {
	uint64_t q[32][2];
	uint32_t fpsr;
	uint32_t fpcr;
};

struct arm64_test_fp_callee_state {
	uint64_t d[8];
	uint32_t fpcr;
};

BUILD_ASSERT(offsetof(struct arm64_test_fp_state, fpsr) == 512U);
BUILD_ASSERT(offsetof(struct arm64_test_fp_state, fpcr) == 516U);
BUILD_ASSERT(offsetof(struct arm64_test_fp_callee_state, d) == 0U);
BUILD_ASSERT(offsetof(struct arm64_test_fp_callee_state, fpcr) == 64U);

int arm64_test_fp_enter(struct arm64_vcpu_context *vcpu,
			const struct arm64_test_fp_state *input,
			struct arm64_test_fp_callee_state *output);
void arm64_test_fp_irq(const struct arm64_test_fp_state *input,
		       struct arm64_test_fp_state *output,
		       volatile uint32_t *flag);

static void fp_state_fill(struct arm64_test_fp_state *state, uint64_t seed)
{
	for (size_t i = 0U; i < ARRAY_SIZE(state->q); i++) {
		state->q[i][0] = seed + i * 0x0101010101010101ULL;
		state->q[i][1] = ~state->q[i][0];
	}
	state->fpsr = 0x08000004U;
	state->fpcr = 0x01400000U;
}

static void fp_state_assert_equal(const struct arm64_test_fp_state *expected,
				  const struct arm64_test_fp_state *actual,
				  const char *what)
{
	for (size_t i = 0U; i < ARRAY_SIZE(expected->q); i++) {
		zassert_equal(actual->q[i][0], expected->q[i][0],
			      "%s q%zu low: %#llx != %#llx", what, i,
			      (unsigned long long)actual->q[i][0],
			      (unsigned long long)expected->q[i][0]);
		zassert_equal(actual->q[i][1], expected->q[i][1],
			      "%s q%zu high: %#llx != %#llx", what, i,
			      (unsigned long long)actual->q[i][1],
			      (unsigned long long)expected->q[i][1]);
	}
	zassert_equal(actual->fpsr, expected->fpsr, "%s FPSR: %#x != %#x",
		      what, actual->fpsr, expected->fpsr);
	zassert_equal(actual->fpcr, expected->fpcr, "%s FPCR: %#x != %#x",
		      what, actual->fpcr, expected->fpcr);
}

static void fp_callee_state_assert_equal(
	const struct arm64_test_fp_state *expected,
	const struct arm64_test_fp_callee_state *actual,
	const char *what)
{
	for (size_t i = 0U; i < ARRAY_SIZE(actual->d); i++) {
		zassert_equal(actual->d[i], expected->q[8U + i][0],
			      "%s d%zu: %#llx != %#llx", what, 8U + i,
			      (unsigned long long)actual->d[i],
			      (unsigned long long)expected->q[8U + i][0]);
	}
	zassert_equal(actual->fpcr, expected->fpcr, "%s FPCR: %#x != %#x",
		      what, actual->fpcr, expected->fpcr);
}

static void fp_control_assert_preserved(uint64_t expected_fpcr,
					uint64_t expected_fpsr,
					const char *what)
{
	uint64_t actual_fpcr = read_sysreg(fpcr);
	uint64_t actual_fpsr = read_sysreg(fpsr);

	zassert_equal(actual_fpcr, expected_fpcr,
		      "%s caller FPCR changed: %#llx != %#llx", what,
		      (unsigned long long)actual_fpcr,
		      (unsigned long long)expected_fpcr);
	zassert_equal(actual_fpsr, expected_fpsr,
		      "%s caller FPSR changed: %#llx != %#llx", what,
		      (unsigned long long)actual_fpsr,
		      (unsigned long long)expected_fpsr);
}

static void fp_state_from_guest(struct arm64_test_fp_state *state,
			       const struct z_arm64_fp_context *context)
{
	state->fpsr = context->fpsr;
	state->fpcr = context->fpcr;
	for (size_t i = 0U; i < ARRAY_SIZE(state->q); i++) {
		memcpy(state->q[i], &context->neon.v_regs[i],
		       sizeof(state->q[i]));
	}
}

static atomic_t host_timeout_seen;

static void host_timeout_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	atomic_set(&host_timeout_seen, 1);
}

K_TIMER_DEFINE(host_timeout, host_timeout_expiry, NULL);
#if defined(CONFIG_ZVISOR_ARM64)
static uint8_t zephyr_guest_backing[ZVISOR_TEST_GUEST_RAM_SIZE]
	__aligned(ZVISOR_TEST_GUEST_RAM_SIZE);

BUILD_ASSERT(CONFIG_KERNEL_VM_OFFSET == 0,
	     "the QEMU EL1 Guest test requires an identity Host boot mapping");
BUILD_ASSERT(
	ZVISOR_TEST_GUEST_MARKER_GPA >= ZVISOR_TEST_GUEST_RAM_GPA &&
	ZVISOR_TEST_GUEST_MARKER_GPA <= ZVISOR_TEST_GUEST_RAM_GPA +
	ZVISOR_TEST_GUEST_RAM_SIZE - sizeof(uint32_t),
	"the Zephyr Guest marker must fit in its RAM mapping");
BUILD_ASSERT(
	IS_ALIGNED(ZVISOR_TEST_GUEST_MARKER_GPA, sizeof(uint32_t)),
	"the Zephyr Guest marker must be word aligned");

static uint64_t zephyr_guest_backing_hpa(void)
{
	return (uint64_t)(uintptr_t)zephyr_guest_backing;
}

static int zephyr_guest_cache_sync(void *address, size_t size)
{
	uintptr_t current;
	uintptr_t end;
	size_t line_size;
	int ret;

	if (address == NULL || size == 0U) {
		return -EINVAL;
	}

	ret = sys_cache_data_flush_range(address, size);
	if (ret != 0) {
		return ret;
	}

	/* ARM64 does not expose an instruction-cache range API. */
	line_size = sys_cache_instr_line_size_get();
	if (line_size == 0U || !IS_POWER_OF_TWO(line_size) ||
	    size > UINTPTR_MAX - (uintptr_t)address) {
		return -ERANGE;
	}

	end = (uintptr_t)address + size;
	if (end > UINTPTR_MAX - (line_size - 1U)) {
		return -ERANGE;
	}

	end = ROUND_UP(end, line_size);
	for (current = ROUND_DOWN((uintptr_t)address, line_size);
	     current < end; current += line_size) {
		__asm__ volatile("ic ivau, %0" :: "r"(current) : "memory");
	}
	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	return 0;
}

#endif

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
#if defined(CONFIG_ZVISOR_ARM64)
	boot_cntp_disarm = true;
#endif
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

#if defined(CONFIG_ZVISOR_ARM64)
static void zephyr_guest_stage2_prepare(void)
{
	const struct arm64_stage2_region guest_ram = {
		.gpa = ZVISOR_TEST_GUEST_RAM_GPA,
		.hpa = zephyr_guest_backing_hpa(),
		.size = ZVISOR_TEST_GUEST_RAM_SIZE,
		.flags = ARM64_STAGE2_READ | ARM64_STAGE2_WRITE |
			 ARM64_STAGE2_EXEC,
	};

	zassert_true(IS_ALIGNED(guest_ram.hpa, ZVISOR_TEST_GUEST_RAM_SIZE));
	zassert_true(ZVISOR_TEST_GUEST_ENTRY_GPA >= ZVISOR_TEST_GUEST_RAM_GPA &&
		     ZVISOR_TEST_GUEST_ENTRY_GPA < ZVISOR_TEST_GUEST_RAM_GPA +
						     ZVISOR_TEST_GUEST_RAM_SIZE,
		     "the Zephyr Guest reset entry must be in its RAM mapping");
	arm64_stage2_clear(&stage2);
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_ok(arm64_stage2_map(&stage2, &guest_ram));
	zassert_ok(arm64_stage2_finish(&stage2));
}

#endif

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

ZTEST(arm64_vcpu, test_gic_sgi_write_traps_to_el2)
{
	static struct gicv3_virt_state gic;
	static struct gicv3_virt_cpu_state gic_cpus[1];
	const uint64_t affinities[] = {0U};
	uint64_t iss;

	zassert_ok(gicv3_virt_init(&gic, gic_cpus, 1U, affinities, 25U, UINT64_MAX));
	vcpu_reset((uintptr_t)arm64_test_guest_sgi);
	vcpu_set_gic(&gic, 0U);
	ctx.regs[0] = BIT64(0);
	vcpu_enter_until_sync();
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_SYS64);
	iss = GET_ESR_ISS(ctx.exit.esr);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_OP0_MASK, iss), 3U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_OP2_MASK, iss), 5U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_CRN_MASK, iss), 12U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_CRM_MASK, iss), 11U);
}

static void gic_guest_exit(uint64_t ec);

ZTEST(arm64_vcpu, test_gic_common_sysregs_are_virtualized)
{
	static struct gicv3_virt_state gic;
	static struct gicv3_virt_cpu_state gic_cpus[1];
	const uint64_t affinities[] = {0U};
	const struct gicv3_virt_config config = {
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities),
	};

	zassert_ok(gicv3_virt_init(&gic, gic_cpus, 1U, affinities, 25U,
				   UINT64_MAX));
	zassert_ok(gicv3_virt_configure(&gic, &config, 0U));
	vcpu_reset((uintptr_t)arm64_test_guest_icc_common);
	vcpu_set_gic(&gic, 0U);

	gic_guest_exit(ARM64_ESR_EC_HVC64);
	zassert_equal(ctx.regs[0] & ICC_CTLR_EL1_EOI_MODE, 0U,
		      "EL1 enabled EOImode: %llx", ctx.regs[0]);
	gic_guest_exit(ARM64_ESR_EC_HVC64);
	zassert_equal(ctx.regs[1], 0x40U, "EL1 PMR changed to %llx",
		      ctx.regs[1]);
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

#if defined(CONFIG_ARM64_VTIMER)
ZTEST(arm64_vcpu, test_icpendr0_keeps_timer_level_source)
{
	static struct gicv3_virt_state gic;
	static struct gicv3_virt_cpu_state gic_cpus[1];
	const uint64_t affinities[] = {0U};
	struct arm64_vtimer_state timer;
	const uint32_t irq = 27U;
	const uint64_t asserted =
		CNTV_CTL_ENABLE_BIT | CNTV_CTL_ISTATUS_BIT;
	const uint64_t masked = CNTV_CTL_IMASK_BIT | CNTV_CTL_ISTATUS_BIT;
	uint64_t pending;

	zassert_ok(gicv3_virt_init(&gic, gic_cpus, 1U, affinities, 25U,
				   BIT(irq)));
	zassert_true(gicv3_virt_gicd_mmio_write(&gic, 0U, 4U, BIT(1)));
	zassert_true(gicv3_virt_gicr_mmio_write(
		&gic, GICV3_VIRT_GICR_SGI_BASE + 0x100U, 4U, BIT(irq), NULL));
	arm64_vtimer_reset(&timer);
	zassert_equal(arm64_vtimer_sync(&timer, asserted),
		      ARM64_VTIMER_LINE_ASSERT);
	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, irq, true));

	/* The Guest drops the software pending instance through ICPENDR0. */
	zassert_true(gicv3_virt_gicr_mmio_write(
		&gic, GICV3_VIRT_GICR_SGI_BASE + 0x280U, 4U, BIT(irq), NULL));
	/* The timer line source must survive the software pending clear. */
	zassert_true(arm64_vtimer_pending(&timer));

	/* Disabling CNTV_CTL then deasserts the level cleanly. */
	zassert_equal(arm64_vtimer_sync(&timer, masked),
		      ARM64_VTIMER_LINE_DEASSERT);
	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, irq, false));
	zassert_true(gicv3_virt_gicr_mmio_read(
		&gic, GICV3_VIRT_GICR_SGI_BASE + 0x200U, 4U, &pending));
	zassert_equal(pending & BIT(irq), 0U);
	zassert_false(arm64_vtimer_pending(&timer));
}
#endif

#if CONFIG_MP_MAX_NUM_CPUS > 1
ZTEST(arm64_vcpu, test_rejects_wrong_logical_cpu)
{
	vcpu_reset((uintptr_t)arm64_test_guest_hvc);
	ctx.lcpu = (arch_curr_cpu()->id + 1U) % CONFIG_MP_MAX_NUM_CPUS;
	zassert_equal(arm64_vcpu_enter(&ctx, NULL, NULL), -EXDEV);
}
#endif

#define ARM64_TEST_MIN_ESF_BUDGET 512U
#ifdef CONFIG_SMP
#define ARM64_TEST_MIN_STACK_SIZE 768U
#else
#define ARM64_TEST_MIN_STACK_SIZE 512U
#endif

K_THREAD_STACK_DEFINE(arm64_test_min_stack, ARM64_TEST_MIN_STACK_SIZE);
static struct k_thread arm64_test_min_thread;
static K_SEM_DEFINE(arm64_test_min_done, 0, 1);
static struct arm64_test_fp_state arm64_test_min_before;
static struct arm64_test_fp_state arm64_test_min_after;
static volatile uint32_t arm64_test_fp_irq_flag;
static uint64_t arm64_test_min_d8;
static uint64_t arm64_test_min_d9;

static void arm64_test_fp_irq_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	arm64_test_fp_irq_flag = 1U;
}

K_TIMER_DEFINE(arm64_test_fp_irq_timer, arm64_test_fp_irq_expiry, NULL);

static void arm64_test_min_entry(void *p1, void *p2, void *p3)
{
	const uint64_t pattern8 = 0xdeadbeefcafebabeULL;
	const uint64_t pattern9 = 0x0123456789abcdefULL;
	uint64_t out8;
	uint64_t out9;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/*
	 * The callee-saved FP registers must survive the cooperative switch
	 * made by the sleep before the thread exercises the exception path.
	 */
	__asm__ volatile("fmov d8, %0\n\tfmov d9, %1"
			 : : "r"(pattern8), "r"(pattern9) : "d8", "d9", "memory");
	k_msleep(2);
	__asm__ volatile("fmov %0, d8\n\tfmov %1, d9"
			 : "=r"(out8), "=r"(out9) : : "memory");
	arm64_test_min_d8 = out8;
	arm64_test_min_d9 = out9;

	fp_state_fill(&arm64_test_min_before, 0x4444444444444444ULL);
	arm64_test_fp_irq_flag = 0U;
	k_timer_start(&arm64_test_fp_irq_timer, K_MSEC(2), K_NO_WAIT);
	arm64_test_fp_irq(&arm64_test_min_before, &arm64_test_min_after,
			  &arm64_test_fp_irq_flag);
	k_timer_stop(&arm64_test_fp_irq_timer);
	k_sem_give(&arm64_test_min_done);
}

ZTEST(arm64_vcpu, test_minimal_stack_thread_preserves_fp)
{
	k_tid_t tid;

	zassert_true(sizeof(struct arch_esf) + 64U <= ARM64_TEST_MIN_ESF_BUDGET,
		     "exception frame no longer fits a 512-byte budget: %zu",
		     sizeof(struct arch_esf));
	k_sem_reset(&arm64_test_min_done);
	arm64_test_min_d8 = 0U;
	arm64_test_min_d9 = 0U;
	tid = k_thread_create(&arm64_test_min_thread, arm64_test_min_stack,
			      K_THREAD_STACK_SIZEOF(arm64_test_min_stack),
			      arm64_test_min_entry, NULL, NULL, NULL,
			      K_PRIO_COOP(1), 0, K_NO_WAIT);
	zassert_not_null(tid);
	zassert_ok(k_sem_take(&arm64_test_min_done, K_MSEC(1000)));
	zassert_equal(arm64_test_min_d8, 0xdeadbeefcafebabeULL);
	zassert_equal(arm64_test_min_d9, 0x0123456789abcdefULL);
	zassert_equal(arm64_test_fp_irq_flag, 1U,
		      "the timer interrupt did not run on the minimal stack");
	fp_state_assert_equal(&arm64_test_min_before, &arm64_test_min_after,
			      "minimal stack");
	zassert_ok(k_thread_join(tid, K_MSEC(1000)));
}

ZTEST(arm64_vcpu, test_host_fp_survives_interrupt)
{
	struct arm64_test_fp_state before;
	struct arm64_test_fp_state after;

	fp_state_fill(&before, 0x5555666677778888ULL);
	arm64_test_fp_irq_flag = 0U;
	k_timer_start(&arm64_test_fp_irq_timer, K_MSEC(2), K_NO_WAIT);
	arm64_test_fp_irq(&before, &after, &arm64_test_fp_irq_flag);
	k_timer_stop(&arm64_test_fp_irq_timer);

	zassert_equal(arm64_test_fp_irq_flag, 1U,
		      "the timer interrupt did not run during the FP loop");
	fp_state_assert_equal(&before, &after, "interrupt");
}

static uint8_t arm64_test_fp_guest_page[CONFIG_MMU_PAGE_SIZE]
	__aligned(CONFIG_MMU_PAGE_SIZE);

ZTEST(arm64_vcpu, test_guest_fp_context_round_trip)
{
	const struct arm64_stage2_region code = {
		.gpa = guest_page(),
		.hpa = guest_page(),
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ | ARM64_STAGE2_EXEC,
	};
	const struct arm64_stage2_region data = {
		.gpa = (uintptr_t)arm64_test_fp_guest_page,
		.hpa = (uintptr_t)arm64_test_fp_guest_page,
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ | ARM64_STAGE2_WRITE,
	};
	struct arm64_test_fp_state *dump =
		(struct arm64_test_fp_state *)arm64_test_fp_guest_page;
	struct arm64_test_fp_state *dump_restored =
		(struct arm64_test_fp_state *)(arm64_test_fp_guest_page + 0x200);
	struct arm64_test_fp_state *guest_entry =
		(struct arm64_test_fp_state *)(arm64_test_fp_guest_page + 0x600);
	struct arm64_test_fp_state host_entry;
	struct arm64_test_fp_state host_second;
	struct arm64_test_fp_callee_state host_exit;
	struct arm64_test_fp_state saved;
	uint64_t caller_fpcr;
	uint64_t caller_fpsr;
	unsigned int attempts;
	int ret;

	arm64_stage2_clear(&stage2);
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_ok(arm64_stage2_map(&stage2, &code));
	zassert_ok(arm64_stage2_map(&stage2, &data));
	zassert_ok(arm64_stage2_finish(&stage2));
	memset(arm64_test_fp_guest_page, 0,
	       sizeof(arm64_test_fp_guest_page));
	fp_state_fill(guest_entry, 0x2000300040005000ULL);
	guest_entry->fpsr = 0x10000001U;
	guest_entry->fpcr = 0x02800000U;
	caller_fpcr = read_sysreg(fpcr);
	caller_fpsr = read_sysreg(fpsr);

	vcpu_reset((uintptr_t)arm64_test_guest_fp);
	ctx.regs[0] = (uint64_t)(uintptr_t)arm64_test_fp_guest_page;

	fp_state_fill(&host_entry, 0x1111222233334444ULL);
	for (attempts = 0U; attempts < 16U; attempts++) {
		ret = arm64_test_fp_enter(&ctx, &host_entry, &host_exit);
		zassert_equal(ret, 0, "guest entry failed: %d", ret);
		fp_control_assert_preserved(caller_fpcr, caller_fpsr,
					    "host exit 1");
		fp_callee_state_assert_equal(&host_entry, &host_exit,
					     "host exit 1");
		if (ctx.exit.type != ARM64_VCPU_EXIT_IRQ) {
			break;
		}
	}
	zassert_true(attempts < 16U, "Guest did not reach its HVC");
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_HVC64);
	fp_state_from_guest(&saved, &ctx.fp);
	fp_state_assert_equal(guest_entry, dump, "guest exit state");
	fp_state_assert_equal(&saved, dump, "saved guest state");
	zassert_not_equal(dump->q[8][0], host_entry.q[8][0],
			  "Host and Guest callee-saved FP patterns are not distinct");
	zassert_not_equal(dump->fpcr, host_entry.fpcr,
			  "Host and Guest FPCR patterns are not distinct");

	fp_state_fill(&host_second, 0x9999aaaabbbbccccULL);
	for (attempts = 0U; attempts < 16U; attempts++) {
		ret = arm64_test_fp_enter(&ctx, &host_second, &host_exit);
		zassert_equal(ret, 0, "guest entry failed: %d", ret);
		fp_control_assert_preserved(caller_fpcr, caller_fpsr,
					    "host exit 2");
		fp_callee_state_assert_equal(&host_second, &host_exit,
					     "host exit 2");
		if (ctx.exit.type != ARM64_VCPU_EXIT_IRQ) {
			break;
		}
	}
	zassert_true(attempts < 16U, "Guest did not reach its HVC");
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_HVC64);
	fp_state_assert_equal(guest_entry, dump_restored, "guest restore");
	fp_state_from_guest(&saved, &ctx.fp);
	fp_state_assert_equal(guest_entry, &saved, "guest saved state");
}

#if defined(CONFIG_ZVISOR_ARM64)
ZTEST(arm64_vcpu, test_bootstrap_timer_disarm_exit_resumes_to_wfi)
{
	struct host_register_state host;
	uint64_t iss;
	uint64_t trapped_pc;

	vcpu_reset((uintptr_t)arm64_test_guest_timer_bootstrap);
	host_registers_save(&host);
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_SYS64);
	iss = GET_ESR_ISS(ctx.exit.esr);
	zassert_false((iss & ARM64_ESR_SYSREG_ISS_READ) != 0U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_OP0_MASK, iss), 3U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_OP1_MASK, iss), 3U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_CRN_MASK, iss), 14U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_CRM_MASK, iss), 2U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_OP2_MASK, iss), 2U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_RT_MASK, iss), 2U);
	zassert_equal(ctx.regs[2], UINT64_MAX);
	zassert_equal(ctx.vtimer.cntv_cval, 0x55U);
	zassert_true(boot_cntp_disarm);

	trapped_pc = ctx.pc;
	zassert_equal(trapped_pc,
		      (uintptr_t)arm64_test_guest_timer_bootstrap + 12U);
	ctx.regs[2] = 0U;
	zassert_equal(zvisor_arm64_bootstrap_timer_exit(
		&ctx, &boot_cntp_disarm),
		      -ENOTSUP);
	zassert_equal(ctx.pc, trapped_pc);
	zassert_true(boot_cntp_disarm);

	ctx.regs[2] = UINT64_MAX;
	zassert_ok(zvisor_arm64_bootstrap_timer_exit(
		&ctx, &boot_cntp_disarm));
	zassert_equal(ctx.pc, trapped_pc + 4U);
	zassert_false(boot_cntp_disarm);
	zassert_equal(zvisor_arm64_bootstrap_timer_exit(
		&ctx, &boot_cntp_disarm),
		      -EALREADY);
	zassert_equal(ctx.pc, trapped_pc + 4U);

	host_registers_save(&host);
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_WFX);
	zassert_equal(ctx.regs[0], 0x7eU);
	zassert_equal(ctx.vtimer.cntv_cval, 0x55U);
}

ZTEST(arm64_vcpu, test_boots_embedded_zephyr_guest_at_el1)
{
	const uintptr_t payload_start =
		(uintptr_t)zvisor_payload_zephyr_guest_start;
	const uintptr_t payload_end = (uintptr_t)zvisor_payload_zephyr_guest_end;
	struct host_register_state host;
	size_t image_size;
	uint64_t marker_offset;

	zassert_true(payload_end > payload_start);
	image_size = payload_end - payload_start;
	zassert_true(image_size <= sizeof(zephyr_guest_backing));
	/* zephyr.bin omits BSS, so reset must clear the complete Guest RAM. */
	memset(zephyr_guest_backing, 0, sizeof(zephyr_guest_backing));
	memcpy(zephyr_guest_backing, zvisor_payload_zephyr_guest_start,
	       image_size);
	zassert_ok(zephyr_guest_cache_sync(zephyr_guest_backing,
					 sizeof(zephyr_guest_backing)));
	zassert_mem_equal(zephyr_guest_backing, zvisor_payload_zephyr_guest_start,
			  image_size);

	zephyr_guest_stage2_prepare();
	vcpu_reset(ZVISOR_TEST_GUEST_ENTRY_GPA);

	/* Zephyr reset's physical-timer disarm remains trapped at EL2. */
	host_registers_save(&host);
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_SYS64);
	zassert_true(boot_cntp_disarm);
	zassert_ok(zvisor_arm64_bootstrap_timer_exit(
		&ctx, &boot_cntp_disarm));

	/* The Guest then reaches main(), writes its marker, and traps its WFI. */
	host_registers_save(&host);
	vcpu_enter_until_sync();
	host_registers_assert_restored(&host);
	zassert_equal(ctx.exit.type, ARM64_VCPU_EXIT_SYNC);
	zassert_equal(GET_ESR_EC(ctx.exit.esr), ARM64_ESR_EC_WFX);
	marker_offset = ZVISOR_TEST_GUEST_MARKER_GPA - ZVISOR_TEST_GUEST_RAM_GPA;
	zassert_equal(*(volatile uint32_t *)&zephyr_guest_backing[marker_offset],
		      ZVISOR_TEST_GUEST_MARKER_VALUE);
}

#endif

ZTEST_SUITE(arm64_vcpu, NULL, NULL, vcpu_before, vcpu_after, NULL);
