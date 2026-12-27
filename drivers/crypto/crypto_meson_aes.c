/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include "crypto_meson.h"

#define AES_BLOCK_SIZE 16U

static int meson_cipher_crypt(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	const bool *encrypt = ctx->drv_sessn_state;
	const uintptr_t src = (uintptr_t)pkt->in_buf;
	const uintptr_t dst = (uintptr_t)pkt->out_buf;
	uint8_t prefix[AES_BLOCK_SIZE];
	size_t in_offset = 0U;
	size_t out_offset = 0U;
	size_t len;
	int ret;

	pkt->out_len = 0;
	if (encrypt == NULL || pkt->in_buf == NULL || pkt->out_buf == NULL || pkt->in_len <= 0 ||
	    pkt->out_buf_max < 0) {
		return -EINVAL;
	}

	len = (size_t)pkt->in_len;
	if (ctx->ops.cipher_mode == CRYPTO_CIPHER_MODE_ECB && len != AES_BLOCK_SIZE) {
		return -EINVAL;
	}
	if (ctx->ops.cipher_mode != CRYPTO_CIPHER_MODE_ECB && iv == NULL) {
		return -EINVAL;
	}
	if (ctx->ops.cipher_mode == CRYPTO_CIPHER_MODE_CBC) {
		if ((len % AES_BLOCK_SIZE) != 0U) {
			return -EINVAL;
		}
		if ((ctx->flags & CAP_NO_IV_PREFIX) == 0U) {
			in_offset = *encrypt ? 0U : AES_BLOCK_SIZE;
			out_offset = *encrypt ? AES_BLOCK_SIZE : 0U;
		}
	}

	if (len <= in_offset) {
		return -EINVAL;
	}
	len -= in_offset;
	if (len > MESON_CRYPTO_MAX_BYTES) {
		return -EMSGSIZE;
	}
	const size_t out_len = len + out_offset;

	if (out_len > (size_t)pkt->out_buf_max) {
		return -ENOSPC;
	}
	if ((dst >= src && dst - src < (size_t)pkt->in_len) || (src > dst && src - dst < out_len)) {
		return -EINVAL;
	}

	/* The supplied IV can reside in the output buffer. */
	if (out_offset != 0U) {
		memcpy(prefix, iv, sizeof(prefix));
	}
	ret = meson_aes_crypt(ctx->device, ctx->key.bit_stream, ctx->keylen, iv,
			      ctx->ops.cipher_mode, *encrypt, pkt->in_buf + in_offset,
			      pkt->out_buf + out_offset, len);
	if (ret != 0) {
		return ret;
	}

	if (out_offset != 0U) {
		memcpy(pkt->out_buf, prefix, sizeof(prefix));
	}
	pkt->out_len = (int)out_len;
	return 0;
}

static int meson_cipher_ecb(struct cipher_ctx *ctx, struct cipher_pkt *pkt)
{
	return meson_cipher_crypt(ctx, pkt, NULL);
}

int meson_cipher_begin_session(const struct device *dev, struct cipher_ctx *ctx,
			       enum cipher_algo algo, enum cipher_mode mode, enum cipher_op op)
{
	static bool directions[] = {
		[CRYPTO_CIPHER_OP_DECRYPT] = false,
		[CRYPTO_CIPHER_OP_ENCRYPT] = true,
	};

	ARG_UNUSED(dev);
	ctx->drv_sessn_state = NULL;

	if (algo != CRYPTO_CIPHER_ALGO_AES || ctx->keylen == 24U ||
	    (ctx->flags | CAP_NO_IV_PREFIX) != MESON_CRYPTO_CAPS) {
		return -ENOTSUP;
	}
	if (ctx->key.bit_stream == NULL || (ctx->keylen != 16U && ctx->keylen != 32U) ||
	    (op != CRYPTO_CIPHER_OP_ENCRYPT && op != CRYPTO_CIPHER_OP_DECRYPT)) {
		return -EINVAL;
	}

	switch (mode) {
	case CRYPTO_CIPHER_MODE_ECB:
		ctx->ops.block_crypt_hndlr = meson_cipher_ecb;
		break;
	case CRYPTO_CIPHER_MODE_CTR:
		if (ctx->keylen != 16U || ctx->mode_params.ctr_info.ctr_len != 32U) {
			return -ENOTSUP;
		}
		ctx->ops.ctr_crypt_hndlr = meson_cipher_crypt;
		break;
	case CRYPTO_CIPHER_MODE_CBC:
		ctx->ops.cbc_crypt_hndlr = meson_cipher_crypt;
		break;
	default:
		return -ENOTSUP;
	}

	ctx->drv_sessn_state = &directions[op];
	return 0;
}

int meson_cipher_free_session(const struct device *dev, struct cipher_ctx *ctx)
{
	if (ctx->device != dev || ctx->drv_sessn_state == NULL) {
		return -EINVAL;
	}

	ctx->drv_sessn_state = NULL;
	return 0;
}
