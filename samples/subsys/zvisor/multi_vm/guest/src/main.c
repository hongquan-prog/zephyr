/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>

#include "sample_status.h"

#define CPU_CHECKS     3U
#define CPU_STACK_SIZE 1024U

static K_THREAD_STACK_ARRAY_DEFINE(cpu_stacks, CONFIG_MP_MAX_NUM_CPUS, CPU_STACK_SIZE);
static K_SEM_DEFINE(cpus_done, 0, CONFIG_MP_MAX_NUM_CPUS);
static struct k_thread cpu_threads[CONFIG_MP_MAX_NUM_CPUS];
static bool cpu_checked[CONFIG_MP_MAX_NUM_CPUS];

static volatile struct zvisor_sample_status *sample_status_get(void)
{
	uintptr_t address = DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) + SAMPLE_STATUS_OFFSET;

	return (volatile struct zvisor_sample_status *)address;
}

static void sample_status_clear(void)
{
	volatile struct zvisor_sample_status *status = sample_status_get();

	status->magic = 0U;
	status->expected_cpus = 0U;
	status->ready_cpus = 0U;
	BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS == ARRAY_SIZE(status->heartbeat));
	for (size_t i = 0; i < ARRAY_SIZE(status->heartbeat); i++) {
		status->heartbeat[i] = 0U;
	}
	barrier_dmem_fence_full();
}

static void sample_status_publish(uint32_t ready_cpus)
{
	volatile struct zvisor_sample_status *status = sample_status_get();

	status->expected_cpus = CONFIG_MP_MAX_NUM_CPUS;
	status->ready_cpus = ready_cpus;
	barrier_dmem_fence_full();
	status->magic = SAMPLE_STATUS_MAGIC;
	barrier_dmem_fence_full();
}

static void check_cpu(void *arg, void *unused1, void *unused2)
{
	unsigned int cpu = POINTER_TO_UINT(arg);
	bool correct_cpu = true;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	for (unsigned int i = 0U; i < CPU_CHECKS; i++) {
		unsigned int key = irq_lock();

		correct_cpu &= arch_curr_cpu()->id == cpu;
		irq_unlock(key);
		k_sleep(K_MSEC(20U + cpu * 10U));
	}
	cpu_checked[cpu] = correct_cpu;
	k_sem_give(&cpus_done);
	for (;;) {
		sample_status_get()->heartbeat[cpu]++;
		k_msleep(10);
	}
}

static int start_cpu_checks(void)
{
	for (unsigned int cpu = 0U; cpu < CONFIG_MP_MAX_NUM_CPUS; cpu++) {
		int ret;

		k_thread_create(&cpu_threads[cpu], cpu_stacks[cpu],
				K_THREAD_STACK_SIZEOF(cpu_stacks[cpu]), check_cpu,
				UINT_TO_POINTER(cpu), NULL, NULL, 1, 0, K_FOREVER);
		ret = k_thread_cpu_pin(&cpu_threads[cpu], cpu);
		if (ret != 0) {
			return ret;
		}
		k_thread_start(&cpu_threads[cpu]);
	}
	for (unsigned int cpu = 0U; cpu < CONFIG_MP_MAX_NUM_CPUS; cpu++) {
		if (k_sem_take(&cpus_done, K_SECONDS(5)) != 0) {
			return -ETIMEDOUT;
		}
	}
	for (unsigned int cpu = 0U; cpu < CONFIG_MP_MAX_NUM_CPUS; cpu++) {
		if (!cpu_checked[cpu]) {
			return -EIO;
		}
	}
	return 0;
}

int main(void)
{
	int ret;

	sample_status_clear();
	ret = start_cpu_checks();
	if (ret != 0) {
		return ret;
	}
	sample_status_publish(CONFIG_MP_MAX_NUM_CPUS);
	return 0;
}
