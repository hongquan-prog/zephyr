/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ARM64 architectural virtual-timer state helper.
 */

#ifndef ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VTIMER_H_
#define ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VTIMER_H_

#include <stdbool.h>

#include <zephyr/types.h>
#include <zephyr/sys/atomic.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct arm64_vtimer_state {
	atomic_t flags;
};

/** Action the virtual timer line needs after a state synchronization. */
enum arm64_vtimer_line {
	/** The line state is already correct. */
	ARM64_VTIMER_LINE_UNCHANGED,
	/** Assert the virtual PPI line. */
	ARM64_VTIMER_LINE_ASSERT,
	/** Deassert the virtual PPI line. */
	ARM64_VTIMER_LINE_DEASSERT,
};

void arm64_vtimer_reset(struct arm64_vtimer_state *timer);
bool arm64_vtimer_irq_asserted(uint64_t cntv_ctl);
enum arm64_vtimer_line arm64_vtimer_sync(struct arm64_vtimer_state *timer,
					 uint64_t cntv_ctl);
bool arm64_vtimer_latch_irq(struct arm64_vtimer_state *timer,
			    uint64_t cntv_ctl);
void arm64_vtimer_set_pending(struct arm64_vtimer_state *timer);
void arm64_vtimer_clear_pending(struct arm64_vtimer_state *timer);
bool arm64_vtimer_pending(const struct arm64_vtimer_state *timer);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VTIMER_H_ */
