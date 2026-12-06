/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>

#include <zephyr/logging/log.h>

#include "zvisor_priv.h"

LOG_MODULE_REGISTER(zvisor_payload, CONFIG_ZVISOR_PAYLOAD_LOG_LEVEL);

int zvisor_payload_size(const struct zvisor_payload *payload, size_t *size)
{
	uintptr_t start;
	uintptr_t end;

	if (payload == NULL || size == NULL ||
	    payload->start == NULL || payload->end == NULL) {
		return -EINVAL;
	}

	end = (uintptr_t)payload->end;
	start = (uintptr_t)payload->start;
	if ((end <= start) || ((end - start) > SIZE_MAX)) {
		return -ERANGE;
	}

	*size = (size_t)(end - start);
	return 0;
}

static bool payload_region_fit(const struct zvisor_vaddr_region *region,
			       uint64_t offset, size_t size, uint64_t *hpa_out)
{
	if ((region->type != ZVISOR_REGION_RAM) || region->shareable) {
		return false;
	}

	return zvisor_region_subrange_hpa(region, offset, (uint64_t)size, hpa_out) == 0;
}

int zvisor_payload_validate(const struct zvisor_vm *vm)
{
	const struct zvisor_vm_config *config;
	const struct zvisor_vaddr_region *region;
	uint64_t offset;
	size_t size;
	int ret;

	if (vm == NULL) {
		return -EINVAL;
	}

	config = vm->config;
	ret = zvisor_payload_size(&config->payload, &size);
	if (ret != 0) {
		LOG_ERR("vm%" PRIu32 ": payload bounds invalid (%d)",
			config->id, ret);
		return ret;
	}

	ret = zvisor_vaddr_lookup(config->vaddr, config->payload.load_gpa,
				  &region, &offset);
	if ((ret != 0) || !payload_region_fit(region, offset, size, NULL)) {
		ret = (ret == 0 || ret == -ENOENT) ? -EINVAL : ret;
		LOG_ERR("vm%" PRIu32 ": payload load rejected at GPA 0x%" PRIx64 " (%d)",
			config->id, config->payload.load_gpa, ret);
		return ret;
	}

	ret = zvisor_vaddr_lookup(config->vaddr,
				  config->boot.params.entry_gpa, &region,
				  &offset);
	if ((ret != 0) || (region->type != ZVISOR_REGION_RAM) ||
	    region->shareable ||
	    ((region->guest.perm & ZVISOR_REGION_PERM_EXEC) == 0U) ||
	    (offset >= region->guest.size) ||
	    (zvisor_arch_vcpu_entry_validate(config->boot.params.entry_gpa,
					     region->guest.size - offset) != 0)) {
		ret = (ret == 0 || ret == -ENOENT) ? -EACCES : ret;
		LOG_ERR("vm%" PRIu32 ": boot entry rejected at GPA 0x%" PRIx64 " (%d)",
			config->id, config->boot.params.entry_gpa, ret);
		return ret;
	}

	return 0;
}

int zvisor_private_ram_clear(const struct zvisor_vm *vm)
{
	const struct zvisor_vaddr_config *space;

	if (vm == NULL) {
		return -EINVAL;
	}
	space = vm->config->vaddr->config;
	for (size_t i = 0U; i < space->region_count; i++) {
		const struct zvisor_vaddr_region *region = &space->regions[i];
		uint64_t remaining = region->guest.size;
		uint64_t address;
		int ret;

		if (region->type != ZVISOR_REGION_RAM || region->shareable) {
			continue;
		}
		ret = zvisor_region_subrange_hpa(region, 0U, remaining, &address);
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 ": region %s has invalid Host backing (%d)",
				vm->config->id, region->name, ret);
			return ret;
		}
		/*
		 * The architecture clear takes a size_t. Split a region that does
		 * not fit one 32-bit size_t instead of truncating it.
		 */
		while (remaining != 0U) {
			size_t chunk = (size_t)MIN(remaining, (uint64_t)SIZE_MAX);

			ret = zvisor_arch_ram_clear(address, chunk);
			if (ret != 0) {
				LOG_ERR("vm%" PRIu32 ": clearing region %s at HPA 0x%" PRIx64
					" failed (%d)", vm->config->id, region->name, address,
					ret);
				return ret;
			}
			address += chunk;
			remaining -= chunk;
		}
	}
	return 0;
}

int zvisor_payload_load(const struct zvisor_vm *vm, zvisor_payload_copy_t copy)
{
	const struct zvisor_vm_config *config;
	const struct zvisor_vaddr_region *region;
	uint64_t offset;
	uint64_t hpa = 0U;
	size_t size;
	int ret;

	if (vm == NULL || copy == NULL) {
		return -EINVAL;
	}
	config = vm->config;
	ret = zvisor_payload_size(&config->payload, &size);
	if (ret != 0) {
		LOG_ERR("vm%" PRIu32 ": payload is missing, empty or has invalid bounds (%d)",
			config->id, ret);
		return ret;
	}
	ret = zvisor_vaddr_lookup(config->vaddr, config->payload.load_gpa,
					&region, &offset);
	if (ret != 0) {
		LOG_ERR("vm%" PRIu32 ": payload GPA 0x%" PRIx64 " is not mapped (%d)",
			config->id, config->payload.load_gpa, ret);
		return ret == -ENOENT ? -EACCES : ret;
	}
	if (!payload_region_fit(region, offset, size, &hpa)) {
		LOG_ERR("vm%" PRIu32 ": payload (%zu bytes at GPA 0x%" PRIx64
			") exceeds private RAM", config->id, size,
			config->payload.load_gpa);
		return -EACCES;
	}

	LOG_DBG("vm%" PRIu32 ": payload copy begin bytes=%zu gpa=%#" PRIx64 " hpa=%#" PRIx64,
		config->id, size, config->payload.load_gpa, hpa);
	ret = copy(hpa, config->payload.start, size);
	LOG_DBG("vm%" PRIu32 ": payload copy end ret=%d", config->id, ret);
	if (ret != 0) {
		LOG_ERR("vm%" PRIu32 ": copying %zu payload bytes to HPA 0x%" PRIx64
			" failed (%d)", config->id, size, hpa, ret);
	} else {
		LOG_INF("vm%" PRIu32 ": loaded %zu bytes at GPA 0x%" PRIx64
			" (HPA 0x%" PRIx64 ")", config->id, size,
			config->payload.load_gpa, hpa);
	}

	return (ret > 0) ? -EIO : ret;
}
