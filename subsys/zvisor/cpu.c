/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#ifdef CONFIG_SHELL_BACKEND_DUMMY
#include <zephyr/shell/shell_dummy.h>
#endif
#ifdef CONFIG_SHELL_BACKEND_SERIAL
#include <zephyr/shell/shell_uart.h>
#endif
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/zvisor/zvisor.h>

#include "cpu.h"
#include "zvisor_priv.h"

LOG_MODULE_REGISTER(zvisor_cpu, CONFIG_ZVISOR_LOG_LEVEL);

#if defined(CONFIG_TIMESLICING) && ZVISOR_GENERATED_VCPU_COUNT > 0
BUILD_ASSERT(CONFIG_TIMESLICE_SIZE == 0 ||
	     MIN(CONFIG_ZVISOR_VCPU_THREAD_PRIORITY, CONFIG_NUM_PREEMPT_PRIORITIES - 1) <
		     CONFIG_TIMESLICE_PRIORITY,
	     "Exclude vCPU threads from global time slicing");
#endif

static struct k_thread handoff;
static K_KERNEL_STACK_DEFINE(handoff_stack, CONFIG_MAIN_STACK_SIZE);

struct boot_service {
	k_tid_t thread;
	uint32_t original_mask;
};

struct host_check {
	struct boot_service *services;
	size_t count;
	uint32_t guests;
	bool conflict;
};

/* Only the boot thread and static services owned during startup may be moved. */
static int pin_boot_thread(k_tid_t thread, unsigned int cpu)
{
	int ret;

	k_thread_suspend(thread);
	ret = k_thread_cpu_pin(thread, (int)cpu);
	k_thread_resume(thread);
	return ret;
}

/* Never retain a thread from the monitor list after the callback returns. */
static void check_thread(const struct k_thread *thread, void *arg)
{
	struct host_check *check = arg;

	if (thread == k_current_get() || thread->base.is_idle ||
	    (thread->base.cpu_mask & check->guests) == 0U) {
		return;
	}
	for (size_t i = 0U; i < check->count; i++) {
		if (thread == check->services[i].thread &&
		    (thread->base.thread_state & _THREAD_SUSPENDED) == 0U) {
			check->services[i].original_mask = thread->base.cpu_mask;
			return;
		}
	}
	check->conflict = true;
}

static void move_boot_thread(void *boot, void *result, void *unused)
{
	ARG_UNUSED(unused);
	*(int *)result = pin_boot_thread(boot, arch_curr_cpu()->id);
}

static void finish_boot(void *boot, void *unused1, void *unused2)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	/* Stop requests can still cancel pending starts while main is running. */
	if (k_thread_join(boot, K_FOREVER) == 0) {
		zvisor_vcpu_threads_boot_complete();
	}
}

static int move_main(unsigned int cpu)
{
	int result = -EIO;
	int ret;

	/* The essential main thread cannot suspend or repin itself. */
	k_thread_create(&handoff, handoff_stack, K_KERNEL_STACK_SIZEOF(handoff_stack),
			move_boot_thread, k_current_get(), &result, NULL,
			K_PRIO_PREEMPT(0), 0, K_FOREVER);
	ret = k_thread_cpu_pin(&handoff, (int)cpu);
	if (ret != 0) {
		k_thread_abort(&handoff);
		return ret;
	}
	k_thread_start(&handoff);
	ret = k_thread_join(&handoff, K_FOREVER);
	return ret != 0 ? ret : result;
}

