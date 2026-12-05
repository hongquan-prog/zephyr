/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#if defined(CONFIG_ZVISOR_SHELL_THREAD_CPU) && CONFIG_ZVISOR_SHELL_THREAD_CPU >= 0

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_uart.h>

LOG_MODULE_REGISTER(zvisor_shell_affinity, CONFIG_ZVISOR_SHELL_AFFINITY_LOG_LEVEL);

BUILD_ASSERT(CONFIG_ZVISOR_SHELL_THREAD_CPU < CONFIG_MP_MAX_NUM_CPUS,
	     "ZVisor shell CPU is outside the configured CPU range");

static int zvisor_shell_init(void)
{
	const struct shell *sh = shell_backend_uart_get_ptr();
	int cpu = CONFIG_ZVISOR_SHELL_THREAD_CPU;
	int ret;

	if (cpu < 0 || (unsigned int)cpu >= arch_num_cpus() ||
	    sh == NULL || sh->ctx->tid == NULL) {
		LOG_ERR("ZVisor shell affinity unavailable on CPU %d", cpu);
		return -ENODEV;
	}

	/* The UART backend already created this thread during POST_KERNEL. */
	k_thread_suspend(sh->thread);
	ret = k_thread_cpu_pin(sh->thread, cpu);
	k_thread_resume(sh->thread);
	if (ret != 0) {
		LOG_ERR("ZVisor shell CPU %d affinity failed (%d)", cpu, ret);
	} else {
		LOG_INF("ZVisor UART shell bound to CPU %d", cpu);
	}
	return ret;
}

SYS_INIT(zvisor_shell_init, SMP, CONFIG_APPLICATION_INIT_PRIORITY);

#endif
