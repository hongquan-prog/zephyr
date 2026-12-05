/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/ztest.h>
#include <zephyr/zvisor/zvisor.h>

#include "ivshmem_proto.h"

#define POLL_INTERVAL_MS 20
#define POLL_TIMEOUT     K_SECONDS(15)

struct zvisor_ivshmem_flat_fixture {
	const struct zvisor_vm *vm0;
	const struct zvisor_vm *vm1;
	volatile struct ivshmem_test_shm *shm;
};

static bool wait_for_round(volatile struct ivshmem_test_shm *shm, uint32_t expected_round)
{
	k_timepoint_t deadline = sys_timepoint_calc(POLL_TIMEOUT);

	for (;;) {
		barrier_dmem_fence_full();
		if (shm->vm0_done >= expected_round && shm->vm1_done >= expected_round) {
			return true;
		}
		if (sys_timepoint_expired(deadline)) {
			return false;
		}
		k_msleep(POLL_INTERVAL_MS);
	}
}

static void *ivshmem_suite_setup(void)
{
	static struct zvisor_ivshmem_flat_fixture fixture;
	uint8_t *mapped = NULL;
	int ret;

	ret = zvisor_boot_status_get();
	zassert_equal(ret, 0, "ZVisor init failed (%d)", ret);

	fixture.vm0 = zvisor_vm_get_by_id(0U);
	fixture.vm1 = zvisor_vm_get_by_id(1U);
	zassert_not_null(fixture.vm0, "VM 0 not found");
	zassert_not_null(fixture.vm1, "VM 1 not found");

	k_mem_map_phys_bare(&mapped, DT_REG_ADDR(DT_NODELABEL(host_shm0)),
			    sizeof(*fixture.shm), K_MEM_CACHE_NONE | K_MEM_PERM_RW);
	zassert_not_null(mapped, "failed to map shared memory");
	fixture.shm = (volatile struct ivshmem_test_shm *)mapped;

	BUILD_ASSERT(sizeof(*fixture.shm) % sizeof(uint32_t) == 0U);
	for (size_t offset = 0U; offset < sizeof(*fixture.shm);
	     offset += sizeof(uint32_t)) {
		sys_write32(0U, (mem_addr_t)(mapped + offset));
	}
	barrier_dmem_fence_full();

	zassert_equal(zvisor_vm_create(fixture.vm0), 0, "VM 0 create failed");
	zassert_equal(zvisor_vm_create(fixture.vm1), 0, "VM 1 create failed");
	zassert_equal(zvisor_vm_start(fixture.vm0), 0, "VM 0 start failed");
	zassert_equal(zvisor_vm_start(fixture.vm1), 0, "VM 1 start failed");

	return &fixture;
}

static void ivshmem_suite_teardown(void *data)
{
	struct zvisor_ivshmem_flat_fixture *fixture = data;

	if (fixture == NULL) {
		return;
	}
	if (fixture->vm0 != NULL) {
		(void)zvisor_vm_stop(fixture->vm0);
		(void)zvisor_vm_destroy(fixture->vm0);
	}
	if (fixture->vm1 != NULL) {
		(void)zvisor_vm_stop(fixture->vm1);
		(void)zvisor_vm_destroy(fixture->vm1);
	}
}

