/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/irq_offload.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#include "test_vm_runtime.h"

#define WAKE_CYCLES       64U
#define LOCAL_WAKE_CYCLES 8U
#define BUSY_ROUNDS       32U

struct signal_sample {
	struct zvisor_vcpu_thread *thread;
	unsigned int signals;
	bool from_isr;
	unsigned int cpu;
	uint32_t calls;
	uint32_t mask;
	atomic_val_t pending;
};

static atomic_t probe_active;
static k_tid_t probe_thread;
static uint32_t probe_calls;
static uint32_t probe_mask;
static atomic_t ipi_received[CONFIG_MP_MAX_NUM_CPUS];

void __real_arch_sched_directed_ipi(uint32_t cpu_bitmap);
void __wrap_arch_sched_directed_ipi(uint32_t cpu_bitmap);

void __wrap_arch_sched_directed_ipi(uint32_t cpu_bitmap)
{
	/* Count only the IPIs requested by the signaling thread or its ISR. */
	if (atomic_get(&probe_active) != 0 && !k_is_pre_kernel() &&
	    k_current_get() == probe_thread) {
		probe_calls++;
		probe_mask |= cpu_bitmap;
	}
	__real_arch_sched_directed_ipi(cpu_bitmap);
}

void z_trace_sched_ipi(void)
{
	atomic_inc(&ipi_received[arch_curr_cpu()->id]);
}

static void signal_burst(const void *arg)
{
	struct signal_sample *sample = (struct signal_sample *)arg;

	sample->cpu = arch_curr_cpu()->id;
	probe_calls = 0U;
	probe_mask = 0U;
	probe_thread = k_current_get();
	atomic_set(&probe_active, 1);
	for (unsigned int i = 0U; i < sample->signals; i++) {
		zvisor_vcpu_thread_signal(sample->thread);
	}
	atomic_clear(&probe_active);
	sample->calls = probe_calls;
	sample->mask = probe_mask;
	sample->pending = zvisor_vcpu_thread_ipi_pending(sample->thread);
}

static void signal_entry(void *p1, void *p2, void *p3)
{
	struct signal_sample *sample = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	if (sample->from_isr) {
		irq_offload(signal_burst, sample);
	} else {
		signal_burst(sample);
	}
}

static struct signal_sample signal_from(unsigned int cpu, unsigned int signals, bool from_isr)
{
	struct signal_sample sample = {
		.thread = test_target,
		.signals = signals,
		.from_isr = from_isr,
	};

	helper_run(cpu, signal_entry, &sample);
	zassert_equal(sample.cpu, cpu);
	return sample;
}

static void wake_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	zvisor_vcpu_wake(test_vcpu);
}

ZTEST(zvisor_vcpu_wake, test_remote_wake_cycles)
{
	vm_start_guest();
	wait_for_boot();
	for (unsigned int i = 0U; i < WAKE_CYCLES; i++) {
		uint32_t waits = guest_status(GUEST_WAITS);

		send_command('x');
		zvisor_vcpu_wake(test_vcpu);
		wait_for_guest(waits);
		zassert_equal(guest_status(GUEST_ECHOES), i + 1U, "cycle %u lost a wake", i);
	}
}

ZTEST(zvisor_vcpu_wake, test_local_wake_cycles)
{
	vm_start_guest();
	wait_for_boot();
	/*
	 * A thread on the vCPU CPU wakes it; the Guest runs once that thread
	 * leaves the CPU.
	 */
	for (unsigned int i = 0U; i < LOCAL_WAKE_CYCLES; i++) {
		uint32_t waits = guest_status(GUEST_WAITS);

		send_command('x');
		helper_run(VCPU_CPU, wake_entry, NULL);
		wait_for_guest(waits);
		zassert_equal(guest_status(GUEST_ECHOES), i + 1U, "cycle %u lost a wake", i);
	}
}

ZTEST(zvisor_vcpu_wake, test_busy_guest_acknowledges_ipi)
{
	uint32_t waits;
	atomic_val_t received;

	vm_start_guest();
	wait_for_boot();
	waits = guest_status(GUEST_WAITS);
	send_command('b');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_BUSY) == 1U, WAIT_US, k_msleep(1)),
		     "Guest did not enter busy polling");
	/*
	 * Busy polling stays inside the architecture run loop. Only its Guest
	 * entry acknowledgment clears the pending bit of each remote wake.
	 */
	for (unsigned int round = 0U; round < BUSY_ROUNDS; round++) {
		struct signal_sample sample;

		zassert_true(WAIT_FOR(zvisor_vcpu_thread_ipi_pending(test_target) == 0, WAIT_US,
				      k_msleep(1)), "round %u: stale pending IPI", round);
		received = atomic_get(&ipi_received[VCPU_CPU]);
		sample = signal_from(MGMT_CPU, 1U, round % 2U != 0U);
		zassert_equal(sample.calls, 1U, "round %u: no directed IPI", round);
		zassert_equal(sample.mask, BIT(VCPU_CPU));
		zassert_true(WAIT_FOR(atomic_get(&ipi_received[VCPU_CPU]) > received, WAIT_US,
				      k_msleep(1)), "round %u: CPU1 took no IPI", round);
	}
	zassert_true(WAIT_FOR(zvisor_vcpu_thread_ipi_pending(test_target) == 0, WAIT_US,
			      k_msleep(1)), "busy Guest left a stale pending IPI");
	zassert_equal(guest_status(GUEST_WAITS), waits, "busy Guest executed WFI");
	send_command('s');
	wait_for_guest(waits);
}

ZTEST_SUITE(zvisor_vcpu_wake, NULL, vm_runtime_setup, vm_runtime_before, vm_runtime_after, NULL);
