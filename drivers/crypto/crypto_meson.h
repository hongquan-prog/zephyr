/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_CRYPTO_CRYPTO_MESON_H_
#define ZEPHYR_DRIVERS_CRYPTO_CRYPTO_MESON_H_

#include <zephyr/crypto/crypto.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/device_mmio.h>

#define MESON_CRYPTO_CAPS                                                                          \
	(CAP_RAW_KEY | CAP_SYNC_OPS | CAP_SEPARATE_IO_BUFS |                                       \
	 (IS_ENABLED(CONFIG_CRYPTO_MESON_AES) ? CAP_NO_IV_PREFIX : 0U))

#define MESON_CRYPTO_MAX_BYTES 4096U

struct meson_hash_session {
	struct hash_ctx *owner;
	enum hash_algo algorithm;
	size_t used;
	uint8_t message[MESON_CRYPTO_MAX_BYTES];
};

struct meson_data {
	DEVICE_MMIO_RAM;
	struct k_mutex dma_lock;
	bool faulted;
#ifdef CONFIG_CRYPTO_MESON_SHA
	struct k_mutex hash_lock;
	struct meson_hash_session sessions[CONFIG_CRYPTO_MESON_HASH_SESSIONS];
#endif
};

static inline int meson_unlock(struct k_mutex *lock, int result)
{
	int ret = k_mutex_unlock(lock);

	return result != 0 ? result : ret;
}

int meson_cipher_begin_session(const struct device *dev, struct cipher_ctx *ctx,
			       enum cipher_algo algo, enum cipher_mode mode, enum cipher_op op);
int meson_cipher_free_session(const struct device *dev, struct cipher_ctx *ctx);
int meson_hash_begin_session(const struct device *dev, struct hash_ctx *ctx, enum hash_algo algo);
int meson_hash_free_session(const struct device *dev, struct hash_ctx *ctx);
int meson_aes_crypt(const struct device *dev, const uint8_t *key, size_t key_len, const uint8_t *iv,
		    enum cipher_mode cipher, bool encrypt, const uint8_t *src, uint8_t *dst,
		    size_t len);
int meson_sha2(const struct device *dev, enum hash_algo algo, const uint8_t *src, size_t len,
	       uint8_t *dst);

#endif /* ZEPHYR_DRIVERS_CRYPTO_CRYPTO_MESON_H_ */
