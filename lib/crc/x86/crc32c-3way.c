// SPDX-License-Identifier: GPL-2.0-only
/*
 * Implement fast CRC32C with PCLMULQDQ instructions. (x86_64)
 *
 * The white papers on CRC32C calculations with PCLMULQDQ instruction can be
 * downloaded from:
 * http://www.intel.com/content/dam/www/public/us/en/documents/white-papers/crc-iscsi-polynomial-crc32-instruction-paper.pdf
 * http://www.intel.com/content/dam/www/public/us/en/documents/white-papers/fast-crc-computation-paper.pdf
 *
 * Copyright (C) 2012 Intel Corporation.
 * Copyright 2024 Google LLC
 *
 * Authors:
 *	Wajdi Feghali <wajdi.k.feghali@intel.com>
 *	James Guilford <james.guilford@intel.com>
 *	David Cote <david.m.cote@intel.com>
 *	Tim Chen <tim.c.chen@linux.intel.com>
 *
 * This software is available to you under a choice of one of two
 * licenses.  You may choose to be licensed under the terms of the GNU
 * General Public License (GPL) Version 2, available from the file
 * COPYING in the main directory of this source tree, or the
 * OpenIB.org BSD license below:
 *
 *     Redistribution and use in source and binary forms, with or
 *     without modification, are permitted provided that the following
 *     conditions are met:
 *
 *      - Redistributions of source code must retain the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer.
 *
 *      - Redistributions in binary form must reproduce the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer in the documentation and/or other materials
 *        provided with the distribution.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <linux/types.h>
#include <linux/compiler.h>

#include "crc32c-3way.h"
#include "crc32c-inst.h"

/*
 * Buffers shorter than this are considered "small" and are routed to regular
 * CRC code that does not interleave the CRC instructions.
 */
#define SMALL_SIZE	200

/* Maximum number of qwords processed from each of the three lanes at a time */
#define MAX_LANE_QWORDS	128

/* CRC one qword from each of the three lanes, which are @chunk_bytes apart. */
static __always_inline void crc32c_3lanes_u64(u32 *crc0, u32 *crc1, u32 *crc2,
					      const u8 *p, size_t chunk_bytes)
{
	*crc0 = crc32c_u64(*crc0, *(const u64 *)p);
	*crc1 = crc32c_u64(*crc1, *(const u64 *)(p + chunk_bytes));
	*crc2 = crc32c_u64(*crc2, *(const u64 *)(p + 2 * chunk_bytes));
}

/*
 * PCLMULQDQ tables.
 *
 * Entry (n - 1) holds the two folding constants for the case where each of the
 * three lanes consists of n qwords, with n in [1, MAX_LANE_QWORDS].
 */
