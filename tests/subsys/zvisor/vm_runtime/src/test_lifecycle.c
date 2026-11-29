/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "test_vm_runtime.h"

ZTEST(zvisor_vm_lifecycle, test_stop_from_wfe_loop)
{
	uint32_t waits;

	vm_start_guest();
	wait_for_boot();
	waits = guest_status(GUEST_WAITS);
	send_command('e');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_WFE) == 1U, WAIT_US, k_msleep(1)),
		     "Guest did not enter the WFE loop");
	/*
	 * QEMU TCG executes WFE as a yield and never takes the HCR_EL2.TWE
	 * trap, so the loop stays in the Guest between its mailbox polls.
	 */
	k_msleep(20);
	zassert_equal(guest_status(GUEST_WAITS), waits, "the WFE loop executed WFI");
	zassert_ok(zvisor_vm_stop(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_STOPPED);
	zassert_false(guest_entered());
}

ZTEST(zvisor_vm_lifecycle, test_stop_from_irq_masked_guest)
{
	enter_spin();
	/* The Guest never exits by itself; the stop IPI forces the exit. */
	zassert_ok(zvisor_vm_stop(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_STOPPED);
	zassert_false(guest_entered());
}

ZTEST(zvisor_vm_lifecycle, test_guest_fault_quiesces_before_publication)
{
	vm_start_guest();
	wait_for_boot();
	check_psci('n', 0);
	send_command('f');
	zvisor_vcpu_wake(test_vcpu);
	zassert_ok(zvisor_vm_fault_wait(test_vm, TIMEOUT));
	zassert_ok(zvisor_vm_fault_wait(test_vm, K_NO_WAIT));
	zassert_true(WAIT_FOR(zvisor_vm_state_get(test_vm) == ZVISOR_VM_FAULTED,
			      WAIT_US, k_msleep(1)));
	check_quiescence(ZVISOR_VM_FAULTED);
	zassert_true(zvisor_vm_fault_pending(test_vm));
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
	zassert_equal(zvisor_vm_stop(test_vm), -EIO);
	zassert_not_equal(zvisor_vm_start(test_vm), 0);
	zassert_ok(zvisor_vm_reset(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_READY);
	zassert_false(zvisor_vm_fault_pending(test_vm));
	zassert_equal(zvisor_vm_fault_wait(test_vm, K_NO_WAIT), -EAGAIN);
	vm_start_guest();
	wait_for_boot();
	check_psci('a', 1);
}

ZTEST(zvisor_vm_lifecycle, test_reset_state_matrix)
{
	static const enum zvisor_vm_state states[] = {
		ZVISOR_VM_READY, ZVISOR_VM_RUNNING, ZVISOR_VM_STOPPED, ZVISOR_VM_FAULTED,
	};
	struct zvisor_vcpu_boot boot = test_vm->config->boot.params;

	for (size_t i = 0U; i < ARRAY_SIZE(states); i++) {
		if (states[i] != ZVISOR_VM_READY) {
			vm_start_guest();
			wait_for_boot();
		}
		if (states[i] == ZVISOR_VM_STOPPED) {
			zassert_ok(zvisor_vm_stop(test_vm));
		} else if (states[i] == ZVISOR_VM_FAULTED) {
			send_command('f');
			zvisor_vcpu_wake(test_vcpu);
			zassert_true(WAIT_FOR(zvisor_vm_state_get(test_vm) == ZVISOR_VM_FAULTED,
					      WAIT_US, k_msleep(1)));
		}
		zassert_equal(zvisor_vm_state_get(test_vm), states[i]);
		zassert_ok(zvisor_vm_reset(test_vm));
		zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_READY);
		zassert_false(zvisor_vm_fault_pending(test_vm));
		zassert_equal(zvisor_vcpu_thread_get(test_vcpu), test_target);
		for (size_t j = 0U; j < test_vm->config->vcpu_count; j++) {
			zassert_equal(zvisor_vcpu_state_get(&test_vm->config->vcpus[j]),
				      ZVISOR_VCPU_OFFLINE);
		}
		zassert_equal(zvisor_vcpu_power_on(test_vcpu, &boot), -ECANCELED);
	}
	zassert_ok(zvisor_vm_destroy(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_DEFINED);
	zassert_ok(zvisor_vm_destroy(test_vm));
	zassert_equal(zvisor_vm_start(test_vm), -EACCES);
	zassert_equal(zvisor_vm_reset(test_vm), -EACCES);
	zassert_ok(zvisor_vm_create(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_READY);
	zassert_equal(zvisor_vm_create(test_vm), -EALREADY);
	vm_start_guest();
	wait_for_boot();
	zassert_equal(zvisor_vm_start(test_vm), -EALREADY);
}

static void verify_clean_boot_cycle(uint32_t cycle)
{
	const struct zvisor_vcpu *secondary = &test_vm->config->vcpus[1];
	struct zvisor_vcpu_arch *boot_arch = zvisor_arm64_vcpu_arch(test_vcpu);
	uint32_t waits;

	/* Commands must work on every cycle. */
	waits = guest_status(GUEST_WAITS);
	send_command('x');
	zvisor_vcpu_wake(test_vcpu);
	wait_for_guest(waits);
	zassert_equal(guest_status(GUEST_ECHOES), 1U, "cycle %u lost a command", cycle);

	/* Virtual timer and vGIC must start clean and fire PPI 27. */
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));
	waits = guest_status(GUEST_WAITS);
	send_command('t');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_VTIMER) == 1U, WAIT_US, k_msleep(1)),
		     "cycle %u virtual timer did not fire", cycle);
	wait_for_guest(waits);
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U,
		      "cycle %u observed stale timer or spurious IRQ", cycle);

	/* Secondary vCPU must begin OFFLINE and come back via PSCI CPU_ON. */
	zassert_equal(zvisor_vcpu_state_get(secondary), ZVISOR_VCPU_OFFLINE);
	check_psci('a', 1);
	check_psci('n', 0);
	zassert_equal(zvisor_vcpu_state_get(secondary), ZVISOR_VCPU_RUNNING);
	zassert_not_null(zvisor_arm64_vcpu_arch(secondary)->ctx.stage2);
	check_psci('a', 0);
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
}

