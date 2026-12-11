/*
 * Copyright (c) 2019 Carlo Caione <ccaione@baylibre.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Definitions for boot code
 */

#ifndef _BOOT_H_
#define _BOOT_H_

#ifndef _ASMLANGUAGE

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/toolchain.h>

extern void *_vector_table[];
extern void __start(void);
extern void z_arm64_mm_init(bool is_primary_core);
extern FUNC_NORETURN void arch_secondary_cpu_init(void);

#ifdef CONFIG_SMP
/* Logical CPU lookup implemented next to the SMP CPU map. */
int arch_cpu_smp_phys_to_logical(uint64_t phys, unsigned int *cpu);
#endif

/* True when this core won the multi-core reset vote. */
bool arm64_cpu_boot_is_primary(void);
/* Return the active secondary boot stack range [base, top) if valid. */
bool arm64_cpu_boot_stack_range(uintptr_t *base, uintptr_t *top);

#endif /* _ASMLANGUAGE */

/* Offsets into the boot_params structure */
#define BOOT_PARAM_MPID_OFFSET		0
#define BOOT_PARAM_SP_OFFSET		8
#define BOOT_PARAM_VOTING_OFFSET	16
/*
 * primary_mpid follows the voting array, the fn/arg pointers and cpu_num.
 * The voting array size depends on the number of enabled CPU nodes.
 */
#define BOOT_PARAM_PRIMARY_MPID_OFFSET					\
	(24 + (((16 + DT_CHILD_NUM_STATUS_OKAY(DT_PATH(cpus))) + 7) & ~7))

#endif /* _BOOT_H_ */
