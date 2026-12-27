/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_g12a_crypto

#include <errno.h>
#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>

#include "crypto_meson.h"

LOG_MODULE_REGISTER(crypto_meson, CONFIG_CRYPTO_LOG_LEVEL);

#define DMA_COMMAND 0x00U
#define DMA_STATUS  0x20U
#define DMA_START   BIT(1)
#define DMA_ERRORS  0x03U
#define DMA_ACK     0xffU

#define DESC_LAST    BIT(18)
#define DESC_KEY     (1U << 20U)
#define DESC_SHA256  (6U << 20U)
#define DESC_SHA224  (7U << 20U)
#define DESC_AES128  (8U << 20U)
#define DESC_AES256  (10U << 20U)
#define DESC_BEGIN   BIT(24)
#define DESC_END     BIT(25)
#define DESC_CBC     BIT(26)
#define DESC_CTR     (2U << 26U)
#define DESC_ENCRYPT BIT(28)
#define DESC_ERROR   BIT(30)
#define DESC_OWN     BIT(31)

#ifdef CONFIG_KERNEL_VM_SUPPORT
BUILD_ASSERT(CONFIG_KERNEL_VM_BASE == CONFIG_SRAM_BASE_ADDRESS && CONFIG_KERNEL_VM_OFFSET == 0 &&
		     CONFIG_SRAM_OFFSET == 0,
	     "Meson crypto DMA requires identity-mapped SRAM");
#endif
BUILD_ASSERT((uint64_t)CONFIG_SRAM_BASE_ADDRESS + CONFIG_SRAM_SIZE * 1024ULL <= BIT64(32));
BUILD_ASSERT(!IS_ENABLED(CONFIG_USERSPACE) || IS_ENABLED(CONFIG_DCACHE),
	     "Meson crypto requires CONFIG_DCACHE to keep DMA buffers private in user mode");

#ifdef CONFIG_DCACHE
#define MESON_DMA_ALIGN CONFIG_DCACHE_LINE_SIZE
#define MESON_DMA_SECTION
#else
#define MESON_DMA_ALIGN   64U
#define MESON_DMA_SECTION __nocache
#endif

struct meson_descriptor {
	volatile uint32_t control;
	uint32_t source;
	uint32_t target;
};

BUILD_ASSERT(sizeof(struct meson_descriptor) == 12U);

/* Keep all DMA cache lines private to the kernel, including tail padding. */
struct meson_dma {
	struct meson_descriptor desc[IS_ENABLED(CONFIG_CRYPTO_MESON_AES) ? 3 : 1];
#ifdef CONFIG_CRYPTO_MESON_AES
	uint8_t key_iv[48];
	uint8_t zeros[48];
#endif
	uint8_t input[MESON_CRYPTO_MAX_BYTES];
	uint8_t output[IS_ENABLED(CONFIG_CRYPTO_MESON_AES) ? MESON_CRYPTO_MAX_BYTES : 32U];
} __aligned(MESON_DMA_ALIGN);

struct meson_config {
	DEVICE_MMIO_ROM;
	struct meson_dma *dma;
	const struct device *clk;
	clock_control_subsys_t clk_id;
};

static uint32_t dma_addr(const void *ptr)
{
	return (uint32_t)(uintptr_t)ptr;
}

static bool dma_done(struct meson_dma *dma, size_t last, mm_reg_t status, int *error)
{
	if (sys_read32(status) == 0U) {
		return false;
	}

	/* Check ownership even if status changed before descriptor writeback. */
	if (IS_ENABLED(CONFIG_DCACHE)) {
		*error = sys_cache_data_invd_range(dma,
						   ROUND_UP(sizeof(dma->desc), MESON_DMA_ALIGN));
	}
	return (*error != 0) || ((dma->desc[last].control & DESC_OWN) == 0U);
}

