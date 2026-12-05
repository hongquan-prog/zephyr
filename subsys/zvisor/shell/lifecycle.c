/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/vm.h>

#include "shell.h"

static int cmd_create(const struct shell *sh, size_t argc, char **argv)
{
	const struct zvisor_vm *vm;
	int ret;

	ARG_UNUSED(argc);

	ret = zvisor_shell_find_vm(sh, argv[1], &vm);
	if (ret == 0) {
		ret = zvisor_vm_create(vm);
	}
	if (ret != 0) {
		shell_error(sh, "create %s failed: %d", argv[1], ret);
		return ret;
	}

	shell_print(sh, "created: %s", argv[1]);
	return 0;
}

static int cmd_start(const struct shell *sh, size_t argc, char **argv)
{
	const struct zvisor_vm *vm;
	int ret;

	ARG_UNUSED(argc);

	ret = zvisor_shell_find_vm(sh, argv[1], &vm);
	if (ret == 0) {
		ret = zvisor_vm_start(vm);
	}
	if (ret != 0) {
		shell_error(sh, "start %s failed: %d", argv[1], ret);
		return ret;
	}

	shell_print(sh, "started: %s", argv[1]);
	return 0;
}

static int cmd_stop(const struct shell *sh, size_t argc, char **argv)
{
	const struct zvisor_vm *vm;
	int ret;

	ARG_UNUSED(argc);

	ret = zvisor_shell_find_vm(sh, argv[1], &vm);
	if (ret == 0) {
		ret = zvisor_vm_stop(vm);
	}
	if (ret != 0) {
		shell_error(sh, "stop %s failed: %d", argv[1], ret);
		return ret;
	}

	shell_print(sh, "stopped: %s", argv[1]);
	return 0;
}

static int cmd_reset(const struct shell *sh, size_t argc, char **argv)
{
	const struct zvisor_vm *vm;
	int ret;

	ARG_UNUSED(argc);

	ret = zvisor_shell_find_vm(sh, argv[1], &vm);
	if (ret == 0) {
		ret = zvisor_vm_reset(vm);
	}
	if (ret != 0) {
		shell_error(sh, "reset %s failed: %d", argv[1], ret);
		return ret;
	}

	shell_print(sh, "reset: %s", argv[1]);
	return 0;
}

static int cmd_destroy(const struct shell *sh, size_t argc, char **argv)
{
	const struct zvisor_vm *vm;
	int ret;

	ARG_UNUSED(argc);

	ret = zvisor_shell_find_vm(sh, argv[1], &vm);
	if (ret == 0) {
		ret = zvisor_vm_destroy(vm);
	}
	if (ret != 0) {
		shell_error(sh, "destroy %s failed: %d", argv[1], ret);
		return ret;
	}

	shell_print(sh, "destroyed: %s", argv[1]);
	return 0;
}

SHELL_DYNAMIC_CMD_CREATE(vm_dynamic, zvisor_shell_vm_dynamic_get);

SHELL_SUBCMD_ADD((zvisor), create, &vm_dynamic,
		 SHELL_HELP("Allocate runtime resources for a DEFINED VM", "<vm>"),
		 cmd_create, 2, 0);

SHELL_SUBCMD_ADD((zvisor), start, &vm_dynamic,
		 SHELL_HELP("Start a ready or stopped VM", "<vm>"),
		 cmd_start, 2, 0);

SHELL_SUBCMD_ADD((zvisor), stop, &vm_dynamic,
		 SHELL_HELP("Stop a VM", "<vm>"),
		 cmd_stop, 2, 0);

SHELL_SUBCMD_ADD((zvisor), reset, &vm_dynamic,
		 SHELL_HELP("Reset a VM to READY; use start to boot it", "<vm>"),
		 cmd_reset, 2, 0);

SHELL_SUBCMD_ADD((zvisor), destroy, &vm_dynamic,
		 SHELL_HELP("Release a VM's runtime resources back to DEFINED", "<vm>"),
		 cmd_destroy, 2, 0);
