/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/esr.h>
#include <zephyr/arch/arm64/exception.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "zvisor/arm64.h"

/* SPIs that no qemu_cortex_a53 device drives. */
#define IRQ_DISPATCH_TEST_IRQ 200U
#define IRQ_DISPATCH_ABORT_IRQ 201U

static volatile uint32_t irq_dispatch_test_count;
static volatile bool irq_dispatch_test_bad_arg;
static volatile uintptr_t irq_dispatch_test_esf_addr;
static volatile uint64_t irq_dispatch_test_esf_spsr;
static const uint32_t irq_dispatch_test_cookie;

extern void z_arm64_irq_dispatch(uint32_t intid);

static void irq_dispatch_test_isr(const void *arg)
{
	uintptr_t esf_addr = ((uintptr_t *)arch_curr_cpu()->irq_stack)[-2];

	/* Capture the published frame while it is still live under the IRQ stack. */
	irq_dispatch_test_esf_addr = esf_addr;
	irq_dispatch_test_esf_spsr =
		(esf_addr != 0U) ? ((const struct arch_esf *)esf_addr)->spsr : 0U;
	if (arg != &irq_dispatch_test_cookie) {
		irq_dispatch_test_bad_arg = true;
	}
	irq_dispatch_test_count++;
}

static struct k_thread irq_dispatch_abort_victim;
static K_THREAD_STACK_DEFINE(irq_dispatch_abort_victim_stack, 2048);
static volatile uint32_t irq_dispatch_abort_isr_count;
static volatile bool irq_dispatch_abort_victim_started;
static volatile bool irq_dispatch_abort_victim_resumed;

static void irq_dispatch_abort_isr(const void *arg)
{
	ARG_UNUSED(arg);

	irq_dispatch_abort_isr_count++;
	k_thread_abort(&irq_dispatch_abort_victim);
}

static void irq_dispatch_abort_victim_entry(void *p1, void *p2, void *p3)
{
	uint32_t word = (IRQ_DISPATCH_ABORT_IRQ - 32U) / 32U;
	uint32_t bit = (IRQ_DISPATCH_ABORT_IRQ - 32U) % 32U;
	uint32_t iar;
	unsigned int key;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	irq_dispatch_abort_victim_started = true;

	/*
	 * This thread is aborted while holding the mask, so use the
	 * architecture lock instead of irq_lock(): on SMP the latter is a
	 * global lock and would remain owned by a dead thread. The SPI is
	 * routed to this PE, which makes a local mask sufficient to keep the
	 * pending interrupt from entering through the vector table.
	 */
	sys_write8(0U, GIC_DIST_BASE + 0x400U + IRQ_DISPATCH_ABORT_IRQ);
	sys_write64(read_mpidr_el1(),
		    GIC_DIST_BASE + 0x6000U + IRQ_DISPATCH_ABORT_IRQ * 8U);
	sys_write32(BIT(bit), GIC_DIST_BASE + 0x280U + (word + 1U) * 4U);
	irq_enable(IRQ_DISPATCH_ABORT_IRQ);

	key = arch_irq_lock();
	sys_write32(BIT(bit),
		    GIC_DIST_BASE + 0x200U + (word + 1U) * 4U);
	barrier_dsync_fence_full();
	barrier_isync_fence_full();
	iar = (uint32_t)(read_sysreg(ICC_IAR1_EL1) & 0xffffffU);
	z_arm64_irq_dispatch(iar);

	/*
	 * The dispatched ISR aborts this thread, so the dispatch path must
	 * switch away and never resume this code.
	 */
	irq_dispatch_abort_victim_resumed = true;
	arch_irq_unlock(key);
}

ZTEST(zvisor_sysreg, test_feature_ids_hide_unmanaged_context)
{
	struct arm64_vcpu_context ctx = {
		.pc = 0x1000U,
		.exit = {
			.type = ARM64_VCPU_EXIT_SYNC,
			.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
			       (3U << 20U) | (4U << 1U) | ARM64_ESR_SYSREG_ISS_READ,
		},
	};

	zassert_ok(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL));
	zassert_equal(ctx.pc, 0x1004U);
	zassert_equal(ctx.regs[0] & 0xffffU, 0x11U);
	zassert_equal(ctx.regs[0] & ~GENMASK64(27, 0), 0U);
	ctx.exit.esr &= ~ARM64_ESR_SYSREG_ISS_READ;
	zassert_equal(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL), -ENOTSUP);
	zassert_equal(ctx.pc, 0x1004U);
}

