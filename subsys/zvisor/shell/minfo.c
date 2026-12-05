/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>

#include <zephyr/shell/shell.h>
#include <zephyr/zvisor/internal/vaddr.h>
#include <zephyr/zvisor/internal/vm.h>

#include "shell.h"

#define MINFO_FLAGS_SIZE 5U

struct minfo_region_context {
	const struct shell *sh;
	size_t remaining;
};

static void region_flags(uint32_t perm, bool shared, char text[MINFO_FLAGS_SIZE])
{
	text[0] = (perm & ZVISOR_REGION_PERM_READ) != 0U ? 'r' : '-';
	text[1] = (perm & ZVISOR_REGION_PERM_WRITE) != 0U ? 'w' : '-';
	text[2] = (perm & ZVISOR_REGION_PERM_EXEC) != 0U ? 'x' : '-';
	text[3] = shared ? 's' : '-';
	text[4] = '\0';
}

static const char *region_attribute(const struct zvisor_vaddr_region *region)
{
	if (region->type != ZVISOR_REGION_RAM) {
		return "i/o";
	}

	return "ram";
}

static const char *region_name(const struct zvisor_vaddr_region *region)
{
	return region->name;
}

static int print_region(const struct zvisor_vaddr_region *region,
			size_t depth, void *user_data)
{
	struct minfo_region_context *context = user_data;
	char flags[MINFO_FLAGS_SIZE];
	const char *connector;
	uint64_t end;

	if (depth != 1U || context->remaining == 0U) {
		return -EINVAL;
	}

	context->remaining--;
	connector = context->remaining == 0U ? "`-- " : "|-- ";
	if (zvisor_range_end(region->guest.base, region->guest.size, &end) != 0) {
		return -ERANGE;
	}
	region_flags(region->guest.perm, region->shareable, flags);

	shell_print(context->sh,
		    "    %s%016" PRIx64 "-%016" PRIx64 " "
		    "(%s, %s): %s",
		    connector, region->guest.base,
		    end, region_attribute(region), flags,
		    region_name(region));

	return 0;
}

static int print_vm_minfo(const struct shell *sh, const struct zvisor_vm *vm)
{
	const struct zvisor_vaddr_config *space = vm->config->vaddr->config;
	char label[ZVISOR_SHELL_VM_LABEL_SIZE];
	struct minfo_region_context context;
	int ret;

	zvisor_shell_vm_label_get(vm, label, sizeof(label));
	shell_print(sh, "address-space: %s", label);
	shell_print(sh,
		    "`-- 0000000000000000-ffffffffffffffff "
		    "(container): system");

	context = (struct minfo_region_context) {
		.sh = sh,
		.remaining = space->region_count,
	};
	ret = 0;
	for (size_t i = 0U; i < space->region_count; i++) {
		ret = print_region(&space->regions[i], 1U, &context);
		if (ret != 0) {
			break;
		}
	}
	if (ret != 0) {
		shell_error(sh, "cannot read Virtual address space: %d", ret);
	}

	return ret;
}

struct minfo_result {
	int error;
	size_t count;
};

static void print_all_vm_minfo(const struct zvisor_vm *vm, void *user_data)
{
	struct zvisor_shell_user_data *data = user_data;
	struct minfo_result *result = data->user_data;

	if (result->error != 0) {
		return;
	}

	if (result->count != 0U) {
		shell_print(data->sh, "");
	}

	result->error = print_vm_minfo(data->sh, vm);
	if (result->error == 0) {
		result->count++;
	}
}

static int cmd_minfo(const struct shell *sh, size_t argc, char **argv)
{
	struct minfo_result result = {};
	struct zvisor_shell_user_data data = {
		.sh = sh,
		.user_data = &result,
	};
	int ret;

	if (argc == 2U) {
		const struct zvisor_vm *vm;

		ret = zvisor_shell_find_vm(sh, argv[1], &vm);
		return ret == 0 ? print_vm_minfo(sh, vm) : ret;
	}

	ret = zvisor_vm_foreach(print_all_vm_minfo, &data);
	if (ret == -EAGAIN) {
		shell_print(sh, "ZVisor is not initialized");
		return ret;
	}
	if (ret != 0 || result.error != 0) {
		ret = ret != 0 ? ret : result.error;
		shell_error(sh, "cannot read VM Virtual address spaces: %d", ret);
		return ret;
	}

	if (result.count == 0U) {
		shell_print(sh, "no static VMs");
	}

	return 0;
}

SHELL_DYNAMIC_CMD_CREATE(vm_dynamic, zvisor_shell_vm_dynamic_get);

SHELL_SUBCMD_ADD((zvisor), minfo, &vm_dynamic,
		 SHELL_HELP("Show VM system Virtual address space", "[<vm>]"),
		 cmd_minfo, 1, 1);
