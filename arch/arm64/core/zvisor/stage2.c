/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/irq.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>
#include <mmu.h>

#include "../mmu.h"
#include "stage2.h"

BUILD_ASSERT(IS_ENABLED(CONFIG_ARM64_PAGE_SIZE_4KB),
	     "ARM64 Stage-2 translation requires a 4 KiB granule");
BUILD_ASSERT(CONFIG_MMU_PAGE_SIZE == BIT(PAGE_SIZE_SHIFT),
	     "CONFIG_MMU_PAGE_SIZE must match ARM64 page granule");
BUILD_ASSERT(ARM64_STAGE2_XLAT_ENTRIES == Ln_XLAT_NUM_ENTRIES,
	     "Stage-2 table entries must match translation granule");

#define ID_AA64MMFR0_PARANGE_MASK		GENMASK64(3, 0)
#define ID_AA64MMFR0_TGRAN4_MASK		GENMASK64(31, 28)
#define ID_AA64MMFR0_TGRAN4_SUPPORTED_MAX	1ULL
#define ID_AA64MMFR0_TGRAN4_2_MASK		GENMASK64(43, 40)
#define ID_AA64MMFR0_TGRAN4_2_AS_STAGE1		0ULL
#define ID_AA64MMFR0_TGRAN4_2_SUPPORTED_MIN	2ULL
#define ID_AA64MMFR0_TGRAN4_2_SUPPORTED_MAX	3ULL

#define ARM64_STAGE2_DESC_MEMATTR_NORMAL	(0xfULL << 2U)
#define ARM64_STAGE2_DESC_MEMATTR_DEVICE_NGNRNE	(0x0ULL << 2U)
#define ARM64_STAGE2_DESC_S2AP_READ		BIT64(6)
#define ARM64_STAGE2_DESC_S2AP_WRITE		BIT64(7)
#define ARM64_STAGE2_DESC_SH_INNER		(3ULL << 8U)
#define ARM64_STAGE2_DESC_AF			BIT64(10)
/* XN[1:0] = 0b10 denies EL1 and EL0 execution, with or without FEAT_XNX. */
#define ARM64_STAGE2_DESC_XN		BIT64(54)

#define ARM64_STAGE2_VTCR_SL0_SHIFT	6U

#define ARM64_STAGE2_VALID_FLAGS \
	(ARM64_STAGE2_READ | ARM64_STAGE2_WRITE | \
	 ARM64_STAGE2_EXEC | ARM64_STAGE2_DEVICE)

static inline uint64_t stage2_vtcr_sl0(uint32_t level)
{
	return (((uint64_t)2U - (uint64_t)level) << ARM64_STAGE2_VTCR_SL0_SHIFT);
}

/* Hardware Stage-2 descriptors encode table pointers as physical addresses. */
static inline uint64_t table_hpa(uint64_t *table)
{
	return (uint64_t)K_MEM_BOOT_VIRT_TO_PHYS(table);
}

/* Hardware Stage-2 table walks dereference boot-mapped kernel virtual addresses. */
static inline uint64_t *table_va(uint64_t descriptor)
{
	uintptr_t hpa = (uintptr_t)(descriptor & PTE_PHYSADDR_MASK);

	return (uint64_t *)K_MEM_BOOT_PHYS_TO_VIRT(hpa);
}

static uint64_t *stage2_alloc_table(struct arm64_stage2 *stage2)
{
	uint64_t *table;

	if (stage2->tables == NULL || stage2->table_used >= stage2->table_cap) {
		return NULL;
	}

	table = stage2->tables[stage2->table_used++];
	(void)memset(table, 0, CONFIG_MMU_PAGE_SIZE);

	return table;
}

static void stage2_metadata_clear(struct arm64_stage2 *stage2)
{
	uint64_t (*tables)[ARM64_STAGE2_XLAT_ENTRIES] = stage2->tables;
	size_t capacity = stage2->table_cap;

	(void)memset(stage2, 0, sizeof(*stage2));
	stage2->tables = tables;
	stage2->table_cap = capacity;
}

static uint64_t stage2_level_size(uint32_t level)
{
	return BIT64(LEVEL_TO_VA_SIZE_SHIFT(level));
}

