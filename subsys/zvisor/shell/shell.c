/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <string.h>

#include <zephyr/shell/shell.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/arch.h>
#include <zephyr/zvisor/internal/vm.h>

#include "shell.h"

struct vm_find_context {
	const char *selector;
	const struct zvisor_vm *vm;
};

void zvisor_shell_vm_label_get(
	const struct zvisor_vm *vm, char *label, size_t size)
{
	if (size == 0U) {
		return;
	}

	(void)snprintk(label, size, "vm%" PRIu32, vm->config->id);
}

static bool vm_matches(const struct zvisor_vm *vm, const char *selector)
{
	char label[ZVISOR_SHELL_VM_LABEL_SIZE];

	zvisor_shell_vm_label_get(vm, label, sizeof(label));
	return strcmp(label, selector) == 0;
}

static void find_vm(const struct zvisor_vm *vm, void *user_data)
{
	struct vm_find_context *context = user_data;

	if (context->vm != NULL || !vm_matches(vm, context->selector)) {
		return;
	}

	context->vm = vm;
}

int zvisor_shell_find_vm(const struct shell *sh, const char *selector,
			 const struct zvisor_vm **vm)
{
	struct vm_find_context context = {
		.selector = selector,
	};
	int ret;

	if (sh == NULL || selector == NULL || vm == NULL) {
		return -EINVAL;
	}

	ret = zvisor_vm_foreach(find_vm, &context);
	if (ret == -EINPROGRESS || ret == -EAGAIN) {
		shell_print(sh, "ZVisor is not initialized");
		return ret;
	}
	if (ret != 0) {
		shell_error(sh, "cannot enumerate VMs: %d", ret);
		return ret;
	}

	if (context.vm == NULL) {
		shell_error(sh, "unknown VM: %s", selector);
		return -ENOENT;
	}

	*vm = context.vm;
	return 0;
}

struct vm_select_context {
	const struct zvisor_vm *selected;
	uint32_t prev_id;
	bool have_prev;
};

static void select_next_vm(const struct zvisor_vm *vm, void *user_data)
{
	struct vm_select_context *context = user_data;
	uint32_t id = vm->config->id;

	/* The idx-th VM in id order is found by repeating "lowest id greater
	 * than the previous pick", which needs no shared mutable array.
	 */
	if (context->have_prev && (id <= context->prev_id)) {
		return;
	}

	if ((context->selected == NULL) ||
	    (id < context->selected->config->id)) {
		context->selected = vm;
	}
}

void zvisor_shell_vm_dynamic_get(size_t idx, struct shell_static_entry *entry)
{
	static K_MUTEX_DEFINE(dynamic_vm_lock);
	/* One immutable label per VM. A label is formatted once and never written
	 * again, so a shell reader may keep using entry->syntax after the lock is
	 * dropped.
	 */
	static char vm_labels[ZVISOR_STORAGE_VM_COUNT][ZVISOR_SHELL_VM_LABEL_SIZE];
	struct vm_select_context context = {};
	const struct zvisor_vm *vm;
	size_t i;
	size_t vm_idx;
	int ret;

	*entry = (struct shell_static_entry) {};

	/* A VM index is its position in the static VM section, so no entry can
	 * exist at or beyond the label array bound.
	 */
	if (idx >= ARRAY_SIZE(vm_labels)) {
		return;
	}

	for (i = 0U; i <= idx; i++) {
		context.selected = NULL;
		ret = zvisor_vm_foreach(select_next_vm, &context);
		if (ret != 0) {
			return;
		}

		if (context.selected == NULL) {
			/* Fewer VMs than idx + 1 are registered. */
			return;
		}

		vm = context.selected;
		context.prev_id = vm->config->id;
		context.have_prev = true;
	}

	vm_idx = zvisor_vm_index_get(vm);
	if (vm_idx >= ARRAY_SIZE(vm_labels)) {
		return;
	}

	(void)k_mutex_lock(&dynamic_vm_lock, K_FOREVER);
	if (vm_labels[vm_idx][0] == '\0') {
		zvisor_shell_vm_label_get(vm, vm_labels[vm_idx],
					  sizeof(vm_labels[vm_idx]));
	}
	entry->syntax = vm_labels[vm_idx];
	entry->help = NULL;
	(void)k_mutex_unlock(&dynamic_vm_lock);
}

SHELL_SUBCMD_SET_CREATE(zvisor_cmds, (zvisor));

SHELL_CMD_REGISTER(zvisor, &zvisor_cmds, "ZVisor management commands", NULL);
