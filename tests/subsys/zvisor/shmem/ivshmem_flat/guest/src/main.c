/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>

#include "ivshmem_proto.h"

#define IVSHMEM_NODE  DT_COMPAT_GET_ANY_STATUS_OKAY(qemu_ivshmem_flat)
#define IVSHMEM_MMR   DT_REG_ADDR_BY_NAME(IVSHMEM_NODE, mmr)
#define IVSHMEM_SHMEM DT_REG_ADDR_BY_NAME(IVSHMEM_NODE, shmem)
#define IVSHMEM_IRQ   DT_IRQN(IVSHMEM_NODE)
#define IVSHMEM_PRIO  DT_IRQ(IVSHMEM_NODE, priority)
#define IVSHMEM_FLAGS DT_IRQ(IVSHMEM_NODE, flags)

#define IVSHMEM_REG_INTMASK   0x00U
#define IVSHMEM_REG_INTSTATUS 0x04U
#define IVSHMEM_REG_IVPOS     0x08U
#define IVSHMEM_REG_DOORBELL  0x0cU

#define PEER_WAIT_TIMEOUT     K_SECONDS(5)
#define DUPLICATE_IRQ_TIMEOUT K_MSEC(100)

static K_SEM_DEFINE(doorbell_sem, 0, 16);
static atomic_t doorbell_irqs;

static void ivshmem_isr(const void *arg)
{
	ARG_UNUSED(arg);

	(void)atomic_inc(&doorbell_irqs);
	k_sem_give(&doorbell_sem);
}

static void ring_doorbell(uint16_t peer_id, uint16_t vector)
{
	uint32_t val = ((uint32_t)peer_id << 16) | (uint32_t)vector;

	sys_write32(val, IVSHMEM_MMR + IVSHMEM_REG_DOORBELL);
}

/*
 * Ring the own doorbell while the SPI keeps the level-sensitive GICD_ICFGR
 * reset configuration, then configure it as edge-triggered and enable it:
 * the early doorbell must be delivered exactly once.
 */
static int check_early_doorbell(uint32_t peer_id)
{
	ring_doorbell((uint16_t)peer_id, 0U);

	IRQ_CONNECT(IVSHMEM_IRQ, IVSHMEM_PRIO, ivshmem_isr, NULL, IVSHMEM_FLAGS);
	irq_enable(IVSHMEM_IRQ);

	if (k_sem_take(&doorbell_sem, PEER_WAIT_TIMEOUT) != 0) {
		return -ETIMEDOUT;
	}
	if (k_sem_take(&doorbell_sem, DUPLICATE_IRQ_TIMEOUT) == 0) {
		return -EALREADY;
	}
	(void)atomic_clear(&doorbell_irqs);

	return 0;
}

static FUNC_NORETURN void fail_boot(volatile struct ivshmem_test_shm *shm, uint32_t peer_id,
				    int32_t err)
{
	if (peer_id == 0U) {
		shm->vm0_err = err;
		barrier_dmem_fence_full();
		shm->vm0_done = UINT32_MAX;
	} else {
		shm->vm1_err = err;
		barrier_dmem_fence_full();
		shm->vm1_done = UINT32_MAX;
	}
	barrier_dmem_fence_full();
	for (;;) {
		k_msleep(100);
	}
}

