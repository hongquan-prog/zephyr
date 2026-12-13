/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "test_vm_runtime.h"

ZTEST(zvisor_psci, test_psci_boot_cpu_off_denied)
{
	const struct arm64_stage2 *stage2;

	vm_start_guest();
	wait_for_boot();
	stage2 = zvisor_arm64_vcpu_arch(test_vcpu)->ctx.stage2;
	check_psci('o', -3);
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_RUNNING);
	zassert_equal(zvisor_vcpu_state_get(test_vcpu), ZVISOR_VCPU_RUNNING);
	zassert_equal(zvisor_arm64_vcpu_arch(test_vcpu)->ctx.stage2, stage2);
	zassert_false(test_vcpu->data->stop_requested);
	check_psci('o', -3);
	send_command('x');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_ECHOES) == 1U, WAIT_US, k_msleep(1)));
}

ZTEST(zvisor_psci, test_psci_affinity_and_duplicate_cpu_on)
{
	const struct zvisor_vcpu *secondary = &test_vm->config->vcpus[1];

	vm_start_guest();
	wait_for_boot();
	check_psci('a', 1);
	check_psci('n', 0);
	zassert_equal(zvisor_vcpu_state_get(secondary), ZVISOR_VCPU_RUNNING);
	zassert_not_null(zvisor_arm64_vcpu_arch(secondary)->ctx.stage2);
	zassert_false(secondary->data->starting);
	check_psci('a', 0);
	check_psci('n', -4);
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
	vm_start_guest();
	wait_for_boot();
	check_psci('a', 1);
}

ZTEST(zvisor_psci, test_psci_suspend_with_pending_irq_does_not_sleep)
{
	struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(test_vcpu);
	uint32_t reports;
	uint32_t waits;

	vm_start_guest();
	wait_for_boot();
	waits = guest_status(GUEST_WAITS);

	/* Stay in the busy loop so the 's' transition consumes its wake. */
	send_command('b');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_BUSY) == 1U, WAIT_US, k_msleep(1)),
		     "Guest did not enter busy polling");
	gicv3_virt_set_ppi_pending(&zvisor_arm64_vm_arch(test_vm)->vgic.state, 0U, 1U);
	send_command('s');
	wait_for_guest(waits);

	/*
	 * SGI 1 is enabled and pending when PSCI_CPU_SUSPEND runs. The
	 * pending virtual interrupt must turn the wait into an immediate
	 * re-entry instead of parking the vCPU without a wake source.
	 */
	reports = guest_status(GUEST_PSCI_SEQ);
	send_command('z');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_PSCI_SEQ) != reports, WAIT_US, k_msleep(1)),
		     "PSCI suspend reported no result");
	zassert_equal(guest_status(GUEST_PSCI_RESULT), 0U);
	zassert_false(zvisor_vcpu_thread_is_waiting(thread),
		      "PSCI suspend slept with a pending virtual interrupt");
	zassert_false(zvisor_arm64_vcpu_arch(test_vcpu)->wake.armed);
	zassert_ok(zvisor_vm_stop(test_vm));
}

ZTEST(zvisor_psci, test_psci_suspend_without_pending_irq_waits_for_wake)
{
	struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(test_vcpu);
	uint32_t reports;
	uint32_t waits;

	vm_start_guest();
	wait_for_boot();
	waits = guest_status(GUEST_WAITS);
	reports = guest_status(GUEST_PSCI_SEQ);

	send_command('z');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_SUSPEND) == 1U, WAIT_US, k_msleep(1)),
		     "Guest did not reach PSCI standby");
	zassert_true(WAIT_FOR(zvisor_vcpu_thread_is_waiting(thread), WAIT_US, k_msleep(1)),
		     "PSCI suspend without a pending interrupt did not wait");
	zassert_false(zvisor_arm64_vcpu_arch(test_vcpu)->wake.armed);
	zassert_equal(guest_status(GUEST_PSCI_SEQ), reports,
		      "PSCI suspend returned before the vCPU blocked");

	/* The Guest has no timer armed, so only an explicit wake resumes it. */
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_PSCI_SEQ) != reports, WAIT_US, k_msleep(1)),
		     "PSCI suspend did not return after the wake");
	zassert_equal(guest_status(GUEST_PSCI_RESULT), 0U);
	wait_for_guest(waits);
	zassert_ok(zvisor_vm_stop(test_vm));
}

