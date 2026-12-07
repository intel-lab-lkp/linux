// SPDX-License-Identifier: GPL-2.0
/*
 * Adiantum length-preserving encryption mode
 *
 * Copyright 2018 Google LLC
 */

/*
 * Adiantum is a tweakable, length-preserving encryption mode designed for fast
 * and secure disk encryption, especially on CPUs without dedicated crypto
 * instructions.  Adiantum encrypts each sector using the XChaCha12 stream
 * cipher, two passes of an ε-almost-∆-universal (ε-∆U) hash function based on
 * NH and Poly1305, and an invocation of the AES-256 block cipher on a single
 * 16-byte block.  See the paper for details:
 *
 *	Adiantum: length-preserving encryption for entry-level processors
 *      (https://eprint.iacr.org/2018/720.pdf)
 *
 * This implementation also allows XChaCha20 to be used instead of XChaCha12.
 */

#include <crypto/internal/adiantum.h>
#include <crypto/internal/poly1305.h>
#include <linux/bug.h>
#include <linux/export.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/unaligned.h>

/* Size of the hash key (K_H) in bytes */
#define HASH_KEY_SIZE		(2 * POLY1305_BLOCK_SIZE + NH_KEY_BYTES)

/*
 * Given the XChaCha stream key K_S, derive the block cipher key K_E and the
 * hash key K_H as follows:
 *
 *     K_E || K_H || ... = XChaCha(key=K_S, nonce=1||0^191)
 *
 * Note that this denotes using bits from the XChaCha keystream, which here we
 * get indirectly by encrypting a buffer containing all 0's.
 */
void adiantum_preparekey(struct adiantum_key *key,
			 const u8 raw_key[at_least ADIANTUM_KEY_SIZE],
			 int nrounds)
{
	u8 poly_keys[2 * POLY1305_BLOCK_SIZE];
	static const u8 nonce[XCHACHA_NONCE_SIZE] = { 1 };
	struct chacha_state state;

	static_assert(sizeof(key->derived_keys) ==
		      AES_KEYSIZE_256 + HASH_KEY_SIZE);

	WARN_ON_ONCE(nrounds != 12 && nrounds != 20);
	key->nrounds = nrounds;

	/* Set the stream cipher key (K_S) */
	for (int i = 0; i < CHACHA_KEY_WORDS; i++)
		key->stream_key[i] = get_unaligned_le32(raw_key + 4 * i);

	memset(key->derived_keys, 0, sizeof(key->derived_keys));
	xchacha_init(&state, key->stream_key, nonce, nrounds);
	chacha_crypt(&state, key->derived_keys, key->derived_keys,
		     sizeof(key->derived_keys), nrounds);
	chacha_zeroize_state(&state);

	/* Set the block cipher key (K_E) */
	WARN_ON_ONCE(aes_preparekey(&key->aes, key->derived_keys,
				    AES_KEYSIZE_256));

	/* Set the hash key (K_H) */
	memcpy(poly_keys, &key->derived_keys[AES_KEYSIZE_256],
	       2 * POLY1305_BLOCK_SIZE);
	memmove(key->nh_key,
		&key->derived_keys[AES_KEYSIZE_256 + 2 * POLY1305_BLOCK_SIZE],
		NH_KEY_BYTES);
	poly1305_core_setkey(&key->header_hash_key, &poly_keys[0]);
	poly1305_core_setkey(&key->msg_poly_key,
			     &poly_keys[POLY1305_BLOCK_SIZE]);
	le32_to_cpu_array(key->nh_key, NH_KEY_WORDS);
	memzero_explicit(poly_keys, sizeof(poly_keys));
}
EXPORT_SYMBOL_GPL(adiantum_preparekey);

/* Addition in Z/(2^{128}Z) */
static inline void le128_add(le128 *r, const le128 *v1, const le128 *v2)
{
	u64 x = le64_to_cpu(v1->b);
	u64 y = le64_to_cpu(v2->b);

	r->b = cpu_to_le64(x + y);
	r->a = cpu_to_le64(le64_to_cpu(v1->a) + le64_to_cpu(v2->a) +
			   (x + y < x));
}

