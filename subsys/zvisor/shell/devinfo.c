/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdint.h>

#include <zephyr/shell/shell.h>
#include <zephyr/zvisor/internal/vaddr.h>
#include <zephyr/zvisor/internal/vdev.h>
#include <zephyr/zvisor/internal/vm.h>

#include "shell.h"

#define DEVINFO_FLAGS_SIZE 5U

static void region_flags(uint32_t perm, char text[DEVINFO_FLAGS_SIZE])
{
	text[0] = (perm & ZVISOR_REGION_PERM_READ) != 0U ? 'r' : '-';
	text[1] = (perm & ZVISOR_REGION_PERM_WRITE) != 0U ? 'w' : '-';
	text[2] = (perm & ZVISOR_REGION_PERM_EXEC) != 0U ? 'x' : '-';
	text[3] = '-';
	text[4] = '\0';
}

static void print_windows(const struct shell *sh, const struct zvisor_vm *vm,
			  const struct zvisor_vdev *vdev)
{
	const struct zvisor_vaddr_config *space = vm->config->vaddr->config;

	for (size_t index = 0U; index < space->region_count; index++) {
		const struct zvisor_vaddr_region *region = &space->regions[index];
		char flags[DEVINFO_FLAGS_SIZE];
		uint64_t end;

		if (region->vdev_window == NULL || region->vdev_window->vdev != vdev) {
			continue;
		}
		if (zvisor_range_end(region->guest.base, region->guest.size, &end) != 0) {
			shell_print(sh, "      gpa: invalid range");
			continue;
		}
		region_flags(region->guest.perm, flags);
		shell_print(sh,
			    "      gpa: %016" PRIx64 "-%016" PRIx64 " (%s, %s, %s)",
			    region->guest.base, end, "mmio", "trap", flags);
	}
}

static void print_devices(const struct shell *sh, const struct zvisor_vm *vm)
{
	const struct zvisor_vaddr_config *space = vm->config->vaddr->config;
	size_t device_count = vm->config->vdev_count;

	shell_print(sh, "  devices:");
	for (size_t index = 0U; index < vm->config->vdev_count; index++) {
		const struct zvisor_vdev *vdev = &vm->config->vdevs[index];
		const struct zvisor_vdev_api *api = zvisor_vdev_api(vdev);

		shell_print(sh, "    device: %s", vdev->name);
		shell_print(sh, "      compatible: %s",
			    api != NULL ? api->compatible : vdev->compatible);
		print_windows(sh, vm, vdev);
	}
	for (size_t index = 0U; index < space->region_count; index++) {
		const struct zvisor_vaddr_region *region = &space->regions[index];
		char flags[DEVINFO_FLAGS_SIZE];
		uint64_t end;
		uint64_t hpa;
		int ret;

		if (region->type != ZVISOR_REGION_MMIO_PASSTHROUGH ||
		    region->vdev_window != NULL) {
			continue;
		}
		device_count++;
		shell_print(sh, "    device: %s", region->name);
		ret = zvisor_vaddr_region_hpa_get(region, &hpa);
		if (ret != 0 ||
		    zvisor_range_end(region->guest.base, region->guest.size, &end) != 0) {
			shell_print(sh, "      gpa: invalid range");
			continue;
		}
		region_flags(region->guest.perm, flags);
		shell_print(sh, "      gpa: %016" PRIx64 "-%016" PRIx64 " (mmio, direct, %s)",
			    region->guest.base, end, flags);
		shell_print(sh, "      hpa: %016" PRIx64, hpa);
	}
	if (device_count == 0U) {
		shell_print(sh, "    none");
	}
}

static const char *vcpu_state_name(enum zvisor_vcpu_state state)
{
	switch (state) {
	case ZVISOR_VCPU_OFFLINE:
		return "OFFLINE";
	case ZVISOR_VCPU_RUNNING:
		return "RUNNING";
	default:
		return "UNKNOWN";
	}
}

static void print_vcpus(const struct shell *sh, const struct zvisor_vm *vm)
{
	const struct zvisor_vm_config *config = vm->config;

	shell_print(sh, "  vcpus:");
	for (size_t index = 0U; index < config->vcpu_count; index++) {
		const struct zvisor_vcpu *vcpu = &config->vcpus[index];
		bool is_boot = vcpu == config->boot.vcpu;

		if (is_boot) {
			shell_print(sh,
				    "    vcpu=%" PRIu64 " pcpu=%" PRIu64 " state=%s "
				    "entry-gpa=%016" PRIx64 " boot",
				    vcpu->config->id,
				    vcpu->config->pcpu,
				    vcpu_state_name(zvisor_vcpu_state_get(vcpu)),
				    config->boot.params.entry_gpa);
		} else {
			/* Secondary vCPU boot entries are runtime state. */
			shell_print(sh, "    vcpu=%" PRIu64 " pcpu=%" PRIu64 " state=%s",
				    vcpu->config->id,
				    vcpu->config->pcpu,
				    vcpu_state_name(zvisor_vcpu_state_get(vcpu)));
		}
	}
}

static void print_vm_devinfo(const struct shell *sh, const struct zvisor_vm *vm)
{
	char label[ZVISOR_SHELL_VM_LABEL_SIZE];

	zvisor_shell_vm_label_get(vm, label, sizeof(label));
	shell_print(sh, "device-info: %s", label);
	print_vcpus(sh, vm);
	print_devices(sh, vm);
}

static void print_all_vm_devinfo(const struct zvisor_vm *vm, void *user_data)
{
	struct zvisor_shell_user_data *data = user_data;
	size_t *count = data->user_data;

	print_vm_devinfo(data->sh, vm);
	(*count)++;
}

static int cmd_devinfo(const struct shell *sh, size_t argc, char **argv)
{
	size_t count = 0U;
	struct zvisor_shell_user_data data = {
		.sh = sh,
		.user_data = &count,
	};
	int ret;

	if (argc == 2U) {
		const struct zvisor_vm *vm;

		ret = zvisor_shell_find_vm(sh, argv[1], &vm);
		if (ret == 0) {
			print_vm_devinfo(sh, vm);
		}
		return ret;
	}

	ret = zvisor_vm_foreach(print_all_vm_devinfo, &data);
	if (ret == -EAGAIN) {
		shell_print(sh, "ZVisor is not initialized");
		return ret;
	}
	if (ret != 0) {
		shell_error(sh, "cannot read VM devices: %d", ret);
		return ret;
	}

	if (count == 0U) {
		shell_print(sh, "no static VMs");
	}

	return 0;
}

SHELL_DYNAMIC_CMD_CREATE(vm_dynamic, zvisor_shell_vm_dynamic_get);

SHELL_SUBCMD_ADD((zvisor), devinfo, &vm_dynamic,
		 SHELL_HELP("Show VM Guest hardware resources", "[<vm>]"),
		 cmd_devinfo, 1, 1);