ZTEST(zvisor_psci, test_psci_secondary_cpu_off_and_reactivation)
{
	const struct zvisor_vcpu *secondary = &test_vm->config->vcpus[1];
	struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(secondary);

	vm_start_guest();
	wait_for_boot();
	for (uint32_t i = 0U; i < 3U; i++) {
		check_psci('q', 0);
		zassert_true(WAIT_FOR(guest_status(GUEST_SECONDARY) == i + 1U &&
				      zvisor_vcpu_state_get(secondary) == ZVISOR_VCPU_OFFLINE,
				      WAIT_US, k_msleep(1)));
		zassert_false(secondary->data->executing);
		zassert_false(secondary->data->starting);
		zassert_equal(zvisor_vcpu_thread_get(secondary), thread);
		zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
		check_psci('a', 1);
	}
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
	vm_start_guest();
	wait_for_boot();
	check_psci('a', 1);
	zassert_equal(guest_status(GUEST_SECONDARY), 0U);
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
}

ZTEST(zvisor_psci, test_psci_system_off)
{
	const struct zvisor_vcpu *secondary = &test_vm->config->vcpus[1];

	vm_start_guest();
	wait_for_boot();
	check_psci('n', 0);
	zassert_equal(zvisor_vcpu_state_get(secondary), ZVISOR_VCPU_RUNNING);

	send_command('x');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_ECHOES) == 1U, WAIT_US, k_msleep(1)));

	send_command('d');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(zvisor_vm_state_get(test_vm) == ZVISOR_VM_STOPPED,
			      WAIT_US, k_msleep(1)),
		     "PSCI SYSTEM_OFF did not stop the VM");
	zassert_false(zvisor_vm_fault_pending(test_vm));
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
	check_quiescence(ZVISOR_VM_STOPPED);

	vm_start_guest();
	wait_for_boot();
	check_psci('a', 1);
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
}

ZTEST(zvisor_psci, test_psci_secondary_system_off)
{
	vm_start_guest();
	wait_for_boot();

	send_command('D');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(zvisor_vm_state_get(test_vm) == ZVISOR_VM_STOPPED,
			      WAIT_US, k_msleep(1)),
		     "Secondary PSCI SYSTEM_OFF did not stop the VM");
	zassert_false(zvisor_vm_fault_pending(test_vm));
	zassert_equal(guest_status(GUEST_SECONDARY), 1U);
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
	check_quiescence(ZVISOR_VM_STOPPED);
}

static void check_system_reset(uint8_t command)
{
	atomic_val_t run = atomic_get(&test_target->run_seq);
	atomic_val_t stop = atomic_get(&test_target->stop_req_seq);

	send_command('x');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_ECHOES) == 1U, WAIT_US, k_msleep(1)));

	send_command(command);
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(atomic_get(&test_target->run_seq) == run + 1 &&
			      guest_status(GUEST_ECHOES) == 0U &&
			      guest_status(GUEST_BOOTS) == 1U &&
			      guest_status(GUEST_WAITS) > 0U &&
			      guest_waiting() &&
			      zvisor_vm_state_get(test_vm) == ZVISOR_VM_RUNNING,
			      WAIT_US, k_msleep(1)),
		     "PSCI command %c did not reboot the VM from cleared RAM", command);
	zassert_equal(atomic_get(&test_target->stop_req_seq), stop + 1);
	zassert_equal(atomic_get(&test_target->stop_ack_seq), stop + 1);
	zassert_false(zvisor_vm_fault_pending(test_vm));
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
	check_psci('a', 1);
}