/* Subtraction in Z/(2^{128}Z) */
static inline void le128_sub(le128 *r, const le128 *v1, const le128 *v2)
{
	u64 x = le64_to_cpu(v1->b);
	u64 y = le64_to_cpu(v2->b);

	r->b = cpu_to_le64(x - y);
	r->a = cpu_to_le64(le64_to_cpu(v1->a) - le64_to_cpu(v2->a) -
			   (x - y > x));
}

/*
 * Apply the Poly1305 ε-∆U hash function to (bulk length, tweak) and save the
 * result to @out.  This is the calculation
 *
 *	H_T ← Poly1305_{K_T}(bin_{128}(|L|) || T)
 *
 * from the procedure in section 6.4 of the Adiantum paper.  The resulting value
 * is reused in both the first and second hash steps.  Specifically, it's added
 * to the result of an independently keyed ε-∆U hash function (for equal length
 * inputs only) taken over the left-hand part (the "bulk") of the message, to
 * give the overall Adiantum hash of the (tweak, left-hand part) pair.
 */
static void adiantum_hash_header(const struct adiantum_key *key,
				 const u8 *tweak, size_t bulk_len, le128 *out)
{
	struct {
		__le64 message_bits;
		__le64 padding;
	} header = {
		.message_bits = cpu_to_le64((u64)bulk_len * 8)
	};
	struct poly1305_state state;

	poly1305_core_init(&state);

	BUILD_BUG_ON(sizeof(header) % POLY1305_BLOCK_SIZE != 0);
	poly1305_core_blocks(&state, &key->header_hash_key,
			     &header, sizeof(header) / POLY1305_BLOCK_SIZE, 1);

	BUILD_BUG_ON(ADIANTUM_TWEAK_SIZE % POLY1305_BLOCK_SIZE != 0);
	poly1305_core_blocks(&state, &key->header_hash_key, tweak,
			     ADIANTUM_TWEAK_SIZE / POLY1305_BLOCK_SIZE, 1);

	poly1305_core_emit(&state, NULL, out);
}

/* Pass the next NH hash value through Poly1305 */
static void process_nh_hash_value(struct adiantum_ctx *ctx,
				  const struct adiantum_key *key)
{
	static_assert(NH_HASH_BYTES % POLY1305_BLOCK_SIZE == 0);

	poly1305_core_blocks(&ctx->poly_state, &key->msg_poly_key, ctx->nh_hash,
			     NH_HASH_BYTES / POLY1305_BLOCK_SIZE, 1);
}

/*
 * Feed the next portion of the message data, as a whole number of 16-byte
 * "NH message units", through NH and Poly1305.  Each NH hash is taken over
 * 1024 bytes, except possibly the final one which is taken over a multiple of
 * 16 bytes up to 1024.  Also, in the case where data is passed in misaligned
 * chunks, we combine partial hashes; the end result is the same either way.
 */
static void nhpoly1305_units(struct adiantum_ctx *ctx,
			     const struct adiantum_key *key,
			     const u8 *data, size_t len)
{
	do {
		unsigned int bytes;

		if (ctx->nh_remaining == 0) {
			/* Starting a new NH message */
			bytes = min(len, NH_MESSAGE_BYTES);
			nh(key->nh_key, data, bytes, ctx->nh_hash);
			ctx->nh_remaining = NH_MESSAGE_BYTES - bytes;
		} else {
			/* Continuing a previous NH message */
			__le64 tmp_hash[NH_NUM_PASSES];
			unsigned int pos;

			pos = NH_MESSAGE_BYTES - ctx->nh_remaining;
			bytes = min(len, ctx->nh_remaining);
			nh(&key->nh_key[pos / 4], data, bytes, tmp_hash);
			for (int i = 0; i < NH_NUM_PASSES; i++)
				le64_add_cpu(&ctx->nh_hash[i],
					     le64_to_cpu(tmp_hash[i]));
			ctx->nh_remaining -= bytes;
		}
		if (ctx->nh_remaining == 0)
			process_nh_hash_value(ctx, key);
		data += bytes;
		len -= bytes;
	} while (len);
}

