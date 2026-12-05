/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/arm64/cpu.h>

#include "vtimer.h"

#define ARM64_VTIMER_IRQ_LATCHED	BIT(0)
#define ARM64_VTIMER_IRQ_PENDING	BIT(1)
#define ARM64_VTIMER_LATCHED_PENDING	\
	(ARM64_VTIMER_IRQ_LATCHED | ARM64_VTIMER_IRQ_PENDING)

void arm64_vtimer_reset(struct arm64_vtimer_state *timer)
{
	(void)atomic_clear(&timer->flags);
}

bool arm64_vtimer_irq_asserted(uint64_t cntv_ctl)
{
	return (cntv_ctl & (CNTV_CTL_ENABLE_BIT | CNTV_CTL_IMASK_BIT |
			 CNTV_CTL_ISTATUS_BIT)) ==
		(CNTV_CTL_ENABLE_BIT | CNTV_CTL_ISTATUS_BIT);
}

enum arm64_vtimer_line arm64_vtimer_sync(struct arm64_vtimer_state *timer,
					 uint64_t cntv_ctl)
{
	for (;;) {
		uintptr_t flags = (uintptr_t)atomic_get(&timer->flags);
		uintptr_t next;

		/*
		 * A dropped level condition invalidates any latched event,
		 * including one injected by the wake timer before the Guest
		 * acknowledged it.
		 */
		if (!arm64_vtimer_irq_asserted(cntv_ctl)) {
			if ((flags & (uintptr_t)ARM64_VTIMER_LATCHED_PENDING) == 0U) {
				return ARM64_VTIMER_LINE_UNCHANGED;
			}
			next = flags & ~(uintptr_t)ARM64_VTIMER_LATCHED_PENDING;
			if (atomic_cas(&timer->flags, (atomic_val_t)flags,
				       (atomic_val_t)next)) {
				return ARM64_VTIMER_LINE_DEASSERT;
			}
			continue;
		}

		/*
		 * Keep tracking level transitions even while a prior delivery is
		 * active so a deassert-then-reassert cycle surfaces as pending.
		 */
		if ((flags & (uintptr_t)ARM64_VTIMER_IRQ_LATCHED) != 0U) {
			return ARM64_VTIMER_LINE_UNCHANGED;
		}

		next = flags | (uintptr_t)ARM64_VTIMER_LATCHED_PENDING;
		if (atomic_cas(&timer->flags, (atomic_val_t)flags,
			       (atomic_val_t)next)) {
			return ARM64_VTIMER_LINE_ASSERT;
		}
	}
}

bool arm64_vtimer_latch_irq(struct arm64_vtimer_state *timer,
			    uint64_t cntv_ctl)
{
	return arm64_vtimer_sync(timer, cntv_ctl) == ARM64_VTIMER_LINE_ASSERT;
}

void arm64_vtimer_set_pending(struct arm64_vtimer_state *timer)
{
	(void)atomic_or(&timer->flags, (atomic_val_t)ARM64_VTIMER_IRQ_PENDING);
}

void arm64_vtimer_clear_pending(struct arm64_vtimer_state *timer)
{
	uintptr_t mask = ~(uintptr_t)ARM64_VTIMER_LATCHED_PENDING;

	(void)atomic_and(&timer->flags, (atomic_val_t)mask);
}

bool arm64_vtimer_pending(const struct arm64_vtimer_state *timer)
{
	uintptr_t flags = (uintptr_t)atomic_get(&timer->flags);

	return (flags & (uintptr_t)ARM64_VTIMER_IRQ_PENDING) != 0U;
}
