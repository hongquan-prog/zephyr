/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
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

static uint32_t host_mask;
static atomic_t entry_released;
static struct k_thread handoff;
static K_KERNEL_STACK_DEFINE(handoff_stack, CONFIG_MAIN_STACK_SIZE);

uint32_t zvisor_host_cpu_mask_get(void)
{
	return !k_is_pre_kernel() && zvisor_vms_accessible() ? host_mask : 0U;
}

bool zvisor_guest_entry_released(void)
{
	return atomic_get(&entry_released) != 0;
}

static void release_guests(void)
{
	atomic_set(&entry_released, 1);
	zvisor_vcpu_threads_boot_complete();
}

static int pin_inactive(k_tid_t thread, unsigned int cpu)
{
	bool suspended = (thread->base.thread_state & _THREAD_SUSPENDED) != 0U;
	int ret;

	if (!suspended) {
		k_thread_suspend(thread);
	}
	ret = k_thread_cpu_pin(thread, (int)cpu);
	if (!suspended) {
		k_thread_resume(thread);
	}
	return ret;
}

/* Never change another thread's affinity under the thread monitor lock. */
static void find_conflict(const struct k_thread *thread, void *arg)
{
	k_tid_t *found = arg;

	if (*found != NULL || thread == k_current_get() || thread->base.is_idle ||
	    (thread->base.cpu_mask & ~host_mask) == 0U) {
		return;
	}
	if (host_mask == 0U && thread == k_work_queue_thread_get(&k_sys_work_q)) {
		return;
	}
	*found = (k_tid_t)thread;
}

static void move_boot_thread(void *boot, void *result, void *unused)
{
	ARG_UNUSED(unused);
	*(int *)result = pin_inactive(boot, arch_curr_cpu()->id);
}

static void finish_boot(void *boot, void *unused1, void *unused2)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	/* No vCPU waits on main directly. STOP can still cancel a pending start. */
	if (k_thread_join(boot, K_FOREVER) != 0) {
		return;
	}
	release_guests();
}

static int prepare_host_threads(unsigned int cpu)
{
	k_tid_t conflict;
	int ret;

	if (host_mask == 0U &&
	    (IS_ENABLED(CONFIG_SHELL) || IS_ENABLED(CONFIG_LOG_PROCESS_THREAD))) {
		LOG_ERR("Host shell and deferred logging require a Host CPU");
		return -ENOTSUP;
	}
#if defined(CONFIG_ZVISOR_SHELL_THREAD_CPU) && CONFIG_ZVISOR_SHELL_THREAD_CPU >= 0
	if ((host_mask & BIT(CONFIG_ZVISOR_SHELL_THREAD_CPU)) == 0U) {
		LOG_ERR("UART shell assigned to a Guest CPU");
		return -EINVAL;
	}
#endif
	/* Boot services have static lifetimes until the application takes control. */
	for (;;) {
		conflict = NULL;
		k_thread_foreach(find_conflict, &conflict);
		if (conflict == NULL) {
			break;
		}
		if (host_mask == 0U) {
			LOG_ERR("Host thread %p requires a Host CPU", conflict);
			return -EBUSY;
		}
		ret = pin_inactive(conflict, cpu);
		if (ret != 0) {
			return ret;
		}
	}

	if (host_mask == 0U) {
		/* No ordinary Host work may be queued after the boot handoff. */
		ret = k_work_queue_drain(&k_sys_work_q, true);
		if (ret < 0) {
			return ret;
		}
		k_thread_create(&handoff, handoff_stack, K_KERNEL_STACK_SIZEOF(handoff_stack),
				finish_boot, k_current_get(), NULL, NULL,
				K_PRIO_PREEMPT(0), 0, K_FOREVER);
	} else if ((host_mask & BIT(0)) == 0U) {
		int result = -EIO;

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
	return 0;
}

int zvisor_cpu_init(void)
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
	host_mask = online & ~guests;
	timer_cpu = host_mask != 0U ? u32_count_trailing_zeros(host_mask) : 0U;
	ret = zvisor_arch_cpu_policy_init(online, guests, timer_cpu);
	if (ret != 0) {
		return ret;
	}
	LOG_DBG("Guest mask %#x Host mask %#x timer CPU %u", guests, host_mask, timer_cpu);
	return prepare_host_threads(timer_cpu);
}

void zvisor_cpu_release(void)
{
	if (host_mask == 0U) {
		k_thread_start(&handoff);
	} else {
		release_guests();
	}
}
