/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_ZVISOR_CPU_H_
#define ZEPHYR_SUBSYS_ZVISOR_CPU_H_

#include <zephyr/kernel.h>

int zvisor_cpu_init(uint32_t *hosts);
void zvisor_cpu_release(uint32_t hosts);

#endif
