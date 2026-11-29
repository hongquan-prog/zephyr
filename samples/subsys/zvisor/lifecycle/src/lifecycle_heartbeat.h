/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZVISOR_SAMPLE_LIFECYCLE_HEARTBEAT_H_
#define ZVISOR_SAMPLE_LIFECYCLE_HEARTBEAT_H_

#include <stdint.h>

#define LIFECYCLE_HEARTBEAT_OFFSET 0x001f0000U
#define LIFECYCLE_HEARTBEAT_MAGIC  0x5a564c43U

struct lifecycle_heartbeat {
	uint32_t magic;
	uint32_t count;
};

#endif /* ZVISOR_SAMPLE_LIFECYCLE_HEARTBEAT_H_ */
