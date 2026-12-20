/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 James Bottomley <James.Bottomley@HansenPartnership.com>
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _LINUX_TCG_HASH_H
#define _LINUX_TCG_HASH_H

#include <crypto/sha1.h>
#include <crypto/sha2.h>
#include <linux/tcg.h>

#if !IS_REACHABLE(CONFIG_TCG_HASH)
#error "Users of <linux/tcg_hash.h> must select TCG_HASH"
#endif

union tcg_hmac_ctx {
	struct hmac_sha1_ctx sha1;
	struct hmac_sha256_ctx sha256;
	struct hmac_sha384_ctx sha384;
	struct hmac_sha512_ctx sha512;
};

union tcg_hash_ctx {
	struct sha1_ctx sha1;
	struct sha256_ctx sha256;
	struct sha384_ctx sha384;
	struct sha512_ctx sha512;
};

/* Validate the algorithm before using the hash and HMAC helpers below. */
static inline unsigned int tcg_hash_digestsize(u16 alg)
{
	switch (alg) {
	case TCG_ALG_SHA1:
		return SHA1_DIGEST_SIZE;
	case TCG_ALG_SHA256:
		return SHA256_DIGEST_SIZE;
	case TCG_ALG_SHA384:
		return SHA384_DIGEST_SIZE;
	case TCG_ALG_SHA512:
		return SHA512_DIGEST_SIZE;
	default:
		return 0;
	}
}

static inline void tcg_hmac_init(u16 alg, union tcg_hmac_ctx *ctx, const u8 *key, size_t key_len)
{
	switch (alg) {
	case TCG_ALG_SHA1:
		hmac_sha1_init_usingrawkey(&ctx->sha1, key, key_len);
		return;
	case TCG_ALG_SHA256:
		hmac_sha256_init_usingrawkey(&ctx->sha256, key, key_len);
		return;
	case TCG_ALG_SHA384:
		hmac_sha384_init_usingrawkey(&ctx->sha384, key, key_len);
		return;
	case TCG_ALG_SHA512:
		hmac_sha512_init_usingrawkey(&ctx->sha512, key, key_len);
		return;
	}
}

static inline void tcg_hmac_update(u16 alg, union tcg_hmac_ctx *ctx, const void *data, size_t len)
{
	switch (alg) {
	case TCG_ALG_SHA1:
		hmac_sha1_update(&ctx->sha1, data, len);
		return;
	case TCG_ALG_SHA256:
		hmac_sha256_update(&ctx->sha256, data, len);
		return;
	case TCG_ALG_SHA384:
		hmac_sha384_update(&ctx->sha384, data, len);
		return;
	case TCG_ALG_SHA512:
		hmac_sha512_update(&ctx->sha512, data, len);
		return;
	}
}

static inline void tcg_hmac_final(u16 alg, union tcg_hmac_ctx *ctx, u8 *out)
{
	switch (alg) {
	case TCG_ALG_SHA1:
		hmac_sha1_final(&ctx->sha1, out);
		return;
	case TCG_ALG_SHA256:
		hmac_sha256_final(&ctx->sha256, out);
		return;
	case TCG_ALG_SHA384:
		hmac_sha384_final(&ctx->sha384, out);
		return;
	case TCG_ALG_SHA512:
		hmac_sha512_final(&ctx->sha512, out);
		return;
	}
}

static inline void tcg_hash_init(u16 alg, union tcg_hash_ctx *ctx)
{
	switch (alg) {
	case TCG_ALG_SHA1:
		sha1_init(&ctx->sha1);
		return;
	case TCG_ALG_SHA256:
		sha256_init(&ctx->sha256);
		return;
	case TCG_ALG_SHA384:
		sha384_init(&ctx->sha384);
		return;
	case TCG_ALG_SHA512:
		sha512_init(&ctx->sha512);
		return;
	}
}

static inline void tcg_hash_update(u16 alg, union tcg_hash_ctx *ctx, const void *data, size_t len)
{
	switch (alg) {
	case TCG_ALG_SHA1:
		sha1_update(&ctx->sha1, data, len);
		return;
	case TCG_ALG_SHA256:
		sha256_update(&ctx->sha256, data, len);
		return;
	case TCG_ALG_SHA384:
		sha384_update(&ctx->sha384, data, len);
		return;
	case TCG_ALG_SHA512:
		sha512_update(&ctx->sha512, data, len);
		return;
	}
}

static inline void tcg_hash_final(u16 alg, union tcg_hash_ctx *ctx, u8 *out)
{
	switch (alg) {
	case TCG_ALG_SHA1:
		sha1_final(&ctx->sha1, out);
		return;
	case TCG_ALG_SHA256:
		sha256_final(&ctx->sha256, out);
		return;
	case TCG_ALG_SHA384:
		sha384_final(&ctx->sha384, out);
		return;
	case TCG_ALG_SHA512:
		sha512_final(&ctx->sha512, out);
		return;
	}
}

#endif /* _LINUX_TCG_HASH_H */
