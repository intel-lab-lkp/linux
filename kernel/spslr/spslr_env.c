// SPDX-License-Identifier: GPL-2.0-only

#include "spslr_env.h"

#include <linux/kernel.h>
#include <linux/hex.h>
#include <linux/random.h>
#include <linux/memblock.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <crypto/chacha.h>

/* When spslr runs, everything of interest is writable anyways. */
int spslr_env_push_writable(void *, spslr_u64)
{
	return 0;
}
int spslr_env_pop_writable(void *, spslr_u64)
{
	return 0;
}

/*
 * Hook runs before slab allocators are available.
 * memblock_alloc() is the correct early-boot allocator.
 */
void *__init spslr_env_early_malloc(spslr_u64 n)
{
	size_t size = PAGE_ALIGN(n ? n : 1);
	return memblock_alloc(size, SMP_CACHE_BYTES);
}

void __init spslr_env_early_free(void *ptr, spslr_u64 n)
{
	if (ptr)
		memblock_free(ptr, PAGE_ALIGN(n ? n : 1));
}

static u8 spslr_key[CHACHA_KEY_SIZE] __initdata;
static bool spslr_key_supplied __initdata;

static struct chacha_state spslr_chacha;
static u8 spslr_block[CHACHA_BLOCK_SIZE];
static unsigned int spslr_block_pos = CHACHA_BLOCK_SIZE;
static bool spslr_prng_initialized;

/*
 * spslr_seed=<64 hex digits>
 */
static int __init spslr_seed_setup(char *str)
{
	int len = 0;

	if (!str || (len = strlen(str)) > CHACHA_KEY_SIZE * 2) {
		pr_err("spslr: seed must be 1 to 64 hex digits\n");
		return -EINVAL;
	}

	memset(spslr_key, 0, sizeof(spslr_key));

	for (int i = 0; i < len; ++i) {
		int v = hex_to_bin(str[len - i - 1]);

		if (v < 0) {
			pr_err("spslr: invalid hex digit in seed\n");
			return -EINVAL;
		}

		if (i % 2)
			v <<= 4;

		spslr_key[CHACHA_KEY_SIZE - (i / 2) - 1] |= (u8)v;
	}

	spslr_key_supplied = true;
	return 0;
}
early_param("spslr_seed", spslr_seed_setup);

static void __init spslr_prng_init(void)
{
	if (spslr_prng_initialized)
		return;

	/*
	 * No explicit seed: seed the local generator once from the
	 * kernel RNG. Can only run after random_init_early().
	 */
	if (!spslr_key_supplied)
		get_random_bytes(spslr_key, sizeof(spslr_key));

	chacha_init_consts(&spslr_chacha);

	memcpy(&spslr_chacha.x[4],
	       spslr_key, CHACHA_KEY_SIZE);

	/*
	 * x[12:13] = 64-bit block counter.
	 *
	 * x[14:15] = fixed domain separator/nonce.
	 *
	 * This gives SPSLR its own deterministic ChaCha stream.
	 */
	spslr_chacha.x[12] = 0;
	spslr_chacha.x[13] = 0;

	spslr_chacha.x[14] = 0x4c535053; /* "SPSL", arbitrary domain */
	spslr_chacha.x[15] = 0x474e5252; /* arbitrary fixed domain */

	spslr_block_pos = CHACHA_BLOCK_SIZE;
	spslr_prng_initialized = true;

	/* Don't leave another copy of the key around. */
	memzero_explicit(spslr_key, sizeof(spslr_key));

	if (spslr_key_supplied)
		pr_info("spslr: deterministic PRNG seed supplied\n");
	else
		pr_info("spslr: PRNG seeded from kernel RNG\n");
}

static void __init spslr_prng_refill(void)
{
	chacha20_block(&spslr_chacha, spslr_block);
	spslr_block_pos = 0;
}

static u64 __init spslr_prng_u64(void)
{
	u64 value;

	if (unlikely(!spslr_prng_initialized))
		spslr_prng_init();

	if (spslr_block_pos + sizeof(value) > CHACHA_BLOCK_SIZE)
		spslr_prng_refill();

	value = get_unaligned_le64(spslr_block + spslr_block_pos);
	spslr_block_pos += sizeof(value);

	return value;
}

spslr_u64 __init spslr_env_random_u64(void)
{
	return spslr_prng_u64();
}