static const u32 k_table[MAX_LANE_QWORDS][2] = {
	{ 0x493c7d27, 0x00000001 },
	{ 0xba4fc28e, 0x493c7d27 },
	{ 0xddc0152b, 0xf20c0dfe },
	{ 0x9e4addf8, 0xba4fc28e },
	{ 0x39d3b296, 0x3da6d0cb },
	{ 0x0715ce53, 0xddc0152b },
	{ 0x47db8317, 0x1c291d04 },
	{ 0x0d3b6092, 0x9e4addf8 },
	{ 0xc96cfdc0, 0x740eef02 },
	{ 0x878a92a7, 0x39d3b296 },
	{ 0xdaece73e, 0x083a6eec },
	{ 0xab7aff2a, 0x0715ce53 },
	{ 0x2162d385, 0xc49f4f67 },
	{ 0x83348832, 0x47db8317 },
	{ 0x299847d5, 0x2ad91c30 },
	{ 0xb9e02b86, 0x0d3b6092 },
	{ 0x18b33a4e, 0x6992cea2 },
	{ 0xb6dd949b, 0xc96cfdc0 },
	{ 0x78d9ccb7, 0x7e908048 },
	{ 0xbac2fd7b, 0x878a92a7 },
	{ 0xa60ce07b, 0x1b3d8f29 },
	{ 0xce7f39f4, 0xdaece73e },
	{ 0x61d82e56, 0xf1d0f55e },
	{ 0xd270f1a2, 0xab7aff2a },
	{ 0xc619809d, 0xa87ab8a8 },
	{ 0x2b3cac5d, 0x2162d385 },
	{ 0x65863b64, 0x8462d800 },
	{ 0x1b03397f, 0x83348832 },
	{ 0xebb883bd, 0x71d111a8 },
	{ 0xb3e32c28, 0x299847d5 },
	{ 0x064f7f26, 0xffd852c6 },
	{ 0xdd7e3b0c, 0xb9e02b86 },
	{ 0xf285651c, 0xdcb17aa4 },
	{ 0x10746f3c, 0x18b33a4e },
	{ 0xc7a68855, 0xf37c5aee },
	{ 0x271d9844, 0xb6dd949b },
	{ 0x8e766a0c, 0x6051d5a2 },
	{ 0x93a5f730, 0x78d9ccb7 },
	{ 0x6cb08e5c, 0x18b0d4ff },
	{ 0x6b749fb2, 0xbac2fd7b },
	{ 0x1393e203, 0x21f3d99c },
	{ 0xcec3662e, 0xa60ce07b },
	{ 0x96c515bb, 0x8f158014 },
	{ 0xe6fc4e6a, 0xce7f39f4 },
	{ 0x8227bb8a, 0xa00457f7 },
	{ 0xb0cd4768, 0x61d82e56 },
	{ 0x39c7ff35, 0x8d6d2c43 },
	{ 0xd7a4825c, 0xd270f1a2 },
	{ 0x0ab3844b, 0x00ac29cf },
	{ 0x0167d312, 0xc619809d },
	{ 0xf6076544, 0xe9adf796 },
	{ 0x26f6a60a, 0x2b3cac5d },
	{ 0xa741c1bf, 0x96638b34 },
	{ 0x98d8d9cb, 0x65863b64 },
	{ 0x49c3cc9c, 0xe0e9f351 },
	{ 0x68bce87a, 0x1b03397f },
	{ 0x57a3d037, 0x9af01f2d },
	{ 0x6956fc3b, 0xebb883bd },
	{ 0x42d98888, 0x2cff42cf },
	{ 0x3771e98f, 0xb3e32c28 },
	{ 0xb42ae3d9, 0x88f25a3a },
	{ 0x2178513a, 0x064f7f26 },
	{ 0xe0ac139e, 0x4e36f0b0 },
	{ 0x170076fa, 0xdd7e3b0c },
	{ 0x444dd413, 0xbd6f81f8 },
	{ 0x6f345e45, 0xf285651c },
	{ 0x41d17b64, 0x91c9bd4b },
	{ 0xff0dba97, 0x10746f3c },
	{ 0xa2b73df1, 0x885f087b },
	{ 0xf872e54c, 0xc7a68855 },
	{ 0x1e41e9fc, 0x4c144932 },
	{ 0x86d8e4d2, 0x271d9844 },
	{ 0x651bd98b, 0x52148f02 },
	{ 0x5bb8f1bc, 0x8e766a0c },
	{ 0xa90fd27a, 0xa3c6f37a },
	{ 0xb3af077a, 0x93a5f730 },
	{ 0x4984d782, 0xd7c0557f },
	{ 0xca6ef3ac, 0x6cb08e5c },
	{ 0x234e0b26, 0x63ded06a },
	{ 0xdd66cbbb, 0x6b749fb2 },
	{ 0x4597456a, 0x4d56973c },
	{ 0xe9e28eb4, 0x1393e203 },
	{ 0x7b3ff57a, 0x9669c9df },
	{ 0xc9c8b782, 0xcec3662e },
	{ 0x3f70cc6f, 0xe417f38a },
	{ 0x93e106a4, 0x96c515bb },
	{ 0x62ec6c6d, 0x4b9e0f71 },
	{ 0xd813b325, 0xe6fc4e6a },
	{ 0x0df04680, 0xd104b8fc },
	{ 0x2342001e, 0x8227bb8a },
	{ 0x0a2a8d7e, 0x5b397730 },
	{ 0x6d9a4957, 0xb0cd4768 },
	{ 0xe8b6368b, 0xe78eb416 },
	{ 0xd2c3ed1a, 0x39c7ff35 },
	{ 0x995a5724, 0x61ff0e01 },
	{ 0x9ef68d35, 0xd7a4825c },
	{ 0x0c139b31, 0x8d96551c },
	{ 0xf2271e60, 0x0ab3844b },
	{ 0x0b0bf8ca, 0x0bf80dd2 },
	{ 0x2664fd8b, 0x0167d312 },
	{ 0xed64812d, 0x8821abed },
	{ 0x02ee03b2, 0xf6076544 },
	{ 0x8604ae0f, 0x6a45d2b2 },
	{ 0x363bd6b3, 0x26f6a60a },
	{ 0x135c83fd, 0xd8d26619 },
	{ 0x5fabe670, 0xa741c1bf },
	{ 0x35ec3279, 0xde87806c },
	{ 0x00bcf5f6, 0x98d8d9cb },
	{ 0x8ae00689, 0x14338754 },
	{ 0x17f27698, 0x49c3cc9c },
	{ 0x58ca5f00, 0x5bd2011f },
	{ 0xaa7c7ad5, 0x68bce87a },
	{ 0xb5cfca28, 0xdd07448e },
	{ 0xded288f8, 0x57a3d037 },
	{ 0x59f229bc, 0xdde8f5b9 },
	{ 0x6d390dec, 0x6956fc3b },
	{ 0x37170390, 0xa3e3e02c },
	{ 0x6353c1cc, 0x42d98888 },
	{ 0xc4584f5c, 0xd73c7bea },
	{ 0xf48642e9, 0x3771e98f },
	{ 0x531377e2, 0x80ff0093 },
	{ 0xdd35bc8d, 0xb42ae3d9 },
	{ 0xb25b29f2, 0x8fe4c34d },
	{ 0x9a5ede41, 0x2178513a },
	{ 0xa563905d, 0xdf99fc11 },
	{ 0x45cddf4e, 0xe0ac139e },
	{ 0xacfa3103, 0x6c23e841 },
	{ 0xa51b6135, 0x170076fa },
};

