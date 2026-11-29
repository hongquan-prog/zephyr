/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_SUBSYS_ZVISOR_SHMEM_RAW_PROTO_H_
#define TESTS_SUBSYS_ZVISOR_SHMEM_RAW_PROTO_H_

#include <stdint.h>

#define RAW_SHM_MAGIC            0x5253484dU
#define RAW_SHM_PING_PATTERN     0x13572468U
#define RAW_SHM_PONG_PATTERN     0x24681357U
#define RAW_SHM_PERSIST_SENTINEL 0xDEADBEEFU

struct raw_shm_state {
	uint32_t vm0_ready;
	uint32_t vm1_ready;
	uint32_t vm0_gpa;
	uint32_t vm1_gpa;
	uint32_t req_seq;
	uint32_t req_data;
	uint32_t ack_seq;
	uint32_t ack_data;
	uint32_t persist_sentinel;
	uint32_t vm0_done;
	uint32_t vm1_done;
	int32_t vm0_err;
	int32_t vm1_err;
};

#endif /* TESTS_SUBSYS_ZVISOR_SHMEM_RAW_PROTO_H_ */
