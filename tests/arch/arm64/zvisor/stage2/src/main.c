/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/ztest.h>
#include "stage2.h"

#define TEST_STAGE2_MAX_TABLES 16U

ARM64_STAGE2_DEFINE(stage2, TEST_STAGE2_MAX_TABLES);

static void stage2_before(void *fixture)
{
	ARG_UNUSED(fixture);
	arm64_stage2_clear(&stage2);
}

ZTEST(arm64_stage2, test_begin_requires_a_nonzero_vmid)
{
	uint8_t vmid_bits;

	zassert_equal(GET_EL(read_currentel()), MODE_EL2);
	zassert_equal(arm64_stage2_begin(&stage2, 0U), -EINVAL);
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_equal(stage2.vmid, 1U);
	zassert_equal(stage2.table_used, ARM64_STAGE2_ROOT_TABLES);
	zassert_false(stage2.finished);
	zassert_equal(arm64_stage2_begin(&stage2, 2U), -EALREADY);
	arm64_stage2_clear(&stage2);

	vmid_bits = arm64_vmid_bits();
	zassert_true(vmid_bits == 8U || vmid_bits == 16U);
	if (vmid_bits == 8U) {
		zassert_equal(arm64_stage2_begin(&stage2, UINT8_MAX + 1U),
			      -ERANGE);
	}
}

ZTEST(arm64_stage2, test_root_tables_are_contiguous_and_aligned)
{
	uint64_t *root = stage2.tables[0];
	uint64_t vtcr;
	uint64_t vttbr;

	zassert_equal(ARM64_STAGE2_ROOT_ALIGN,
		      (size_t)ARM64_STAGE2_ROOT_TABLES * CONFIG_MMU_PAGE_SIZE);
	zassert_true(IS_ALIGNED((uintptr_t)root, ARM64_STAGE2_ROOT_ALIGN));
#if (CONFIG_ARM64_PA_BITS >= 44)
	zassert_equal(ARM64_STAGE2_BASE_XLAT_LEVEL, 0U);
	zassert_equal(ARM64_STAGE2_ROOT_TABLES, 1U);
#elif (CONFIG_ARM64_PA_BITS > 30)
	zassert_equal(ARM64_STAGE2_BASE_XLAT_LEVEL, 1U);
	zassert_equal(ARM64_STAGE2_ROOT_TABLES,
		      CONFIG_ARM64_PA_BITS > 39 ?
		      (size_t)BIT(CONFIG_ARM64_PA_BITS - 39) : (size_t)1);
#else
	zassert_equal(ARM64_STAGE2_BASE_XLAT_LEVEL, 2U);
	zassert_equal(ARM64_STAGE2_ROOT_TABLES, 1U);
#endif
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	for (size_t index = 0U; index < ARM64_STAGE2_ROOT_TABLES; index++) {
		zassert_equal((uintptr_t)&stage2.tables[index][0],
			      (uintptr_t)root + index * CONFIG_MMU_PAGE_SIZE);
		for (size_t entry = 0U; entry < ARM64_STAGE2_XLAT_ENTRIES;
		     entry++) {
			zassert_equal(stage2.tables[index][entry], 0U);
		}
	}
	zassert_equal(stage2.table_used, ARM64_STAGE2_ROOT_TABLES);

	zassert_ok(arm64_stage2_finish(&stage2));
	zassert_ok(arm64_stage2_context_get(&stage2, &vtcr, &vttbr));
	zassert_equal((vtcr >> 6) & 0x3U, 2U - ARM64_STAGE2_BASE_XLAT_LEVEL);
	zassert_equal(vttbr & (ARM64_STAGE2_ROOT_ALIGN - 1U), 0U);
	arm64_stage2_clear(&stage2);
}

ZTEST(arm64_stage2, test_rejects_misaligned_root_tables)
{
	static uint64_t storage[TEST_STAGE2_MAX_TABLES + 1U]
		[ARM64_STAGE2_XLAT_ENTRIES] __aligned(ARM64_STAGE2_ROOT_ALIGN);
	struct arm64_stage2 misaligned = {
		.tables = (uint64_t (*)[ARM64_STAGE2_XLAT_ENTRIES])
			((uint8_t *)storage + CONFIG_MMU_PAGE_SIZE),
		.table_cap = TEST_STAGE2_MAX_TABLES,
	};

	if (ARM64_STAGE2_ROOT_ALIGN == CONFIG_MMU_PAGE_SIZE) {
		ztest_test_skip();
	}
	zassert_equal(arm64_stage2_begin(&misaligned, 1U), -EINVAL);
	zassert_equal(misaligned.vmid, 0U);
}