static int prepare_host_threads(uint32_t guests, uint32_t hosts, unsigned int cpu)
{
	struct boot_service services[] = {
		{.thread = k_work_queue_thread_get(&k_sys_work_q)},
#ifdef CONFIG_SHELL_BACKEND_SERIAL
		{.thread = shell_backend_uart_get_ptr()->thread},
#endif
#ifdef CONFIG_SHELL_BACKEND_DUMMY
		{.thread = shell_backend_dummy_get_ptr()->thread},
#endif
	};
	struct host_check check = {
		.services = services,
		.count = ARRAY_SIZE(services),
		.guests = guests,
	};
	size_t moved = 0U;
	int ret;

	if (hosts == 0U &&
	    (IS_ENABLED(CONFIG_SHELL) || IS_ENABLED(CONFIG_LOG_PROCESS_THREAD))) {
		LOG_ERR("Host shell and deferred logging require a Host CPU");
		return -ENOTSUP;
	}
#if defined(CONFIG_ZVISOR_SHELL_THREAD_CPU) && CONFIG_ZVISOR_SHELL_THREAD_CPU >= 0
	if ((guests & BIT(CONFIG_ZVISOR_SHELL_THREAD_CPU)) != 0U) {
		LOG_ERR("UART shell assigned to a Guest CPU");
		return -EINVAL;
	}
#endif
	k_thread_foreach(check_thread, &check);
	if (check.conflict) {
		LOG_ERR("Bind Host threads outside the Guest CPU mask %#x", guests);
		return -EBUSY;
	}

	if (hosts == 0U) {
		/* Even an empty queue needs its worker to acknowledge the drain. */
		if ((k_work_queue_thread_get(&k_sys_work_q)->base.cpu_mask & guests) == 0U) {
			LOG_ERR("System workqueue requires an online CPU for handoff");
			return -ENODEV;
		}
		ret = k_work_queue_drain(&k_sys_work_q, true);
		if (ret < 0) {
			return ret;
		}
		k_thread_create(&handoff, handoff_stack, K_KERNEL_STACK_SIZEOF(handoff_stack),
				finish_boot, k_current_get(), NULL, NULL,
				K_PRIO_PREEMPT(0), 0, K_FOREVER);
		return 0;
	}

	for (; moved < ARRAY_SIZE(services); moved++) {
		if (services[moved].original_mask == 0U) {
			continue;
		}
		ret = pin_boot_thread(services[moved].thread, cpu);
		if (ret != 0) {
			goto rollback;
		}
	}
	if ((guests & BIT(0)) == 0U) {
		return 0;
	}
	ret = move_main(cpu);
	if (ret == 0) {
		return 0;
	}

rollback:
	while (moved > 0U) {
		const struct boot_service *service = &services[--moved];

		if (service->original_mask != 0U) {
			(void)pin_boot_thread(service->thread,
					      u32_count_trailing_zeros(service->original_mask));
		}
	}
	return ret;
}

int zvisor_cpu_init(uint32_t *hosts)
{
	static const uint64_t physical[] = {
		DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_PATH(cpus), DT_REG_ADDR, (,))
	};
	uint32_t online = 0U;
	uint32_t guests = 0U;
	unsigned int timer_cpu;
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(physical); i++) {
		unsigned int cpu;

		if (zvisor_arch_cpu_phys_to_logical(physical[i], &cpu) == 0 &&
		    cpu < CONFIG_MP_MAX_NUM_CPUS) {
			online |= BIT(cpu);
		}
	}
	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		for (size_t i = 0; i < vm->config->vcpu_count; i++) {
			unsigned int cpu = vm->config->vcpus[i].data->lcpu;

			if (cpu >= CONFIG_MP_MAX_NUM_CPUS || (online & BIT(cpu)) == 0U) {
				LOG_ERR("Guest CPU unavailable at partition handoff");
				return -ENODEV;
			}
			if ((guests & BIT(cpu)) != 0U) {
				return -EINVAL;
			}
			guests |= BIT(cpu);
		}
	}
	*hosts = online & ~guests;
	timer_cpu = *hosts != 0U ? u32_count_trailing_zeros(*hosts) : 0U;
	ret = prepare_host_threads(guests, *hosts, timer_cpu);
	if (ret != 0) {
		return ret;
	}
	zvisor_arch_timer_cpu_set(timer_cpu);
	return 0;
}

void zvisor_cpu_release(uint32_t hosts)
{
	if (hosts == 0U) {
		k_thread_start(&handoff);
	} else {
		zvisor_vcpu_threads_boot_complete();
	}
}
