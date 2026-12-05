/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/arch/cpu.h>

/*
 * A demand-paging fault is normally recoverable. The vCPU FP/SIMD overflow
 * state makes it unrecoverable: the exception that overflowed the save slots
 * did not preserve the interrupted FP/SIMD state, so resuming it would run
 * with clobbered registers. Force that state and take a fault that the
 * demand-paging handler would otherwise resolve.
 */
int main(void)
{
	volatile uint8_t *page;
	unsigned int key;

	page = k_mem_map(CONFIG_MMU_PAGE_SIZE, K_MEM_PERM_RW);
	if (page == NULL) {
		printk("fatal_fp_overflow: k_mem_map() failed\n");
		return 0;
	}

	/* The anonymous mapping is populated on first access. */
	printk("fatal_fp_overflow: triggering recoverable page fault\n");
	key = irq_lock();
	arch_curr_cpu()->arch.nested_fp_overflow = 1U;
	*page = 1U;
	irq_unlock(key);

	printk("fatal_fp_overflow: demand-paging fault was recovered\n");

	return 0;
}

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	printk("fatal_fp_overflow: halting\n");
	k_fatal_halt(reason);
}
