/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Adiantum encryption
 *
 * Copyright 2018 Google LLC
 */
#ifndef _CRYPTO_ADIANTUM_H
#define _CRYPTO_ADIANTUM_H

#include <crypto/aes.h>
#include <crypto/chacha.h>
#include <crypto/nh.h>
#include <crypto/poly1305.h>
#include <linux/string.h>
#include <linux/types.h>

#define ADIANTUM_KEY_SIZE	CHACHA_KEY_SIZE

/*
 * The specification allows variable-length tweaks, but Linux's crypto API
 * currently only allows algorithms to support a single length.  The "natural"
 * tweak length for Adiantum is 16, since that fits into one Poly1305 block for
 * the best performance.  But longer tweaks are useful for fscrypt, to avoid
 * needing to derive per-file keys.  So instead we use two blocks, or 32 bytes.
 */
#define ADIANTUM_TWEAK_SIZE	32

#define ADIANTUM_MIN_LEN	AES_BLOCK_SIZE

/**
 * struct adiantum_key - A key prepared for Adiantum encryption and decryption
 */
struct adiantum_key {
	/* private: */
	struct aes_key aes;
	u32 stream_key[CHACHA_KEY_WORDS];
	int nrounds;
	union {
		struct {
			struct poly1305_core_key header_hash_key;
			struct poly1305_core_key msg_poly_key;
			u32 nh_key[NH_KEY_WORDS];
		};
		/* Used only during adiantum_preparekey() */
		u8 derived_keys[AES_KEYSIZE_256 + 2 * POLY1305_BLOCK_SIZE +
				NH_KEY_BYTES];
	};
};

/**
 * adiantum_zeroize_key() - Zeroize an adiantum_key structure
 * @key: The adiantum_key to zeroize
 */
static inline void adiantum_zeroize_key(struct adiantum_key *key)
{
	memzero_explicit(key, sizeof(*key));
}

/**
 * adiantum_preparekey() - Prepare a key for Adiantum encryption and decryption
 * @key: (output) The key structure to initialize
 * @raw_key: The raw key, of length ADIANTUM_KEY_SIZE
 * @nrounds: The number of XChaCha rounds to use: 12 or 20. Adiantum as
 *	     specified uses 12.
 *
 * Users should use adiantum_zeroize_key() to zeroize the key struct at the end
 * of its lifetime.
 *
 * Context: Any context.
 */
void adiantum_preparekey(struct adiantum_key *key,
			 const u8 raw_key[at_least ADIANTUM_KEY_SIZE],
			 int nrounds);

/**
 * adiantum_encrypt() - Encrypt a message using Adiantum
 * @dst: The destination buffer, of length @len. Can be in-place or
 *	 out-of-place. For other overlaps the behavior is unspecified.
 * @src: The plaintext, of length @len
 * @len: The message length in bytes. It must be at least ADIANTUM_MIN_LEN and
 *	 at most 256 GiB, as the ChaCha block counter is 32 bits.
 * @tweak: The tweak, of length ADIANTUM_TWEAK_SIZE
 * @key: The key, already prepared using adiantum_preparekey()
 *
 * Context: Any context.
 */
void adiantum_encrypt(u8 *dst, const u8 *src, size_t len,
		      const u8 tweak[at_least ADIANTUM_TWEAK_SIZE],
		      const struct adiantum_key *key);

/**
 * adiantum_decrypt() - Decrypt a message using Adiantum
 * @dst: The destination buffer, of length @len. Can be in-place or
 *	 out-of-place. For other overlaps the behavior is unspecified.
 * @src: The ciphertext, of length @len
 * @len: The message length in bytes. It must be at least ADIANTUM_MIN_LEN and
 *	 at most 256 GiB, as the ChaCha block counter is 32 bits.
 * @tweak: The tweak, of length ADIANTUM_TWEAK_SIZE
 * @key: The key, already prepared using adiantum_preparekey()
 *
 * Context: Any context.
 */
void adiantum_decrypt(u8 *dst, const u8 *src, size_t len,
		      const u8 tweak[at_least ADIANTUM_TWEAK_SIZE],
		      const struct adiantum_key *key);

#endif
