/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GHASH and POLYVAL, x86_64 optimized
 *
 * Copyright 2025 Google LLC
 */
#include <asm/fpu/api.h>
#include <linux/cpufeature.h>

#define NUM_H_POWERS 8

static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_pclmul);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_pclmul_avx);

asmlinkage void polyval_mul_pclmul(struct polyval_elem *a,
				   const struct polyval_elem *b);
asmlinkage void polyval_mul_pclmul_avx(struct polyval_elem *a,
				       const struct polyval_elem *b);

asmlinkage void ghash_blocks_pclmul(struct polyval_elem *acc,
				    const struct polyval_elem *key,
				    const u8 *data, size_t nblocks);
asmlinkage void ghash_pclmul_avx(struct polyval_elem *acc,
				 const struct ghash_key *key,
				 const u8 *data, size_t len);
asmlinkage void polyval_pclmul_avx(struct polyval_elem *acc,
				   const struct polyval_key *key,
				   const u8 *data, size_t len);

/* The last entry already holds H in POLYVAL representation. */
static void precompute_powers(struct polyval_elem *h)
{
	if (static_branch_likely(&have_pclmul_avx) && irq_fpu_usable()) {
		kernel_fpu_begin();
		for (int i = NUM_H_POWERS - 2; i >= 0; i--) {
			h[i] = h[i + 1];
			polyval_mul_pclmul_avx(&h[i], &h[NUM_H_POWERS - 1]);
		}
		kernel_fpu_end();
	} else {
		for (int i = NUM_H_POWERS - 2; i >= 0; i--) {
			h[i] = h[i + 1];
			polyval_mul_generic(&h[i], &h[NUM_H_POWERS - 1]);
		}
	}
}

#define ghash_preparekey_arch ghash_preparekey_arch
static void ghash_preparekey_arch(struct ghash_key *key,
				  const u8 raw_key[GHASH_BLOCK_SIZE])
{
	static_assert(ARRAY_SIZE(key->h_powers) == NUM_H_POWERS);
	ghash_key_to_polyval(raw_key, &key->h_powers[NUM_H_POWERS - 1]);
	precompute_powers(key->h_powers);
}

#define polyval_preparekey_arch polyval_preparekey_arch
static void polyval_preparekey_arch(struct polyval_key *key,
				    const u8 raw_key[POLYVAL_BLOCK_SIZE])
{
	static_assert(ARRAY_SIZE(key->h_powers) == NUM_H_POWERS);
	memcpy(&key->h_powers[NUM_H_POWERS - 1], raw_key, POLYVAL_BLOCK_SIZE);
	precompute_powers(key->h_powers);
}

static void polyval_mul_x86(struct polyval_elem *a,
			    const struct polyval_elem *b)
{
	if (static_branch_likely(&have_pclmul) && irq_fpu_usable()) {
		kernel_fpu_begin();
		if (static_branch_likely(&have_pclmul_avx))
			polyval_mul_pclmul_avx(a, b);
		else
			polyval_mul_pclmul(a, b);
		kernel_fpu_end();
	} else {
		polyval_mul_generic(a, b);
	}
}

#define ghash_mul_arch ghash_mul_arch
static void ghash_mul_arch(struct polyval_elem *acc,
			   const struct ghash_key *key)
{
	polyval_mul_x86(acc, &key->h_powers[NUM_H_POWERS - 1]);
}

#define polyval_mul_arch polyval_mul_arch
static void polyval_mul_arch(struct polyval_elem *acc,
			     const struct polyval_key *key)
{
	polyval_mul_x86(acc, &key->h_powers[NUM_H_POWERS - 1]);
}

static bool gf128hash_can_use_avx(size_t len)
{
	static_assert(GHASH_BLOCK_SIZE == POLYVAL_BLOCK_SIZE);
	return len >= GHASH_BLOCK_SIZE && len <= 4096 &&
	       static_branch_likely(&have_pclmul_avx) && irq_fpu_usable();
}

#define ghash_arch ghash_arch
static bool ghash_arch(struct polyval_elem *acc, const struct ghash_key *key,
		       const u8 *data, size_t len)
{
	if (!gf128hash_can_use_avx(len))
		return false;

	kernel_fpu_begin();
	ghash_pclmul_avx(acc, key, data, len);
	kernel_fpu_end();
	return true;
}

#define polyval_arch polyval_arch
static bool polyval_arch(struct polyval_elem *acc, const struct polyval_key *key,
			 const u8 *data, size_t len)
{
	if (!gf128hash_can_use_avx(len))
		return false;

	kernel_fpu_begin();
	polyval_pclmul_avx(acc, key, data, len);
	kernel_fpu_end();
	return true;
}

#define ghash_blocks_arch ghash_blocks_arch
static void ghash_blocks_arch(struct polyval_elem *acc,
			      const struct ghash_key *key,
			      const u8 *data, size_t nblocks)
{
	const struct polyval_elem *h = &key->h_powers[NUM_H_POWERS - 1];

	if (static_branch_likely(&have_pclmul) && irq_fpu_usable()) {
		do {
			/* Allow rescheduling every 4 KiB. */
			size_t n = min_t(size_t, nblocks,
					 4096 / GHASH_BLOCK_SIZE);

			kernel_fpu_begin();
			if (static_branch_likely(&have_pclmul_avx))
				ghash_pclmul_avx(acc, key, data,
						 n * GHASH_BLOCK_SIZE);
			else
				ghash_blocks_pclmul(acc, h, data, n);
			kernel_fpu_end();
			data += n * GHASH_BLOCK_SIZE;
			nblocks -= n;
		} while (nblocks);
	} else {
		ghash_blocks_generic(acc, h, data, nblocks);
	}
}

#define polyval_blocks_arch polyval_blocks_arch
static void polyval_blocks_arch(struct polyval_elem *acc,
				const struct polyval_key *key,
				const u8 *data, size_t nblocks)
{
	if (static_branch_likely(&have_pclmul_avx) && irq_fpu_usable()) {
		do {
			/* Allow rescheduling every 4 KiB. */
			size_t n = min_t(size_t, nblocks,
					 4096 / POLYVAL_BLOCK_SIZE);

			kernel_fpu_begin();
			polyval_pclmul_avx(acc, key, data, n * POLYVAL_BLOCK_SIZE);
			kernel_fpu_end();
			data += n * POLYVAL_BLOCK_SIZE;
			nblocks -= n;
		} while (nblocks);
	} else {
		polyval_blocks_generic(acc, &key->h_powers[NUM_H_POWERS - 1],
				       data, nblocks);
	}
}

#define gf128hash_mod_init_arch gf128hash_mod_init_arch
static void gf128hash_mod_init_arch(void)
{
	if (boot_cpu_has(X86_FEATURE_PCLMULQDQ) &&
	    boot_cpu_has(X86_FEATURE_SSSE3)) {
		static_branch_enable(&have_pclmul);
		if (boot_cpu_has(X86_FEATURE_AVX))
			static_branch_enable(&have_pclmul_avx);
	}
}
