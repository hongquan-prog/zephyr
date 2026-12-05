/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/zvisor/zvisor.h>

int main(void)
{
	return zvisor_boot_status_get();
}
