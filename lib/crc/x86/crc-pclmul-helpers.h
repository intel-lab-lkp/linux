/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Small helpers shared by the C-intrinsics versions of the [V]PCLMULQDQ-based
 * CRC functions.  Each helper has the target attribute for the ISA extensions
 * it needs, so that they can be used by the functions with the same or a
 * wider target.
 *
 * Copyright 2025 Google LLC
 *
 * Author: Eric Biggers <ebiggers@google.com>
 */
#ifndef _CRC_PCLMUL_HELPERS_H
#define _CRC_PCLMUL_HELPERS_H

#include <linux/types.h>
#include <asm/x86-intrinsics.h>

/* The ISA extensions needed for each vector length */
#define CRC_TARGET_128	"sse4.1,pclmul"
#define CRC_TARGET_256	"sse4.1,pclmul,avx2,vpclmulqdq"
#define CRC_TARGET_512	"sse4.1,pclmul,avx2,vpclmulqdq,avx512f,avx512bw,avx512vl"

/* The target attributes of the helpers, to keep their signatures short */
#define __crc128	__attribute__((target(CRC_TARGET_128)))
#define __crc256	__attribute__((target(CRC_TARGET_256)))
#define __crc512	__attribute__((target(CRC_TARGET_512)))

static __always_inline __crc128 __m128i loadu128(const u8 *p)
{
	return _mm_loadu_si128((const __m128i *)p);
}

/* Load 16 bytes, and reflect the bytes within each 128-bit lane. */
static __always_inline __crc128 __m128i load_bswap128(const u8 *p, __m128i bswap)
{
	return _mm_shuffle_epi8(loadu128(p), bswap);
}

/*
 * Fold acc into data, across the distance that k was generated for: the qwords
 * of k and acc with the same index are multiplied.  The compilers turn the
 * three-way XOR into a single ternary logic instruction if the target has it.
 */
static __always_inline __crc128 __m128i fold128(__m128i acc, __m128i data, __m128i k)
{
	__m128i lo = _mm_clmulepi64_si128(acc, k, 0x00);
	__m128i hi = _mm_clmulepi64_si128(acc, k, 0x11);

	return _mm_xor_si128(_mm_xor_si128(hi, data), lo);
}

static __always_inline __crc256 __m256i loadu256(const u8 *p)
{
	return _mm256_loadu_si256((const __m256i *)p);
}

/* Load 32 bytes, and reflect the bytes within each 128-bit lane. */
static __always_inline __crc256 __m256i load_bswap256(const u8 *p, __m256i bswap)
{
	return _mm256_shuffle_epi8(loadu256(p), bswap);
}

static __always_inline __crc256 __m256i fold256(__m256i acc, __m256i data, __m256i k)
{
	__m256i lo = _mm256_clmulepi64_epi128(acc, k, 0x00);
	__m256i hi = _mm256_clmulepi64_epi128(acc, k, 0x11);

	return _mm256_xor_si256(_mm256_xor_si256(hi, data), lo);
}

static __always_inline __crc512 __m512i loadu512(const u8 *p)
{
	return _mm512_loadu_si512(p);
}

/* Load 64 bytes, and reflect the bytes within each 128-bit lane. */
static __always_inline __crc512 __m512i load_bswap512(const u8 *p, __m512i bswap)
{
	return _mm512_shuffle_epi8(loadu512(p), bswap);
}

static __always_inline __crc512 __m512i fold512(__m512i acc, __m512i data, __m512i k)
{
	__m512i lo = _mm512_clmulepi64_epi128(acc, k, 0x00);
	__m512i hi = _mm512_clmulepi64_epi128(acc, k, 0x11);

	return _mm512_ternarylogic_epi64(hi, data, lo, 0x96);
}

#endif /* _CRC_PCLMUL_HELPERS_H */