static uint64_t stage2_leaf_desc(uint64_t hpa, uint32_t flags, bool device,
				 uint32_t level)
{
	uint64_t descriptor = (hpa & PTE_PHYSADDR_MASK) | ARM64_STAGE2_DESC_AF;

	if (level == XLAT_LAST_LEVEL) {
		descriptor |= PTE_PAGE_DESC;
	} else {
		descriptor |= PTE_BLOCK_DESC;
	}

	if (device) {
		descriptor |= ARM64_STAGE2_DESC_MEMATTR_DEVICE_NGNRNE |
			      ARM64_STAGE2_DESC_XN;
	} else {
		descriptor |= ARM64_STAGE2_DESC_MEMATTR_NORMAL |
			      ARM64_STAGE2_DESC_SH_INNER;
	}

	if ((flags & ARM64_STAGE2_READ) != 0U) {
		descriptor |= ARM64_STAGE2_DESC_S2AP_READ;
	}

	if ((flags & ARM64_STAGE2_WRITE) != 0U) {
		descriptor |= ARM64_STAGE2_DESC_S2AP_WRITE;
	}

	if ((flags & ARM64_STAGE2_EXEC) == 0U) {
		descriptor |= ARM64_STAGE2_DESC_XN;
	}

	return descriptor;
}

static bool stage2_block_aligned(uint64_t gpa, uint64_t hpa, uint64_t size,
				 uint64_t block_size)
{
	return (gpa % block_size) == 0U && (hpa % block_size) == 0U &&
	       size >= block_size;
}

static int stage2_map_level(struct arm64_stage2 *stage2,
			    uint64_t *table, uint32_t level, uint64_t gpa,
			    uint64_t hpa, uint64_t size, uint32_t flags, bool device,
			    uint64_t *mapped)
{
	while (level <= XLAT_LAST_LEVEL) {
		uint64_t block_size = stage2_level_size(level);
		size_t index = (size_t)XLAT_TABLE_VA_IDX(gpa, level);
		uint64_t descriptor = table[index];

		/* A 4 KiB Stage-2 regime does not permit level-zero blocks. */
		if (level != 0U &&
		    stage2_block_aligned(gpa, hpa, size, block_size)) {
			if ((descriptor & PTE_DESC_TYPE_MASK) != PTE_INVALID_DESC) {
				return -EEXIST;
			}

			table[index] = stage2_leaf_desc(hpa, flags, device, level);
			*mapped = block_size;
			return 0;
		}

		if (level == XLAT_LAST_LEVEL) {
			return -EINVAL;
		}

		if ((descriptor & PTE_DESC_TYPE_MASK) == PTE_INVALID_DESC) {
			uint64_t *next = stage2_alloc_table(stage2);

			if (next == NULL) {
				return -ENOSPC;
			}

			table[index] = (table_hpa(next) & PTE_PHYSADDR_MASK) |
				       PTE_TABLE_DESC;
			table = next;
		} else if ((descriptor & PTE_DESC_TYPE_MASK) == PTE_TABLE_DESC) {
			table = table_va(descriptor);
		} else {
			return -EEXIST;
		}

		level++;
	}

	return -EINVAL;
}

/* Return the root table covering this input address. */
static uint64_t *stage2_root_table(const struct arm64_stage2 *stage2,
				   uint64_t gpa)
{
	/*
	 * Concatenated level-one roots are selected by the input address bits
	 * above the 512 GiB covered by one table. A single root table always
	 * has a zero mask and stays selected.
	 */
	size_t root_index = (size_t)((gpa >> L0_XLAT_VA_SIZE_SHIFT) &
				     (uint64_t)(ARM64_STAGE2_ROOT_TABLES - 1U));

	return stage2->tables[root_index];
}

static int stage2_map_range(
	struct arm64_stage2 *stage2, uint64_t gpa,
	uint64_t hpa, uint64_t size, uint32_t flags, bool device)
{
	for (uint64_t offset = 0U; offset < size;) {
		uint64_t address = gpa + offset;
		uint64_t window = BIT64(L0_XLAT_VA_SIZE_SHIFT);
		uint64_t remaining = window - (address & (window - 1U));
		uint64_t mapped = 0U;
		int ret = stage2_map_level(stage2, stage2_root_table(stage2, address),
					   ARM64_STAGE2_BASE_XLAT_LEVEL, address,
					   hpa + offset, MIN(size - offset, remaining),
					   flags, device, &mapped);

		if (ret != 0) {
			return ret;
		}

		offset += mapped;
	}

	return 0;
}

static uint64_t stage2_vtcr(const struct arm64_stage2 *stage2)
{
	uint64_t vtcr = VTCR_EL2_RES1 | TCR_T0SZ(CONFIG_ARM64_PA_BITS) |
			stage2_vtcr_sl0(ARM64_STAGE2_BASE_XLAT_LEVEL) |
			TCR_IRGN_WBWA | TCR_ORGN_WBWA | TCR_SHARED_INNER |
			TCR_TG0_4K | (TCR_PS_BITS << TCR_EL2_PS_SHIFT);

	if (stage2->vmid_bits == 16U) {
		vtcr |= VTCR_EL2_VS;
	}

	return vtcr;
}

