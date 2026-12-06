/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/esr.h>

#include "arm64.h"

int zvisor_arm64_trap_decode(struct arm64_vcpu_context *ctx,
			     enum zvisor_arm64_mmio_result mmio,
			     enum zvisor_exit_reason *reason)
{
	*reason = ZVISOR_EXIT_ARCH_FAULT;

	switch (ctx->exit.type) {
	case ARM64_VCPU_EXIT_IRQ:
	case ARM64_VCPU_EXIT_FIQ:
		*reason = ZVISOR_EXIT_IRQ;
		break;
	case ARM64_VCPU_EXIT_SYNC:
		if (GET_ESR_EC(ctx->exit.esr) == ARM64_ESR_EC_WFX) {
			if (ctx->pc > UINT64_MAX - sizeof(uint32_t)) {
				return -ERANGE;
			}

			*reason = ((GET_ESR_ISS(ctx->exit.esr) &
				    ARM64_ESR_WFX_ISS_TI) != 0U) ?
				  ZVISOR_EXIT_WAIT_EVENT : ZVISOR_EXIT_WAIT;
			ctx->pc += sizeof(uint32_t);
		} else if (GET_ESR_EC(ctx->exit.esr) == ARM64_ESR_EC_DABT_LOWER) {
			*reason =
				mmio == ZVISOR_ARM64_MMIO_FAILED ?
				ZVISOR_EXIT_UNHANDLED_MMIO :
				ZVISOR_EXIT_ADDRESS_FAULT;
		} else {
			/* Unhandled synchronous traps remain ZVISOR_EXIT_ARCH_FAULT. */
		}
		break;
	case ARM64_VCPU_EXIT_SERROR:
	default:
		break;
	}

	return 0;
}

#define CNTP_CVAL_EL0_SYSREG_OP0	3U
#define CNTP_CVAL_EL0_SYSREG_OP1	3U
#define CNTP_CVAL_EL0_SYSREG_CRN	14U
#define CNTP_CVAL_EL0_SYSREG_CRM	2U
#define CNTP_CVAL_EL0_SYSREG_OP2	2U

static bool is_cntp_cval_el0_write(uint64_t esr, uint32_t *rt)
{
	uint64_t iss = GET_ESR_ISS(esr);

	if ((iss & ARM64_ESR_SYSREG_ISS_READ) != 0U ||
	    FIELD_GET(ARM64_ESR_SYSREG_ISS_OP0_MASK, iss) != CNTP_CVAL_EL0_SYSREG_OP0 ||
	    FIELD_GET(ARM64_ESR_SYSREG_ISS_OP1_MASK, iss) != CNTP_CVAL_EL0_SYSREG_OP1 ||
	    FIELD_GET(ARM64_ESR_SYSREG_ISS_CRN_MASK, iss) != CNTP_CVAL_EL0_SYSREG_CRN ||
	    FIELD_GET(ARM64_ESR_SYSREG_ISS_CRM_MASK, iss) != CNTP_CVAL_EL0_SYSREG_CRM ||
	    FIELD_GET(ARM64_ESR_SYSREG_ISS_OP2_MASK, iss) != CNTP_CVAL_EL0_SYSREG_OP2) {
		return false;
	}

	*rt = (uint32_t)FIELD_GET(ARM64_ESR_SYSREG_ISS_RT_MASK, iss);
	return true;
}

int zvisor_arm64_bootstrap_timer_exit(struct arm64_vcpu_context *ctx, bool *pending)
{
	uint32_t rt;

	if (ctx == NULL || pending == NULL) {
		return -EINVAL;
	}

	if (!*pending) {
		return -EALREADY;
	}

	if (ctx->exit.type != ARM64_VCPU_EXIT_SYNC ||
	    GET_ESR_EC(ctx->exit.esr) != ARM64_ESR_EC_SYS64 ||
	    !is_cntp_cval_el0_write(ctx->exit.esr, &rt) ||
	    (size_t)rt >= ARRAY_SIZE(ctx->regs) ||
	    ctx->regs[rt] != UINT64_MAX) {
		return -ENOTSUP;
	}

	if (ctx->pc > (UINT64_MAX - sizeof(uint32_t))) {
		return -ERANGE;
	}

	ctx->pc += sizeof(uint32_t);
	*pending = false;

	return 0;
}
