// SPDX-License-Identifier: GPL-2.0-only
/*
 * Accelerated CRC64 (NVMe) using ARM NEON C intrinsics
 */

#include <linux/types.h>
#include <asm/neon-intrinsics.h>

#include "crc64-neon.h"

u64 crc64_nvme_neon(u64 crc, const u8 *p, size_t len);

#ifdef CONFIG_ARM64
u64 crc64_nvme_neon_pmull_eor3(u64 crc, const u8 *p, size_t len);

/* x^575 mod G, x^511 mod G */
static const u64 fold_consts_4x_val[2] = { 0x0c32cdb31e18a84aULL,
					   0x62242240ace5045aULL };
/* x^319 mod G, x^255 mod G */
static const u64 fold_consts_2x_val[2] = { 0xb0bc2e589204f500ULL,
					   0xe1e0bb9d45d7a44cULL };
#endif

/* x^191 mod G, x^127 mod G */
static const u64 fold_consts_val[2] = { 0xeadc41fd2ba3d420ULL,
					0x21e9761e252621acULL };
/* floor(x^127 / G), (G - x^64) / x */
static const u64 bconsts_val[2] = { 0x27ecfa329aef9f77ULL,
				    0x34d926535897936aULL };

u64 crc64_nvme_neon(u64 crc, const u8 *p, size_t len)
{
	uint64x2_t fold_consts = vld1q_u64(fold_consts_val);
	uint64x2_t v0 = { crc, 0 };
	uint64x2_t zero = { };

	for (;;) {
		v0 ^= vreinterpretq_u64_u8(vld1q_u8(p));

		p += 16;
		len -= 16;
		if (len < 16)
			break;

		v0 = pmull64(fold_consts, v0) ^ pmull64_high(fold_consts, v0);
	}

	/* Multiply the 128-bit value by x^64 and reduce it back to 128 bits. */
	v0 = vextq_u64(v0, zero, 1) ^ pmull64_hi_lo(fold_consts, v0);

	/* Final Barrett reduction */
	uint64x2_t bconsts = vld1q_u64(bconsts_val);
	uint64x2_t final = pmull64(bconsts, v0);

	v0 ^= vextq_u64(zero, final, 1) ^ pmull64_hi_lo(bconsts, final);

	return vgetq_lane_u64(v0, 1);
}

#ifdef CONFIG_ARM64
#define SHA3_TARGET __attribute__((target("arch=armv8.2-a+crypto+sha3")))

SHA3_TARGET
static inline uint64x2_t fold_single_round(uint64x2_t fold,
					   uint64x2_t temp,
					   uint64x2_t consts)
{
	uint64x2_t temp1 = pmull64(consts, fold);
	uint64x2_t temp2 = pmull64_high(consts, fold);

	return veor3q_u64(temp, temp1, temp2);
}

SHA3_TARGET
u64 crc64_nvme_neon_pmull_eor3(u64 crc, const u8 *p, size_t len)
{
	/* Assumes len >= 64. */
	uint64x2_t fold_consts = vld1q_u64(fold_consts_val);
	uint64x2_t fold_consts_4x = vld1q_u64(fold_consts_4x_val);
	uint64x2_t fold_consts_2x = vld1q_u64(fold_consts_2x_val);
	uint64x2_t v0 = { crc, 0 };
	uint64x2_t zero = { };
	uint64x2_t v1, v2, v3;

	v0 ^= vreinterpretq_u64_u8(vld1q_u8(p));
	v1  = vreinterpretq_u64_u8(vld1q_u8(p + 16));
	v2  = vreinterpretq_u64_u8(vld1q_u8(p + 32));
	v3  = vreinterpretq_u64_u8(vld1q_u8(p + 48));

	p += 64;
	len -= 64;
	while (len >= 64) {
		uint64x2_t t0 = vreinterpretq_u64_u8(vld1q_u8(p +  0));
		uint64x2_t t1 = vreinterpretq_u64_u8(vld1q_u8(p + 16));
		uint64x2_t t2 = vreinterpretq_u64_u8(vld1q_u8(p + 32));
		uint64x2_t t3 = vreinterpretq_u64_u8(vld1q_u8(p + 48));

		v0 = fold_single_round(v0, t0, fold_consts_4x);
		v1 = fold_single_round(v1, t1, fold_consts_4x);
		v2 = fold_single_round(v2, t2, fold_consts_4x);
		v3 = fold_single_round(v3, t3, fold_consts_4x);
		p += 64;
		len -= 64;
	}

	v0 = fold_single_round(v0, v2, fold_consts_2x);
	v1 = fold_single_round(v1, v3, fold_consts_2x);
	v0 = fold_single_round(v0, v1, fold_consts);

	while (len >= 16) {
		uint64x2_t t0 = vreinterpretq_u64_u8(vld1q_u8(p));

		v0 = fold_single_round(v0, t0, fold_consts);
		p += 16;
		len -= 16;
	}

	/* Multiply the 128-bit value by x^64 and reduce it back to 128 bits. */
	v0 = vextq_u64(v0, zero, 1) ^ pmull64_hi_lo(fold_consts, v0);

	/* Final Barrett reduction */
	uint64x2_t bconsts = vld1q_u64(bconsts_val);
	uint64x2_t final = pmull64(bconsts, v0);

	v0 = veor3q_u64(v0, vextq_u64(zero, final, 1),
			pmull64_hi_lo(bconsts, final));

	return vgetq_lane_u64(v0, 1);
}
#endif
