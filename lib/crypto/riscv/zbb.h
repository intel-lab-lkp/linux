/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <asm/cpufeature.h>

/* Unpatched alternatives select the generic path during early boot. */
static __always_inline bool riscv_use_zbb(void)
{
	return riscv_has_extension_likely(RISCV_ISA_EXT_ZBB) &&
	       riscv_has_extension_likely(RISCV_ISA_EXT_ZKT);
}

struct chacha_state;

void chacha20_block_zbb(struct chacha_state *state, u8 *out);

struct sha3_state;

void sha3_keccakf_zbb(struct sha3_state *state, const u64 *rc);

struct sha256_block_state;

void sha256_blocks_zbb(struct sha256_block_state *state, const u8 *data,
		       size_t nblocks, const u32 *k);
