/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/arch.h>
#include <zephyr/zvisor/internal/vm.h>

#include "shell.h"

static int cmd_architecture(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "architecture: %s", zvisor_arch_name_get());
	return 0;
}

static void print_status(const struct zvisor_vm *vm, void *user_data)
{
	struct zvisor_shell_user_data *data = user_data;
	size_t *count = data->user_data;

	shell_print(data->sh, "vm%" PRIu32 " %-8s vcpus=%zu",
		    vm->config->id,
		    zvisor_vm_state_str(zvisor_vm_state_get(vm)),
		    vm->config->vcpu_count);
	(*count)++;
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	size_t count = 0U;
	struct zvisor_shell_user_data data = {
		.sh = sh,
		.user_data = &count,
	};
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	unsigned int key = irq_lock();
	unsigned int cpu = arch_curr_cpu()->id;

	irq_unlock(key);
	shell_print(sh, "shell CPU: %u", cpu);
	ret = zvisor_vm_foreach(print_status, &data);
	if (ret == -EAGAIN) {
		shell_print(sh, "ZVisor is not initialized");
		return ret;
	}
	if (ret != 0) {
		shell_error(sh, "cannot read VM status: %d", ret);
		return ret;
	}

	if (count == 0U) {
		shell_print(sh, "no static VMs");
	}
	return 0;
}

SHELL_SUBCMD_ADD((zvisor), architecture, NULL,
		 SHELL_HELP("Show the selected architecture", ""),
		 cmd_architecture, 1, 0);

SHELL_SUBCMD_ADD((zvisor), status, NULL,
		 SHELL_HELP("Show static VM state", ""),
		 cmd_status, 1, 0);
