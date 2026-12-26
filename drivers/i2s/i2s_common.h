/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_I2S_I2S_COMMON_H_
#define ZEPHYR_DRIVERS_I2S_I2S_COMMON_H_

#include <zephyr/drivers/i2s.h>

int i2s_buf_get(const struct device *dev, enum i2s_dir dir, void **block, size_t *size,
		struct k_mem_slab **slab);

#endif /* ZEPHYR_DRIVERS_I2S_I2S_COMMON_H_ */
