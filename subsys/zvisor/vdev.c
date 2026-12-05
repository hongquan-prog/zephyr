/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <string.h>

#include <zephyr/logging/log.h>

#include "zvisor_priv.h"

LOG_MODULE_REGISTER(zvisor_vdev, CONFIG_ZVISOR_VDEV_LOG_LEVEL);

static const struct zvisor_vdev_api *vdev_api_get(const char *compatible)
{
	const struct zvisor_vdev_api *api = NULL;

	if (compatible == NULL) {
		return NULL;
	}

	STRUCT_SECTION_FOREACH(zvisor_vdev_backend, backend) {
		if (backend->compatible == NULL || backend->api == NULL ||
		    strcmp(backend->compatible, compatible) != 0) {
			continue;
		}
		if (api != NULL) {
			return NULL;
		}
		api = backend->api;
	}

	return api;
}

int zvisor_vdev_registry_validate(void)
{
	STRUCT_SECTION_FOREACH(zvisor_vdev_backend, backend) {
		if (backend->compatible == NULL || backend->compatible[0] == '\0' ||
		    backend->api == NULL || backend->api->compatible == NULL ||
		    backend->api->compatible[0] == '\0' ||
		    strcmp(backend->compatible, backend->api->compatible) != 0 ||
		    (backend->api->read == NULL && backend->api->write == NULL)) {
			return -EINVAL;
		}
		STRUCT_SECTION_FOREACH(zvisor_vdev_backend, other) {
			if (other == backend) {
				continue;
			}
			if (other->compatible != NULL &&
			    strcmp(other->compatible, backend->compatible) == 0) {
				return -EINVAL;
			}
		}
	}

	return 0;
}

static bool vdev_name_valid(const char *name)
{
	return name != NULL && name[0] != '\0';
}

static int vdev_lookup_api(const struct zvisor_vdev *vdev,
			   const struct zvisor_vdev_api **api_out)
{
	const struct zvisor_vdev_api *api;
	const struct zvisor_vdev_api *resolved;

	if (vdev == NULL || vdev->data == NULL || vdev->config == NULL ||
	    !vdev_name_valid(vdev->compatible)) {
		return -EINVAL;
	}

	api = vdev_api_get(vdev->compatible);
	if (api == NULL) {
		return -ENODEV;
	}

	resolved = zvisor_vdev_api(vdev);
	if (resolved != NULL && resolved != api) {
		return -EINVAL;
	}

	*api_out = api;
	return 0;
}

static int vdev_resolve(const struct zvisor_vdev *vdev)
{
	const struct zvisor_vdev_api *api;
	const struct zvisor_vdev_api *resolved;
	int ret = vdev_lookup_api(vdev, &api);

	if (ret != 0) {
		return ret;
	}

	/*
	 * Publish the backend with an atomic compare-and-set: MMIO dispatch
	 * may load the pointer concurrently, and a repeated resolution must
	 * not rewrite a value another CPU is reading.
	 */
	resolved = zvisor_vdev_api(vdev);
	if (resolved == NULL) {
		(void)atomic_ptr_cas(
			(atomic_ptr_t *)(uintptr_t)&vdev->data->api, NULL,
			(atomic_ptr_val_t)(uintptr_t)api);
		resolved = zvisor_vdev_api(vdev);
	}
	if (resolved != api) {
		return -EINVAL;
	}

	return 0;
}