static int execute(const struct device *dev, size_t last)
{
	struct meson_data *data = dev->data;
	const struct meson_config *cfg = dev->config;
	struct meson_dma *dma = cfg->dma;
	const mm_reg_t base = DEVICE_MMIO_GET(dev);
	const mm_reg_t status = base + DMA_STATUS;
	int ret = 0;

	if (IS_ENABLED(CONFIG_DCACHE)) {
		ret = sys_cache_data_flush_and_invd_range(dma, sizeof(*dma));
		if (ret != 0) {
			return ret;
		}
	}

	sys_write32(DMA_ACK, status);
	barrier_dsync_fence_full();
	sys_write32(dma_addr(dma->desc) | DMA_START, base + DMA_COMMAND);
	if (!WAIT_FOR(dma_done(dma, last, status, &ret), 10000U, k_busy_wait(1U))) {
		ret = -ETIMEDOUT;
	}
	if (ret != 0) {
		/* DMA may still own the buffers. Quarantine them until reset. */
		data->faulted = true;
		return ret;
	}

	uint32_t result = sys_read32(status);

	sys_write32(DMA_ACK, status);
	barrier_dsync_fence_full();
	if (IS_ENABLED(CONFIG_DCACHE)) {
		ret = sys_cache_data_invd_range(dma, sizeof(*dma));
		if (ret != 0) {
			return ret;
		}
	}
	if ((result & DMA_ERRORS) != 0U) {
		return -EIO;
	}
	for (size_t i = 0U; i <= last; i++) {
		if ((dma->desc[i].control & DESC_ERROR) != 0U) {
			return -EIO;
		}
	}
	return 0;
}

static int transfer(const struct device *dev, uint32_t mode, const uint8_t *key, size_t key_len,
		    const uint8_t *iv, const uint8_t *src, uint8_t *dst, size_t len)
{
	struct meson_data *data = dev->data;
	const struct meson_config *cfg = dev->config;
	struct meson_dma *dma = cfg->dma;
	const bool cipher = IS_ENABLED(CONFIG_CRYPTO_MESON_AES) && key != NULL;
	const size_t payload = cipher ? 1U : 0U;
	const size_t out_len = cipher ? len : ((mode & GENMASK(23, 20)) == DESC_SHA224 ? 28U : 32U);
	const size_t dma_len = ROUND_UP(len, 16U);
	int ret = k_mutex_lock(&data->dma_lock, K_FOREVER);

	if (ret != 0) {
		return ret;
	}
	if (data->faulted) {
		ret = -EIO;
		goto out;
	}

#ifdef CONFIG_CRYPTO_MESON_AES
	if (cipher) {
		memcpy(dma->key_iv, key, key_len);
		if (iv != NULL) {
			if ((mode & DESC_CTR) != 0U) {
				/* The low counter byte comes first in memory. */
				sys_memcpy_swap(&dma->key_iv[36], iv, 12U);
			} else {
				memcpy(&dma->key_iv[32], iv, 16U);
			}
		}
		/* Load a raw key and overwrite the working context after the data. */
		dma->desc[0] = (struct meson_descriptor){
			.control = DESC_OWN | DESC_KEY | sizeof(dma->key_iv),
			.source = dma_addr(dma->key_iv),
		};
		dma->desc[2] = (struct meson_descriptor){
			.control = DESC_OWN | DESC_KEY | DESC_LAST | sizeof(dma->zeros),
			.source = dma_addr(dma->zeros),
		};
	}
#endif
	memcpy(dma->input, src, len);
	dma->desc[payload] = (struct meson_descriptor){
		.control = DESC_OWN | mode | (uint32_t)(cipher ? dma_len : len),
		.source = dma_addr(dma->input),
		.target = dma_addr(dma->output),
	};

	ret = execute(dev, cipher ? 2U : 0U);
	if (ret == 0) {
		memcpy(dst, dma->output, out_len);
	}
	if (!data->faulted) {
#ifdef CONFIG_CRYPTO_MESON_AES
		memset(dma->key_iv, 0, sizeof(dma->key_iv));
#endif
		memset(dma->input, 0, len);
		memset(dma->output, 0, cipher ? dma_len : 32U);
		int clean_ret = IS_ENABLED(CONFIG_DCACHE)
					? sys_cache_data_flush_range(dma, sizeof(*dma))
					: 0;

		if (clean_ret != 0) {
			data->faulted = true;
			if (ret == 0) {
				ret = clean_ret;
			}
		}
	}
out:
	return meson_unlock(&data->dma_lock, ret);
}

#ifdef CONFIG_CRYPTO_MESON_AES
int meson_aes_crypt(const struct device *dev, const uint8_t *key, size_t key_len, const uint8_t *iv,
		    enum cipher_mode cipher, bool encrypt, const uint8_t *src, uint8_t *dst,
		    size_t len)
{
	uint32_t mode = key_len == 16U ? DESC_AES128 : DESC_AES256;

	if (cipher == CRYPTO_CIPHER_MODE_CTR) {
		mode |= DESC_CTR | DESC_ENCRYPT;
	}
	if (cipher == CRYPTO_CIPHER_MODE_CBC) {
		mode |= DESC_CBC;
	}
	if (encrypt) {
		mode |= DESC_ENCRYPT;
	}
	return transfer(dev, mode, key, key_len, iv, src, dst, len);
}
#else
int meson_cipher_begin_session(const struct device *dev, struct cipher_ctx *ctx,
			       enum cipher_algo algo, enum cipher_mode mode, enum cipher_op op)
{
	return -ENOTSUP;
}

