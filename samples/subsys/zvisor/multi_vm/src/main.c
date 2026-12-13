/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/zvisor.h>
#include <zephyr/zvisor_generated.h>

#include "sample_status.h"

#define SAMPLE_STATUS_POLL_MS 10
#define SAMPLE_STATUS_TIMEOUT K_SECONDS(20)
#define SAMPLE_VM_SLOTS       MAX(ZVISOR_GENERATED_VM_COUNT, 1)

struct vm_observer {
	const struct zvisor_vm *vm;
	volatile struct zvisor_sample_status *status;
	uint32_t id;
	size_t vcpu_count;
};

static struct vm_observer observers[SAMPLE_VM_SLOTS];
static size_t observer_count;
static size_t observer_vcpu_count;
static int observer_error;

static uintptr_t vm_ram_base(uint32_t id)
{
	if (id == 0U) {
		return DT_REG_ADDR(DT_NODELABEL(host_vm0_ram));
	}
	if (id == 1U) {
		return DT_REG_ADDR(DT_NODELABEL(host_vm1_ram));
	}
	return 0U;
}

static void observe_vm(const struct zvisor_vm *vm, void *user_data)
{
	struct zvisor_vm_status status;
	uintptr_t base;
	uint8_t *mapped;
	int ret;

	ARG_UNUSED(user_data);
	if (observer_error != 0) {
		return;
	}
	if (observer_count >= ARRAY_SIZE(observers)) {
		observer_error = -ENOSPC;
		return;
	}
	ret = zvisor_vm_status_get(vm, &status);
	if (ret != 0) {
		observer_error = ret;
		return;
	}
	base = vm_ram_base(status.id);
	if (base == 0U) {
		observer_error = -ENODEV;
		return;
	}
	/* The Guest publishes these words with its MMU off. */
	k_mem_map_phys_bare(&mapped, base + SAMPLE_STATUS_OFFSET,
			    sizeof(struct zvisor_sample_status),
			    K_MEM_CACHE_NONE | K_MEM_PERM_RW);
	observers[observer_count].vm = vm;
	observers[observer_count].status =
		(volatile struct zvisor_sample_status *)mapped;
	observers[observer_count].id = status.id;
	observers[observer_count].vcpu_count = status.vcpu_count;
	observer_vcpu_count += status.vcpu_count;
	observer_count++;
}

static bool guest_ready(const struct vm_observer *observer)
{
	volatile struct zvisor_sample_status *status = observer->status;

	if (status->magic != SAMPLE_STATUS_MAGIC) {
		return false;
	}
	/* Pairs with the Guest barrier between ready_cpus and magic. */
	barrier_dmem_fence_full();
	if (status->expected_cpus != observer->vcpu_count ||
	    status->ready_cpus != observer->vcpu_count) {
		return false;
	}
	for (size_t i = 0; i < ARRAY_SIZE(status->heartbeat); i++) {
		if (status->heartbeat[i] < 2U) {
			return false;
		}
	}
	return true;
}

static k_timepoint_t deadline;

/* A bounded boot diagnostic must not need a runnable Host thread. */
static void check_guests(struct k_timer *timer)
{
	const struct vm_observer *pending = NULL;

	for (size_t i = 0; i < observer_count; i++) {
		struct zvisor_vm_status status;
		struct vm_observer *observer = &observers[i];

		if (zvisor_vm_status_get(observer->vm, &status) != 0 ||
		    status.state != ZVISOR_VM_RUNNING || status.fault_pending) {
			printk("VM%u: Guest is no longer running\n", observer->id);
			return;
		}
		if (pending == NULL && !guest_ready(observer)) {
			pending = observer;
		}
	}
	if (pending != NULL) {
		if (sys_timepoint_expired(deadline)) {
			printk("VM%u: Guest readiness timed out\n", pending->id);
		} else {
			k_timer_start(timer, K_MSEC(SAMPLE_STATUS_POLL_MS), K_NO_WAIT);
		}
		return;
	}
	for (size_t i = 0; i < observer_count; i++) {
		printk("VM%u: ZVisor Guest ready: %zu CPUs\n", observers[i].id,
		       observers[i].vcpu_count);
	}
	printk("ZVisor SMP sample ready: %zu VMs, %zu vCPUs\n",
	       observer_count, observer_vcpu_count);
}

static K_TIMER_DEFINE(boot_check, check_guests, NULL);

int main(void)
{
	int ret;

	ret = zvisor_boot_status_get();
	if (ret != 0) {
		printk("ZVisor initialization failed (%d)\n", ret);
		return ret;
	}

	ret = zvisor_vm_foreach(observe_vm, NULL);
	if (ret != 0 || observer_error != 0 || observer_count == 0U) {
		ret = ret != 0 ? ret : observer_error;
		if (ret == 0) {
			ret = -ENOENT;
		}
		printk("ZVisor VM discovery failed (%d)\n", ret);
		return ret;
	}

	uint32_t hosts = zvisor_host_cpu_mask_get();

	if (POPCOUNT(hosts) + observer_vcpu_count != CONFIG_MP_MAX_NUM_CPUS ||
	    (hosts != 0U && (hosts & BIT(arch_curr_cpu()->id)) == 0U)) {
		printk("Invalid Host CPU assignment\n");
		return -EINVAL;
	}
	printk("Host CPU mask: 0x%x\n", hosts);
	if (!IS_ENABLED(CONFIG_ZVISOR_AUTO_START)) {
		for (size_t i = 0; i < observer_count; i++) {
			ret = zvisor_vm_create(observers[i].vm);
			if (ret == 0) {
				ret = zvisor_vm_start(observers[i].vm);
			}
			if (ret != 0) {
				printk("VM%u: startup failed (%d)\n", observers[i].id, ret);
				return ret;
			}
		}
	}
	deadline = sys_timepoint_calc(SAMPLE_STATUS_TIMEOUT);
	k_timer_start(&boot_check, K_MSEC(SAMPLE_STATUS_POLL_MS), K_NO_WAIT);
	return 0;
}
