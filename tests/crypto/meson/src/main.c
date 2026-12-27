/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/crypto/crypto.h>
#include <zephyr/device.h>
#include <zephyr/ztest.h>

static const struct device *const dev = DEVICE_DT_GET(DT_NODELABEL(crypto));

static void *meson_setup(void)
{
	zassert_true(device_is_ready(dev));
	return NULL;
}

#ifdef CONFIG_CRYPTO_MESON_AES
/* NIST SP 800-38A, F.1 and F.2. */
static const uint8_t key128[] = {
	0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
	0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c,
};
static const uint8_t key256[] = {
	0x60, 0x3d, 0xeb, 0x10, 0x15, 0xca, 0x71, 0xbe, 0x2b, 0x73, 0xae,
	0xf0, 0x85, 0x7d, 0x77, 0x81, 0x1f, 0x35, 0x2c, 0x07, 0x3b, 0x61,
	0x08, 0xd7, 0x2d, 0x98, 0x10, 0xa3, 0x09, 0x14, 0xdf, 0xf4,
};

static void check_aes(enum cipher_mode mode, const uint8_t *key, uint16_t key_len,
		      const uint8_t *expected, uint16_t flags)
{
	static const uint8_t plaintext[] = {
		0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e,
		0x11, 0x73, 0x93, 0x17, 0x2a, 0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03,
		0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51,
	};
	int plain_len = mode == CRYPTO_CIPHER_MODE_ECB ? 16 : (int)sizeof(plaintext);
	int len = plain_len;
	const uint8_t *ciphertext = expected;

	if (mode == CRYPTO_CIPHER_MODE_CBC) {
		if ((flags & CAP_NO_IV_PREFIX) != 0U) {
			ciphertext += 16U;
		} else {
			len += 16;
		}
	}

	for (size_t i = 0U; i < 2U; i++) {
		bool encrypt = i == 0U;
		enum cipher_op op = encrypt ? CRYPTO_CIPHER_OP_ENCRYPT : CRYPTO_CIPHER_OP_DECRYPT;
		uint8_t input[48];
		uint8_t output[48];
		struct cipher_ctx ctx = {
			.keylen = key_len,
			.key.bit_stream = key,
			.flags = (uint16_t)(CAP_RAW_KEY | CAP_SYNC_OPS | CAP_SEPARATE_IO_BUFS |
					    flags),
		};
		struct cipher_pkt pkt = {
			.in_buf = input,
			.in_len = encrypt ? plain_len : len,
			.out_buf = output,
			.out_buf_max = encrypt ? len : plain_len,
		};
		int ret;

		memcpy(input, encrypt ? plaintext : ciphertext, (size_t)pkt.in_len);
		if (mode == CRYPTO_CIPHER_MODE_CTR) {
			ctx.mode_params.ctr_info.ctr_len = 32U;
		}
		zassert_ok(cipher_begin_session(dev, &ctx, CRYPTO_CIPHER_ALGO_AES, mode, op));
		if (mode == CRYPTO_CIPHER_MODE_ECB) {
			ret = cipher_block_op(&ctx, &pkt);
		} else if (mode == CRYPTO_CIPHER_MODE_CTR) {
			uint8_t iv[] = {0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5,
					0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xfb};

			ret = cipher_ctr_op(&ctx, &pkt, iv);
		} else {
			uint8_t iv[16];

			memcpy(iv, expected, sizeof(iv));
			ret = cipher_cbc_op(&ctx, &pkt, iv);
		}
		zassert_ok(cipher_free_session(dev, &ctx));
		zassert_ok(ret, "AES operation %d failed (%d)", op, ret);
		zassert_equal(pkt.out_len, pkt.out_buf_max);
		zassert_mem_equal(output, encrypt ? ciphertext : plaintext, (size_t)pkt.out_len);
	}
}

ZTEST(meson_crypto, test_ecb)
{
	static const uint8_t ecb128[] = {
		0x3a, 0xd7, 0x7b, 0xb4, 0x0d, 0x7a, 0x36, 0x60,
		0xa8, 0x9e, 0xca, 0xf3, 0x24, 0x66, 0xef, 0x97,
	};
	static const uint8_t ecb256[] = {
		0xf3, 0xee, 0xd1, 0xbd, 0xb5, 0xd2, 0xa0, 0x3c,
		0x06, 0x4b, 0x5a, 0x7e, 0x3d, 0xb1, 0x81, 0xf8,
	};

	check_aes(CRYPTO_CIPHER_MODE_ECB, key128, sizeof(key128), ecb128, 0U);
	check_aes(CRYPTO_CIPHER_MODE_ECB, key256, sizeof(key256), ecb256, 0U);
}