int zvisor_vdev_resolve_all(const struct zvisor_vm *vm)
{
	const struct zvisor_vm_config *config;
	int ret;

	if (vm == NULL) {
		return -EINVAL;
	}
	config = vm->config;

	/*
	 * Pass 1 checks every backend and its interrupt support before any
	 * vdev->data->api is published, so a failing device never leaves a
	 * partially resolved VM observable to MMIO dispatch.
	 */
	for (size_t i = 0U; i < config->vdev_count; i++) {
		const struct zvisor_vdev *vdev = &config->vdevs[i];
		const struct zvisor_vdev_api *api;

		ret = vdev_lookup_api(vdev, &api);
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 ": device %s (%s) resolution failed (%d)",
				config->id,
				vdev->name != NULL ? vdev->name : "<unnamed>",
				vdev->compatible != NULL ? vdev->compatible : "<none>",
				ret);
			return ret;
		}
		if ((vdev->config->irq != 0U) && (api->irq_pending == NULL)) {
			LOG_ERR("vm%" PRIu32 ": device %s (%s) missing irq_pending handler",
				config->id,
				vdev->name != NULL ? vdev->name : "<unnamed>",
				vdev->compatible);
			return -EINVAL;
		}
	}

	for (size_t i = 0U; i < config->vdev_count; i++) {
		ret = vdev_resolve(&config->vdevs[i]);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

void zvisor_vdev_destroy_all(const struct zvisor_vm *vm)
{
	for (size_t i = vm->config->vdev_count; i > 0U; i--) {
		const struct zvisor_vdev *vdev = &vm->config->vdevs[i - 1U];
		const struct zvisor_vdev_api *api = zvisor_vdev_api(vdev);

		if (vdev->data->instance != NULL) {
			if (api != NULL && api->destroy != NULL) {
				LOG_DBG("vm%" PRIu32 ": device release %s", vm->config->id,
					api->compatible);
				api->destroy(vdev->data->instance);
			}
		}
		vdev->data->instance = NULL;
	}
}

int zvisor_vdev_create_all(const struct zvisor_vm *vm)
{
	for (size_t i = 0U; i < vm->config->vdev_count; i++) {
		const struct zvisor_vdev *vdev = &vm->config->vdevs[i];
		const struct zvisor_vdev_api *api = zvisor_vdev_api(vdev);
		int ret;

		if (api == NULL) {
			zvisor_vdev_destroy_all(vm);
			return -EINVAL;
		}
		if (api->create == NULL) {
			continue;
		}
		ret = api->create(vm, vdev, &vdev->data->instance);
		LOG_DBG("vm%" PRIu32 ": device create %s ret=%d", vm->config->id,
			api->compatible, ret);
		if (ret != 0) {
			zvisor_vdev_destroy_all(vm);
			return ret;
		}
	}

	return 0;
}

void zvisor_vdev_reset_all(const struct zvisor_vm *vm)
{
	for (size_t i = 0U; i < vm->config->vdev_count; i++) {
		const struct zvisor_vdev *vdev = &vm->config->vdevs[i];
		const struct zvisor_vdev_api *api = zvisor_vdev_api(vdev);

		if (vdev->data->instance != NULL && api != NULL &&
		    api->reset != NULL) {
			LOG_DBG("vm%" PRIu32 ": device reset %s", vm->config->id,
				api->compatible);
			api->reset(vdev->data->instance);
		}
	}
}

static bool mmio_width_valid(size_t width)
{
	return width == sizeof(uint8_t) || width == sizeof(uint16_t) ||
		width == sizeof(uint32_t) || width == sizeof(uint64_t);
}

static uint64_t mmio_value_mask(uint64_t value, size_t width)
{
	switch (width) {
	case sizeof(uint8_t):
		return value & UINT64_C(0xff);
	case sizeof(uint16_t):
		return value & UINT64_C(0xffff);
	case sizeof(uint32_t):
		return value & UINT64_C(0xffffffff);
	default:
		return value;
	}
}

int zvisor_mmio_dispatch(const struct zvisor_vm *vm, struct zvisor_mmio_access *access)
{
	const struct zvisor_vaddr_region *region;
	const struct zvisor_vdev_window *window;
	const struct zvisor_vdev *vdev;
	const struct zvisor_vdev_api *api;
	uint64_t offset;
	uint32_t permission;
	int ret;

	if (vm == NULL || vm->config == NULL || access == NULL ||
	    access->vcpu == NULL || access->vcpu->vm != vm ||
	    !mmio_width_valid(access->width)) {
		return -EINVAL;
	}
	if (!zvisor_vm_operation_begin(vm)) {
		return -ECANCELED;
	}

	ret = zvisor_vaddr_lookup(vm->config->vaddr, access->gpa,
					&region, &offset);
	if (ret != 0) {
		goto out;
	}

	window = region->vdev_window;
	permission = (uint32_t)(access->write ? ZVISOR_REGION_PERM_WRITE :
						ZVISOR_REGION_PERM_READ);
	if (region->type != ZVISOR_REGION_MMIO_EMULATED || window == NULL ||
	    (region->guest.perm & permission) == 0U ||
	    (uint64_t)access->width > region->guest.size - offset) {
		ret = -EACCES;
		goto out;
	}
	vdev = window->vdev;
	api = zvisor_vdev_api(vdev);
	if (api == NULL) {
		ret = -EINVAL;
		goto out;
	}

	if (access->write) {
		if (api->write == NULL) {
			ret = -ENOSYS;
			goto out;
		}
		ret = api->write(vdev->data->instance, access->vcpu,
				 window->reg_index, offset, access->width,
				 mmio_value_mask(access->value, access->width));
		goto out;
	}

	if (api->read == NULL) {
		ret = -ENOSYS;
		goto out;
	}
	ret = api->read(vdev->data->instance, access->vcpu, window->reg_index,
			offset, access->width, &access->value);
	if (ret == 0) {
		access->value = mmio_value_mask(access->value, access->width);
	}

out:
	zvisor_vm_operation_end(vm);
	return ret;
}
