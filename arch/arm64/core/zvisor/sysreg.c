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

#include "arm64.h"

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

static int id_register(uint32_t crm, uint32_t op2, uint64_t *value)
{
	*value = 0ULL;
	if (crm == 4U && op2 == 0U) {
		/* EL0/EL1 are AArch64-only; retain FP/SIMD and the GIC interface. */
		*value = (read_sysreg(id_aa64pfr0_el1) & GENMASK64(27, 16)) | 0x11ULL;
	} else if (crm == 5U && op2 == 0U) {
		/*
		 * Debug architecture 6: no PMU or trace service, one breakpoint
		 * and one watchpoint, both mediated as reset-only registers.
		 */
		*value = 6ULL;
	} else if (crm == 6U && op2 == 0U) {
		*value = read_sysreg(id_aa64isar0_el1) & ~GENMASK64(63, 60);
	} else if (crm == 6U && op2 == 1U) {
		/* Pointer authentication key registers are not context-switched. */
		*value = read_sysreg(id_aa64isar1_el1) &
			 ~(GENMASK64(11, 4) | GENMASK64(31, 24));
	} else if (crm == 7U && op2 == 0U) {
		*value = read_sysreg(id_aa64mmfr0_el1);
	} else if (crm < 1U || crm > 7U) {
		return -ENOTSUP;
	}
	/* Unimplemented ID registers in crm 1..7 read as zero. */
	return 0;
}

int zvisor_arm64_sysreg_handle(struct arm64_vcpu_context *ctx,
			       const struct arm64_vcpu_gic *gic,
			       uint64_t *wake_cpus)
{
	struct arm64_sysreg_trap trap;
	uint64_t value;
	int ret;

	if (wake_cpus != NULL) {
		*wake_cpus = 0ULL;
	}
	if (ctx == NULL) {
		return -EINVAL;
	}
	if (ctx->exit.type != ARM64_VCPU_EXIT_SYNC ||
	    GET_ESR_EC(ctx->exit.esr) != ARM64_ESR_EC_SYS64) {
		return -ENOTSUP;
	}
	/* Reject early when PC cannot advance, before any emulation side effect. */
	if (ctx->pc > UINT64_MAX - sizeof(uint32_t)) {
		return -ERANGE;
	}
	arm64_sysreg_decode(ctx->exit.esr, &trap);
	value = ((size_t)trap.rt < ARRAY_SIZE(ctx->regs)) ? ctx->regs[trap.rt] : 0ULL;
	if (trap.op0 == 3U && trap.op1 == 0U && trap.crn == 0U && trap.read) {
		ret = id_register(trap.crm, trap.op2, &value);
		if (ret != 0) {
			return ret;
		}
	} else if (trap.key == arm64_sysreg_key(2U, 0U, 0U, 2U, 2U)) {
		/* MDSCR_EL1: accept the reset operation that disables EL0 DCC. */
		if (!trap.read && (value & ~BIT64(12)) != 0ULL) {
			return -ENOTSUP;
		}
		value = BIT64(12);
	} else if (trap.op0 == 2U && trap.op1 == 0U && trap.crn == 0U &&
		   trap.crm == 0U &&
		   (trap.op2 == 4U || trap.op2 == 5U || trap.op2 == 6U ||
		    trap.op2 == 7U)) {
		/*
		 * The advertised breakpoint and watchpoint may only be reset;
		 * accepting other values would program the Host debug unit.
		 */
		if (!trap.read && value != 0ULL) {
			return -ENOTSUP;
		}
		value = 0ULL;
	} else if (trap.key == arm64_sysreg_key(2U, 0U, 1U, 0U, 4U) && !trap.read &&
		   value == 0ULL) {
		/* OSLAR_EL1: the virtual debug interface is never OS-locked. */
	} else if (trap.key == arm64_sysreg_key(2U, 0U, 1U, 1U, 4U) && trap.read) {
		value = 0ULL;
	} else if (trap.key == arm64_sysreg_key(2U, 0U, 1U, 3U, 4U)) {
		/* OSDLR_EL1: OS double lock is implemented and always unlocked. */
		if (!trap.read && value != 0ULL) {
			return -ENOTSUP;
		}
		value = 0ULL;
	} else if (trap.key == arm64_sysreg_key(3U, 0U, 12U, 11U, 5U) &&
		   !trap.read && gic != NULL && gic->state != NULL) {
		uint64_t targets = gicv3_virt_send_sgi(gic->state, gic->cpu, value);

		if (wake_cpus != NULL) {
			*wake_cpus = targets;
		}
	} else if (trap.key == arm64_sysreg_key(3U, 0U, 12U, 11U, 6U) ||
		   trap.key == arm64_sysreg_key(3U, 0U, 12U, 11U, 7U)) {
		/* ASGI1R/SGI0R are RAZ/WI: Group 0 is outside the contract. */
		value = 0ULL;
	} else {
		return -ENOTSUP;
	}
	if (trap.read && ((size_t)trap.rt < ARRAY_SIZE(ctx->regs))) {
		ctx->regs[trap.rt] = value;
	}
	ctx->pc += sizeof(uint32_t);
	return 0;
}