static void nhpoly1305_init(struct adiantum_ctx *ctx)
{
	poly1305_core_init(&ctx->poly_state);
	ctx->buflen = 0;
	ctx->nh_remaining = 0;
}

/*
 * Hash the left-hand part (the "bulk") of the message as follows:
 *
 *	H_L ← Poly1305_{K_L}(NH_{K_N}(pad_{128}(L)))
 *
 * See section 6.4 of the Adiantum paper.  This is an ε-almost-∆-universal
 * (ε-∆U) hash function for equal-length inputs over Z/(2^{128}Z), where the "∆"
 * operation is addition.  It hashes 1024-byte chunks of the input with the NH
 * hash function, reducing the input length by 32x.  The resulting NH hashes are
 * evaluated as a polynomial in GF(2^{130}-5), like in the Poly1305 MAC.  Note
 * that the polynomial evaluation by itself would suffice to achieve the ε-∆U
 * property; NH is used for performance since it's much faster than Poly1305.
 */
void adiantum_hash_update(struct adiantum_ctx *ctx,
			  const struct adiantum_key *key, const u8 *data,
			  size_t len)
{
	size_t bytes;

	if (ctx->buflen) {
		bytes = min(len, (size_t)NH_MESSAGE_UNIT - ctx->buflen);
		memcpy(&ctx->buffer[ctx->buflen], data, bytes);
		ctx->buflen += bytes;
		if (ctx->buflen < NH_MESSAGE_UNIT)
			return;
		nhpoly1305_units(ctx, key, ctx->buffer, NH_MESSAGE_UNIT);
		ctx->buflen = 0;
		data += bytes;
		len -= bytes;
	}

	if (len >= NH_MESSAGE_UNIT) {
		bytes = round_down(len, NH_MESSAGE_UNIT);
		nhpoly1305_units(ctx, key, data, bytes);
		data += bytes;
		len -= bytes;
	}

	if (len) {
		memcpy(ctx->buffer, data, len);
		ctx->buflen = len;
	}
}
EXPORT_SYMBOL_NS_GPL(adiantum_hash_update, "CRYPTO_INTERNAL");

static void nhpoly1305_final(struct adiantum_ctx *ctx,
			     const struct adiantum_key *key, le128 *out)
{
	if (ctx->buflen) {
		memset(&ctx->buffer[ctx->buflen], 0,
		       NH_MESSAGE_UNIT - ctx->buflen);
		nhpoly1305_units(ctx, key, ctx->buffer, NH_MESSAGE_UNIT);
	}

	if (ctx->nh_remaining)
		process_nh_hash_value(ctx, key);

	poly1305_core_emit(&ctx->poly_state, NULL, out);
}

void adiantum_begin(struct adiantum_ctx *ctx, const struct adiantum_key *key,
		    const u8 tweak[at_least ADIANTUM_TWEAK_SIZE], size_t len)
{
	adiantum_hash_header(key, tweak, len - ADIANTUM_MIN_LEN,
			     &ctx->header_hash);
	nhpoly1305_init(ctx);
	ctx->has_stream = len > ADIANTUM_MIN_LEN;
}
EXPORT_SYMBOL_NS_GPL(adiantum_begin, "CRYPTO_INTERNAL");

