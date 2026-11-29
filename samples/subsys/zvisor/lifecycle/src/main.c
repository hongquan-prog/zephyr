/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/zvisor.h>
#include <zephyr/zvisor_generated.h>

#include "lifecycle_heartbeat.h"

#define SAMPLE_VM_SLOTS     MAX(ZVISOR_GENERATED_VM_COUNT, 1)
#define HEARTBEAT_POLL_MS   10
#define HEARTBEAT_TIMEOUT   K_SECONDS(10)

struct vm_entry {
	const struct zvisor_vm *vm;
	volatile struct lifecycle_heartbeat *hb;
	uint32_t id;
};

struct vm_list {
	struct vm_entry entries[SAMPLE_VM_SLOTS];
	size_t count;
	int err;
};

static uintptr_t vm_ram_base(uint32_t id)
{
	switch (id) {
	case 0U:
		return DT_REG_ADDR(DT_NODELABEL(host_vm0_ram));
	case 1U:
		return DT_REG_ADDR(DT_NODELABEL(host_vm1_ram));
	default:
		return 0U;
	}
}

static void collect_vm(const struct zvisor_vm *vm, void *user_data)
{
	struct vm_list *list = user_data;
	struct zvisor_vm_status status;
	uintptr_t base;
	uint8_t *mapped;
	int ret;

	if (list->err != 0) {
		return;
	}
	if (list->count >= ARRAY_SIZE(list->entries)) {
		list->err = -ENOSPC;
		return;
	}

	ret = zvisor_vm_status_get(vm, &status);
	if (ret != 0) {
		list->err = ret;
		return;
	}
	if (status.state != ZVISOR_VM_DEFINED) {
		list->err = -EALREADY;
		return;
	}

	base = vm_ram_base(status.id);
	if (base == 0U) {
		list->err = -ENODEV;
		return;
	}

	k_mem_map_phys_bare(&mapped, base + LIFECYCLE_HEARTBEAT_OFFSET,
			    sizeof(struct lifecycle_heartbeat),
			    K_MEM_CACHE_WB | K_MEM_PERM_RW);

	list->entries[list->count].vm = vm;
	list->entries[list->count].hb = (volatile struct lifecycle_heartbeat *)mapped;
	list->entries[list->count].id = status.id;
	list->count++;
}

static uint32_t read_heartbeat(const struct vm_entry *entry, bool *valid)
{
	(void)sys_cache_data_invd_range(
		(void *)entry->hb,
		ROUND_UP(sizeof(*entry->hb), CONFIG_DCACHE_LINE_SIZE));

	*valid = entry->hb->magic == LIFECYCLE_HEARTBEAT_MAGIC;
	return entry->hb->count;
}

static int wait_heartbeat_advance(const struct vm_entry *entry, uint32_t after,
				  uint32_t *observed)
{
	k_timepoint_t deadline = sys_timepoint_calc(HEARTBEAT_TIMEOUT);

	for (;;) {
		bool valid;
		uint32_t count = read_heartbeat(entry, &valid);

		if (valid && (count > after)) {
			if (observed != NULL) {
				*observed = count;
			}
			return 0;
		}
		if (sys_timepoint_expired(deadline)) {
			return -ETIMEDOUT;
		}
		k_msleep(HEARTBEAT_POLL_MS);
	}
}

static void vms_destroy_prefix(const struct vm_list *list, size_t count)
{
	for (size_t i = count; i > 0U; i--) {
		const struct vm_entry *entry = &list->entries[i - 1U];
		int ret = zvisor_vm_destroy(entry->vm);

		if (ret != 0) {
			printk("vm%" PRIu32 ": destroy failed (%d)\n", entry->id, ret);
		}
	}
}

/*
 * All-or-nothing startup policy: create and start every VM in order, and roll
 * back all previously created VMs if any step fails.
 */
