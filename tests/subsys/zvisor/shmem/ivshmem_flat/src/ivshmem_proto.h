/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_SUBSYS_ZVISOR_SHMEM_IVSHMEM_FLAT_PROTO_H_
#define TESTS_SUBSYS_ZVISOR_SHMEM_IVSHMEM_FLAT_PROTO_H_

#include <stdint.h>

#define IVSHMEM_TEST_MAGIC       0x49565348U
#define IVSHMEM_PING_PATTERN     0xA55A1234U
#define IVSHMEM_PONG_PATTERN     0x5AA54321U
#define IVSHMEM_PERSIST_SENTINEL 0xCAFEBABEU

struct ivshmem_test_shm {
	uint32_t vm0_ready;
	uint32_t vm1_ready;
	uint32_t vm0_peer_id;
	uint32_t vm1_peer_id;
	uint32_t vm0_req_seq;
	uint32_t vm0_req_data;
	uint32_t vm1_ack_seq;
	uint32_t vm1_ack_data;
	uint32_t vm0_irq_count;
	uint32_t vm1_irq_count;
	uint32_t persist_sentinel;
	uint32_t vm0_done;
	uint32_t vm1_done;
	int32_t vm0_err;
	int32_t vm1_err;
	uint32_t vm0_early_doorbells;
	uint32_t vm1_early_doorbells;
};

#endif /* TESTS_SUBSYS_ZVISOR_SHMEM_IVSHMEM_FLAT_PROTO_H_ */
