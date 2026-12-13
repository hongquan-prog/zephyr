/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/ztest.h>
#include <zephyr/zvisor/zvisor.h>

static struct k_thread worker;
static int worker_cpu = -1;

static void record_cpu(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	worker_cpu = arch_curr_cpu()->id;
}

/* Only the application may start or move this thread from its default CPU0. */
static int create_worker(void)
{
	static K_KERNEL_STACK_DEFINE(worker_stack, 1024);

	k_thread_create(&worker, worker_stack, K_KERNEL_STACK_SIZEOF(worker_stack),
			record_cpu, NULL, NULL, NULL, 0, 0, K_FOREVER);
	return 0;
}

SYS_INIT(create_worker, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

ZTEST(zvisor_conflict, test_reject_host_thread_on_guest_cpu)
{
	zassert_equal(zvisor_boot_status_get(), -EBUSY);
	zassert_equal(zvisor_host_cpu_mask_get(), 0U);
	zassert_is_null(zvisor_vm_get_by_id(0U));
	zassert_equal(shell_backend_dummy_get_ptr()->thread->base.cpu_mask, BIT(0));
	zassert_equal(k_work_queue_thread_get(&k_sys_work_q)->base.cpu_mask, BIT(0));
	zassert_equal(worker_cpu, -1);
	k_thread_start(&worker);
	zassert_ok(k_thread_join(&worker, K_SECONDS(1)));
	zassert_equal(worker_cpu, 0);
}

ZTEST_SUITE(zvisor_conflict, NULL, NULL, NULL, NULL, NULL);
