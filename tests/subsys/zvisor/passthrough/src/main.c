/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>
#include <zephyr/zvisor/internal/vm.h>

#include "guest_layout.h"
#include "vcpu_thread.h"
#include "zvisor/arm64.h"
#include "zvisor/virq.h"
#include "zvisor_priv.h"

#define PL031_INTID      34U
#define TEST_ROUTE_INTID 35U
#define GUEST_WAIT_US    3000000U

BUILD_ASSERT(GUEST_MAILBOX_OFFSET + GUEST_CMD < DT_REG_SIZE(DT_NODELABEL(host_vm0_ram)),
	     "the Guest mailbox must lie in host_vm0_ram");

static const struct zvisor_vm *passthrough_vm;
/* Host mapping of the Guest mailbox page. */
static uint8_t *mailbox;

static void collect_vm(const struct zvisor_vm *found, void *user_data)
{
	const struct zvisor_vm **out = user_data;

	*out = found;
}

/* The Guest writes its status words with the MMU off, bypassing the cache. */
static uint32_t guest_status(size_t offset)
{
	zassert_ok(sys_cache_data_invd_range(
		mailbox, ROUND_UP(GUEST_STATUS_SIZE, CONFIG_DCACHE_LINE_SIZE)));
	return sys_read32((mem_addr_t)&mailbox[offset]);
}

static uint32_t phys_spi_enabled(uint32_t intid)
{
	return (sys_read32(GIC_DIST_BASE + 0x100U + ((intid / 32U) * 4U)) >>
		(intid % 32U)) & 1U;
}

static uint32_t phys_spi_active(uint32_t intid)
{
	return (sys_read32(GIC_DIST_BASE + 0x300U + ((intid / 32U) * 4U)) >>
		(intid % 32U)) & 1U;
}

static uint64_t phys_spi_route(uint32_t intid)
{
	return sys_read64(GIC_DIST_BASE + 0x6000U + (intid * 8U));
}

static void *passthrough_setup(void)
{
	zassert_ok(zvisor_vm_foreach(collect_vm, &passthrough_vm));
	zassert_not_null(passthrough_vm);
	zassert_equal(passthrough_vm->config->payload.load_gpa, GUEST_RAM_GPA);
	zassert_ok(zvisor_vm_destroy(passthrough_vm));
	k_mem_map_phys_bare(&mailbox,
			    DT_REG_ADDR(DT_NODELABEL(host_vm0_ram)) + GUEST_MAILBOX_OFFSET,
			    CONFIG_MMU_PAGE_SIZE, K_MEM_CACHE_WB | K_MEM_PERM_RW);
	return NULL;
}

static void check_vcpus_offline(const struct zvisor_vm *vm)
{
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		zassert_equal(zvisor_vcpu_state_get(&vm->config->vcpus[i]),
			      ZVISOR_VCPU_OFFLINE);
	}
}

/* Each start boots from cleared RAM, so every step reports exactly once. */
static void wait_passthrough_cycle(const struct zvisor_vm *vm)
{
	static const struct {
		size_t offset;
		const char *name;
	} steps[] = {
		{GUEST_PID, "pid"},       {GUEST_ARMED, "armed"}, {GUEST_IRQ0, "irq0"},
		{GUEST_ARMED1, "armed1"}, {GUEST_IRQ1, "irq1"},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(steps); i++) {
		zassert_true(WAIT_FOR(guest_status(steps[i].offset) == 1U, GUEST_WAIT_US,
				      k_msleep(10)),
			     "%s=%u err=%u(%c) route=%llx en=%u", steps[i].name,
			     guest_status(steps[i].offset), guest_status(GUEST_ERR),
			     (char)guest_status(GUEST_LAST_ERR),
			     (unsigned long long)phys_spi_route(PL031_INTID),
			     phys_spi_enabled(PL031_INTID));
	}
	zassert_equal(guest_status(GUEST_LEFT_PENDING), 0U);
	zassert_equal(phys_spi_route(PL031_INTID), 2U);
	zassert_equal(zvisor_vcpu_state_get(&vm->config->vcpus[1]),
		      ZVISOR_VCPU_RUNNING);
	zassert_equal(guest_status(GUEST_ERR), 0U);
}