static int run_initiator(volatile struct ivshmem_test_shm *shm, uint32_t peer_id)
{
	k_timepoint_t deadline;
	uint32_t seq;

	shm->vm0_peer_id = peer_id;
	barrier_dmem_fence_full();
	shm->vm0_ready = IVSHMEM_TEST_MAGIC;
	barrier_dmem_fence_full();

	deadline = sys_timepoint_calc(PEER_WAIT_TIMEOUT);
	while (shm->vm1_ready != IVSHMEM_TEST_MAGIC) {
		if (sys_timepoint_expired(deadline)) {
			return -ETIMEDOUT;
		}
		k_msleep(5);
	}

	seq = shm->vm0_req_seq + 1U;
	shm->vm0_req_data = IVSHMEM_PING_PATTERN ^ seq;
	barrier_dmem_fence_full();
	shm->vm0_req_seq = seq;
	barrier_dmem_fence_full();

	/* Ring peer VM 1 and wait for its edge-triggered doorbell reply. */
	ring_doorbell(1U, 0U);
	if (k_sem_take(&doorbell_sem, PEER_WAIT_TIMEOUT) != 0) {
		return -ETIMEDOUT;
	}

	barrier_dmem_fence_full();
	if (shm->vm1_ack_seq != seq || shm->vm1_ack_data != (IVSHMEM_PONG_PATTERN ^ seq)) {
		return -EBADMSG;
	}

	/* Exercise self-doorbell delivery on the same virtual SPI. */
	ring_doorbell((uint16_t)peer_id, 0U);
	if (k_sem_take(&doorbell_sem, PEER_WAIT_TIMEOUT) != 0) {
		return -ETIMEDOUT;
	}

	if (shm->persist_sentinel == 0U) {
		shm->persist_sentinel = IVSHMEM_PERSIST_SENTINEL;
	}
	shm->vm0_irq_count = (uint32_t)atomic_get(&doorbell_irqs);
	shm->vm0_err = 0;
	barrier_dmem_fence_full();
	shm->vm0_done = seq;
	barrier_dmem_fence_full();

	return 0;
}

static void run_responder(volatile struct ivshmem_test_shm *shm, uint32_t peer_id)
{
	uint32_t handled_seq = 0U;

	shm->vm1_peer_id = peer_id;
	barrier_dmem_fence_full();
	shm->vm1_ready = IVSHMEM_TEST_MAGIC;
	barrier_dmem_fence_full();

	for (;;) {
		uint32_t seq;

		(void)k_sem_take(&doorbell_sem, K_FOREVER);
		barrier_dmem_fence_full();
		seq = shm->vm0_req_seq;
		if (seq == handled_seq) {
			continue;
		}

		if (shm->vm0_req_data != (IVSHMEM_PING_PATTERN ^ seq)) {
			shm->vm1_err = -EBADMSG;
		} else {
			shm->vm1_err = 0;
		}
		shm->vm1_ack_data = IVSHMEM_PONG_PATTERN ^ seq;
		shm->vm1_ack_seq = seq;
		shm->vm1_irq_count = (uint32_t)atomic_get(&doorbell_irqs);
		barrier_dmem_fence_full();
		shm->vm1_done = seq;
		barrier_dmem_fence_full();

		handled_seq = seq;
		ring_doorbell(0U, 0U);
	}
}

int main(void)
{
	volatile struct ivshmem_test_shm *shm =
		(volatile struct ivshmem_test_shm *)IVSHMEM_SHMEM;
	uint32_t peer_id;
	int ret;

	peer_id = sys_read32(IVSHMEM_MMR + IVSHMEM_REG_IVPOS);
	if (sys_read32(IVSHMEM_MMR + IVSHMEM_REG_INTMASK) != 0U ||
	    sys_read32(IVSHMEM_MMR + IVSHMEM_REG_INTSTATUS) != 0U ||
	    sys_read32(IVSHMEM_MMR + IVSHMEM_REG_DOORBELL) != 0U) {
		fail_boot(shm, peer_id, -EIO);
	}

	ret = check_early_doorbell(peer_id);
	if (ret != 0) {
		fail_boot(shm, peer_id, ret);
	}
	if (peer_id == 0U) {
		shm->vm0_early_doorbells++;
	} else {
		shm->vm1_early_doorbells++;
	}
	barrier_dmem_fence_full();

	if (peer_id == 0U) {
		ret = run_initiator(shm, peer_id);
		if (ret != 0) {
			shm->vm0_err = ret;
			barrier_dmem_fence_full();
			shm->vm0_done = shm->vm0_req_seq + 1U;
			barrier_dmem_fence_full();
		}
		for (;;) {
			k_msleep(100);
		}
	}

	if (peer_id == 1U) {
		run_responder(shm, peer_id);
	}

	for (;;) {
		k_msleep(100);
	}
}
