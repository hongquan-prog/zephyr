/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>

#include "lifecycle_heartbeat.h"

int main(void)
{
	uintptr_t addr = DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) + LIFECYCLE_HEARTBEAT_OFFSET;
	volatile struct lifecycle_heartbeat *hb = (volatile struct lifecycle_heartbeat *)addr;

	hb->count = 0U;
	barrier_dmem_fence_full();
	hb->magic = LIFECYCLE_HEARTBEAT_MAGIC;
	barrier_dmem_fence_full();

	for (;;) {
		hb->count++;
		barrier_dmem_fence_full();
		k_msleep(5);
	}
}
