/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>
#include <zephyr/zvisor/internal/vcpu.h>
#include <zephyr/zvisor/internal/vm.h>
#include <zephyr/zvisor/zvisor.h>

#include "guest_layout.h"
#include "shell.h"
#include "zvisor_priv.h"

#define OUTPUT_SIZE 2048U
#define GUEST_BOOT_TIMEOUT_US 5000000U

BUILD_ASSERT(GUEST_STATUS_OFFSET + GUEST_STATUS_SIZE <= DT_REG_SIZE(DT_NODELABEL(host_vm0_ram)),
	     "the Guest status words must lie in host_vm0_ram");

static const struct zvisor_vm *shell_vm;
static char output[OUTPUT_SIZE];
static size_t output_size;
/* Host mapping of the page that holds the Guest status words. */
static uint8_t *guest_page;

#ifdef CONFIG_TRACING_USER
static atomic_t premature_mask;

/* Ztest creates a fresh runner for each test with the kernel's CPU0 default. */
void sys_trace_thread_create_user(struct k_thread *thread);
void sys_trace_thread_create_user(struct k_thread *thread)
{
	uint32_t hosts = zvisor_host_cpu_mask_get();

	if (zvisor_boot_status_get() == -EINPROGRESS) {
		if (hosts != 0U) {
			atomic_set(&premature_mask, 1);
		}
		return;
	}
	if (hosts == BIT(1)) {
		(void)k_thread_cpu_pin(thread, 1);
	}
}
#endif

static bool output_contains(const struct shell *sh, const char *text)
{
	const char *chunk;
	size_t size;
	size_t available;

	chunk = shell_backend_dummy_get_output(sh, &size);
	available = sizeof(output) - output_size - 1U;
	size = MIN(size, available);
	memcpy(&output[output_size], chunk, size);
	output_size += size;
	output[output_size] = '\0';
	return strstr(output, text) != NULL;
}

static void reset_output(const struct shell *sh)
{
	shell_backend_dummy_clear_output(sh);
	output_size = 0U;
	output[0] = '\0';
}

static void push_input(const struct shell *sh, const uint8_t *data,
		       size_t size)
{
	zassert_ok(shell_backend_dummy_push_input(sh, data, size));
	k_event_post(&sh->ctx->signal_event, SHELL_SIGNAL_RXRDY);
}

/* The Guest writes its status words with the MMU off, bypassing the cache. */
static uint32_t guest_status(size_t offset)
{
	zassert_ok(sys_cache_data_invd_range(
		guest_page, ROUND_UP(GUEST_STATUS_SIZE, CONFIG_DCACHE_LINE_SIZE)));
	return sys_read32((mem_addr_t)&guest_page[offset]);
}

/* Clear the status words while the Guest is not running. */
static void guest_status_clear(void)
{
	sys_write32(0U, (mem_addr_t)&guest_page[GUEST_READY]);
	sys_write32(0U, (mem_addr_t)&guest_page[GUEST_HEARTBEAT]);
	zassert_ok(sys_cache_data_flush_range(
		guest_page, ROUND_UP(GUEST_STATUS_SIZE, CONFIG_DCACHE_LINE_SIZE)));
}

/* The Guest publishes its ready marker at boot, then a 1 ms heartbeat. */
static void wait_for_guest(void)
{
	uint32_t heartbeat;

	zassert_true(WAIT_FOR(guest_status(GUEST_READY) == GUEST_READY_MAGIC,
			      GUEST_BOOT_TIMEOUT_US, k_msleep(1)), "Guest did not boot");
	heartbeat = guest_status(GUEST_HEARTBEAT);
	zassert_true(WAIT_FOR(guest_status(GUEST_HEARTBEAT) != heartbeat,
			      GUEST_BOOT_TIMEOUT_US, k_msleep(1)), "Guest heartbeat stalled");
}

static void *setup(void)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	struct zvisor_vm_status status = {0};

	WAIT_FOR(shell_ready(sh), 20000, k_msleep(1));
	zassert_true(shell_ready(sh));
	zassert_equal(zvisor_boot_status_get(), 0);
#ifdef CONFIG_TRACING_USER
	zassert_false(atomic_get(&premature_mask), "Host CPUs exposed during startup");
#endif
	zassert_true(zvisor_host_cpu_mask_get() & BIT(arch_curr_cpu()->id));
	zassert_equal(sh->thread->base.cpu_mask, zvisor_host_cpu_mask_get());
	zassert_equal(k_work_queue_thread_get(&k_sys_work_q)->base.cpu_mask,
		      zvisor_host_cpu_mask_get());
	zassert_ok(zvisor_shell_find_vm(sh, "vm0", &shell_vm));
	zassert_equal_ptr(zvisor_vm_get_by_id(0U), shell_vm);
	zassert_is_null(zvisor_vm_get_by_id(99U));
	zassert_ok(zvisor_vm_status_get(shell_vm, &status));
	zassert_equal(status.id, 0U);
	zassert_equal(status.vcpu_count, 1U);
	zassert_false(status.fault_pending);
	zassert_equal(status.state, IS_ENABLED(CONFIG_ZVISOR_AUTO_START) ?
		      ZVISOR_VM_RUNNING : ZVISOR_VM_DEFINED);
	k_mem_map_phys_bare(&guest_page,
			    DT_REG_ADDR(DT_NODELABEL(host_vm0_ram)) + GUEST_STATUS_OFFSET,
			    CONFIG_MMU_PAGE_SIZE, K_MEM_CACHE_WB | K_MEM_PERM_RW);
	return NULL;
}

