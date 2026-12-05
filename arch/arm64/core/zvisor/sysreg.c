/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/esr.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>

#include "switch.h"

#define ARM64_SYSREG_KEY(op0, op1, crn, crm, op2) \
	(((uint32_t)(op0) << 14U) | ((uint32_t)(op1) << 11U) | \
	 ((uint32_t)(crn) << 7U) | ((uint32_t)(crm) << 3U) | (uint32_t)(op2))

static inline uint32_t arm64_sysreg_key(uint32_t op0, uint32_t op1, uint32_t crn,
					uint32_t crm, uint32_t op2)
{
	return (op0 << 14U) | (op1 << 11U) | (crn << 7U) | (crm << 3U) | op2;
}

struct arm64_sysreg_trap {
	uint32_t op0;
	uint32_t op1;
	uint32_t op2;
	uint32_t crn;
	uint32_t crm;
	uint32_t rt;
	uint32_t key;
	bool read;
};

static void arm64_sysreg_decode(uint64_t esr, struct arm64_sysreg_trap *trap)
{
	uint64_t iss = GET_ESR_ISS(esr);

	trap->op0 = (uint32_t)FIELD_GET(ARM64_ESR_SYSREG_ISS_OP0_MASK, iss);
	trap->op1 = (uint32_t)FIELD_GET(ARM64_ESR_SYSREG_ISS_OP1_MASK, iss);
	trap->op2 = (uint32_t)FIELD_GET(ARM64_ESR_SYSREG_ISS_OP2_MASK, iss);
	trap->crn = (uint32_t)FIELD_GET(ARM64_ESR_SYSREG_ISS_CRN_MASK, iss);
	trap->crm = (uint32_t)FIELD_GET(ARM64_ESR_SYSREG_ISS_CRM_MASK, iss);
	trap->rt = (uint32_t)FIELD_GET(ARM64_ESR_SYSREG_ISS_RT_MASK, iss);
	trap->key = arm64_sysreg_key(trap->op0, trap->op1, trap->crn,
				     trap->crm, trap->op2);
	trap->read = (iss & ARM64_ESR_SYSREG_ISS_READ) != 0ULL;
}

static int gic_common_register(uint32_t key, enum gicv3_virt_sysreg *reg)
{
	switch (key) {
	case ARM64_SYSREG_KEY(3, 0, 12, 12, 5):
		*reg = GICV3_VIRT_SYSREG_ICC_SRE;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 12, 4):
		*reg = GICV3_VIRT_SYSREG_ICC_CTLR;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 4, 6, 0):
		*reg = GICV3_VIRT_SYSREG_ICC_PMR;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 11, 3):
		*reg = GICV3_VIRT_SYSREG_ICC_RPR;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 8, 3):
		*reg = GICV3_VIRT_SYSREG_ICC_BPR0;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 12, 3):
		*reg = GICV3_VIRT_SYSREG_ICC_BPR1;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 12, 6):
		*reg = GICV3_VIRT_SYSREG_ICC_IGRPEN0;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 12, 7):
		*reg = GICV3_VIRT_SYSREG_ICC_IGRPEN1;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 8, 4):
		*reg = GICV3_VIRT_SYSREG_ICC_AP0R0;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 8, 5):
		*reg = GICV3_VIRT_SYSREG_ICC_AP0R1;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 8, 6):
		*reg = GICV3_VIRT_SYSREG_ICC_AP0R2;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 8, 7):
		*reg = GICV3_VIRT_SYSREG_ICC_AP0R3;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 9, 0):
		*reg = GICV3_VIRT_SYSREG_ICC_AP1R0;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 9, 1):
		*reg = GICV3_VIRT_SYSREG_ICC_AP1R1;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 9, 2):
		*reg = GICV3_VIRT_SYSREG_ICC_AP1R2;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 9, 3):
		*reg = GICV3_VIRT_SYSREG_ICC_AP1R3;
		return 0;
	case ARM64_SYSREG_KEY(3, 0, 12, 11, 1):
		*reg = GICV3_VIRT_SYSREG_ICC_DIR;
		return 0;
	default:
		return -ENOENT;
	}
}

int arm64_gic_sysreg_handle(struct arm64_vcpu_context *ctx,
			    const struct arm64_vcpu_gic *gic)
{
	struct arm64_sysreg_trap trap;
	enum gicv3_virt_sysreg reg;
	uint64_t value;
	int ret;

	/*
	 * ESR_EL2 still holds the previous synchronous exception on an
	 * asynchronous exit.  Decoding it again would skip the Guest instruction
	 * at the new PC and can livelock a guest under an interrupt storm.
	 */
	if (ctx == NULL || ctx->exit.type != ARM64_VCPU_EXIT_SYNC ||
	    GET_ESR_EC(ctx->exit.esr) != ARM64_ESR_EC_SYS64) {
		return 0;
	}
	arm64_sysreg_decode(ctx->exit.esr, &trap);

	if (gic_common_register(trap.key, &reg) != 0) {
		return 0;
	}
	if (gic == NULL || gic->state == NULL) {
		return -ENOTSUP;
	}
	if (ctx->pc > UINT64_MAX - sizeof(uint32_t)) {
		return -ERANGE;
	}
	value = ((size_t)trap.rt < ARRAY_SIZE(ctx->regs)) ? ctx->regs[trap.rt] : 0ULL;
	ret = trap.read ? gicv3_virt_sysreg_read(gic->state, gic->cpu, reg,
						 &value) :
			  gicv3_virt_sysreg_write(gic->state, gic->cpu, reg,
						  value);
	if (ret != 0) {
		return ret;
	}
	if (trap.read && ((size_t)trap.rt < ARRAY_SIZE(ctx->regs))) {
		ctx->regs[trap.rt] = value;
	}
	ctx->pc += sizeof(uint32_t);
	return 1;
}
