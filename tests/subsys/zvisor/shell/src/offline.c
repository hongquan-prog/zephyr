/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/smp.h>
#include <zephyr/ztest.h>
#include <zephyr/zvisor/zvisor.h>

static int pin_result = -EINVAL;
static K_SEM_DEFINE(work_done, 0, 1);

static int bind_workqueue(void)
{
	k_tid_t worker = k_work_queue_thread_get(&k_sys_work_q);

	k_thread_suspend(worker);
	pin_result = k_thread_cpu_pin(worker, 1);
	k_thread_resume(worker);
	return pin_result;
}

SYS_INIT(bind_workqueue, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static void signal_done(struct k_work *work)
{
	ARG_UNUSED(work);
	k_sem_give(&work_done);
}

ZTEST(zvisor_offline, test_reject_offline_workqueue_before_drain)
{
	static K_WORK_DEFINE(probe, signal_done);

	zassert_ok(pin_result);
	zassert_equal(zvisor_boot_status_get(), -ENODEV);
	zassert_is_null(zvisor_vm_get_by_id(0U));
	zassert_equal(k_work_queue_thread_get(&k_sys_work_q)->base.cpu_mask, BIT(1));

	/* Failed handoff must leave the queue usable on its original CPU. */
	k_smp_cpu_start(1, NULL, NULL);
	zassert_true(k_work_submit(&probe) > 0);
	zassert_ok(k_sem_take(&work_done, K_SECONDS(1)));
}

ZTEST_SUITE(zvisor_offline, NULL, NULL, NULL, NULL, NULL);