static void before(void *fixture)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	ARG_UNUSED(fixture);
	zassert_true(zvisor_host_cpu_mask_get() & BIT(arch_curr_cpu()->id));
	shell_backend_dummy_clear_input(sh);
	reset_output(sh);

	zassert_ok(zvisor_vm_destroy(shell_vm));
	zassert_ok(zvisor_vm_create(shell_vm));
}

static void teardown(void *fixture)
{
	ARG_UNUSED(fixture);
	zassert_ok(zvisor_vm_destroy(shell_vm));
}

ZTEST(zvisor_shell, test_reports_static_vm_resources)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	zassert_ok(shell_execute_cmd(sh, "zvisor minfo"));
	zassert_true(output_contains(sh, "address-space: vm0"));
	zassert_true(output_contains(sh, "(container): system"));
	zassert_true(output_contains(sh, "(ram, rwx-): /memory@40000000"));
	zassert_false(output_contains(sh, "hpa"));
}

ZTEST(zvisor_shell, test_reports_vcpu_and_device_assignments)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	zassert_ok(shell_execute_cmd(sh, "zvisor devinfo vm0"));
	zassert_true(output_contains(sh, "device-info: vm0"));
	zassert_true(output_contains(sh, "vcpus:"));
	zassert_true(output_contains(sh, "entry-gpa="));
	zassert_true(output_contains(sh, "boot"));
	zassert_true(output_contains(sh, "device: /interrupt-controller@8000000"));
	zassert_true(output_contains(sh, "compatible: arm,gic-v3"));
}

ZTEST(zvisor_shell, test_completes_static_vm_label)
{
	static const uint8_t command[] = "zvisor minfo vm\t";
	static const uint8_t cancel[] = {0x03};
	const struct shell *sh = shell_backend_dummy_get_ptr();

	push_input(sh, command, sizeof(command) - 1U);
	zassert_true(WAIT_FOR(output_contains(sh, "vm0"), 20000, k_msleep(1)));
	push_input(sh, cancel, sizeof(cancel));
}

ZTEST(zvisor_shell, test_wakes_vcpu)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	zassert_ok(zvisor_vm_start(shell_vm));
	reset_output(sh);
	zassert_ok(shell_execute_cmd(sh, "zvisor wake vm0 0"));
	zassert_true(output_contains(sh, "woke: vm0 vcpu0"));

	zassert_ok(shell_execute_cmd(sh, "zvisor wake vm0"));
	zassert_true(output_contains(sh, "woke: vm0 (all)"));
}

ZTEST(zvisor_shell, test_starts_guest_after_reset)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	zassert_ok(shell_execute_cmd(sh, "zvisor start vm0"));
	zassert_equal(zvisor_vm_state_get(shell_vm), ZVISOR_VM_RUNNING);
	wait_for_guest();
	zassert_ok(shell_execute_cmd(sh, "zvisor reset vm0"));
	zassert_true(output_contains(sh, "reset: vm0"));
	zassert_equal(zvisor_vm_state_get(shell_vm), ZVISOR_VM_READY);
	for (size_t i = 0U; i < shell_vm->config->vcpu_count; i++) {
		zassert_equal(zvisor_vcpu_state_get(&shell_vm->config->vcpus[i]),
			      ZVISOR_VCPU_OFFLINE);
	}
	/* Reset restores private RAM, so only a new boot publishes the marker. */
	zassert_equal(guest_status(GUEST_READY), 0U);
	zassert_equal(guest_status(GUEST_HEARTBEAT), 0U);

	reset_output(sh);
	zassert_ok(shell_execute_cmd(sh, "zvisor start vm0"));
	zassert_true(output_contains(sh, "started: vm0"));
	zassert_equal(zvisor_vm_state_get(shell_vm), ZVISOR_VM_RUNNING);
	wait_for_guest();
}