static uint64_t stage2_vttbr(const struct arm64_stage2 *stage2)
{
	return ((uint64_t)stage2->vmid << TTBR_ASID_SHIFT) |
	       table_hpa(stage2->tables[0]);
}

static int stage2_invalidate_all(const struct arm64_stage2 *stage2)
{
	uint64_t daif;
	uint64_t host_vtcr;
	uint64_t host_vttbr;
	unsigned int key;

	if (GET_EL(read_currentel()) != MODE_EL2) {
		return -ENOTSUP;
	}

	key = arch_irq_lock();
	/*
	 * IRQs are disabled: the thread can no longer migrate to another CPU
	 * between saving the Host context and restoring it. Sample DAIF after
	 * the lock so the unlock key still carries the original IRQ state.
	 */
	daif = read_daif();
	disable_debug_exceptions();
	disable_serror_exceptions();
	disable_fiq();

	host_vtcr = read_vtcr_el2();
	host_vttbr = read_vttbr_el2();

	write_vtcr_el2(stage2_vtcr(stage2));
	write_vttbr_el2(stage2_vttbr(stage2));
	barrier_isync_fence_full();
	__asm__ volatile("dsb ishst\n"
			 "tlbi vmalls12e1is\n"
			 "dsb ish\n"
			 "isb\n"
			 : : : "memory");
	write_vtcr_el2(host_vtcr);
	write_vttbr_el2(host_vttbr);
	barrier_isync_fence_full();
	write_daif(daif);
	arch_irq_unlock(key);

	return 0;
}

static bool stage2_region_valid(
	const struct arm64_stage2_region *region)
{
	const uint64_t address_limit = BIT64(CONFIG_ARM64_PA_BITS);
	const uint64_t page_mask = (uint64_t)CONFIG_MMU_PAGE_SIZE - 1ULL;

	return region->size != 0U &&
	       (region->flags & ~ARM64_STAGE2_VALID_FLAGS) == 0U &&
	       (region->flags & ARM64_STAGE2_READ) != 0U &&
	       !((region->flags & ARM64_STAGE2_DEVICE) != 0U &&
		 (region->flags & ARM64_STAGE2_EXEC) != 0U) &&
	       ((region->gpa | region->hpa | region->size) & page_mask) == 0U &&
	       region->gpa < address_limit && region->hpa < address_limit &&
	       region->size <= address_limit - region->gpa &&
	       region->size <= address_limit - region->hpa;
}

void arm64_stage2_clear(struct arm64_stage2 *stage2)
{
	if (stage2 == NULL) {
		return;
	}

	if (stage2->finished && GET_EL(read_currentel()) == MODE_EL2) {
		(void)stage2_invalidate_all(stage2);
	}

	stage2_metadata_clear(stage2);
	barrier_dsync_fence_full();
}

static uint8_t stage2_pe_pa_bits(void)
{
	switch (read_id_aa64mmfr0_el1() & ID_AA64MMFR0_PARANGE_MASK) {
	case 0U:
		return 32U;
	case 1U:
		return 36U;
	case 2U:
		return 40U;
	case 3U:
		return 42U;
	case 4U:
		return 44U;
	case 5U:
		return 48U;
	case 6U:
		return 52U;
	case 7U:
		return 56U;
	default:
		return 0U;
	}
}

uint8_t arm64_vmid_bits(void)
{
	uint64_t vmid_bits = (read_id_aa64mmfr1_el1() >>
				      ID_AA64MMFR1_VMIDBITS_SHIFT) &
			     ID_AA64MMFR1_VMIDBITS_MASK;

	return vmid_bits == ID_AA64MMFR1_VMIDBITS_16 ? 16U : 8U;
}

static bool stage2_pe_granule_4k_supported(void)
{
	uint64_t mmfr0 = read_id_aa64mmfr0_el1();
	uint64_t tgran4_2 = FIELD_GET(ID_AA64MMFR0_TGRAN4_2_MASK, mmfr0);

	if (tgran4_2 == ID_AA64MMFR0_TGRAN4_2_AS_STAGE1) {
		uint64_t tgran4 = FIELD_GET(ID_AA64MMFR0_TGRAN4_MASK, mmfr0);

		return tgran4 <= ID_AA64MMFR0_TGRAN4_SUPPORTED_MAX;
	}

	return tgran4_2 >= ID_AA64MMFR0_TGRAN4_2_SUPPORTED_MIN &&
	       tgran4_2 <= ID_AA64MMFR0_TGRAN4_2_SUPPORTED_MAX;
}