static void trigger_live_spi_assertion(const struct zvisor_vm *vm)
{
	const struct zvisor_vcpu *boot = &vm->config->vcpus[0];
	const struct zvisor_vcpu *secondary = &vm->config->vcpus[1];
	struct gicv3_virt_state *vgic = &zvisor_arm64_vm_arch(vm)->vgic.state;
	uint8_t *command = &mailbox[GUEST_CMD];

	/*
	 * Wait for vCPU 1 to park after its first SPI 34 completion so its
	 * saved CPU-interface state is clean before we observe the next pending
	 * assertion in the virtual GIC.
	 */
	zassert_true(WAIT_FOR(zvisor_vcpu_thread_is_waiting(zvisor_vcpu_thread_get(secondary)),
			      GUEST_WAIT_US, k_msleep(10)));
	sys_write32(GUEST_CMD_LEAVE_PENDING, (mem_addr_t)command);
	zassert_ok(sys_cache_data_flush_range(
		command, ROUND_UP(sizeof(uint32_t), CONFIG_DCACHE_LINE_SIZE)));
	/* Re-wake on each poll in case an early exit consumed a wake before WFI. */
	zvisor_vcpu_wake(boot);
	zassert_true(WAIT_FOR(guest_status(GUEST_LEFT_PENDING) == 1U, GUEST_WAIT_US,
			      (zvisor_vcpu_wake(boot), k_msleep(10))));
	/* Wait until both the physical GIC and the virtual GIC own the live SPI. */
	zassert_true(WAIT_FOR(phys_spi_active(PL031_INTID) == 1U &&
			      gicv3_virt_cpu_has_pending(vgic, 1U),
			      GUEST_WAIT_US, k_msleep(10)));
	/* The assertion stays on vCPU 1, so stop and reset must restore the route. */
	zassert_equal(phys_spi_route(PL031_INTID), 2U);
}

static void check_pl031_stage2_mapping(const struct zvisor_vm *vm)
{
	bool device_mapping = false;

	for (size_t i = 0U; i < zvisor_arm64_vm_arch(vm)->stage2.table_used; i++) {
		for (size_t j = 0U; j < ARM64_STAGE2_XLAT_ENTRIES; j++) {
			uint64_t desc = zvisor_arm64_vm_arch(vm)->stage2.tables[i][j];

			if ((desc & 3U) == 3U &&
			    (desc & GENMASK64(47, 12)) == DT_REG_ADDR(DT_NODELABEL(pl031))) {
				/* Device-nGnRnE, read-write, execute-never. */
				zassert_equal(desc & GENMASK64(5, 2), 0U);
				zassert_equal(desc & GENMASK64(7, 6), GENMASK64(7, 6));
				zassert_not_equal(desc & BIT64(54), 0U);
				device_mapping = true;
			}
		}
	}
	zassert_true(device_mapping);
}

ZTEST(zvisor_passthrough, test_pl031_passthrough_e2e)
{
	const struct zvisor_vm *vm = passthrough_vm;

	zassert_not_null(vm);
	zassert_equal(vm->config->passthrough_count, 1U);
	zassert_equal(vm->config->passthroughs[0].host_irq, PL031_INTID);
	zassert_equal(vm->config->passthroughs[0].guest_irq, PL031_INTID);
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 0U);

	zassert_ok(zvisor_vm_create(vm));
	check_pl031_stage2_mapping(vm);
	zassert_ok(zvisor_vm_start(vm));
	wait_passthrough_cycle(vm);

	/* Leave a live level SPI asserted before stopping the VM. */
	trigger_live_spi_assertion(vm);
	k_msleep(50);
	zassert_equal(guest_status(GUEST_IRQ1), 1U);

	zassert_ok(zvisor_vm_stop(vm));
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 1U);

	zassert_ok(zvisor_vm_reset(vm));
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 0U);
	zassert_equal(phys_spi_route(PL031_INTID), 1U);

	zassert_ok(zvisor_vm_start(vm));
	wait_passthrough_cycle(vm);

	zassert_ok(zvisor_vm_destroy(vm));
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 0U);
}