ZTEST(zvisor_shell, test_starts_guest_after_stop)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	uint32_t heartbeat;

	zassert_ok(shell_execute_cmd(sh, "zvisor start vm0"));
	wait_for_guest();
	zassert_ok(shell_execute_cmd(sh, "zvisor stop vm0"));
	zassert_true(output_contains(sh, "stopped: vm0"));
	zassert_equal(zvisor_vm_state_get(shell_vm), ZVISOR_VM_STOPPED);
	heartbeat = guest_status(GUEST_HEARTBEAT);
	k_msleep(20);
	zassert_equal(guest_status(GUEST_HEARTBEAT), heartbeat, "stopped Guest kept running");

	/* Only a Guest that boots again republishes the cleared marker. */
	guest_status_clear();
	reset_output(sh);
	zassert_ok(shell_execute_cmd(sh, "zvisor start vm0"));
	zassert_true(output_contains(sh, "started: vm0"));
	zassert_equal(zvisor_vm_state_get(shell_vm), ZVISOR_VM_RUNNING);
	wait_for_guest();
}

ZTEST(zvisor_shell, test_reports_start_errors)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	zassert_equal(shell_execute_cmd(sh, "zvisor start vm1"), -ENOENT);
	zassert_true(output_contains(sh, "start vm1 failed:"));
	zassert_equal(zvisor_vm_state_get(shell_vm), ZVISOR_VM_READY);

	zassert_ok(zvisor_vm_destroy(shell_vm));
	reset_output(sh);
	zassert_equal(shell_execute_cmd(sh, "zvisor start vm0"), -EACCES);
	zassert_true(output_contains(sh, "start vm0 failed:"));
	zassert_false(output_contains(sh, "started: vm0"));
	zassert_equal(zvisor_vm_state_get(shell_vm), ZVISOR_VM_DEFINED);

	zassert_ok(zvisor_vm_create(shell_vm));
	zassert_ok(shell_execute_cmd(sh, "zvisor start vm0"));
	reset_output(sh);
	zassert_equal(shell_execute_cmd(sh, "zvisor start vm0"), -EALREADY);
	zassert_true(output_contains(sh, "start vm0 failed:"));
	zassert_false(output_contains(sh, "started: vm0"));
	zassert_equal(zvisor_vm_state_get(shell_vm), ZVISOR_VM_RUNNING);
}

ZTEST(zvisor_shell, test_finds_vcpu_by_configured_id)
{
	static const struct zvisor_vcpu_config vcpu_configs[2] = {
		{.id = 5U},
		{.id = 9U},
	};
	struct zvisor_vcpu_data vcpu_data[2];
	struct zvisor_vcpu vcpus[2] = {
		{.config = &vcpu_configs[0], .data = &vcpu_data[0]},
		{.config = &vcpu_configs[1], .data = &vcpu_data[1]},
	};
	const struct zvisor_vm_config config = {
		.vcpus = vcpus,
		.vcpu_count = ARRAY_SIZE(vcpus),
	};
	const struct zvisor_vm synthetic = {
		.config = &config,
	};
	const struct zvisor_vcpu *found = NULL;
	const struct shell *sh = shell_backend_dummy_get_ptr();

	/* The selector is the configured vCPU id, not its array index. */
	zassert_ok(zvisor_shell_find_vcpu(sh, &synthetic, "9", &found));
	zassert_equal_ptr(found, &vcpus[1]);
	zassert_ok(zvisor_shell_find_vcpu(sh, &synthetic, "5", &found));
	zassert_equal_ptr(found, &vcpus[0]);
	zassert_equal(zvisor_shell_find_vcpu(sh, &synthetic, "0", &found), -EINVAL);
	zassert_equal(zvisor_shell_find_vcpu(sh, &synthetic, "18446744073709551615",
					     &found),
		      -EINVAL);
	zassert_equal(zvisor_shell_find_vcpu(sh, &synthetic, "-1", &found), -EINVAL);
	zassert_equal(zvisor_shell_find_vcpu(sh, &synthetic, "x", &found), -EINVAL);
}

ZTEST(zvisor_shell, test_creates_and_destroys_vm)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	struct zvisor_vm_status status = {0};

	zassert_equal(zvisor_vm_status_get(NULL, &status), -EINVAL);
	zassert_equal(zvisor_vm_status_get(shell_vm, NULL), -EINVAL);
	zassert_equal(zvisor_vm_fault_wait(NULL, K_NO_WAIT), -EINVAL);
	zassert_equal(zvisor_vm_fault_wait(shell_vm, K_NO_WAIT), -EAGAIN);
	zassert_equal(zvisor_vm_fault_wait(shell_vm, K_MSEC(5)), -ETIMEDOUT);

	zassert_ok(shell_execute_cmd(sh, "zvisor destroy vm0"));
	zassert_true(output_contains(sh, "destroyed: vm0"));
	zassert_ok(zvisor_vm_status_get(shell_vm, &status));
	zassert_equal(status.state, ZVISOR_VM_DEFINED);

	reset_output(sh);
	zassert_ok(shell_execute_cmd(sh, "zvisor create vm0"));
	zassert_true(output_contains(sh, "created: vm0"));
	zassert_ok(zvisor_vm_status_get(shell_vm, &status));
	zassert_equal(status.state, ZVISOR_VM_READY);
}

ZTEST_SUITE(zvisor_shell, NULL, setup, before, NULL, teardown);
