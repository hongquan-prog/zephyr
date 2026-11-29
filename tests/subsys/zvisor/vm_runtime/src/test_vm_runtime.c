/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "test_vm_runtime.h"
#include "zvisor_priv.h"

BUILD_ASSERT(GUEST_MAILBOX_OFFSET + GUEST_CMD < DT_REG_SIZE(DT_NODELABEL(host_vm0_ram)),
	     "the Guest mailbox must lie in host_vm0_ram");

const struct zvisor_vm *test_vm;
const struct zvisor_vcpu *test_vcpu;
struct zvisor_vcpu_thread *test_target;

/* Host mapping of the Guest mailbox page. */
static uint8_t *mailbox;
static K_THREAD_STACK_DEFINE(helper_stack, 2048);
static struct k_thread helper_thread;

/* The Guest writes its status words with the MMU off, bypassing the cache. */
uint32_t guest_status(size_t offset)
{
	zassert_ok(sys_cache_data_invd_range(
		mailbox, ROUND_UP(GUEST_STATUS_SIZE, CONFIG_DCACHE_LINE_SIZE)));
	return sys_read32((mem_addr_t)&mailbox[offset]);
}

/* Post a command byte under the next sequence number. */
void send_command(uint8_t command)
{
	static uint32_t seq;
	uint8_t *word = &mailbox[GUEST_CMD];

	seq++;
	sys_write32((seq << 8) | command, (mem_addr_t)word);
	zassert_ok(sys_cache_data_flush_range(
		word, ROUND_UP(sizeof(uint32_t), CONFIG_DCACHE_LINE_SIZE)));
}

static void collect_vm(const struct zvisor_vm *found, void *unused)
{
	ARG_UNUSED(unused);
	test_vm = found;
}

void *vm_runtime_setup(void)
{
	if (test_vm == NULL) {
		zassert_ok(zvisor_vm_foreach(collect_vm, NULL));
		zassert_not_null(test_vm);
		zassert_equal(test_vm->config->payload.load_gpa, GUEST_RAM_GPA);
		test_vcpu = &test_vm->config->vcpus[0];
	}
	if (mailbox == NULL) {
		k_mem_map_phys_bare(&mailbox,
				    DT_REG_ADDR(DT_NODELABEL(host_vm0_ram)) + GUEST_MAILBOX_OFFSET,
				    CONFIG_MMU_PAGE_SIZE, K_MEM_CACHE_WB | K_MEM_PERM_RW);
	}
	return NULL;
}

void vm_runtime_before(void *unused)
{
	ARG_UNUSED(unused);

	if (zvisor_vm_state_get(test_vm) != ZVISOR_VM_DEFINED) {
		zassert_ok(zvisor_vm_destroy(test_vm));
	}
	zassert_ok(zvisor_vm_create(test_vm));
	test_target = zvisor_vcpu_thread_get(test_vcpu);
	zassert_not_null(test_target);
	zassert_equal(test_vcpu->data->lcpu, VCPU_CPU);
	zassert_equal(test_target->kernel.base.cpu_mask, BIT(VCPU_CPU));
	zassert_equal(zvisor_vcpu_thread_ipi_pending(test_target), 0);
}

void vm_runtime_after(void *unused)
{
	ARG_UNUSED(unused);
	zassert_ok(zvisor_vm_destroy(test_vm));
}

bool guest_waiting(void)
{
	struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(test_vcpu);

	return zvisor_vcpu_thread_is_waiting(thread);
}

bool guest_entered(void)
{
	k_spinlock_key_t key = k_spin_lock(&test_vm->data->lock);
	bool executing = test_vcpu->data->executing;

	k_spin_unlock(&test_vm->data->lock, key);
	return executing;
}

void vm_start_guest(void)
{
	struct zvisor_vcpu_thread *previous = test_target;

	zassert_ok(zvisor_vm_start(test_vm));
	test_target = zvisor_vcpu_thread_get(test_vcpu);
	zassert_not_null(test_target);
	if (previous != NULL) {
		zassert_equal(test_target, previous);
	}
	zassert_equal(test_target->kernel.base.cpu_mask, BIT(VCPU_CPU));
}

void wait_for_guest(uint32_t previous_waits)
{
	zassert_true(WAIT_FOR(guest_status(GUEST_WAITS) > previous_waits &&
			      zvisor_vcpu_thread_ipi_pending(test_target) == 0 && guest_waiting(),
			      WAIT_US, k_msleep(1)), "Guest did not reach another WFI");
}

/* Every start boots the Guest once from cleared private RAM. */
void wait_for_boot(void)
{
	wait_for_guest(0U);
	zassert_equal(guest_status(GUEST_BOOTS), 1U, "Guest did not boot once from cleared RAM");
	zassert_equal(guest_status(GUEST_ECHOES), 0U, "Guest state survived the restart");
}

void check_psci(uint8_t command, int32_t expected)
{
	uint32_t waits = guest_status(GUEST_WAITS);
	uint32_t reports = guest_status(GUEST_PSCI_SEQ);

	send_command(command);
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_PSCI_SEQ) != reports, WAIT_US, k_msleep(1)),
		     "command %c reported no PSCI result", command);
	zassert_equal((int32_t)guest_status(GUEST_PSCI_RESULT), expected, "command %c",
		      command);
	wait_for_guest(waits);
}

void check_quiescence(enum zvisor_vm_state state)
{
	zassert_equal(zvisor_vm_state_get(test_vm), state);
	zassert_equal(zvisor_vm_active_ops(test_vm), 0U);
	for (size_t i = 0U; i < test_vm->config->vcpu_count; i++) {
		const struct zvisor_vcpu *cpu = &test_vm->config->vcpus[i];
		struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(cpu);

		zassert_equal(zvisor_vcpu_state_get(cpu), ZVISOR_VCPU_OFFLINE);
		zassert_false(cpu->data->starting);
		zassert_false(cpu->data->executing);
		zassert_is_null(zvisor_arm64_vcpu_arch(cpu)->ctx.stage2);
		zassert_is_null(zvisor_arm64_vcpu_arch(cpu)->gic.state);
		zassert_not_null(thread);
		zassert_true((zvisor_vcpu_thread_state_get(thread) == ZVISOR_VCPU_THREAD_PARKED) ||
			     k_thread_join(&thread->kernel, K_NO_WAIT) == 0);
	}
}

void helper_run(unsigned int cpu, k_thread_entry_t entry, void *arg)
{
	k_thread_create(&helper_thread, helper_stack, K_THREAD_STACK_SIZEOF(helper_stack),
			entry, arg, NULL, NULL, CONTROL_PRIORITY, 0, K_FOREVER);
	zassert_ok(k_thread_cpu_pin(&helper_thread, (int)cpu));
	k_thread_start(&helper_thread);
	zassert_ok(k_thread_join(&helper_thread, TIMEOUT));
}

void enter_spin(void)
{
	uint32_t waits;

	vm_start_guest();
	wait_for_boot();
	waits = guest_status(GUEST_WAITS);
	send_command('i');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_SPIN) == 1U, WAIT_US, k_msleep(1)),
		     "Guest did not enter the interrupt-masked loop");
	zassert_true(WAIT_FOR(guest_entered(), WAIT_US, k_msleep(1)));
	/*
	 * A Host interrupt on CPU1 may exit the Guest briefly; the loop itself
	 * never reaches WFI.
	 */
	k_msleep(20);
	zassert_true(WAIT_FOR(guest_entered(), WAIT_US, k_msleep(1)));
	zassert_equal(guest_status(GUEST_WAITS), waits, "the masked loop executed WFI");
}