ZTEST(zvisor_passthrough, test_pl031_passthrough_multi_cycle_restart)
{
	const struct zvisor_vm *vm = passthrough_vm;

	zassert_not_null(vm);
	zassert_true(vm->config->vcpu_count > 1U);
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 0U);

	/* Cycle 1: READY -> start -> PL031 on vCPU0 & vCPU1 -> live SPI -> stop. */
	zassert_ok(zvisor_vm_create(vm));
	zassert_ok(zvisor_vm_start(vm));
	wait_passthrough_cycle(vm);
	trigger_live_spi_assertion(vm);

	zassert_ok(zvisor_vm_stop(vm));
	zassert_equal(zvisor_vm_state_get(vm), ZVISOR_VM_STOPPED);
	check_vcpus_offline(vm);
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 1U);

	/* Cycle 2: direct STOPPED -> start clears active SPI, RAM, and route. */
	zassert_ok(zvisor_vm_start(vm));
	wait_passthrough_cycle(vm);

	/* Leave a live SPI and reset from RUNNING. */
	trigger_live_spi_assertion(vm);
	zassert_ok(zvisor_vm_reset(vm));
	zassert_equal(zvisor_vm_state_get(vm), ZVISOR_VM_READY);
	check_vcpus_offline(vm);
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 0U);
	zassert_equal(phys_spi_route(PL031_INTID), 1U);

	/* Cycle 3: READY -> start after direct RUNNING -> reset. */
	zassert_ok(zvisor_vm_start(vm));
	wait_passthrough_cycle(vm);
	trigger_live_spi_assertion(vm);

	/* Stop then reset from STOPPED with an asserted physical SPI. */
	zassert_ok(zvisor_vm_stop(vm));
	zassert_equal(zvisor_vm_state_get(vm), ZVISOR_VM_STOPPED);
	check_vcpus_offline(vm);
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 1U);
	zassert_ok(zvisor_vm_reset(vm));
	zassert_equal(zvisor_vm_state_get(vm), ZVISOR_VM_READY);
	check_vcpus_offline(vm);
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 0U);
	zassert_equal(phys_spi_route(PL031_INTID), 1U);

	/* Cycle 4: READY -> start after STOPPED -> reset. */
	zassert_ok(zvisor_vm_start(vm));
	wait_passthrough_cycle(vm);

	zassert_ok(zvisor_vm_destroy(vm));
	zassert_equal(phys_spi_enabled(PL031_INTID), 0U);
	zassert_equal(phys_spi_active(PL031_INTID), 0U);
}

ZTEST(zvisor_passthrough, test_irq_route_contract)
{
	const struct zvisor_vm *vm = passthrough_vm;
	const struct zvisor_vm *claimed_vm = NULL;
	uint8_t claimed_vcpu = UINT8_MAX;

	zassert_equal(zvisor_irq_route_register(NULL, TEST_ROUTE_INTID, 0U), -EINVAL);
	zassert_equal(zvisor_irq_route_register(vm, 31U, 0U), -EINVAL);
	zassert_equal(zvisor_irq_route_register(vm, ZVISOR_MAX_INTID, 0U), -EINVAL);
	zassert_equal(zvisor_irq_route_register(vm, TEST_ROUTE_INTID,
						(uint8_t)vm->config->vcpu_count),
		      -EINVAL);

	zassert_ok(zvisor_irq_route_register(vm, TEST_ROUTE_INTID, 0U));
	zassert_true(zvisor_irq_route_reserved(TEST_ROUTE_INTID));
	zassert_equal(zvisor_irq_route_register(vm, TEST_ROUTE_INTID, 0U), -EALREADY);
	zassert_equal(zvisor_irq_route_register(vm, TEST_ROUTE_INTID, 1U), -EBUSY);
	zassert_false(zvisor_irq_route_claim(TEST_ROUTE_INTID, &claimed_vm,
					     &claimed_vcpu));

	zassert_ok(zvisor_vm_create(vm));
	zassert_ok(zvisor_vm_start(vm));
	/* Let the Guest acknowledge PL031 so SPI 34 is deasserted before destroy. */
	wait_passthrough_cycle(vm);

	zassert_true(zvisor_irq_route_claim(TEST_ROUTE_INTID, &claimed_vm,
					    &claimed_vcpu));
	zassert_equal(claimed_vm, vm);
	zassert_equal(claimed_vcpu, 0U);

	zvisor_vgic_route_update(TEST_ROUTE_INTID, 1U, (void *)vm);
	claimed_vm = NULL;
	claimed_vcpu = UINT8_MAX;
	zassert_true(zvisor_irq_route_claim(TEST_ROUTE_INTID, &claimed_vm,
					    &claimed_vcpu));
	zassert_equal(claimed_vm, vm);
	zassert_equal(claimed_vcpu, 1U);

	zvisor_irq_route_release(vm);
	zvisor_irq_route_release(vm);
	zvisor_irq_route_remove(vm, TEST_ROUTE_INTID);
	zvisor_irq_route_quiesce(vm);

	zassert_false(zvisor_irq_route_claim(TEST_ROUTE_INTID, &claimed_vm,
					     &claimed_vcpu));
	zassert_true(zvisor_irq_route_reserved(TEST_ROUTE_INTID));

	zassert_ok(zvisor_vm_destroy(vm));
}

ZTEST_SUITE(zvisor_passthrough, NULL, passthrough_setup, NULL, NULL, NULL);
