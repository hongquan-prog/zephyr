/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZVISOR_SAMPLE_MULTI_VM_STATUS_H_
#define ZVISOR_SAMPLE_MULTI_VM_STATUS_H_

#include <stdint.h>

/*
 * Readiness record shared by each Guest and the Host sample. Each Guest
 * publishes it in the last 64 KiB of its 2 MiB boot RAM; the Host maps the
 * matching physical page of each VM reservation and polls it.
 */
#define SAMPLE_STATUS_OFFSET 0x001f0000U
#define SAMPLE_STATUS_MAGIC  0x5a565354U

struct zvisor_sample_status {
	uint32_t magic;
	uint32_t expected_cpus;
	uint32_t ready_cpus;
	uint32_t heartbeat[2];
};

#endif /* ZVISOR_SAMPLE_MULTI_VM_STATUS_H_ */
