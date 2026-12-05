/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_ARM64_ESR_H_
#define ZEPHYR_INCLUDE_ARCH_ARM64_ESR_H_

#include <zephyr/sys/util_macro.h>

#if defined(_ASMLANGUAGE)
#define ARM64_ESR_EC_VAL(val)		val
#else
#define ARM64_ESR_EC_VAL(val)		val##U
#endif

#define ARM64_ESR_EC_WIDTH		6

#define ARM64_ESR_EC_WFX		ARM64_ESR_EC_VAL(0x01)
#define ARM64_ESR_EC_FP_ASIMD		ARM64_ESR_EC_VAL(0x07)
#define ARM64_ESR_EC_PAUTH		ARM64_ESR_EC_VAL(0x09)
#define ARM64_ESR_EC_SVC64		ARM64_ESR_EC_VAL(0x15)
#define ARM64_ESR_EC_HVC64		ARM64_ESR_EC_VAL(0x16)
#define ARM64_ESR_EC_SMC64		ARM64_ESR_EC_VAL(0x17)
#define ARM64_ESR_EC_SYS64		ARM64_ESR_EC_VAL(0x18)
#define ARM64_ESR_EC_SVE		ARM64_ESR_EC_VAL(0x19)
#define ARM64_ESR_EC_SME		ARM64_ESR_EC_VAL(0x1d)
#define ARM64_ESR_EC_IABT_LOWER		ARM64_ESR_EC_VAL(0x20)
#define ARM64_ESR_EC_DABT_LOWER		ARM64_ESR_EC_VAL(0x24)

#ifndef _ASMLANGUAGE

#include <zephyr/types.h>
#include <zephyr/sys/util.h>

#define ARM64_ESR_WFX_ISS_TI		BIT(0)

#define ARM64_ESR_DABT_ISS_WNR		BIT(6)
/*
 * Decode the following instruction syndrome fields only when ISV is set.
 */
#define ARM64_ESR_DABT_ISS_SF		BIT(15)
#define ARM64_ESR_DABT_ISS_SRT_SHIFT	16U
#define ARM64_ESR_DABT_ISS_SRT_MASK	GENMASK(20, 16)
#define ARM64_ESR_DABT_ISS_SSE		BIT(21)
#define ARM64_ESR_DABT_ISS_SAS_SHIFT	22U
#define ARM64_ESR_DABT_ISS_SAS_MASK	GENMASK(23, 22)
#define ARM64_ESR_DABT_ISS_ISV		BIT(24)

#define ARM64_ESR_SYSREG_ISS_READ	BIT(0)
#define ARM64_ESR_SYSREG_ISS_CRM_MASK	GENMASK(4, 1)
#define ARM64_ESR_SYSREG_ISS_RT_MASK	GENMASK(9, 5)
#define ARM64_ESR_SYSREG_ISS_CRN_MASK	GENMASK(13, 10)
#define ARM64_ESR_SYSREG_ISS_OP1_MASK	GENMASK(16, 14)
#define ARM64_ESR_SYSREG_ISS_OP2_MASK	GENMASK(19, 17)
#define ARM64_ESR_SYSREG_ISS_OP0_MASK	GENMASK(21, 20)

#define ARM64_HPFAR_FIPA_MASK		GENMASK64(39, 4)
#define ARM64_IPA_FIPA_SHIFT		12U
#define ARM64_IPA_OFFSET_MASK		GENMASK64(11, 0)

static inline uint64_t arm64_esr_fault_ipa(uint64_t hpfar, uint64_t far)
{
	uint64_t fipa = FIELD_GET(ARM64_HPFAR_FIPA_MASK, hpfar);
	uint64_t offset = far & ARM64_IPA_OFFSET_MASK;

	return (fipa << ARM64_IPA_FIPA_SHIFT) | offset;
}

#endif /* !_ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_ESR_H_ */
