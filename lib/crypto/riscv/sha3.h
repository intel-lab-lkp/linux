/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "zbb.h"

static void sha3_keccakf(struct sha3_state *state)
{
	if (riscv_use_zbb())
		sha3_keccakf_zbb(state, sha3_keccakf_rndc);
	else
		sha3_keccakf_generic(state);
}

static void sha3_absorb_blocks(struct sha3_state *state, const u8 *data,
			       size_t nblocks, size_t block_size)
{
	if (!riscv_use_zbb()) {
		sha3_absorb_blocks_generic(state, data, nblocks, block_size);
		return;
	}

	do {
		crypto_xor(state->bytes, data, block_size);
		sha3_keccakf_zbb(state, sha3_keccakf_rndc);
		data += block_size;
	} while (--nblocks);
}
