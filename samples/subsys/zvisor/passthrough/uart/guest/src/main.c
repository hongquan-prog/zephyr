/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_uart.h>

static bool wait_for_shell(const struct shell *sh)
{
	k_timepoint_t deadline = sys_timepoint_calc(K_SECONDS(5));

	if (sh == NULL) {
		return false;
	}
	while (!shell_ready(sh) && !sys_timepoint_expired(deadline)) {
		k_msleep(5);
	}
	return shell_ready(sh);
}

int main(void)
{
	const struct shell *sh = shell_backend_uart_get_ptr();

	if (!wait_for_shell(sh)) {
		return -ENODEV;
	}
	shell_print(sh, "ZVisor Guest ready: %u CPUs", CONFIG_MP_MAX_NUM_CPUS);
	return 0;
}
