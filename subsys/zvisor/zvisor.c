/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/zvisor.h>

#include "cpu.h"
#include "zvisor_priv.h"

LOG_MODULE_REGISTER(zvisor, CONFIG_ZVISOR_LOG_LEVEL);

static struct {
	atomic_t done;
	atomic_ptr_t thread;
	uint32_t host_mask;
	int vms_err;
	int start_err;
} zvisor_boot;

static int vms_status(void)
{
	return (atomic_get(&zvisor_boot.done) != 0) ? zvisor_boot.vms_err : -EINPROGRESS;
}

uint32_t zvisor_host_cpu_mask_get(void)
{
	return vms_status() == 0 ? zvisor_boot.host_mask : 0U;
}

bool zvisor_vms_accessible(void)
{
	k_tid_t current;

	if (atomic_get(&zvisor_boot.done) != 0) {
		return zvisor_boot.vms_err == 0;
	}

	/* An ISR preempting the boot thread must not inherit its access. */
	if (k_is_in_isr()) {
		return false;
	}

	current = k_current_get();
	return (current != NULL) && (atomic_ptr_get(&zvisor_boot.thread) == current);
}

int zvisor_boot_status_get(void)
{
	if (atomic_get(&zvisor_boot.done) == 0) {
		return -EINPROGRESS;
	}

	return (zvisor_boot.vms_err != 0) ? zvisor_boot.vms_err : zvisor_boot.start_err;
}

const struct zvisor_vm *zvisor_vm_get_by_id(uint32_t id)
{
	if (vms_status() != 0) {
		return NULL;
	}

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		if (vm->config->id == id) {
			return vm;
		}
	}

	return NULL;
}

int zvisor_vm_foreach(zvisor_vm_foreach_cb_t cb, void *user_data)
{
	int ret;

	if (cb == NULL) {
		return -EINVAL;
	}

	ret = vms_status();
	if (ret != 0) {
		return ret;
	}

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		cb(vm, user_data);
	}

	return 0;
}

static int vms_load(void)
{
	const struct zvisor_vm *failed_vm = NULL;
	size_t count;
	int ret;

	STRUCT_SECTION_COUNT(zvisor_vm, &count);
	if (count > ZVISOR_STORAGE_VM_COUNT) {
		LOG_ERR("%zu VMs exceed static VM capacity", count);
		return -ENOSPC;
	}

	ret = zvisor_vdev_registry_validate();
	if (ret != 0) {
		LOG_ERR("vdev registry validation failed (%d)", ret);
		return ret;
	}

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		ret = zvisor_vm_prepare(vm);
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 ": prepare failed (%d)",
				vm->config->id, ret);
			failed_vm = vm;
			goto err_rollback;
		}
		(void)atomic_set(&vm->data->managed, 1);
	}

	/* Freeze the scheduling policy before any vCPU thread can start. */
	ret = zvisor_cpu_init(&zvisor_boot.host_mask);
	if (ret != 0) {
		goto err_rollback;
	}

	return 0;

err_rollback:
	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		if (vm == failed_vm) {
			break;
		}
		(void)atomic_clear(&vm->data->managed);
		zvisor_vm_state_set(vm, ZVISOR_VM_STATE_UNSET);
	}

	return ret;
}

/*
 * Start every loaded VM. A failing VM is destroyed and skipped; auto-start
 * fails only if cleanup itself fails or no VM could start.
 */
static int vms_auto_start(void)
{
	size_t started = 0U;
	int first_err = 0;

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		int cleanup;
		int ret;

		ret = zvisor_vm_create(vm);
		if (ret == 0) {
			ret = zvisor_vm_start(vm);
		}
		if (ret == 0) {
			started++;
			continue;
		}

		LOG_ERR("vm%" PRIu32 ": auto-start failed (%d)",
			vm->config->id, ret);
		if (first_err == 0) {
			first_err = ret;
		}

		cleanup = zvisor_vm_destroy(vm);
		if (cleanup != 0) {
			LOG_ERR("vm%" PRIu32 ": cleanup failed (%d)",
				vm->config->id, cleanup);
			return cleanup;
		}
	}

	if ((started == 0U) && (first_err != 0)) {
		return first_err;
	}

	LOG_INF("static VM set started: %zu VMs", started);
	return 0;
}

static int zvisor_init(void)
{
	int ret;

	(void)atomic_ptr_set(&zvisor_boot.thread, k_current_get());

	LOG_DBG("Initializing %s backend", zvisor_arch_name_get());
	ret = zvisor_arch_init();
	if (ret != 0) {
		LOG_ERR("%s initialization failed (%d)",
			zvisor_arch_name_get(), ret);
		zvisor_boot.vms_err = ret;
		goto publish;
	}

	ret = vms_load();
	if (ret != 0) {
		zvisor_boot.vms_err = ret;
		goto publish;
	}

	if (IS_ENABLED(CONFIG_ZVISOR_AUTO_START)) {
		ret = vms_auto_start();
		zvisor_boot.start_err = ret;
	}

publish:
	(void)atomic_set(&zvisor_boot.done, 1);
	(void)atomic_ptr_clear(&zvisor_boot.thread);
	if (zvisor_boot.vms_err == 0) {
		zvisor_cpu_release(zvisor_boot.host_mask);
	}

	if (ret != 0) {
		LOG_ERR("initialization failed (%d)", ret);
	}

	return ret;
}

SYS_INIT(zvisor_init, SMP, CONFIG_ZVISOR_SYS_INIT_PRIORITY);
