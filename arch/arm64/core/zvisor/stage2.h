/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ARM64 Stage-2 translation primitives.
 */

#ifndef ZEPHYR_ARCH_ARM64_CORE_ZVISOR_STAGE2_H_
#define ZEPHYR_ARCH_ARM64_CORE_ZVISOR_STAGE2_H_

#include <stdint.h>

#include <zephyr/arch/arm64/zvisor.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

/** Permit Guest reads from the Stage-2 region. */
#define ARM64_STAGE2_READ	BIT(0)

/** Permit Guest writes to the Stage-2 region. */
#define ARM64_STAGE2_WRITE	BIT(1)

/** Permit Guest instruction fetches from the Stage-2 region. */
#define ARM64_STAGE2_EXEC	BIT(2)

/** Map the region with Device-nGnRnE attributes. */
#define ARM64_STAGE2_DEVICE	BIT(3)

/** One static Stage-2 mapping request. */
struct arm64_stage2_region {
	/** Guest physical base address. */
	uint64_t gpa;
	/** Host physical base address. */
	uint64_t hpa;
	/** Mapping size in bytes. */
	uint64_t size;
	/** Bitmask of @ref ARM64_STAGE2_* access flags. */
	uint32_t flags;
};

/**
 * Begin construction of a static Stage-2 context.
 *
 * The root table set must be aligned to @ref ARM64_STAGE2_ROOT_ALIGN and
 * large enough to hold @ref ARM64_STAGE2_ROOT_TABLES contiguous tables.
 *
 * @retval 0 Context initialized.
 * @retval -EINVAL Invalid argument, VMID zero, or misaligned root tables.
 * @retval -EALREADY Context has not been cleared.
 * @retval -ERANGE VMID exceeds implemented width.
 * @retval -ENOSPC Static table storage is unavailable.
 * @retval -ENOTSUP Configured physical address width exceeds PE PARange.
 */
int arm64_stage2_begin(struct arm64_stage2 *stage2, uint16_t vmid);

/**
 * Add a mapping to a Stage-2 context under construction.
 *
 * Any mapping failure clears the context so it cannot be used. The caller
 * must begin it again before adding further mappings.
 *
 * @retval 0 Mapping added.
 * @retval -EINVAL Invalid context or region.
 * @retval -EEXIST Region overlaps a previously mapped range.
 * @retval -ENOSPC Static table capacity was exhausted.
 */
int arm64_stage2_map(struct arm64_stage2 *stage2,
		     const struct arm64_stage2_region *region);

/**
 * Finish a Stage-2 context and make its table contents visible to EL2.
 *
 * @retval 0 Context finalized.
 * @retval -EINVAL Context is not ready to finish.
 * @retval -ENOTSUP Caller is not executing at EL2 or PARange is too narrow.
 */
int arm64_stage2_finish(struct arm64_stage2 *stage2);

/**
 * Clear a Stage-2 context and invalidate its finished translation state.
 */
void arm64_stage2_clear(struct arm64_stage2 *stage2);

/** Return the VMID width implemented by the current PE. */
uint8_t arm64_vmid_bits(void);

/**
 * Return the finalized translation-control register values for a context.
 *
 * The ARM64 guest entry primitive consumes these values. The query does not
 * activate Stage-2 translation or enter a Guest OS.
 */
int arm64_stage2_context_get(const struct arm64_stage2 *stage2,
			     uint64_t *vtcr, uint64_t *vttbr);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_STAGE2_H_ */