ZTEST(zvisor_sysreg, test_debug_reset_does_not_enable_host_debug)
{
	struct arm64_vcpu_context ctx = {
		.pc = 0x1000U,
		.exit = {
			.type = ARM64_VCPU_EXIT_SYNC,
			.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
			       (2U << 20U) | (2U << 17U) | (2U << 1U),
		},
	};

	ctx.regs[0] = BIT(12);
	zassert_ok(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL));
	ctx.regs[0] = BIT(15);
	zassert_equal(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL), -ENOTSUP);
	zassert_equal(ctx.pc, 0x1004U);
}

ZTEST(zvisor_sysreg, test_guest_sgi_targets_virtual_cpu)
{
	static struct gicv3_virt_state gic;
	static struct gicv3_virt_cpu_state gic_cpu;
	const uint64_t affinity = 0U;
	const struct arm64_vcpu_gic guest_gic = {
		.state = &gic,
		.cpu = 0U,
	};
	struct arm64_vcpu_context ctx = {
		.pc = 0x1000U,
		.exit = {
			.type = ARM64_VCPU_EXIT_SYNC,
			.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
			       (3U << 20U) | (5U << 17U) | (12U << 10U) | (11U << 1U),
		},
	};
	uint64_t value;

	zassert_ok(gicv3_virt_init(&gic, &gic_cpu, 1U, &affinity, 25U, UINT64_MAX));
	ctx.regs[0] = BIT64(0);
	zassert_ok(zvisor_arm64_sysreg_handle(&ctx, &guest_gic, NULL));
	zassert_equal(ctx.pc, 0x1004U);
	zassert_true(gicv3_virt_gicr_mmio_read(&gic, 0x10200U, sizeof(uint32_t), &value));
	zassert_equal(value, BIT(0));
}

ZTEST(zvisor_sysreg, test_debug_resources_are_reset_only)
{
	struct arm64_vcpu_context ctx = {
		.pc = 0x1000U,
		.exit = {
			.type = ARM64_VCPU_EXIT_SYNC,
			.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
			       (3U << 20U) | (5U << 1U) | ARM64_ESR_SYSREG_ISS_READ,
		},
	};
	const uint32_t op2s[] = {4U, 5U, 6U, 7U};
	uint32_t pc = 0x1004U;

	/* ID_AA64DFR0_EL1: DebugVer=6, one breakpoint and one watchpoint. */
	zassert_ok(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL));
	zassert_equal(ctx.pc, pc);
	zassert_equal(ctx.regs[0] & GENMASK64(3, 0), 6U);
	zassert_equal(FIELD_GET(GENMASK64(15, 12), ctx.regs[0]), 0U);
	zassert_equal(FIELD_GET(GENMASK64(23, 20), ctx.regs[0]), 0U);

	for (size_t i = 0U; i < ARRAY_SIZE(op2s); i++) {
		/* Reset write must not touch Host debug state. */
		ctx.pc = pc;
		ctx.exit.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
			       (2U << 20U) | (op2s[i] << 17U);
		ctx.regs[0] = 0U;
		zassert_ok(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL));
		zassert_equal(ctx.pc, pc + sizeof(uint32_t));

		/* Readback is the reset value. */
		ctx.exit.esr |= ARM64_ESR_SYSREG_ISS_READ;
		ctx.regs[0] = UINT64_MAX;
		zassert_ok(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL));
		zassert_equal(ctx.regs[0], 0U);
		zassert_equal(ctx.pc, pc + 2U * sizeof(uint32_t));

		/* Programming them is not mediated. */
		ctx.exit.esr &= ~ARM64_ESR_SYSREG_ISS_READ;
		ctx.regs[0] = BIT64(0);
		zassert_equal(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL), -ENOTSUP);
		zassert_equal(ctx.pc, pc + 2U * sizeof(uint32_t));
		pc += 2U * sizeof(uint32_t);
	}
}

