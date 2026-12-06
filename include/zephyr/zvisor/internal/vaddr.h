/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor virtual address space and memory region model.
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VADDR_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VADDR_H_

#include <errno.h>
#include <stdbool.h>

#include <zephyr/types.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vdev_window;

/**
 * @name Region Permissions and Types
 * @{
 */

/** Region grants Guest read access. */
#define ZVISOR_REGION_PERM_READ BIT(0)
/** Region grants Guest write access. */
#define ZVISOR_REGION_PERM_WRITE BIT(1)
/** Region grants Guest execute access. */
#define ZVISOR_REGION_PERM_EXEC BIT(2)

/** Kind of memory described by a region. */
enum zvisor_region_type {
	/** Directly backed RAM. */
	ZVISOR_REGION_RAM,
	/** MMIO emulated by a virtual device. */
	ZVISOR_REGION_MMIO_EMULATED,
	/** MMIO mapped directly to a Host device. */
	ZVISOR_REGION_MMIO_PASSTHROUGH,
};

/** @} */

/**
 * @name Address Space Descriptors
 * @{
 */

/** Address range and its access permissions. */
struct zvisor_addr_range {
	/** First address of the range. */
	uint64_t base;
	/** Size of the range in bytes. */
	uint64_t size;
	/** Read, write and execute permissions for the range. */
	uint32_t perm;
};

/** Memory region within a Virtual address space. */
struct zvisor_vaddr_region {
	/** Diagnostic region name. */
	const char *name;
	/** Region kind. */
	enum zvisor_region_type type;
	/** Guest physical window and granted permissions. */
	struct zvisor_addr_range guest;
	/** Host physical window and permission limits; zero for emulated MMIO. */
	struct zvisor_addr_range host;
	/** Emulated MMIO binding; NULL for directly mapped regions. */
	const struct zvisor_vdev_window *vdev_window;
	/** This RAM region shares physical memory with a region in another VM. */
	bool shareable;
};

/** Virtual address space configuration. */
struct zvisor_vaddr_config {
	/** Non-empty array of regions. */
	const struct zvisor_vaddr_region *regions;
	/** Number of entries in @ref regions. */
	size_t region_count;
};

/** Read-only address space object. */
struct zvisor_vaddr {
	/** Immutable configuration. */
	const struct zvisor_vaddr_config *config;
};

/** @} */

/**
 * @name Address Resolution Helpers
 * @{
 */

/**
 * @brief Resolve the Host physical base address of a region.
 *
 * @param region Region with physical backing or an emulated device binding.
 * @param[out] hpa Destination for the resolved address; unchanged on error.
 *
 * @retval 0 Address resolved successfully.
 * @retval -EINVAL NULL argument or empty Host window.
 * @retval -ENOTSUP Region is bound to an emulated device.
 */
int zvisor_vaddr_region_hpa_get(const struct zvisor_vaddr_region *region, uint64_t *hpa);

/**
 * @brief Compute the inclusive end address of a range.
 *
 * @param start First address of the range.
 * @param size Size of the range in bytes.
 * @param[out] end Destination for the last address.
 *
 * @retval 0 The end address was computed.
 * @retval -EINVAL @p end is NULL or @p size is zero.
 * @retval -ERANGE The range overflows the address space.
 */
static inline int zvisor_range_end(uint64_t start, uint64_t size,
				   uint64_t *end)
{
	if (end == NULL || size == 0U) {
		return -EINVAL;
	}
	if (size - 1U > UINT64_MAX - start) {
		return -ERANGE;
	}

	*end = start + size - 1U;
	return 0;
}

/**
 * @brief Check whether two address ranges are disjoint.
 *
 * @param a_start First address of the first range.
 * @param a_size Size of the first range in bytes.
 * @param b_start First address of the second range.
 * @param b_size Size of the second range in bytes.
 * @param[out] disjoint Set to true when the ranges do not overlap, false otherwise.
 *
 * @retval 0 Disjointness was determined.
 * @retval -EINVAL @p disjoint is NULL, or either range has zero size.
 * @retval -ERANGE Either range overflows the address space.
 */
static inline int zvisor_range_disjoint(uint64_t a_start, uint64_t a_size,
					uint64_t b_start, uint64_t b_size,
					bool *disjoint)
{
	uint64_t a_end;
	uint64_t b_end;
	int ret;

	if (disjoint == NULL) {
		return -EINVAL;
	}
	ret = zvisor_range_end(a_start, a_size, &a_end);
	if (ret != 0) {
		return ret;
	}
	ret = zvisor_range_end(b_start, b_size, &b_end);
	if (ret != 0) {
		return ret;
	}

	*disjoint = (a_end < b_start) || (b_end < a_start);
	return 0;
}

/**
 * @brief Resolve and bounds-check the Host physical base of a region subrange.
 *
 * Verifies that @p region has physical backing, that [@p offset, @p offset + @p size)
 * lies within both the Guest and Host windows, and that the resulting Host physical
 * range does not overflow the 64-bit address space.
 *
 * @param region Region with physical backing.
 * @param offset Byte offset within @p region.
 * @param size Non-zero subrange length in bytes.
 * @param[out] hpa_out Optional destination for the resolved Host physical base;
 *                     unchanged on error.
 *
 * @retval 0 The subrange fits within the region and does not overflow.
 * @retval -EINVAL @p region is NULL, @p size is zero, or the Host window is empty.
 * @retval -ENOTSUP @p region is bound to an emulated device.
 * @retval -ERANGE The subrange exceeds the region bounds or overflows the address space.
 */
static inline int zvisor_region_subrange_hpa(const struct zvisor_vaddr_region *region,
					     uint64_t offset, uint64_t size,
					     uint64_t *hpa_out)
{
	uint64_t hpa;
	uint64_t target;
	uint64_t end;
	int ret;

	if (region == NULL || size == 0U) {
		return -EINVAL;
	}
	ret = zvisor_vaddr_region_hpa_get(region, &hpa);
	if (ret != 0) {
		return ret;
	}
	if ((offset >= region->guest.size) || (size > (region->guest.size - offset)) ||
	    (offset >= region->host.size) || (size > (region->host.size - offset)) ||
	    (hpa > (UINT64_MAX - offset))) {
		return -ERANGE;
	}

	target = hpa + offset;
	ret = zvisor_range_end(target, size, &end);
	if (ret != 0) {
		return ret;
	}
	if (hpa_out != NULL) {
		*hpa_out = target;
	}

	return 0;
}

/**
 * @brief Find the region that contains a Guest physical address.
 *
 * @param vaddr Address space.
 * @param gpa Guest physical address to resolve.
 * @param[out] region Destination for the containing region.
 * @param[out] offset Destination for the offset inside the region.
 *
 * @retval 0 The address is mapped.
 * @retval -EINVAL The address space or an output is NULL.
 * @retval -ENOENT No region contains @p gpa.
 */
int zvisor_vaddr_lookup(const struct zvisor_vaddr *vaddr,
			uint64_t gpa,
			const struct zvisor_vaddr_region **region,
			uint64_t *offset);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VADDR_H_ */