ZTEST(meson_crypto, test_cbc)
{
	static const uint8_t cbc128[] = {
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
		0x0c, 0x0d, 0x0e, 0x0f, 0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46,
		0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d, 0x50, 0x86, 0xcb, 0x9b,
		0x50, 0x72, 0x19, 0xee, 0x95, 0xdb, 0x11, 0x3a, 0x91, 0x76, 0x78, 0xb2,
	};
	static const uint8_t cbc256[] = {
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
		0x0c, 0x0d, 0x0e, 0x0f, 0xf5, 0x8c, 0x4c, 0x04, 0xd6, 0xe5, 0xf1, 0xba,
		0x77, 0x9e, 0xab, 0xfb, 0x5f, 0x7b, 0xfb, 0xd6, 0x9c, 0xfc, 0x4e, 0x96,
		0x7e, 0xdb, 0x80, 0x8d, 0x67, 0x9f, 0x77, 0x7b, 0xc6, 0x70, 0x2c, 0x7d,
	};

	check_aes(CRYPTO_CIPHER_MODE_CBC, key128, sizeof(key128), cbc128, 0U);
	check_aes(CRYPTO_CIPHER_MODE_CBC, key128, sizeof(key128), cbc128, CAP_NO_IV_PREFIX);
	check_aes(CRYPTO_CIPHER_MODE_CBC, key256, sizeof(key256), cbc256, 0U);
	check_aes(CRYPTO_CIPHER_MODE_CBC, key256, sizeof(key256), cbc256, CAP_NO_IV_PREFIX);
}

ZTEST(meson_crypto, test_ctr)
{
	/* 96-bit IV followed by an initial counter of zero. */
	static const uint8_t ctr128[] = {
		0x22, 0xe5, 0x2f, 0xb1, 0x77, 0xd8, 0x65, 0xb2, 0xf7, 0xc6, 0xb5,
		0x12, 0x69, 0x2d, 0x11, 0x4d, 0xed, 0x6c, 0x1c, 0x72, 0x25, 0xda,
		0xf6, 0xa2, 0xaa, 0xd9, 0xd3, 0xda, 0x2d, 0xba, 0x21, 0x68,
	};

	check_aes(CRYPTO_CIPHER_MODE_CTR, key128, sizeof(key128), ctr128, 0U);
}

ZTEST(meson_crypto, test_aes192_unsupported)
{
	static const uint8_t key[24];
	struct cipher_ctx ctx = {
		.keylen = sizeof(key),
		.key.bit_stream = key,
		.flags = CAP_RAW_KEY | CAP_SYNC_OPS | CAP_SEPARATE_IO_BUFS,
	};

	zassert_equal(cipher_begin_session(dev, &ctx, CRYPTO_CIPHER_ALGO_AES,
					   CRYPTO_CIPHER_MODE_ECB, CRYPTO_CIPHER_OP_ENCRYPT),
		      -ENOTSUP);
}

#else
ZTEST(meson_crypto, test_aes_disabled)
{
	static const uint8_t key[16];
	struct cipher_ctx ctx = {
		.keylen = sizeof(key),
		.key.bit_stream = key,
		.flags = CAP_RAW_KEY | CAP_SYNC_OPS | CAP_SEPARATE_IO_BUFS,
	};

	zassert_equal(crypto_query_hwcaps(dev) & CAP_NO_IV_PREFIX, 0);
	zassert_equal(cipher_begin_session(dev, &ctx, CRYPTO_CIPHER_ALGO_AES,
					   CRYPTO_CIPHER_MODE_ECB, CRYPTO_CIPHER_OP_ENCRYPT),
		      -ENOTSUP);
}
#endif /* CONFIG_CRYPTO_MESON_AES */

