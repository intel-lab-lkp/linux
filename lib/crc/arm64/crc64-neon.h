// SPDX-License-Identifier: GPL-2.0-only

static inline uint64x2_t pmull64(uint64x2_t a, uint64x2_t b)
{
	uint64x2_t r;

	asm("pmull %0.1q, %1.1d, %2.1d" : "=w"(r) : "w" (a), "w" (b));
	return r;
}

static inline uint64x2_t pmull64_high(uint64x2_t a, uint64x2_t b)
{
	uint64x2_t r;

	asm("pmull2 %0.1q, %1.2d, %2.2d" : "=w"(r) : "w" (a), "w" (b));
	return r;
}

static inline uint64x2_t pmull64_hi_lo(uint64x2_t a, uint64x2_t b)
{
	return pmull64(vextq_u64(a, a, 1), b);
}