ZTEST(zvisor_sysreg, test_debug_os_lock_registers)
{
	const struct {
		uint32_t crn;
		uint32_t crm;
		uint32_t op2;
		bool read;
	} regs[] = {
		{1U, 0U, 4U, false}, /* OSLAR_EL1 */
		{1U, 1U, 4U, true},  /* OSLSR_EL1 */
		{1U, 3U, 4U, true},  /* OSDLR_EL1 */
		{1U, 3U, 4U, false}, /* OSDLR_EL1 */
	};
	struct arm64_vcpu_context ctx = {
		.pc = 0x1000U,
		.exit = {
			.type = ARM64_VCPU_EXIT_SYNC,
		},
	};
	uint32_t pc = 0x1000U;

	for (size_t i = 0U; i < ARRAY_SIZE(regs); i++) {
		ctx.pc = pc;
		ctx.exit.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
			       (2U << 20U) | (regs[i].op2 << 17U) |
			       (regs[i].crn << 10U) | (regs[i].crm << 1U) |
			       (regs[i].read ? ARM64_ESR_SYSREG_ISS_READ : 0U);
		ctx.regs[0] = 0U;
		zassert_ok(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL));
		zassert_equal(ctx.pc, pc + sizeof(uint32_t));
		if (regs[i].read) {
			zassert_equal(ctx.regs[0], 0U);
		}
		pc += sizeof(uint32_t);
	}

	/* Unsupported access directions are rejected without advancing the PC. */
	ctx.pc = pc;
	ctx.exit.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
		       (2U << 20U) | (4U << 17U) | (1U << 10U) |
		       ARM64_ESR_SYSREG_ISS_READ;
	zassert_equal(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL), -ENOTSUP);
	ctx.exit.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
		       (2U << 20U) | (4U << 17U) | (1U << 10U) | (1U << 1U);
	zassert_equal(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL), -ENOTSUP);
	ctx.regs[0] = BIT64(0);
	ctx.exit.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
		       (2U << 20U) | (4U << 17U) | (1U << 10U);
	zassert_equal(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL), -ENOTSUP);
	zassert_equal(ctx.pc, pc);

	/* OSDLR_EL1 can only be set to its unlocked reset value. */
	ctx.pc = pc;
	ctx.exit.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
		       (2U << 20U) | (4U << 17U) | (1U << 10U) | (3U << 1U);
	ctx.regs[0] = BIT64(0);
	zassert_equal(zvisor_arm64_sysreg_handle(&ctx, NULL, NULL), -ENOTSUP);
	zassert_equal(ctx.pc, pc);
}

ZTEST(zvisor_sysreg, test_sgi_pc_overflow_has_no_side_effect)
{
	static struct gicv3_virt_state gic;
	static struct gicv3_virt_cpu_state gic_cpu;
	static const uint64_t affinity;
	const struct arm64_vcpu_gic guest_gic = {
		.state = &gic,
		.cpu = 0U,
	};
	struct arm64_vcpu_context ctx = {
		.pc = UINT64_MAX - 3U,
		.exit = {
			.type = ARM64_VCPU_EXIT_SYNC,
			.esr = ((uint64_t)ARM64_ESR_EC_SYS64 << 26U) |
			       (3U << 20U) | (5U << 17U) | (12U << 10U) | (11U << 1U),
		},
	};
	uint64_t value;

	zassert_ok(gicv3_virt_init(&gic, &gic_cpu, 1U, &affinity, 25U, UINT64_MAX));
	ctx.regs[0] = BIT64(24) | BIT64(0);
	zassert_equal(zvisor_arm64_sysreg_handle(&ctx, &guest_gic, NULL), -ERANGE);
	zassert_equal(ctx.pc, UINT64_MAX - 3U);
	zassert_true(gicv3_virt_gicr_mmio_read(&gic, 0x10200U,
					       sizeof(uint32_t), &value));
	zassert_equal(value, 0U);

	/* The same write succeeds once the PC can advance. */
	ctx.pc = 0x1000U;
	zassert_ok(zvisor_arm64_sysreg_handle(&ctx, &guest_gic, NULL));
	zassert_equal(ctx.pc, 0x1004U);
	zassert_true(gicv3_virt_gicr_mmio_read(&gic, 0x10200U,
					       sizeof(uint32_t), &value));
	zassert_equal(value, BIT(1));
}

