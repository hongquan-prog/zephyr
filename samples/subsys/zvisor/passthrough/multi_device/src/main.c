/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/zvisor.h>

#include "device_status.h"

#define POLL_INTERVAL_MS 20
#define POLL_TIMEOUT     K_SECONDS(15)

static volatile struct device_sample_status *map_status(uintptr_t ram_base)
{
	uint8_t *mapped;

	k_mem_map_phys_bare(&mapped, ram_base + DEVICE_STATUS_OFFSET,
			    sizeof(struct device_sample_status),
			    K_MEM_CACHE_WB | K_MEM_PERM_RW);
	return (volatile struct device_sample_status *)mapped;
}

static bool status_ready(volatile struct device_sample_status *status)
{
	(void)sys_cache_data_invd_range(
		(void *)status,
		ROUND_UP(sizeof(*status), CONFIG_DCACHE_LINE_SIZE));
	return status->magic == DEVICE_STATUS_MAGIC;
}

int main(void)
{
	volatile struct device_sample_status *vm0_status;
	volatile struct device_sample_status *vm1_status;
	k_timepoint_t deadline;
	int ret;

	ret = zvisor_boot_status_get();
	if (ret != 0) {
		printk("ZVisor init failed (%d)\n", ret);
		return ret;
	}

	vm0_status = map_status(DT_REG_ADDR(DT_NODELABEL(host_vm0_ram)));
	vm1_status = map_status(DT_REG_ADDR(DT_NODELABEL(host_vm1_ram)));

	deadline = sys_timepoint_calc(POLL_TIMEOUT);
	while (!status_ready(vm0_status) || !status_ready(vm1_status)) {
		if (sys_timepoint_expired(deadline)) {
			printk("Multi-device passthrough Guests timed out\n");
			return -ETIMEDOUT;
		}
		k_msleep(POLL_INTERVAL_MS);
	}

	if ((vm0_status->err != 0) || (vm1_status->err != 0)) {
		printk("Multi-device passthrough failed: vm0=%" PRId32 " vm1=%" PRId32 "\n",
		       vm0_status->err, vm1_status->err);
		return (vm0_status->err != 0) ? (int)vm0_status->err : (int)vm1_status->err;
	}

	printk("vm0 PL031 RTC ready: pid=0x%08" PRIx32 " irqs=%" PRIu32 "\n",
	       vm0_status->periph_id, vm0_status->metric);
	printk("vm1 PL061 GPIO ready: pid=0x%08" PRIx32 " value=0x%02" PRIx32 "\n",
	       vm1_status->periph_id, vm1_status->metric);
	printk("Multi-device passthrough complete: 2 VMs\n");
	return 0;
}