/*
 * Fold the CRCs of lane 0 and lane 1 into a single 64-bit value, which is to be
 * XOR'ed into the last qword of lane 2 before being CRC'ed.
 */
static __always_inline u64 crc32c_fold_lanes(u32 crc0, u32 crc1, const u32 *k)
{
	u64 res;

	asm("pmovzxdq	%[k], %%xmm0\n\t"	/* 2 consts: K2:K1 */
	    "movq	%[crc0], %%xmm1\n\t"	/* CRC for lane 0 */
	    "pclmulqdq	$0x00, %%xmm0, %%xmm1\n\t" /* Multiply by K2 */
	    "movq	%[crc1], %%xmm2\n\t"	/* CRC for lane 1 */
	    "pclmulqdq	$0x10, %%xmm0, %%xmm2\n\t" /* Multiply by K1 */
	    "pxor	%%xmm2, %%xmm1\n\t"
	    "movq	%%xmm1, %[res]"
	    : [res] "=r" (res)
	    : [crc0] "r" ((u64)crc0), [crc1] "r" ((u64)crc1),
	      [k] "m" (*(const u64 *)k)
	    : "xmm0", "xmm1", "xmm2");
	return res;
}

/* Compute the CRC32C of @p using three interleaved streams. */
u32 crc32c_x86_3way(u32 crc0, const u8 *p, size_t len)
{
	size_t n_misaligned;

	if (len < SMALL_SIZE)
		goto small;

	/*
	 * 1) ALIGN:
	 * Process 0 <= n_misaligned <= 7 bytes individually in order to align
	 * the remaining data to an 8-byte boundary.
	 */
	n_misaligned = -(unsigned long)p & 7;
	len -= n_misaligned;
	for (; n_misaligned; n_misaligned--)
		crc0 = crc32c_u8(crc0, *p++);

	do {
		/*
		 * 2) PROCESS BLOCK:
		 * Number of qwords to process from each lane.  For a partial
		 * block this is floor(len / 24).
		 */
		size_t n = len >= MAX_LANE_QWORDS * 24 ?
			   MAX_LANE_QWORDS : len / 24;
		size_t chunk_bytes = n * 8;
		size_t rem = n - 1;
		u32 crc1 = 0, crc2 = 0;
		u64 folded;

		/*
		 * 3) CRC each of three lanes:
		 * Unroll the loop by a factor of 4 to reduce the overhead of the
		 * loop bookkeeping instructions, which can compete with crc32q
		 * for the ALUs.
		 */
		for (; rem >= 4; rem -= 4, p += 32) {
			crc32c_3lanes_u64(&crc0, &crc1, &crc2, p, chunk_bytes);
			crc32c_3lanes_u64(&crc0, &crc1, &crc2, p + 8, chunk_bytes);
			crc32c_3lanes_u64(&crc0, &crc1, &crc2, p + 16, chunk_bytes);
			crc32c_3lanes_u64(&crc0, &crc1, &crc2, p + 24, chunk_bytes);
		}
		for (; rem; rem--, p += 8)
			crc32c_3lanes_u64(&crc0, &crc1, &crc2, p, chunk_bytes);

		/*
		 * The last qword of lanes 0 and 1.  The last qword of lane 2 is
		 * handled below, merged with the fold result.
		 */
		crc0 = crc32c_u64(crc0, *(const u64 *)p);
		crc1 = crc32c_u64(crc1, *(const u64 *)(p + chunk_bytes));

		/* 4) Combine three results: */
		folded = crc32c_fold_lanes(crc0, crc1, k_table[n - 1]);
		crc0 = crc32c_u64(crc2, folded ^
				  *(const u64 *)(p + 2 * chunk_bytes));
		p += 8 + 2 * chunk_bytes;
		len -= 3 * chunk_bytes;

		/* 5) If more blocks remain, goto (2): */
	} while (len >= SMALL_SIZE);

small:
	/* 6) Process any remainder without interleaving: */
	for (; len >= 8; len -= 8, p += 8)
		crc0 = crc32c_u64(crc0, *(const u64 *)p);
	if (len & 4) {
		crc0 = crc32c_u32(crc0, *(const u32 *)p);
		p += 4;
	}
	if (len & 2) {
		crc0 = crc32c_u16(crc0, *(const u16 *)p);
		p += 2;
	}
	if (len & 1)
		crc0 = crc32c_u8(crc0, *p);
	return crc0;
}
