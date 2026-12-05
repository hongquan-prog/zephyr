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

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_ARM64_VCPU)
#define ARM64_VCPU_EXIT_SYNC_VALUE   0
#define ARM64_VCPU_EXIT_IRQ_VALUE    1
#define ARM64_VCPU_EXIT_FIQ_VALUE    2
#define ARM64_VCPU_EXIT_SERROR_VALUE 3

#if defined(_ASMLANGUAGE)
#define ARM64_VCPU_EXIT_SYNC   ARM64_VCPU_EXIT_SYNC_VALUE
#define ARM64_VCPU_EXIT_IRQ    ARM64_VCPU_EXIT_IRQ_VALUE
#define ARM64_VCPU_EXIT_FIQ    ARM64_VCPU_EXIT_FIQ_VALUE
#define ARM64_VCPU_EXIT_SERROR ARM64_VCPU_EXIT_SERROR_VALUE
#endif
#endif

#ifndef _ASMLANGUAGE

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

#if defined(CONFIG_ARM64_VCPU)
#include <zephyr/arch/arm64/thread.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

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

#if defined(CONFIG_ARM64_VCPU)

/** EL2 vector class that returned control from an AArch64 vCPU. */
enum arm64_vcpu_exit_type {
	ARM64_VCPU_EXIT_SYNC = ARM64_VCPU_EXIT_SYNC_VALUE,
	ARM64_VCPU_EXIT_IRQ = ARM64_VCPU_EXIT_IRQ_VALUE,
	ARM64_VCPU_EXIT_FIQ = ARM64_VCPU_EXIT_FIQ_VALUE,
	ARM64_VCPU_EXIT_SERROR = ARM64_VCPU_EXIT_SERROR_VALUE,
};

/** Captured EL2 exception syndrome for the last vCPU exit. */
struct arm64_vcpu_exit {
	enum arm64_vcpu_exit_type type;
	uint64_t esr;
	uint64_t far;
	uint64_t hpfar;
};

/** Saved ARM generic virtual timer registers for one vCPU. */
struct arm64_vtimer_regs {
	uint64_t cntv_ctl;
	uint64_t cntv_cval;
	uint64_t cntvoff;
};

/** Saved AArch64 EL1 system-register state for one vCPU. */
struct arm64_el1_sysregs {
	uint64_t sctlr_el1;
	uint64_t tcr_el1;
	uint64_t ttbr0_el1;
	uint64_t ttbr1_el1;
	uint64_t mair_el1;
	uint64_t amair_el1;
	uint64_t vbar_el1;
	uint64_t cpacr_el1;
	uint64_t contextidr_el1;
	uint64_t csselr_el1;
	uint64_t tpidr_el0;
	uint64_t tpidr_el1;
	uint64_t tpidrro_el0;
	uint64_t sp_el0;
	uint64_t sp_el1;
	uint64_t elr_el1;
	uint64_t spsr_el1;
	uint64_t esr_el1;
	uint64_t far_el1;
	uint64_t afsr0_el1;
	uint64_t afsr1_el1;
	uint64_t par_el1;
	uint64_t cntkctl_el1;
};

/** Register context of one AArch64 EL1 vCPU. */
struct arm64_vcpu_context {
	uint64_t regs[31];
	uint64_t pc;
	uint64_t pstate;
	uint64_t host_return;
	struct arm64_vcpu_exit exit;
	const struct arm64_stage2 *stage2;
	uint64_t vmpidr;
	unsigned int lcpu;
	struct arm64_vtimer_regs vtimer;
	struct arm64_el1_sysregs el1;
	struct z_arm64_fp_context fp;
	bool native_wfi;
};

#endif /* CONFIG_ARM64_VCPU */

#ifdef __cplusplus
}
#endif

#endif /* _ASMLANGUAGE */

/** @endcond */

#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_ZVISOR_H_ */
