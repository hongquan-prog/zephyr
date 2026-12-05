/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZVISOR_SAMPLE_PASSTHROUGH_MULTI_DEVICE_STATUS_H_
#define ZVISOR_SAMPLE_PASSTHROUGH_MULTI_DEVICE_STATUS_H_

#include <stdint.h>

#define DEVICE_STATUS_OFFSET 0x001f0000U
#define DEVICE_STATUS_MAGIC  0x5a564d44U

struct device_sample_status {
	uint32_t magic;
	uint32_t periph_id;
	uint32_t metric;
	int32_t err;
};

#endif /* ZVISOR_SAMPLE_PASSTHROUGH_MULTI_DEVICE_STATUS_H_ */
