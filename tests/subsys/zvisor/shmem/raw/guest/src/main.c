/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>

#include "raw_proto.h"

#define RAW_SHM_ADDR      DT_REG_ADDR(DT_ALIAS(raw_shm))
#define PEER_WAIT_TIMEOUT K_SECONDS(5)

static int run_initiator(volatile struct raw_shm_state *shm)
{
	k_timepoint_t deadline;
	uint32_t seq;

	shm->vm0_gpa = (uint32_t)RAW_SHM_ADDR;
	barrier_dmem_fence_full();
	shm->vm0_ready = RAW_SHM_MAGIC;
	barrier_dmem_fence_full();

	deadline = sys_timepoint_calc(PEER_WAIT_TIMEOUT);
	while (shm->vm1_ready != RAW_SHM_MAGIC) {
		if (sys_timepoint_expired(deadline)) {
			return -ETIMEDOUT;
		}
		k_msleep(5);
	}

	seq = shm->req_seq + 1U;
	shm->req_data = RAW_SHM_PING_PATTERN ^ seq;
	barrier_dmem_fence_full();
	shm->req_seq = seq;
	barrier_dmem_fence_full();

	deadline = sys_timepoint_calc(PEER_WAIT_TIMEOUT);
	while (shm->ack_seq != seq) {
		if (sys_timepoint_expired(deadline)) {
			return -ETIMEDOUT;
		}
		k_msleep(5);
	}

	barrier_dmem_fence_full();
	if (shm->ack_data != (RAW_SHM_PONG_PATTERN ^ seq)) {
		return -EBADMSG;
	}

	if (shm->persist_sentinel == 0U) {
		shm->persist_sentinel = RAW_SHM_PERSIST_SENTINEL;
	}
	shm->vm0_err = 0;
	barrier_dmem_fence_full();
	shm->vm0_done = seq;
	barrier_dmem_fence_full();

	return 0;
}

static void run_responder(volatile struct raw_shm_state *shm)
{
	uint32_t handled_seq = 0U;

	shm->vm1_gpa = (uint32_t)RAW_SHM_ADDR;
	barrier_dmem_fence_full();
	shm->vm1_ready = RAW_SHM_MAGIC;
	barrier_dmem_fence_full();

	for (;;) {
		uint32_t seq;

		barrier_dmem_fence_full();
		seq = shm->req_seq;
		if (seq == handled_seq) {
			k_msleep(5);
			continue;
		}

		if (shm->req_data != (RAW_SHM_PING_PATTERN ^ seq)) {
			shm->vm1_err = -EBADMSG;
		} else {
			shm->vm1_err = 0;
		}
		shm->ack_data = RAW_SHM_PONG_PATTERN ^ seq;
		barrier_dmem_fence_full();
		shm->ack_seq = seq;
		shm->vm1_done = seq;
		barrier_dmem_fence_full();
		handled_seq = seq;
	}
}

int main(void)
{
	volatile struct raw_shm_state *shm =
		(volatile struct raw_shm_state *)RAW_SHM_ADDR;

	if (IS_ENABLED(CONFIG_TEST_ZVISOR_RAW_SHM_INITIATOR)) {
		int ret = run_initiator(shm);

		if (ret != 0) {
			shm->vm0_err = ret;
			barrier_dmem_fence_full();
			shm->vm0_done = shm->req_seq + 1U;
			barrier_dmem_fence_full();
		}
	} else {
		run_responder(shm);
	}

	for (;;) {
		k_msleep(100);
	}
}
