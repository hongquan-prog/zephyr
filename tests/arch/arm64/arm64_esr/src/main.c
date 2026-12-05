/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/arm64/esr.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/ztest.h>

BUILD_ASSERT(ARM64_ESR_WFX_ISS_TI == 0x00000001U);

BUILD_ASSERT(ARM64_ESR_DABT_ISS_WNR == 0x00000040U);
BUILD_ASSERT(ARM64_ESR_DABT_ISS_SF == 0x00008000U);
BUILD_ASSERT(ARM64_ESR_DABT_ISS_SRT_SHIFT == 16U);
BUILD_ASSERT(ARM64_ESR_DABT_ISS_SRT_MASK == 0x001f0000U);
BUILD_ASSERT(ARM64_ESR_DABT_ISS_SSE == 0x00200000U);
BUILD_ASSERT(ARM64_ESR_DABT_ISS_SAS_SHIFT == 22U);
BUILD_ASSERT(ARM64_ESR_DABT_ISS_SAS_MASK == 0x00c00000U);
BUILD_ASSERT(ARM64_ESR_DABT_ISS_ISV == 0x01000000U);

BUILD_ASSERT(ARM64_ESR_SYSREG_ISS_READ == 0x000001U);
BUILD_ASSERT(ARM64_ESR_SYSREG_ISS_CRM_MASK == 0x00001eU);
BUILD_ASSERT(ARM64_ESR_SYSREG_ISS_RT_MASK == 0x0003e0U);
BUILD_ASSERT(ARM64_ESR_SYSREG_ISS_CRN_MASK == 0x003c00U);
BUILD_ASSERT(ARM64_ESR_SYSREG_ISS_OP1_MASK == 0x01c000U);
BUILD_ASSERT(ARM64_ESR_SYSREG_ISS_OP2_MASK == 0x0e0000U);
BUILD_ASSERT(ARM64_ESR_SYSREG_ISS_OP0_MASK == 0x300000U);

BUILD_ASSERT(ARM64_HPFAR_FIPA_MASK == 0x000000fffffffff0ULL);
BUILD_ASSERT(ARM64_IPA_FIPA_SHIFT == 12U);
BUILD_ASSERT(ARM64_IPA_OFFSET_MASK == 0x0000000000000fffULL);

ZTEST(arm64_esr, test_ec_and_iss_decode)
{
	static const struct {
		uint32_t value;
		uint32_t expected;
	} exception_classes[] = {
		{ ARM64_ESR_EC_WFX, 0x01U },
		{ ARM64_ESR_EC_FP_ASIMD, 0x07U },
		{ ARM64_ESR_EC_PAUTH, 0x09U },
		{ ARM64_ESR_EC_SVC64, 0x15U },
		{ ARM64_ESR_EC_HVC64, 0x16U },
		{ ARM64_ESR_EC_SMC64, 0x17U },
		{ ARM64_ESR_EC_SYS64, 0x18U },
		{ ARM64_ESR_EC_SVE, 0x19U },
		{ ARM64_ESR_EC_SME, 0x1dU },
		{ ARM64_ESR_EC_IABT_LOWER, 0x20U },
		{ ARM64_ESR_EC_DABT_LOWER, 0x24U },
	};
	const uint32_t iss = 0x123456U;

	for (size_t idx = 0U; idx < ARRAY_SIZE(exception_classes); idx++) {
		uint64_t esr = ((uint64_t)exception_classes[idx].expected << 26U) | iss;

		zassert_equal(exception_classes[idx].value,
			      exception_classes[idx].expected);
		zassert_equal(GET_ESR_EC(esr), exception_classes[idx].expected);
		zassert_equal(GET_ESR_ISS(esr), iss);
	}
}

