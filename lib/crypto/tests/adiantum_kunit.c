// SPDX-License-Identifier: GPL-2.0-or-later
#include <crypto/internal/adiantum.h>
#include <crypto/sha2.h>
#include <kunit/test.h>
#include "adiantum-testvecs.h"
#include "test-utils.h"

#define MAX_LEN 5000

/* Generate the inputs of a test vector. Changing this breaks the vectors. */
static void gen_inputs(int nrounds, size_t len, u8 raw_key[ADIANTUM_KEY_SIZE],
		       u8 tweak[ADIANTUM_TWEAK_SIZE], u8 *plaintext)
{
	random_seed = ((u64)nrounds << 16) | len;
	rand_bytes(raw_key, ADIANTUM_KEY_SIZE);
	rand_bytes(tweak, ADIANTUM_TWEAK_SIZE);
	rand_bytes(plaintext, len);
}

static void test_vectors(struct kunit *test)
{
	struct adiantum_key *key = alloc_buf(test, sizeof(*key));

	for (size_t i = 0; i < ARRAY_SIZE(adiantum_test_vectors); i++) {
		const int nrounds = adiantum_test_vectors[i].nrounds;
		const size_t len = adiantum_test_vectors[i].len;
		u8 raw_key[ADIANTUM_KEY_SIZE], tweak[ADIANTUM_TWEAK_SIZE];
		u8 *plaintext = alloc_guarded_buf(test, len);
		u8 *ciphertext = alloc_guarded_buf(test, len);
		u8 *decrypted = alloc_guarded_buf(test, len);
		u8 digest[SHA256_DIGEST_SIZE];

		gen_inputs(nrounds, len, raw_key, tweak, plaintext);
		adiantum_preparekey(key, raw_key, nrounds);

		adiantum_encrypt(ciphertext, plaintext, len, tweak, key);
		sha256(ciphertext, len, digest);
		KUNIT_ASSERT_MEMEQ_MSG(test, digest,
				       adiantum_test_vectors[i].ctext_sha256,
				       SHA256_DIGEST_SIZE,
				       "encrypt: nrounds=%d len=%zu", nrounds,
				       len);

		adiantum_decrypt(decrypted, ciphertext, len, tweak, key);
		KUNIT_ASSERT_MEMEQ_MSG(test, decrypted, plaintext, len,
				       "decrypt: nrounds=%d len=%zu", nrounds,
				       len);
	}
}

static void test_in_place(struct kunit *test)
{
	struct adiantum_key *key = alloc_buf(test, sizeof(*key));
	u8 *plaintext = alloc_buf(test, MAX_LEN);
	u8 *expected = alloc_buf(test, MAX_LEN);
	u8 *buf = alloc_buf(test, MAX_LEN);

	for (size_t len = ADIANTUM_MIN_LEN; len <= MAX_LEN;
	     len += (len < 300 ? 1 : 67)) {
		const int nrounds = (len % 2) ? 12 : 20;
		u8 raw_key[ADIANTUM_KEY_SIZE], tweak[ADIANTUM_TWEAK_SIZE];

		gen_inputs(nrounds, len, raw_key, tweak, plaintext);
		adiantum_preparekey(key, raw_key, nrounds);

		adiantum_encrypt(expected, plaintext, len, tweak, key);
		memcpy(buf, plaintext, len);
		adiantum_encrypt(buf, buf, len, tweak, key);
		KUNIT_ASSERT_MEMEQ_MSG(test, buf, expected, len,
				       "encrypt: len=%zu", len);

		adiantum_decrypt(buf, buf, len, tweak, key);
		KUNIT_ASSERT_MEMEQ_MSG(test, buf, plaintext, len,
				       "decrypt: len=%zu", len);
	}
}

