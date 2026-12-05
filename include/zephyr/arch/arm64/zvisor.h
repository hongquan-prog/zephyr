/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ARM64 CPU virtualization primitives.
 */

#ifndef ZEPHYR_INCLUDE_ARCH_ARM64_ZVISOR_H_
#define ZEPHYR_INCLUDE_ARCH_ARM64_ZVISOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

/*
 * The Stage-2 geometry stays visible when the MMU and Stage-2 support are
 * disabled, so its Kconfig inputs can be absent.  Fall back to the 4 KiB
 * granule and the default 40-bit physical address range in that case.
 */
#if defined(CONFIG_MMU_PAGE_SIZE)
#define ARM64_STAGE2_PAGE_SIZE CONFIG_MMU_PAGE_SIZE
#else
#define ARM64_STAGE2_PAGE_SIZE 4096U
#endif

#if defined(CONFIG_ARM64_PA_BITS)
#define ARM64_STAGE2_PA_BITS CONFIG_ARM64_PA_BITS
#else
#define ARM64_STAGE2_PA_BITS 40
#endif

/** Number of entries in a Stage-2 translation table. */
#define ARM64_STAGE2_XLAT_ENTRIES \
	(ARM64_STAGE2_PAGE_SIZE / sizeof(uint64_t))

/*
 * Stage-2 root geometry for the 4 KiB granule.
 *
 * A level-zero Stage-2 root is only permitted when the input address range is
 * at least 44 bits. Smaller sizes start at level one, where the 40- and 42-bit
 * ranges concatenate two and eight root tables respectively. Each concatenated
 * table covers 512 GiB of the input address space.
 */
#if (ARM64_STAGE2_PA_BITS >= 44)
#define ARM64_STAGE2_BASE_XLAT_LEVEL 0U
#define ARM64_STAGE2_ROOT_TABLES 1U
#elif (ARM64_STAGE2_PA_BITS >= 31)
#define ARM64_STAGE2_BASE_XLAT_LEVEL 1U
#define ARM64_STAGE2_ROOT_TABLES \
	((ARM64_STAGE2_PA_BITS > 39) ? BIT(ARM64_STAGE2_PA_BITS - 39) : 1U)
#else
#define ARM64_STAGE2_BASE_XLAT_LEVEL 2U
#define ARM64_STAGE2_ROOT_TABLES 1U
#endif

/** Alignment of the Stage-2 root table set. */
#define ARM64_STAGE2_ROOT_ALIGN \
	((size_t)ARM64_STAGE2_ROOT_TABLES * ARM64_STAGE2_PAGE_SIZE)

/**
 * Static ARM64 Stage-2 translation context.
 *
 * The caller owns the table storage, which must remain in boot-mapped RAM
 * throughout the context lifetime.
 */
struct arm64_stage2 {
	uint16_t vmid;
	uint8_t vmid_bits;
	bool finished;
	size_t table_used;
	size_t table_cap;
	uint64_t (*tables)[ARM64_STAGE2_XLAT_ENTRIES];
};

/** Define page-table storage for a Stage-2 context. */
#define ARM64_STAGE2_TABLES_DEFINE(name, count) \
	static uint64_t name[count][ARM64_STAGE2_XLAT_ENTRIES] \
		__aligned(ARM64_STAGE2_ROOT_ALIGN)

/** Define a Stage-2 context with its own page-table storage. */
#define ARM64_STAGE2_DEFINE(name, count)                       \
	ARM64_STAGE2_TABLES_DEFINE(name##_tables, count);      \
	static struct arm64_stage2 name = {                    \
		.vmid = 0U,                                    \
		.vmid_bits = 0U,                               \
		.finished = false,                             \
		.table_used = 0U,                              \
		.table_cap = (count),                          \
		.tables = name##_tables,                       \
	}

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_ZVISOR_H_ */
