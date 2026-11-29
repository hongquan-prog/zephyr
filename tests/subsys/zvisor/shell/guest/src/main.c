/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>

#include "guest_layout.h"

#define GUEST_STATUS (DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) + GUEST_STATUS_OFFSET)

int main(void)
{
	uint32_t heartbeat = 0U;

	/* The MMU is off, so these stores reach RAM without cache maintenance. */
	sys_write32(GUEST_READY_MAGIC, GUEST_STATUS + GUEST_READY);
	for (;;) {
		heartbeat++;
		sys_write32(heartbeat, GUEST_STATUS + GUEST_HEARTBEAT);
		k_msleep(1);
	}
}