static int vms_start_all_or_rollback(const struct vm_list *list)
{
	for (size_t i = 0U; i < list->count; i++) {
		const struct vm_entry *entry = &list->entries[i];
		int ret;

		ret = zvisor_vm_create(entry->vm);
		if (ret == 0) {
			ret = zvisor_vm_start(entry->vm);
		}
		if (ret != 0) {
			printk("vm%" PRIu32 ": start failed (%d), rolling back all VMs\n",
			       entry->id, ret);
			vms_destroy_prefix(list, i + 1U);
			return ret;
		}
	}

	return 0;
}

static int expect_state(const struct vm_entry *entry, enum zvisor_vm_state expected)
{
	struct zvisor_vm_status status;
	int ret = zvisor_vm_status_get(entry->vm, &status);

	if (ret != 0) {
		return ret;
	}

	return (status.state == expected) ? 0 : -EIO;
}

static int exercise_vm_lifecycle(const struct vm_entry *entry)
{
	uint32_t after;
	int ret;

	ret = zvisor_vm_stop(entry->vm);
	if (ret == 0) {
		ret = expect_state(entry, ZVISOR_VM_STOPPED);
	}
	if (ret != 0) {
		return ret;
	}
	printk("vm%" PRIu32 ": stopped\n", entry->id);

	ret = zvisor_vm_reset(entry->vm);
	if (ret == 0) {
		ret = expect_state(entry, ZVISOR_VM_READY);
	}
	if (ret != 0) {
		return ret;
	}
	printk("vm%" PRIu32 ": reset to READY\n", entry->id);

	ret = zvisor_vm_start(entry->vm);
	if (ret == 0) {
		ret = expect_state(entry, ZVISOR_VM_RUNNING);
	}
	if (ret == 0) {
		ret = wait_heartbeat_advance(entry, 0U, &after);
	}
	if (ret != 0) {
		return ret;
	}
	printk("vm%" PRIu32 ": restarted (heartbeat %" PRIu32 ")\n", entry->id, after);

	return 0;
}

int main(void)
{
	struct vm_list list = {0};
	int ret;

	ret = zvisor_boot_status_get();
	if (ret != 0) {
		printk("ZVisor init failed (%d)\n", ret);
		return ret;
	}

	ret = zvisor_vm_foreach(collect_vm, &list);
	if ((ret != 0) || (list.err != 0) || (list.count == 0U)) {
		ret = (ret != 0) ? ret : ((list.err != 0) ? list.err : -ENOENT);
		printk("VM discovery failed (%d)\n", ret);
		return ret;
	}
	printk("Discovered %zu DEFINED VMs\n", list.count);

	ret = vms_start_all_or_rollback(&list);
	if (ret != 0) {
		return ret;
	}

	for (size_t i = 0U; i < list.count; i++) {
		uint32_t count;

		ret = wait_heartbeat_advance(&list.entries[i], 0U, &count);
		if (ret != 0) {
			printk("vm%" PRIu32 ": Guest heartbeat timeout\n", list.entries[i].id);
			vms_destroy_prefix(&list, list.count);
			return ret;
		}
		printk("vm%" PRIu32 ": running (heartbeat %" PRIu32 ")\n",
		       list.entries[i].id, count);
	}

	ret = exercise_vm_lifecycle(&list.entries[0]);
	if (ret != 0) {
		printk("vm%" PRIu32 ": lifecycle transition failed (%d)\n",
		       list.entries[0].id, ret);
		vms_destroy_prefix(&list, list.count);
		return ret;
	}

	vms_destroy_prefix(&list, list.count);
	for (size_t i = 0U; i < list.count; i++) {
		ret = expect_state(&list.entries[i], ZVISOR_VM_DEFINED);
		if (ret != 0) {
			printk("vm%" PRIu32 ": expected DEFINED after destroy\n",
			       list.entries[i].id);
			return ret;
		}
	}

	printk("ZVisor lifecycle sample complete: %zu VMs\n", list.count);
	return 0;
}
