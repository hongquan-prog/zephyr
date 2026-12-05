/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>

#include "device_status.h"

#define PL061_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(arm_pl061)
#define PL061_BASE DT_REG_ADDR(PL061_NODE)

#define PL061_DATA(mask) ((uintptr_t)((mask) << 2U))
#define PL061_DIR        0x400U
#define PL061_AFSEL      0x420U
#define PL061_PERIPHID   0xfe0U

#define PL061_EXPECTED_PID 0x00041061U
#define PL061_TEST_PINS    0x07U

int main(void)
{
	uintptr_t status_addr = DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) + DEVICE_STATUS_OFFSET;
	volatile struct device_sample_status *status =
		(volatile struct device_sample_status *)status_addr;
	uint32_t pid = 0U;
	uint32_t value;
	int ret = 0;

	status->magic = 0U;
	status->err = 0;
	barrier_dmem_fence_full();

	for (uint32_t i = 0U; i < 4U; i++) {
		pid |= (sys_read32(PL061_BASE + PL061_PERIPHID + (i * 4U)) & 0xffU) << (i * 8U);
	}
	status->periph_id = pid;
	if (pid != PL061_EXPECTED_PID) {
		ret = -ENODEV;
		goto publish;
	}

	sys_write32(0U, PL061_BASE + PL061_AFSEL);
	sys_write32(PL061_TEST_PINS, PL061_BASE + PL061_DIR);
	sys_write32(0x05U, PL061_BASE + PL061_DATA(PL061_TEST_PINS));
	value = sys_read32(PL061_BASE + PL061_DATA(PL061_TEST_PINS)) & PL061_TEST_PINS;
	status->metric = value;
	if (value != 0x05U) {
		ret = -EIO;
	}

publish:
	status->err = ret;
	barrier_dmem_fence_full();
	status->magic = DEVICE_STATUS_MAGIC;
	barrier_dmem_fence_full();

	for (;;) {
		k_msleep(100);
	}
}