#ifdef CONFIG_CRYPTO_MESON_SHA
ZTEST(meson_crypto, test_sha256_multipart)
{
	static const uint8_t expected[] = {
		0xf3, 0x71, 0xbc, 0x4a, 0x31, 0x1f, 0x2b, 0x00, 0x9e, 0xef, 0x95,
		0x2d, 0xd8, 0x3c, 0xa8, 0x0e, 0x2b, 0x60, 0x02, 0x6c, 0x8e, 0x93,
		0x55, 0x92, 0xd0, 0xf9, 0xc3, 0x08, 0x45, 0x3c, 0x81, 0x3e,
	};
	static const uint8_t message[] =
		"12345678901234567890123456789012345678901234567890123456789012345678901234567890";

	uint8_t digest[32];
	struct hash_ctx ctx = {.flags = CAP_SYNC_OPS | CAP_SEPARATE_IO_BUFS};
	struct hash_pkt pkt = {.in_buf = message, .in_len = 33U};

	zassert_ok(hash_begin_session(dev, &ctx, CRYPTO_HASH_ALGO_SHA256));
	zassert_ok(hash_update(&ctx, &pkt));
	pkt.in_buf += pkt.in_len;
	zassert_ok(hash_update(&ctx, &pkt));
	pkt.in_buf += pkt.in_len;
	/* An oversized update must leave the partial message intact. */
	pkt.in_len = SIZE_MAX;
	zassert_equal(hash_update(&ctx, &pkt), -EMSGSIZE);
	pkt.in_len = sizeof(message) - 1U - 66U;
	pkt.out_buf = digest;
	zassert_ok(hash_compute(&ctx, &pkt));
	zassert_ok(hash_free_session(dev, &ctx));
	zassert_mem_equal(digest, expected, sizeof(digest));
}

ZTEST(meson_crypto, test_hash_sessions)
{
	static const uint8_t sha224_abc[] = {
		0x23, 0x09, 0x7d, 0x22, 0x34, 0x05, 0xd8, 0x22, 0x86, 0x42, 0xa4, 0x77, 0xbd, 0xa2,
		0x55, 0xb3, 0x2a, 0xad, 0xbc, 0xe4, 0xbd, 0xa0, 0xb3, 0xf7, 0xe3, 0x6c, 0x9d, 0xa7};
	struct hash_ctx slots[CONFIG_CRYPTO_MESON_HASH_SESSIONS] = {0};
	struct hash_ctx extra = {.flags = CAP_SYNC_OPS | CAP_SEPARATE_IO_BUFS};
	uint8_t digest[32];
	struct hash_pkt pkt = {.in_buf = (const uint8_t *)"a", .in_len = 1U};

	for (size_t i = 0U; i < ARRAY_SIZE(slots); i++) {
		slots[i].flags = extra.flags;
		zassert_ok(hash_begin_session(dev, &slots[i], CRYPTO_HASH_ALGO_SHA256));
	}
	zassert_equal(hash_begin_session(dev, &extra, CRYPTO_HASH_ALGO_SHA224), -EBUSY);
	zassert_ok(hash_update(&slots[0], &pkt));
	zassert_ok(hash_free_session(dev, &slots[0]));
	zassert_ok(hash_begin_session(dev, &extra, CRYPTO_HASH_ALGO_SHA224));
	zassert_ok(hash_update(&extra, &pkt));

	if (ARRAY_SIZE(slots) > 1U) {
		pkt.in_buf = (const uint8_t *)"d";
		zassert_ok(hash_update(&slots[1], &pkt));
	}
	pkt.in_buf = (const uint8_t *)"bc";
	pkt.in_len = 2U;
	memset(digest, 0xa5, sizeof(digest));
	pkt.out_buf = digest;
	zassert_ok(hash_compute(&extra, &pkt));
	zassert_mem_equal(digest, sha224_abc, sizeof(sha224_abc));
	for (size_t i = sizeof(sha224_abc); i < sizeof(digest); i++) {
		zassert_equal(digest[i], 0xa5U);
	}
	zassert_ok(hash_free_session(dev, &extra));
	if (ARRAY_SIZE(slots) > 1U) {
		static const uint8_t sha256_def[] = {
			0xcb, 0x83, 0x79, 0xac, 0x20, 0x98, 0xaa, 0x16, 0x50, 0x29, 0xe3,
			0x93, 0x8a, 0x51, 0xda, 0x0b, 0xce, 0xcf, 0xc0, 0x08, 0xfd, 0x67,
			0x95, 0xf4, 0x01, 0x17, 0x86, 0x47, 0xf9, 0x6c, 0x5b, 0x34};

		pkt.in_buf = (const uint8_t *)"ef";
		zassert_ok(hash_compute(&slots[1], &pkt));
		zassert_mem_equal(digest, sha256_def, sizeof(sha256_def));
		for (size_t i = 1U; i < ARRAY_SIZE(slots); i++) {
			zassert_ok(hash_free_session(dev, &slots[i]));
		}
	}
}

#else
ZTEST(meson_crypto, test_sha_disabled)
{
	struct hash_ctx ctx = {.flags = CAP_SYNC_OPS | CAP_SEPARATE_IO_BUFS};

	zassert_equal(hash_begin_session(dev, &ctx, CRYPTO_HASH_ALGO_SHA256), -ENOTSUP);
}
#endif /* CONFIG_CRYPTO_MESON_SHA */

ZTEST_SUITE(meson_crypto, NULL, meson_setup, NULL, NULL, NULL);