ZTEST(zvisor_sysreg, test_irq_dispatch_returns_with_caller_state)
{
	uint32_t nested = arch_curr_cpu()->nested;
	uint32_t word = (IRQ_DISPATCH_TEST_IRQ - 32U) / 32U;
	uint32_t bit = (IRQ_DISPATCH_TEST_IRQ - 32U) % 32U;
	uint64_t expected_spsr;
	uint64_t esf_spsr;
	uintptr_t esf_addr;
	uint32_t iar;
	unsigned int key;

	irq_dispatch_test_count = 0U;
	irq_dispatch_test_bad_arg = false;
	irq_dispatch_test_esf_addr = 0U;
	irq_dispatch_test_esf_spsr = 0U;
	IRQ_CONNECT(IRQ_DISPATCH_TEST_IRQ, 0, irq_dispatch_test_isr,
		    &irq_dispatch_test_cookie, 0);
	irq_enable(IRQ_DISPATCH_TEST_IRQ);

	/* Route the otherwise unused SPI to this PE at the highest priority. */
	sys_write8(0U, GIC_DIST_BASE + 0x400U + IRQ_DISPATCH_TEST_IRQ);
	sys_write64(read_mpidr_el1(),
		    GIC_DIST_BASE + 0x6000U + IRQ_DISPATCH_TEST_IRQ * 8U);
	sys_write32(BIT(bit), GIC_DIST_BASE + 0x100U + (word + 1U) * 4U);

	key = irq_lock();
	sys_write32(BIT(bit), GIC_DIST_BASE + 0x200U + (word + 1U) * 4U);
	barrier_dsync_fence_full();
	barrier_isync_fence_full();
	zassert_not_equal(
		sys_read32(GIC_DIST_BASE + 0x200U + (word + 1U) * 4U) & BIT(bit),
		0U, "SPI %u is not pending", IRQ_DISPATCH_TEST_IRQ);
	iar = (uint32_t)(read_sysreg(ICC_IAR1_EL1) & 0xffffffU);
	zassert_equal(iar, IRQ_DISPATCH_TEST_IRQ,
		      "physical acknowledgment returned %u", iar);

	zassert_equal(arch_curr_cpu()->nested, 0U,
		      "dispatch test requires thread context");
	expected_spsr = read_currentel() | read_sysreg(SPSel) |
			(read_daif() & 0x3c0U);

	/* The dispatched ISR performs the real EOI. */
	z_arm64_irq_dispatch(iar);

	esf_addr = irq_dispatch_test_esf_addr;
	esf_spsr = irq_dispatch_test_esf_spsr;
	zassert_not_equal(esf_addr, 0U,
			  "no synthesized arch_esf was published");
	zassert_equal(esf_spsr & 0xfU, expected_spsr & 0xfU,
		      "synthesized SPSR mode 0x%x, expected 0x%x",
		      (uint32_t)(esf_spsr & 0xfU),
		      (uint32_t)(expected_spsr & 0xfU));
	zassert_equal(esf_spsr & 0x3c0U, expected_spsr & 0x3c0U,
		      "synthesized SPSR lost the caller DAIF state");
	zassert_equal(
		sys_read32(GIC_DIST_BASE + 0x300U + (word + 1U) * 4U) & BIT(bit),
		0U, "EOI left SPI %u active", IRQ_DISPATCH_TEST_IRQ);
	zassert_equal(
		sys_read32(GIC_DIST_BASE + 0x200U + (word + 1U) * 4U) & BIT(bit),
		0U, "EOI left SPI %u pending", IRQ_DISPATCH_TEST_IRQ);
	irq_unlock(key);

	irq_disable(IRQ_DISPATCH_TEST_IRQ);
	zassert_equal(irq_dispatch_test_count, 1U,
		      "registered ISR did not run exactly once");
	zassert_false(irq_dispatch_test_bad_arg,
		      "registered ISR received the wrong argument");
	zassert_equal(arch_curr_cpu()->nested, nested,
		      "nested counter was not restored");
}

ZTEST(zvisor_sysreg, test_irq_dispatch_does_not_resume_aborted_thread)
{
	k_tid_t self = k_current_get();
	int ret;

	irq_dispatch_abort_isr_count = 0U;
	irq_dispatch_abort_victim_started = false;
	irq_dispatch_abort_victim_resumed = false;

	IRQ_CONNECT(IRQ_DISPATCH_ABORT_IRQ, 0, irq_dispatch_abort_isr, NULL, 0);
	irq_disable(IRQ_DISPATCH_ABORT_IRQ);

	/*
	 * The victim has a lower priority than this cooperative test thread,
	 * so it only runs once k_thread_join() blocks. Its own ISR then
	 * aborts it from inside z_arm64_irq_dispatch().
	 */
	k_thread_create(&irq_dispatch_abort_victim,
			irq_dispatch_abort_victim_stack,
			K_THREAD_STACK_SIZEOF(irq_dispatch_abort_victim_stack),
			irq_dispatch_abort_victim_entry, NULL, NULL, NULL,
			K_PRIO_PREEMPT(0), 0, K_NO_WAIT);
	(void)k_thread_name_set(&irq_dispatch_abort_victim,
				"irq_dispatch_victim");

	ret = k_thread_join(&irq_dispatch_abort_victim, K_FOREVER);
	zassert_ok(ret, "k_thread_join() failed: %d", ret);
	zassert_true(irq_dispatch_abort_victim_started,
		     "the victim thread never ran");
	zassert_false(irq_dispatch_abort_victim_resumed,
		      "z_arm64_irq_dispatch() returned to the aborted thread");
	zassert_equal(irq_dispatch_abort_isr_count, 1U,
		      "the test ISR ran %u times", irq_dispatch_abort_isr_count);
	zassert_equal(k_current_get(), self,
		      "control did not return to the test thread");

	irq_disable(IRQ_DISPATCH_ABORT_IRQ);
}

ZTEST_SUITE(zvisor_sysreg, NULL, NULL, NULL, NULL, NULL);