ZTEST(arm64_esr, test_data_abort_iss_decode)
{
	const uint32_t signed_load_iss =
		ARM64_ESR_DABT_ISS_ISV |
		FIELD_PREP(ARM64_ESR_DABT_ISS_SAS_MASK, 2U) |
		ARM64_ESR_DABT_ISS_SSE |
		FIELD_PREP(ARM64_ESR_DABT_ISS_SRT_MASK, 17U) |
		ARM64_ESR_DABT_ISS_SF;
	const uint32_t store_iss =
		ARM64_ESR_DABT_ISS_ISV |
		FIELD_PREP(ARM64_ESR_DABT_ISS_SAS_MASK, 2U) |
		FIELD_PREP(ARM64_ESR_DABT_ISS_SRT_MASK, 31U) |
		ARM64_ESR_DABT_ISS_WNR;
	const uint64_t esr =
		((uint64_t)ARM64_ESR_EC_DABT_LOWER << ESR_EC_SHIFT) |
		signed_load_iss;

	zassert_equal(signed_load_iss, 0x01b18000U);
	zassert_true((signed_load_iss & ARM64_ESR_DABT_ISS_ISV) != 0U);
	zassert_equal(FIELD_GET(ARM64_ESR_DABT_ISS_SAS_MASK,
				signed_load_iss), 2U);
	zassert_true((signed_load_iss & ARM64_ESR_DABT_ISS_SSE) != 0U);
	zassert_equal(FIELD_GET(ARM64_ESR_DABT_ISS_SRT_MASK,
				signed_load_iss), 17U);
	zassert_true((signed_load_iss & ARM64_ESR_DABT_ISS_SF) != 0U);
	zassert_false((signed_load_iss & ARM64_ESR_DABT_ISS_WNR) != 0U);
	zassert_equal(GET_ESR_EC(esr), ARM64_ESR_EC_DABT_LOWER);
	zassert_equal(GET_ESR_ISS(esr), signed_load_iss);

	zassert_equal(store_iss, 0x019f0040U);
	zassert_equal(FIELD_GET(ARM64_ESR_DABT_ISS_SAS_MASK, store_iss), 2U);
	zassert_equal(FIELD_GET(ARM64_ESR_DABT_ISS_SRT_MASK, store_iss), 31U);
	zassert_false((store_iss & ARM64_ESR_DABT_ISS_SSE) != 0U);
	zassert_false((store_iss & ARM64_ESR_DABT_ISS_SF) != 0U);
	zassert_true((store_iss & ARM64_ESR_DABT_ISS_WNR) != 0U);
}

ZTEST(arm64_esr, test_wfx_and_sysreg_iss_decode)
{
	const uint32_t sysreg_iss =
		FIELD_PREP(ARM64_ESR_SYSREG_ISS_OP0_MASK, 3U) |
		FIELD_PREP(ARM64_ESR_SYSREG_ISS_OP2_MASK, 6U) |
		FIELD_PREP(ARM64_ESR_SYSREG_ISS_OP1_MASK, 5U) |
		FIELD_PREP(ARM64_ESR_SYSREG_ISS_CRN_MASK, 12U) |
		FIELD_PREP(ARM64_ESR_SYSREG_ISS_RT_MASK, 29U) |
		FIELD_PREP(ARM64_ESR_SYSREG_ISS_CRM_MASK, 11U) |
		ARM64_ESR_SYSREG_ISS_READ;

	zassert_equal(sysreg_iss, 0x003d73b7U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_OP0_MASK, sysreg_iss), 3U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_OP2_MASK, sysreg_iss), 6U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_OP1_MASK, sysreg_iss), 5U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_CRN_MASK, sysreg_iss), 12U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_RT_MASK, sysreg_iss), 29U);
	zassert_equal(FIELD_GET(ARM64_ESR_SYSREG_ISS_CRM_MASK, sysreg_iss), 11U);
	zassert_true((sysreg_iss & ARM64_ESR_SYSREG_ISS_READ) != 0U);
}

ZTEST(arm64_esr, test_fault_ipa)
{
	const uint64_t hpfar = 0xffffff123456789fULL;
	const uint64_t far = 0xfffffffffffffabcULL;
	const uint64_t max_fipa_hpfar = 0x000000fffffffff0ULL;

	zassert_equal(arm64_esr_fault_ipa(0U, 0U), 0U);
	zassert_equal(arm64_esr_fault_ipa(hpfar, far), 0x123456789abcULL);
	zassert_equal(arm64_esr_fault_ipa(max_fipa_hpfar, 0xffffffffffffffffULL),
		      0x0000ffffffffffffULL);
}

ZTEST_SUITE(arm64_esr, NULL, NULL, NULL, NULL, NULL);
