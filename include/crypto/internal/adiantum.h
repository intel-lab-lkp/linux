/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Adiantum incremental API
 *
 * Copyright 2018 Google LLC
 */
#ifndef _CRYPTO_INTERNAL_ADIANTUM_H
#define _CRYPTO_INTERNAL_ADIANTUM_H

#include <crypto/adiantum.h>
#include <crypto/b128ops.h>
#include <linux/math.h>

struct adiantum_ctx {
	struct poly1305_state poly_state;
	u8 buffer[NH_MESSAGE_UNIT];
	unsigned int buflen;

	/*
	 * Number of bytes remaining until the current NH message reaches
	 * NH_MESSAGE_BYTES.  When nonzero, 'nh_hash' holds the partial NH hash.
	 */
	unsigned int nh_remaining;

	__le64 nh_hash[NH_NUM_PASSES];

	le128 header_hash;
	le128 last_out;
	bool has_stream;
	struct chacha_state chacha;
};

/* Round up to whole ChaCha blocks when that fits, as it is faster. */
static inline size_t adiantum_stream_len(size_t len)
{
	size_t stream_len = len - ADIANTUM_MIN_LEN;

	if (round_up(stream_len, CHACHA_BLOCK_SIZE) <= len)
		stream_len = round_up(stream_len, CHACHA_BLOCK_SIZE);
	return stream_len;
}

void adiantum_begin(struct adiantum_ctx *ctx, const struct adiantum_key *key,
		    const u8 tweak[at_least ADIANTUM_TWEAK_SIZE], size_t len);

void adiantum_hash_update(struct adiantum_ctx *ctx,
			  const struct adiantum_key *key, const u8 *data,
			  size_t len);

void adiantum_start_stream(struct adiantum_ctx *ctx,
			   const struct adiantum_key *key,
			   const u8 last[at_least ADIANTUM_MIN_LEN], bool enc);

/*
 * Every call except the last must pass a whole number of ChaCha blocks. The
 * total is the message length minus 16 or adiantum_stream_len(). Do not call
 * this for a 16-byte message.
 */
static inline void adiantum_stream_crypt(struct adiantum_ctx *ctx,
					 const struct adiantum_key *key,
					 u8 *dst, const u8 *src, size_t len)
{
	chacha_crypt(&ctx->chacha, dst, src, len, key->nrounds);
}

void adiantum_finish(struct adiantum_ctx *ctx, const struct adiantum_key *key,
		     u8 out[at_least ADIANTUM_MIN_LEN]);

#endif