ZTEST_F(zvisor_ivshmem_flat, test_1_bidirectional_doorbell_and_shmem)
{
	volatile struct ivshmem_test_shm *shm = fixture->shm;

	zassert_true(wait_for_round(shm, 1U),
		     "round 1 timed out (vm0_ready=0x%x vm1_ready=0x%x vm0_done=%u vm1_done=%u "
		     "vm0_irq=%u vm1_irq=%u vm0_err=%d vm1_err=%d)",
		     shm->vm0_ready, shm->vm1_ready, shm->vm0_done, shm->vm1_done,
		     shm->vm0_irq_count, shm->vm1_irq_count, shm->vm0_err, shm->vm1_err);

	zassert_equal(shm->vm0_err, 0, "VM 0 reported error %d", shm->vm0_err);
	zassert_equal(shm->vm1_err, 0, "VM 1 reported error %d", shm->vm1_err);
	zassert_equal(shm->vm0_peer_id, 0U, "unexpected VM 0 IVPOSITION");
	zassert_equal(shm->vm1_peer_id, 1U, "unexpected VM 1 IVPOSITION");
	zassert_equal(shm->vm0_req_seq, 1U, "unexpected request sequence");
	zassert_equal(shm->vm1_ack_seq, 1U, "unexpected reply sequence");
	zassert_equal(shm->vm1_ack_data, IVSHMEM_PONG_PATTERN ^ 1U, "unexpected reply data");
	zassert_equal(shm->vm0_irq_count, 2U, "expected peer + self doorbell on VM 0");
	zassert_equal(shm->vm1_irq_count, 1U, "expected peer doorbell on VM 1");
	zassert_equal(shm->persist_sentinel, IVSHMEM_PERSIST_SENTINEL,
		      "sentinel was not written");
	zassert_equal(shm->vm0_early_doorbells, 1U,
		      "VM 0 lost the doorbell rung before its GICD_ICFGR write");
	zassert_equal(shm->vm1_early_doorbells, 1U,
		      "VM 1 lost the doorbell rung before its GICD_ICFGR write");
}

ZTEST_F(zvisor_ivshmem_flat, test_2_shmem_preserved_across_vm_reset)
{
	volatile struct ivshmem_test_shm *shm = fixture->shm;
	struct zvisor_vm_status status;

	zassert_equal(zvisor_vm_stop(fixture->vm0), 0, "VM 0 stop failed");
	zassert_equal(zvisor_vm_reset(fixture->vm0), 0, "VM 0 reset failed");

	barrier_dmem_fence_full();
	zassert_equal(shm->persist_sentinel, IVSHMEM_PERSIST_SENTINEL,
		      "shared memory was cleared by single-VM reset");

	zassert_equal(zvisor_vm_status_get(fixture->vm1, &status), 0, "VM 1 status failed");
	zassert_equal(status.state, ZVISOR_VM_RUNNING, "VM 1 should remain running");

	zassert_equal(zvisor_vm_start(fixture->vm0), 0, "VM 0 restart failed");

	zassert_true(wait_for_round(shm, 2U),
		     "round 2 timed out (vm0_done=%u vm1_done=%u vm0_irq=%u vm1_irq=%u "
		     "vm0_err=%d vm1_err=%d)",
		     shm->vm0_done, shm->vm1_done, shm->vm0_irq_count, shm->vm1_irq_count,
		     shm->vm0_err, shm->vm1_err);

	zassert_equal(shm->vm0_err, 0, "VM 0 reported error %d after reset", shm->vm0_err);
	zassert_equal(shm->vm1_err, 0, "VM 1 reported error %d after reset", shm->vm1_err);
	zassert_equal(shm->vm0_req_seq, 2U, "unexpected round 2 request sequence");
	zassert_equal(shm->vm1_ack_seq, 2U, "unexpected round 2 reply sequence");
	zassert_equal(shm->vm1_ack_data, IVSHMEM_PONG_PATTERN ^ 2U, "unexpected round 2 data");
	zassert_equal(shm->vm0_irq_count, 2U, "expected peer + self doorbell after VM 0 reset");
	zassert_equal(shm->vm1_irq_count, 2U, "expected cumulative 2 doorbells on VM 1");
	zassert_equal(shm->persist_sentinel, IVSHMEM_PERSIST_SENTINEL,
		      "sentinel was modified");
	zassert_equal(shm->vm0_early_doorbells, 2U,
		      "VM 0 lost the doorbell rung before its GICD_ICFGR write after reset");
	zassert_equal(shm->vm1_early_doorbells, 1U, "VM 1 rebooted unexpectedly");
}

ZTEST_SUITE(zvisor_ivshmem_flat, NULL, ivshmem_suite_setup, NULL, NULL,
	    ivshmem_suite_teardown);
