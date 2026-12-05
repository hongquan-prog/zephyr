/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>

#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/vcpu.h>
#include <zephyr/zvisor/internal/vm.h>

#include "shell.h"

int zvisor_shell_find_vcpu(const struct shell *sh, const struct zvisor_vm *vm,
			   const char *selector, const struct zvisor_vcpu **vcpu)
{
	unsigned long long id;
	int err = 0;

	id = shell_strtoull(selector, 10, &err);
	if (err != 0 || vm == NULL || vm->config == NULL) {
		shell_error(sh, "invalid vCPU: %s", selector);
		return -EINVAL;
	}

	*vcpu = zvisor_vcpu_get_by_id(vm, (uint64_t)id);
	if (*vcpu == NULL) {
		shell_error(sh, "invalid vCPU: %s", selector);
		return -EINVAL;
	}
	return 0;
}

static int cmd_wake(const struct shell *sh, size_t argc, char **argv)
{
	const struct zvisor_vm *vm;
	int ret;

	ret = zvisor_shell_find_vm(sh, argv[1], &vm);
	if (ret != 0) {
		return ret;
	}

	if (argc == 2U) {
		zvisor_vm_wake(vm);
		shell_print(sh, "woke: %s (all)", argv[1]);
		return 0;
	}

	const struct zvisor_vcpu *vcpu;

	ret = zvisor_shell_find_vcpu(sh, vm, argv[2], &vcpu);
	if (ret != 0) {
		return ret;
	}
	zvisor_vcpu_wake(vcpu);
	shell_print(sh, "woke: %s vcpu%" PRIu64, argv[1], vcpu->config->id);
	return 0;
}

SHELL_DYNAMIC_CMD_CREATE(vm_dynamic, zvisor_shell_vm_dynamic_get);

SHELL_SUBCMD_ADD((zvisor), wake, &vm_dynamic,
		 SHELL_HELP("Wake a vCPU or all vCPUs", "<vm> [<vcpu>]"),
		 cmd_wake, 2, 1);