void adiantum_start_stream(struct adiantum_ctx *ctx,
			   const struct adiantum_key *key,
			   const u8 last[at_least ADIANTUM_MIN_LEN], bool enc)
{
	union {
		u8 bytes[XCHACHA_NONCE_SIZE];
		__le32 words[XCHACHA_NONCE_SIZE / sizeof(__le32)];
		le128 bignum; /* interpret as element of Z/(2^{128}Z) */
	} rbuf;
	le128 msg_hash;

	/*
	 * First hash step
	 *	enc: P_M = P_R + H_{K_H}(T, P_L)
	 *	dec: C_M = C_R + H_{K_H}(T, C_L)
	 */
	nhpoly1305_final(ctx, key, &msg_hash);
	memcpy(&rbuf.bignum, last, sizeof(le128));
	le128_add(&rbuf.bignum, &rbuf.bignum, &ctx->header_hash);
	le128_add(&rbuf.bignum, &rbuf.bignum, &msg_hash);

	/* If encrypting, encrypt P_M with the block cipher to get C_M */
	if (enc)
		aes_encrypt(&key->aes, rbuf.bytes, rbuf.bytes);

	/* Initialize the rest of the XChaCha nonce (first part is C_M) */
	BUILD_BUG_ON(AES_BLOCK_SIZE != 16);
	rbuf.words[4] = cpu_to_le32(1);
	rbuf.words[5] = 0;
	if (ctx->has_stream)
		xchacha_init(&ctx->chacha, key->stream_key, rbuf.bytes,
			     key->nrounds);

	/* If decrypting, decrypt C_M with the block cipher to get P_M */
	if (!enc)
		aes_decrypt(&key->aes, rbuf.bytes, rbuf.bytes);

	/*
	 * Second hash step
	 *	enc: C_R = C_M - H_{K_H}(T, C_L)
	 *	dec: P_R = P_M - H_{K_H}(T, P_L)
	 */
	le128_sub(&ctx->last_out, &rbuf.bignum, &ctx->header_hash);
	nhpoly1305_init(ctx);
}
EXPORT_SYMBOL_NS_GPL(adiantum_start_stream, "CRYPTO_INTERNAL");

void adiantum_finish(struct adiantum_ctx *ctx, const struct adiantum_key *key,
		     u8 out[at_least ADIANTUM_MIN_LEN])
{
	le128 msg_hash;

	nhpoly1305_final(ctx, key, &msg_hash);
	le128_sub(&ctx->last_out, &ctx->last_out, &msg_hash);
	memcpy(out, &ctx->last_out, sizeof(le128));
	if (ctx->has_stream)
		chacha_zeroize_state(&ctx->chacha);
}
EXPORT_SYMBOL_NS_GPL(adiantum_finish, "CRYPTO_INTERNAL");

static void adiantum_crypt(const struct adiantum_key *key, u8 *dst,
			   const u8 *src, size_t len,
			   const u8 tweak[at_least ADIANTUM_TWEAK_SIZE],
			   bool enc)
{
	const size_t bulk_len = len - ADIANTUM_MIN_LEN;
	struct adiantum_ctx ctx;

	if (WARN_ON_ONCE(len < ADIANTUM_MIN_LEN))
		return;

	adiantum_begin(&ctx, key, tweak, len);
	if (bulk_len)
		adiantum_hash_update(&ctx, key, src, bulk_len);
	adiantum_start_stream(&ctx, key, src + bulk_len, enc);
	if (bulk_len) {
		adiantum_stream_crypt(&ctx, key, dst, src,
				      adiantum_stream_len(len));
		adiantum_hash_update(&ctx, key, dst, bulk_len);
	}
	adiantum_finish(&ctx, key, dst + bulk_len);
}

void adiantum_encrypt(u8 *dst, const u8 *src, size_t len,
		      const u8 tweak[at_least ADIANTUM_TWEAK_SIZE],
		      const struct adiantum_key *key)
{
	adiantum_crypt(key, dst, src, len, tweak, true);
}
EXPORT_SYMBOL_GPL(adiantum_encrypt);

void adiantum_decrypt(u8 *dst, const u8 *src, size_t len,
		      const u8 tweak[at_least ADIANTUM_TWEAK_SIZE],
		      const struct adiantum_key *key)
{
	adiantum_crypt(key, dst, src, len, tweak, false);
}
EXPORT_SYMBOL_GPL(adiantum_decrypt);

MODULE_DESCRIPTION("Adiantum length-preserving encryption mode");
MODULE_LICENSE("GPL");