static void hash_in_pieces(struct adiantum_ctx *ctx,
			   const struct adiantum_key *key, const u8 *data,
			   size_t len)
{
	for (size_t pos = 0; pos < len;) {
		size_t n = min(len - pos, (size_t)1 + rand32() % 150);

		adiantum_hash_update(ctx, key, &data[pos], n);
		pos += n;
	}
}

static void crypt_in_pieces(struct kunit *test, const struct adiantum_key *key,
			    u8 *dst, const u8 *src, size_t len, const u8 *tweak,
			    bool enc)
{
	const size_t bulk_len = len - ADIANTUM_MIN_LEN;
	const size_t stream_len = (rand32() & 1) ? adiantum_stream_len(len) :
						    len - ADIANTUM_MIN_LEN;
	struct adiantum_ctx ctx;

	/* Poison the state to expose a field that is never initialized */
	memset(&ctx, 0xff, sizeof(ctx));
	adiantum_begin(&ctx, key, tweak, len);
	hash_in_pieces(&ctx, key, src, bulk_len);
	adiantum_start_stream(&ctx, key, &src[bulk_len], enc);
	for (size_t pos = 0; bulk_len && pos < stream_len;) {
		size_t n = min(stream_len - pos,
			       (size_t)CHACHA_BLOCK_SIZE * (1 + rand32() % 8));

		adiantum_stream_crypt(&ctx, key, &dst[pos], &src[pos], n);
		pos += n;
	}
	hash_in_pieces(&ctx, key, dst, bulk_len);
	adiantum_finish(&ctx, key, &dst[bulk_len]);
	if (bulk_len)
		KUNIT_ASSERT_NULL(test, memchr_inv(&ctx.chacha, 0,
						   sizeof(ctx.chacha)));
}

static void test_incremental(struct kunit *test)
{
	struct adiantum_key *key = alloc_buf(test, sizeof(*key));
	u8 *plaintext = alloc_buf(test, MAX_LEN);
	u8 *expected = alloc_buf(test, MAX_LEN);

	for (size_t len = ADIANTUM_MIN_LEN; len <= MAX_LEN;
	     len += (len < 300 ? 1 : 67)) {
		const int nrounds = (len % 2) ? 12 : 20;
		u8 raw_key[ADIANTUM_KEY_SIZE], tweak[ADIANTUM_TWEAK_SIZE];
		u8 *dst = alloc_guarded_buf(test, len);

		gen_inputs(nrounds, len, raw_key, tweak, plaintext);
		adiantum_preparekey(key, raw_key, nrounds);

		KUNIT_ASSERT_GE(test, adiantum_stream_len(len),
				len - ADIANTUM_MIN_LEN);
		KUNIT_ASSERT_LE(test, adiantum_stream_len(len), len);

		adiantum_encrypt(expected, plaintext, len, tweak, key);
		crypt_in_pieces(test, key, dst, plaintext, len, tweak, true);
		KUNIT_ASSERT_MEMEQ_MSG(test, dst, expected, len,
				       "encrypt: len=%zu", len);

		adiantum_decrypt(expected, dst, len, tweak, key);
		crypt_in_pieces(test, key, dst, dst, len, tweak, false);
		KUNIT_ASSERT_MEMEQ_MSG(test, dst, expected, len,
				       "decrypt: len=%zu", len);
		KUNIT_ASSERT_MEMEQ_MSG(test, dst, plaintext, len,
				       "round trip: len=%zu", len);
	}
}

static struct kunit_case adiantum_test_cases[] = {
	KUNIT_CASE(test_vectors),
	KUNIT_CASE(test_in_place),
	KUNIT_CASE(test_incremental),
	{},
};

static struct kunit_suite adiantum_test_suite = {
	.name = "adiantum",
	.test_cases = adiantum_test_cases,
};
kunit_test_suite(adiantum_test_suite);

MODULE_DESCRIPTION("KUnit tests for Adiantum");
MODULE_IMPORT_NS("CRYPTO_INTERNAL");
MODULE_LICENSE("GPL");
