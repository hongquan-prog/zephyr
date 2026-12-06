/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include "guest_layout.h"

int main(void)
{
	*(volatile uint32_t *)(uintptr_t)ZVISOR_TEST_GUEST_MARKER_GPA =
		ZVISOR_TEST_GUEST_MARKER_VALUE;

	for (;;) {
		__asm__ volatile("wfi" ::: "memory");
	}
}
