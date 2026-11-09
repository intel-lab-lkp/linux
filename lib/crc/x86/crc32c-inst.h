/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Inline wrappers around the x86 CRC32C instructions (SSE4.2)
 */
#ifndef _CRC32C_INST_H
#define _CRC32C_INST_H

#include <linux/types.h>
#include <linux/compiler.h>

static __always_inline u32 crc32c_u8(u32 crc, u8 v)
{
	asm("crc32b %1, %0" : "+r" (crc) : ASM_INPUT_RM (v));
	return crc;
}

static __always_inline u32 crc32c_u16(u32 crc, u16 v)
{
	asm("crc32w %1, %0" : "+r" (crc) : ASM_INPUT_RM (v));
	return crc;
}

static __always_inline u32 crc32c_u32(u32 crc, u32 v)
{
	asm("crc32l %1, %0" : "+r" (crc) : ASM_INPUT_RM (v));
	return crc;
}

#ifdef CONFIG_X86_64
/* The upper 32 bits of the destination are zeroed by crc32q. */
static __always_inline u32 crc32c_u64(u32 crc, u64 v)
{
	asm("crc32q %1, %q0" : "+r" (crc) : ASM_INPUT_RM (v));
	return crc;
}

#define crc32c_ulong	crc32c_u64
#else
#define crc32c_ulong	crc32c_u32
#endif

#endif /* _CRC32C_INST_H */