ZTEST(zvisor_psci, test_psci_system_reset)
{
	const struct zvisor_vcpu *secondary = &test_vm->config->vcpus[1];

	vm_start_guest();
	wait_for_boot();
	check_psci('n', 0);
	zassert_equal(zvisor_vcpu_state_get(secondary), ZVISOR_VCPU_RUNNING);
	check_system_reset('r');
	check_system_reset('R');

	send_command('x');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_ECHOES) == 1U, WAIT_US, k_msleep(1)));
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
}

ZTEST(zvisor_psci, test_psci_destroy_with_pending_reset)
{
	struct k_mutex *control = &test_vm->data->control_mutex;
	bool parked;
	int ret;

	vm_start_guest();
	wait_for_boot();
	/* Keep the lifecycle owner in control until the boot vCPU has to defer RESET. */
	zassert_ok(k_mutex_lock(control, TIMEOUT));
	send_command('R');
	zvisor_vcpu_wake(test_vcpu);
	parked = WAIT_FOR(guest_status(GUEST_SECONDARY) == 1U &&
			  zvisor_vcpu_thread_state_get(test_target) == ZVISOR_VCPU_THREAD_PARKED,
			  WAIT_US, k_msleep(1));
	ret = zvisor_vm_destroy(test_vm);
	zassert_ok(k_mutex_unlock(control));
	zassert_true(parked);
	zassert_ok(ret);
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_DEFINED);
	zassert_is_null(zvisor_vcpu_thread_get(test_vcpu));
}

ZTEST(zvisor_psci, test_secondary_reset_with_suspended_boot_vcpu)
{
	int64_t start;
	int64_t elapsed;
	int ret;

	vm_start_guest();
	wait_for_boot();
	check_psci('h', 0);
	k_thread_suspend(&test_target->kernel);
	start = k_uptime_ticks();
	send_command('r');
	ret = zvisor_vm_fault_wait(test_vm, TIMEOUT);
	elapsed = k_uptime_ticks() - start;
	k_thread_resume(&test_target->kernel);

	zassert_ok(ret);
	zassert_true(elapsed + 1 >= k_ms_to_ticks_ceil64(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS));
	zassert_equal(guest_status(GUEST_SECONDARY), 1U);
	zassert_true(WAIT_FOR(zvisor_vm_state_get(test_vm) == ZVISOR_VM_FAULTED,
			      WAIT_US, k_msleep(1)));
	check_quiescence(ZVISOR_VM_FAULTED);
	zassert_ok(zvisor_vm_reset(test_vm));
	vm_start_guest();
	wait_for_boot();
	zassert_equal(zvisor_vm_fault_wait(test_vm, K_NO_WAIT), -EAGAIN);
}

ZTEST(zvisor_psci, test_psci_reset_drain_timeout)
{
	atomic_val_t run;
	int64_t start;
	int64_t elapsed;
	int ret;

	vm_start_guest();
	wait_for_boot();
	run = atomic_get(&test_target->run_seq);
	/* Hold a real VM operation open past the stop deadline. */
	zassert_true(zvisor_vm_operation_begin(test_vm));
	start = k_uptime_ticks();
	send_command('r');
	zvisor_vcpu_wake(test_vcpu);
	ret = zvisor_vm_fault_wait(test_vm, TIMEOUT);
	elapsed = k_uptime_ticks() - start;
	zvisor_vm_operation_end(test_vm);
	zassert_ok(ret);
	zassert_true(elapsed + 1 >= k_ms_to_ticks_ceil64(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS));
	zassert_true(WAIT_FOR(zvisor_vm_state_get(test_vm) == ZVISOR_VM_FAULTED,
			      WAIT_US, k_msleep(1)));
	check_quiescence(ZVISOR_VM_FAULTED);
	zassert_equal(atomic_get(&test_target->run_seq), run);
	zassert_ok(zvisor_vm_reset(test_vm));
	vm_start_guest();
	wait_for_boot();
}

ZTEST_SUITE(zvisor_psci, NULL, vm_runtime_setup, vm_runtime_before, vm_runtime_after, NULL);