ZTEST(arm64_stage2, test_accepts_normal_and_device_mappings)
{
	const struct arm64_stage2_region normal = {
		.gpa = 0x40000000U,
		.hpa = 0x41000000U,
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ | ARM64_STAGE2_WRITE |
			 ARM64_STAGE2_EXEC,
	};
	const struct arm64_stage2_region device = {
		.gpa = 0x40001000U,
		.hpa = 0x09000000U,
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ | ARM64_STAGE2_WRITE |
			 ARM64_STAGE2_DEVICE,
	};
	const struct arm64_stage2_region normal_block = {
		.gpa = 0x40400000U,
		.hpa = 0x42000000U,
		.size = 2U * 1024U * 1024U,
		.flags = ARM64_STAGE2_READ | ARM64_STAGE2_WRITE,
	};
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_ok(arm64_stage2_map(&stage2, &normal));
	zassert_ok(arm64_stage2_map(&stage2, &device));
	zassert_ok(arm64_stage2_map(&stage2, &normal_block));
	zassert_true(stage2.table_used > 1U);
}

ZTEST(arm64_stage2, test_rejects_invalid_or_overlapping_map_fail_closed)
{
	struct arm64_stage2_region region = {
		.gpa = 0x40000000U,
		.hpa = 0x41000000U,
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ,
	};

	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	region.size = 0U;
	zassert_equal(arm64_stage2_map(&stage2, &region), -EINVAL);
	zassert_equal(stage2.vmid, 0U);

	region.size = CONFIG_MMU_PAGE_SIZE;
	region.flags = ARM64_STAGE2_WRITE;
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_equal(arm64_stage2_map(&stage2, &region), -EINVAL);
	zassert_equal(stage2.vmid, 0U);

	region.flags = ARM64_STAGE2_READ;
	region.gpa++;
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_equal(arm64_stage2_map(&stage2, &region), -EINVAL);
	zassert_equal(stage2.vmid, 0U);
	region.gpa--;

	region.flags = ARM64_STAGE2_READ | ARM64_STAGE2_EXEC |
		       ARM64_STAGE2_DEVICE;
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_equal(arm64_stage2_map(&stage2, &region), -EINVAL);
	zassert_equal(stage2.vmid, 0U);

	region.flags = ARM64_STAGE2_READ;
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_ok(arm64_stage2_map(&stage2, &region));
	zassert_equal(arm64_stage2_map(&stage2, &region), -EEXIST);
	zassert_equal(stage2.vmid, 0U);

	/* A NULL region in a valid context must also fail closed. */
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_ok(arm64_stage2_map(&stage2, &region));
	zassert_equal(arm64_stage2_map(&stage2, NULL), -EINVAL);
	zassert_equal(stage2.vmid, 0U);
	zassert_equal(arm64_stage2_finish(&stage2), -EINVAL);
	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	arm64_stage2_clear(&stage2);
}

ZTEST(arm64_stage2, test_exhausted_static_tables_fail_closed)
{
	struct arm64_stage2_region region = {
		.gpa = 0x40000000U,
		.hpa = 0x60000000U,
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ,
	};
	bool exhausted = false;

	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	for (uint32_t index = 0U;
	     index < TEST_STAGE2_MAX_TABLES; index++) {
		int ret = arm64_stage2_map(&stage2, &region);

		if (ret != 0) {
			zassert_equal(ret, -ENOSPC);
			exhausted = true;
			break;
		}

		region.gpa += 2U * 1024U * 1024U;
		region.hpa += 2U * 1024U * 1024U;
	}

	zassert_true(exhausted);
	zassert_equal(stage2.vmid, 0U);
}

ZTEST(arm64_stage2, test_finish_preserves_host_registers)
{
	const struct arm64_stage2_region region = {
		.gpa = 0x40000000U,
		.hpa = 0x41000000U,
		.size = CONFIG_MMU_PAGE_SIZE,
		.flags = ARM64_STAGE2_READ | ARM64_STAGE2_WRITE |
			 ARM64_STAGE2_EXEC,
	};
	uint64_t host_daif;
	uint64_t host_vtcr;
	uint64_t host_vttbr;
	uint64_t vtcr;
	uint64_t vttbr;

	zassert_ok(arm64_stage2_begin(&stage2, 1U));
	zassert_ok(arm64_stage2_map(&stage2, &region));
	zassert_equal(arm64_stage2_context_get(&stage2, &vtcr, &vttbr),
		      -EINVAL);

	host_daif = read_daif();
	host_vtcr = read_vtcr_el2();
	host_vttbr = read_vttbr_el2();
	zassert_ok(arm64_stage2_finish(&stage2));
	zassert_true(stage2.finished);
	zassert_ok(arm64_stage2_context_get(&stage2, &vtcr, &vttbr));
	zassert_true((vttbr & (CONFIG_MMU_PAGE_SIZE - 1U)) == 0U);
	zassert_not_equal(vtcr, 0U);
	zassert_equal(read_daif(), host_daif);
	zassert_equal(read_vtcr_el2(), host_vtcr);
	zassert_equal(read_vttbr_el2(), host_vttbr);
	zassert_equal(arm64_stage2_map(&stage2, &region), -EINVAL);

	arm64_stage2_clear(&stage2);
	zassert_equal(stage2.vmid, 0U);
	zassert_equal(read_daif(), host_daif);
	zassert_equal(read_vtcr_el2(), host_vtcr);
	zassert_equal(read_vttbr_el2(), host_vttbr);
}

ZTEST_SUITE(arm64_stage2, NULL, NULL, stage2_before, NULL, NULL);