ZTEST(zvisor_vm_lifecycle, test_multi_cycle_clean_restart)
{
	struct zvisor_vcpu_arch *boot_arch = zvisor_arm64_vcpu_arch(test_vcpu);

	zassert_true(test_vm->config->vcpu_count > 1U);

	/* Cycle 1: initial start from READY. */
	vm_start_guest();
	wait_for_boot();
	verify_clean_boot_cycle(1U);

	/* Leave an asserted vtimer and online secondary vCPU before stop. */
	send_command('p');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_VTIMER_PENDING) == 1U &&
			      arm64_vtimer_pending(&boot_arch->vtimer),
			      WAIT_US, k_msleep(1)),
		     "cycle 1 virtual timer did not latch pending");
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
	zassert_equal(zvisor_vcpu_thread_get(test_vcpu), test_target);
	zassert_equal(zvisor_vcpu_thread_state_get(test_target), ZVISOR_VCPU_THREAD_PARKED);
	zassert_equal(k_thread_join(&test_target->kernel, K_NO_WAIT), -EBUSY);
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));

	/* Cycle 2: direct start from STOPPED rebuilds RAM, vtimer, vGIC, vCPUs. */
	vm_start_guest();
	wait_for_boot();
	verify_clean_boot_cycle(2U);

	/* Leave an armed Host wake timer and online secondary before reset. */
	send_command('l');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_VTIMER_LONG) == 1U &&
			      boot_arch->wake.armed && guest_waiting(),
			      WAIT_US, k_msleep(1)),
		     "cycle 2 wake timer was not armed");
	zassert_ok(zvisor_vm_reset(test_vm));
	check_quiescence(ZVISOR_VM_READY);
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));

	/* Cycle 3: start from READY after direct RUNNING -> reset. */
	vm_start_guest();
	wait_for_boot();
	verify_clean_boot_cycle(3U);

	/* Stop then reset from STOPPED with pending vtimer and online secondary. */
	send_command('p');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_VTIMER_PENDING) == 1U &&
			      arm64_vtimer_pending(&boot_arch->vtimer),
			      WAIT_US, k_msleep(1)),
		     "cycle 3 virtual timer did not latch pending");
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
	zassert_ok(zvisor_vm_reset(test_vm));
	check_quiescence(ZVISOR_VM_READY);
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));

	/* Cycle 4: start from READY after STOPPED -> reset. */
	vm_start_guest();
	wait_for_boot();
	verify_clean_boot_cycle(4U);

	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
}

ZTEST_SUITE(zvisor_vm_lifecycle, NULL, vm_runtime_setup, vm_runtime_before,
	    vm_runtime_after, NULL);