int arm64_stage2_begin(
	struct arm64_stage2 *stage2, uint16_t vmid)
{
	uint8_t vmid_bits;

	if (stage2 == NULL || vmid == 0U || stage2->tables == NULL ||
	    stage2->table_cap == 0U) {
		return -EINVAL;
	}

	if (stage2->vmid != 0U) {
		return -EALREADY;
	}

	if (!stage2_pe_granule_4k_supported() ||
	    stage2_pe_pa_bits() < (uint8_t)CONFIG_ARM64_PA_BITS) {
		return -ENOTSUP;
	}

	vmid_bits = arm64_vmid_bits();
	if (vmid_bits == 8U && vmid > UINT8_MAX) {
		return -ERANGE;
	}

	if (!IS_ALIGNED(table_hpa(stage2->tables[0]),
			ARM64_STAGE2_ROOT_ALIGN)) {
		return -EINVAL;
	}

	if (stage2->table_cap < ARM64_STAGE2_ROOT_TABLES) {
		return -ENOSPC;
	}

	stage2_metadata_clear(stage2);
	stage2->vmid = vmid;
	stage2->vmid_bits = vmid_bits;

	/*
	 * Concatenated roots must stay contiguous and zeroed, so reserve the
	 * complete root set before any mapping is added.
	 */
	for (size_t index = 0U; index < ARM64_STAGE2_ROOT_TABLES; index++) {
		if (stage2_alloc_table(stage2) == NULL) {
			arm64_stage2_clear(stage2);
			return -ENOSPC;
		}
	}

	return 0;
}

int arm64_stage2_map(struct arm64_stage2 *stage2,
			    const struct arm64_stage2_region *region)
{
	int ret;

	if (stage2 == NULL || stage2->vmid == 0U ||
	    stage2->table_used == 0U || stage2->finished) {
		return -EINVAL;
	}

	if (region == NULL || !stage2_region_valid(region)) {
		arm64_stage2_clear(stage2);
		return -EINVAL;
	}

	ret = stage2_map_range(stage2, region->gpa, region->hpa, region->size,
			       region->flags,
			       (region->flags & ARM64_STAGE2_DEVICE) != 0U);
	if (ret != 0) {
		/* Never leave a partially constructed context usable. */
		arm64_stage2_clear(stage2);
	}

	return ret;
}

static int stage2_cache_flush(void *address, size_t size)
{
	int ret = sys_cache_data_flush_range(address, size);

	/*
	 * An unavailable cache-maintenance API is accepted only for page-table
	 * memory declared hardware coherent. Every other error prevents
	 * finalization.
	 */
	if (ret == -ENOTSUP &&
	    IS_ENABLED(CONFIG_ARM64_STAGE2_COHERENT_MEMORY)) {
		return 0;
	}

	return ret;
}

int arm64_stage2_finish(struct arm64_stage2 *stage2)
{
	int ret;

	if (stage2 == NULL || stage2->vmid == 0U || stage2->table_used == 0U ||
	    stage2->finished) {
		return -EINVAL;
	}

	if (GET_EL(read_currentel()) != MODE_EL2 ||
	    !stage2_pe_granule_4k_supported() ||
	    stage2_pe_pa_bits() < (uint8_t)CONFIG_ARM64_PA_BITS) {
		return -ENOTSUP;
	}

	for (size_t index = 0U; index < stage2->table_used; index++) {
		ret = stage2_cache_flush(stage2->tables[index],
					 CONFIG_MMU_PAGE_SIZE);
		if (ret != 0) {
			arm64_stage2_clear(stage2);
			return ret;
		}
	}

	barrier_dsync_fence_full();
	ret = stage2_invalidate_all(stage2);
	if (ret != 0) {
		arm64_stage2_clear(stage2);
		return ret;
	}

	stage2->finished = true;
	return 0;
}

int arm64_stage2_context_get(
	const struct arm64_stage2 *stage2,
	uint64_t *vtcr, uint64_t *vttbr)
{
	if (stage2 == NULL || vtcr == NULL || vttbr == NULL ||
	    !stage2->finished) {
		return -EINVAL;
	}

	*vtcr = stage2_vtcr(stage2);
	*vttbr = stage2_vttbr(stage2);

	return 0;
}
