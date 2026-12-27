/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/crypto/crypto.h>
#include <zephyr/kernel.h>

#include "crypto_meson.h"

static struct meson_hash_session *lookup(struct meson_data *data, const struct hash_ctx *ctx)
{
	for (size_t i = 0U; i < ARRAY_SIZE(data->sessions); i++) {
		struct meson_hash_session *session = &data->sessions[i];

		if (session == ctx->drv_sessn_state && session->owner == ctx) {
			return session;
		}
	}
	return NULL;
}

static void reset_message(struct meson_hash_session *session)
{
	memset(session->message, 0, session->used);
	session->used = 0U;
	session->owner->started = false;
}

static int meson_hash_op(struct hash_ctx *ctx, struct hash_pkt *pkt, bool finish)
{
	struct meson_data *data = ctx->device->data;
	struct meson_hash_session *session;
	int ret;

	if ((pkt->in_len > 0U && pkt->in_buf == NULL) || (finish && pkt->out_buf == NULL)) {
		return -EINVAL;
	}

	ret = k_mutex_lock(&data->hash_lock, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	session = lookup(data, ctx);
	if (session == NULL) {
		ret = -EINVAL;
		goto out;
	}
	if (pkt->in_len > sizeof(session->message) - session->used) {
		ret = -EMSGSIZE;
		goto out;
	}
	if (pkt->in_len > 0U) {
		memcpy(&session->message[session->used], pkt->in_buf, pkt->in_len);
		session->used += pkt->in_len;
	}
	if (finish) {
		ret = meson_sha2(ctx->device, session->algorithm, session->message, session->used,
				 pkt->out_buf);
		reset_message(session);
	} else {
		ctx->started = true;
	}

out:
	return meson_unlock(&data->hash_lock, ret);
}

int meson_hash_begin_session(const struct device *dev, struct hash_ctx *ctx, enum hash_algo algo)
{
	const uint16_t required = CAP_SYNC_OPS | CAP_SEPARATE_IO_BUFS;
	struct meson_data *data = dev->data;
	struct meson_hash_session *slot = NULL;
	int ret;

	if ((algo != CRYPTO_HASH_ALGO_SHA256 && algo != CRYPTO_HASH_ALGO_SHA224) ||
	    (ctx->flags & ~MESON_CRYPTO_CAPS) != 0U || (ctx->flags & required) != required) {
		return -ENOTSUP;
	}

	ret = k_mutex_lock(&data->hash_lock, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	for (size_t i = 0U; i < ARRAY_SIZE(data->sessions); i++) {
		if (data->sessions[i].owner == ctx) {
			slot = NULL;
			break;
		}
		if (data->sessions[i].owner == NULL) {
			slot = &data->sessions[i];
		}
	}
	if (slot == NULL) {
		ret = -EBUSY;
	} else {
		slot->owner = ctx;
		slot->algorithm = algo;
		ctx->drv_sessn_state = slot;
		ctx->hash_hndlr = meson_hash_op;
		ctx->started = false;
	}
	return meson_unlock(&data->hash_lock, ret);
}

int meson_hash_free_session(const struct device *dev, struct hash_ctx *ctx)
{
	struct meson_data *data = dev->data;
	struct meson_hash_session *session;
	int ret = k_mutex_lock(&data->hash_lock, K_FOREVER);

	if (ret != 0) {
		return ret;
	}
	session = lookup(data, ctx);
	if (session != NULL && ctx->device == dev) {
		reset_message(session);
		session->owner = NULL;
		ctx->drv_sessn_state = NULL;
	} else {
		ret = -EINVAL;
	}
	return meson_unlock(&data->hash_lock, ret);
}