int meson_cipher_free_session(const struct device *dev, struct cipher_ctx *ctx)
{
	return -ENOTSUP;
}
#endif

#ifdef CONFIG_CRYPTO_MESON_SHA
int meson_sha2(const struct device *dev, enum hash_algo algo, const uint8_t *src, size_t len,
	       uint8_t *dst)
{
	if (len == 0U) {
		/* A zero-length descriptor does not submit a message. */
		if (algo == CRYPTO_HASH_ALGO_SHA224) {
			static const uint8_t empty224[28] = {
				0xd1, 0x4a, 0x2,  0x8c, 0x2a, 0x3a, 0x2b, 0xc9, 0x47, 0x61,
				0x2,  0xbb, 0x28, 0x82, 0x34, 0xc4, 0x15, 0xa2, 0xb0, 0x1f,
				0x82, 0x8e, 0xa6, 0x2a, 0xc5, 0xb3, 0xe4, 0x2f};

			memcpy(dst, empty224, sizeof(empty224));
		} else {
			static const uint8_t empty[32] = {
				0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14, 0x9a, 0xfb, 0xf4,
				0xc8, 0x99, 0x6f, 0xb9, 0x24, 0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b,
				0x93, 0x4c, 0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55,
			};

			memcpy(dst, empty, sizeof(empty));
		}
		return 0;
	}

	uint32_t mode = algo == CRYPTO_HASH_ALGO_SHA224 ? DESC_SHA224 : DESC_SHA256;

	return transfer(dev, mode | DESC_BEGIN | DESC_END | DESC_ENCRYPT | DESC_LAST, NULL, 0U,
			NULL, src, dst, len);
}
#else
int meson_hash_begin_session(const struct device *dev, struct hash_ctx *ctx, enum hash_algo algo)
{
	return -ENOTSUP;
}

int meson_hash_free_session(const struct device *dev, struct hash_ctx *ctx)
{
	return -ENOTSUP;
}
#endif

static int meson_caps(const struct device *dev)
{
	ARG_UNUSED(dev);
	return MESON_CRYPTO_CAPS;
}

static int meson_init(const struct device *dev)
{
	const struct meson_config *cfg = dev->config;
	struct meson_data *data = dev->data;
	const struct device *clk = cfg->clk;
	uint32_t rate;
	int ret;

	if (!device_is_ready(clk)) {
		LOG_ERR_DEVICE_NOT_READY(clk);
		return -ENODEV;
	}
	ret = clock_control_get_rate(clk, cfg->clk_id, &rate);
	if (ret != 0) {
		return ret;
	}
	if (rate == 0U) {
		return -EIO;
	}

	if (!IS_ENABLED(CONFIG_DCACHE)) {
		memset(cfg->dma, 0, sizeof(*cfg->dma));
	}
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	ret = k_mutex_init(&data->dma_lock);
#ifdef CONFIG_CRYPTO_MESON_SHA
	if (ret == 0) {
		ret = k_mutex_init(&data->hash_lock);
	}
#endif
	return ret;
}

static DEVICE_API(crypto, meson_api) = {
	.query_hw_caps = meson_caps,
	.cipher_begin_session = meson_cipher_begin_session,
	.cipher_free_session = meson_cipher_free_session,
	.hash_begin_session = meson_hash_begin_session,
	.hash_free_session = meson_hash_free_session,
};

#define MESON_CRYPTO_DEFINE(n)                                                                     \
	BUILD_ASSERT((size_t)DT_INST_REG_SIZE(n) >= (size_t)DMA_STATUS + sizeof(uint32_t),         \
		     "Meson crypto register window is too small");                                 \
	static struct meson_dma dma_##n MESON_DMA_SECTION;                                         \
	static struct meson_data data_##n;                                                         \
	static const struct meson_config config_##n = {                                            \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.dma = &dma_##n,                                                                   \
		.clk = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                      \
		.clk_id = UINT_TO_POINTER(DT_INST_PHA_OR(n, clocks, id, 0)),                       \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, meson_init, NULL, &data_##n, &config_##n, POST_KERNEL,            \
			      CONFIG_CRYPTO_INIT_PRIORITY, &meson_api);

DT_INST_FOREACH_STATUS_OKAY(MESON_CRYPTO_DEFINE)
