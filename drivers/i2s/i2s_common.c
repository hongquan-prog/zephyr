/*
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <string.h>
#include <zephyr/drivers/i2s.h>

#include "i2s_common.h"

int i2s_buf_get(const struct device *dev, enum i2s_dir dir, void **block, size_t *size,
		struct k_mem_slab **slab)
{
	const struct i2s_driver_api *api = DEVICE_API_GET(i2s, dev);
	const struct i2s_config *cfg;

	if (api->buf_get != NULL) {
		return api->buf_get(dev, dir, block, size, slab);
	}

	if (dir == I2S_DIR_RX) {
		int ret = i2s_read(dev, block, size);

		if (ret == 0) {
			*slab = i2s_config_get(dev, dir)->mem_slab;
		}
		return ret;
	}

	cfg = i2s_config_get(dev, dir);
	if (cfg == NULL) {
		return -EIO;
	}

	/* A blocked allocation must be returned to its original slab on failure. */
	*slab = cfg->mem_slab;
	if (*slab == NULL || *size > cfg->block_size || *size > (*slab)->info.block_size) {
		return -EINVAL;
	}

	return k_mem_slab_alloc(*slab, block, SYS_TIMEOUT_MS(cfg->timeout));
}

int z_impl_i2s_buf_read(const struct device *dev, void *buf, size_t *size)
{
	struct k_mem_slab *slab;
	void *mem_block;
	int ret = i2s_buf_get(dev, I2S_DIR_RX, &mem_block, size, &slab);

	if (ret == 0) {
		memcpy(buf, mem_block, *size);
		k_mem_slab_free(slab, mem_block);
	}

	return ret;
}

int z_impl_i2s_buf_write(const struct device *dev, void *buf, size_t size)
{
	struct k_mem_slab *slab;
	void *mem_block;
	int ret = i2s_buf_get(dev, I2S_DIR_TX, &mem_block, &size, &slab);

	if (ret != 0) {
		return ret;
	}

	memcpy(mem_block, buf, size);

	ret = i2s_write(dev, mem_block, size);
	if (ret != 0) {
		k_mem_slab_free(slab, mem_block);
	}

	return ret;
}
