/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * GHASH and POLYVAL, RISC-V optimized
 *
 * Copyright (C) 2023 VRULL GmbH
 * Copyright (C) 2023 SiFive, Inc.
 * Copyright 2026 Google LLC
 */

#include <asm/cpufeature.h>

#ifdef CONFIG_RISCV_ISA_ZBC
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_clmul);

static __always_inline void riscv_clmul64(u64 a, u64 b, u64 *lo, u64 *hi)
{
	/* The first result must not clobber either input to clmulh. */
	asm (".option push\n\t"
	     ".option arch, +zbc\n\t"
	     "clmul %0, %2, %3\n\t"
	     "clmulh %1, %2, %3\n\t"
	     ".option pop"
	     : "=&r" (*lo), "=r" (*hi) : "r" (a), "r" (b));
}

#define polyval_blocks_arch polyval_blocks_arch
static void polyval_blocks_arch(struct polyval_elem *acc,
				const struct polyval_key *key,
				const u8 *data, size_t nblocks)
{
	if (!static_branch_likely(&have_clmul)) {
		polyval_blocks_generic(acc, &key->h, data, nblocks);
		return;
	}

	do {
		acc->lo ^= get_unaligned((__le64 *)data);
		acc->hi ^= get_unaligned((__le64 *)(data + 8));
		polyval_mul_core(acc, &key->h, riscv_clmul64);
		data += POLYVAL_BLOCK_SIZE;
	} while (--nblocks);
}
#endif

#ifdef CONFIG_CRYPTO_LIB_RISCV_VECTOR
#include <asm/simd.h>
#include <asm/vector.h>

static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_zvkg);

asmlinkage void ghash_zvkg(u8 accumulator[GHASH_BLOCK_SIZE],
			   const u8 key[GHASH_BLOCK_SIZE],
			   const u8 *data, size_t nblocks);

#define ghash_preparekey_arch ghash_preparekey_arch
static void ghash_preparekey_arch(struct ghash_key *key,
				  const u8 raw_key[GHASH_BLOCK_SIZE])
{
	/* Save key in POLYVAL format for fallback */
	ghash_key_to_polyval(raw_key, &key->h);

	/* Save key in GHASH format for zvkg */
	memcpy(key->h_raw, raw_key, GHASH_BLOCK_SIZE);
}
#endif

#define ghash_blocks_arch ghash_blocks_arch
static void ghash_blocks_arch(struct polyval_elem *acc,
			      const struct ghash_key *key,
			      const u8 *data, size_t nblocks)
{
#ifdef CONFIG_CRYPTO_LIB_RISCV_VECTOR
	if (static_branch_likely(&have_zvkg) && likely(may_use_simd())) {
		u8 ghash_acc[GHASH_BLOCK_SIZE];

		polyval_acc_to_ghash(acc, ghash_acc);

		kernel_vector_begin();
		ghash_zvkg(ghash_acc, key->h_raw, data, nblocks);
		kernel_vector_end();

		ghash_acc_to_polyval(ghash_acc, acc);
		memzero_explicit(ghash_acc, sizeof(ghash_acc));
		return;
	}
#endif
#ifdef CONFIG_RISCV_ISA_ZBC
	if (static_branch_likely(&have_clmul)) {
		do {
			acc->lo ^= cpu_to_le64(get_unaligned_be64(data + 8));
			acc->hi ^= cpu_to_le64(get_unaligned_be64(data));
			polyval_mul_core(acc, &key->h, riscv_clmul64);
			data += GHASH_BLOCK_SIZE;
		} while (--nblocks);
		return;
	}
#endif
	ghash_blocks_generic(acc, &key->h, data, nblocks);
}

#define gf128hash_mod_init_arch gf128hash_mod_init_arch
static void gf128hash_mod_init_arch(void)
{
#ifdef CONFIG_RISCV_ISA_ZBC
	/* Zbkc provides both halves of the product too. */
	if ((riscv_isa_extension_available(NULL, ZBC) ||
	     riscv_isa_extension_available(NULL, ZBKC)) &&
	    riscv_isa_extension_available(NULL, ZKT))
		static_branch_enable(&have_clmul);
#endif
#ifdef CONFIG_CRYPTO_LIB_RISCV_VECTOR
	if (riscv_isa_extension_available(NULL, ZVKG) &&
	    riscv_vector_vlen() >= 128)
		static_branch_enable(&have_zvkg);
#endif
}
