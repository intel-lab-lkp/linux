/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Binary format definitions for .lr_unwind_fde and .lr_unwind_ranges.
 *
 * Each function (FDE) is described by an 8-byte struct lr_fde containing a
 * 32-bit PC-relative start_offset and a 32-bit range_desc encoding instruction
 * ranges and how to unwind across an exception boundary at each range:
 *   - LR_UNWIND_LIVE: return address is live in x30; caller FP is in x29
 *   - LR_UNWIND_FP:   frame record {caller_fp, caller_lr} is at [x29]
 *   - LR_UNWIND_SP:   frame record {caller_fp, caller_lr} is at [sp + sp_off]
 */
#ifndef __ASM_LR_UNWIND_H
#define __ASM_LR_UNWIND_H

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/types.h>

enum lr_unwind_mode {
	LR_UNWIND_LIVE	= 0,
	LR_UNWIND_FP	= 1,
	LR_UNWIND_SP	= 2,
};

struct lr_fde {
	s32 start_offset;	/* PC-relative offset from &fde->start_offset */
	u32 range_desc;		/* Inline (bit 31 = 1) or OOL (bit 31 = 0) */
};

/*
 * Out-of-line range entry:
 *   [15:14] mode (2 bits): enum lr_unwind_mode
 *   [13:0]  len (14 bits): length in 4-byte instructions (1..16,383)
 */
typedef u16 lr_range_t;

#define LR_RANGE_LEN_BITS	14
#define LR_RANGE_LEN_MAX	((1U << LR_RANGE_LEN_BITS) - 1)

#define LR_RANGE_MAKE(mode, len) \
	((lr_range_t)((((u32)(mode)) << LR_RANGE_LEN_BITS) | \
		      ((u32)(len) & LR_RANGE_LEN_MAX)))
#define LR_RANGE_MODE(r)	((enum lr_unwind_mode)((r) >> LR_RANGE_LEN_BITS))
#define LR_RANGE_LEN(r)		((u32)((r) & LR_RANGE_LEN_MAX))

/*
 * Common range_desc header bits (both inline and out-of-line):
 *   [31]    inline flag (1 = inline, 0 = out-of-line)
 *   [30:26] sp_off (5 bits): frame record offset from SP in 16-byte units
 */
#define LR_FDE_INLINE		BIT(31)
#define LR_FDE_SP_OFF_SHIFT	26
#define LR_FDE_SP_OFF_MAX	0x1fU
#define LR_FDE_SP_OFF_BYTES(d)	((((d) >> LR_FDE_SP_OFF_SHIFT) & LR_FDE_SP_OFF_MAX) << 4)

/*
 * Inline range_desc layout (bit 31 == 1):
 *   [25]    body_sp (1 bit): r1 mode (0 = LR_UNWIND_FP, 1 = LR_UNWIND_SP)
 *   [24:20] r0 (5 bits):     prologue LR_UNWIND_LIVE insns
 *   [19:8]  r1 (12 bits):    body LR_UNWIND_FP / LR_UNWIND_SP insns
 *   [7:4]   r2 (4 bits):     epilogue LR_UNWIND_SP insns
 *   [3:0]   r3 (4 bits):     return LR_UNWIND_LIVE insns
 */
#define LR_INLINE_BODY_SP	BIT(25)
#define LR_INLINE_R0_MAX	0x1fU
#define LR_INLINE_R1_MAX	0xfffU
#define LR_INLINE_R2_MAX	0xfU
#define LR_INLINE_R3_MAX	0xfU

#define LR_INLINE_MAKE(sp_off, body_sp, r0, r1, r2, r3) \
	(LR_FDE_INLINE | \
	 (((u32)(sp_off) & LR_FDE_SP_OFF_MAX) << LR_FDE_SP_OFF_SHIFT) | \
	 ((body_sp) ? LR_INLINE_BODY_SP : 0U) | \
	 (((u32)(r0) & LR_INLINE_R0_MAX) << 20) | \
	 (((u32)(r1) & LR_INLINE_R1_MAX) << 8) | \
	 (((u32)(r2) & LR_INLINE_R2_MAX) << 4) | \
	 ((u32)(r3) & LR_INLINE_R3_MAX))

#define LR_INLINE_R0(d)		(((d) >> 20) & LR_INLINE_R0_MAX)
#define LR_INLINE_R1(d)		(((d) >> 8) & LR_INLINE_R1_MAX)
#define LR_INLINE_R2(d)		(((d) >> 4) & LR_INLINE_R2_MAX)
#define LR_INLINE_R3(d)		((d) & LR_INLINE_R3_MAX)

static __always_inline void lr_fde_unpack_inline(u32 desc, lr_range_t ranges[4])
{
	enum lr_unwind_mode body_mode = (desc & LR_INLINE_BODY_SP) ?
					LR_UNWIND_SP : LR_UNWIND_FP;

	ranges[0] = LR_RANGE_MAKE(LR_UNWIND_LIVE, LR_INLINE_R0(desc));
	ranges[1] = LR_RANGE_MAKE(body_mode, LR_INLINE_R1(desc));
	ranges[2] = LR_RANGE_MAKE(LR_UNWIND_SP, LR_INLINE_R2(desc));
	ranges[3] = LR_RANGE_MAKE(LR_UNWIND_LIVE, LR_INLINE_R3(desc));
}

/*
 * Out-of-line range_desc layout (bit 31 == 0):
 *   [25:6] idx (20 bits): starting index into .lr_unwind_ranges
 *   [5:0]  cnt (6 bits):  number of lr_range_t entries
 */
#define LR_OOL_IDX_MAX		0xfffffU
#define LR_OOL_COUNT_MAX	0x3fU

#define LR_OOL_MAKE(sp_off, idx, cnt) \
	((((u32)(sp_off) & LR_FDE_SP_OFF_MAX) << LR_FDE_SP_OFF_SHIFT) | \
	 (((u32)(idx) & LR_OOL_IDX_MAX) << 6) | \
	 ((u32)(cnt) & LR_OOL_COUNT_MAX))

#define LR_OOL_IDX(d)		(((d) >> 6) & LR_OOL_IDX_MAX)
#define LR_OOL_COUNT(d)		((d) & LR_OOL_COUNT_MAX)

#ifdef __KERNEL__

#include <linux/errno.h>
#include <linux/init.h>

struct module;

struct lr_unwind_section {
	const struct lr_fde	*fdes;
	unsigned int		num_fdes;
	const lr_range_t	*ranges;
	unsigned int		num_ranges;
};

#ifdef CONFIG_ARM64_LR_UNWIND

void __init init_lr_unwind_table(void);
void lr_unwind_module_init(struct module *mod, void *fdes, size_t fdes_size,
			   const void *ranges, size_t ranges_size);
int lr_unwind_find(unsigned long ip, enum lr_unwind_mode *mode,
		   unsigned int *sp_off);

#else /* !CONFIG_ARM64_LR_UNWIND */

static inline void __init init_lr_unwind_table(void) {}
static inline void lr_unwind_module_init(struct module *mod, void *fdes,
					 size_t fdes_size, const void *ranges,
					 size_t ranges_size) {}
static inline int lr_unwind_find(unsigned long ip, enum lr_unwind_mode *mode,
				 unsigned int *sp_off)
{
	return -EINVAL;
}

#endif /* CONFIG_ARM64_LR_UNWIND */

#endif /* __KERNEL__ */

#endif /* __ASM_LR_UNWIND_H */
