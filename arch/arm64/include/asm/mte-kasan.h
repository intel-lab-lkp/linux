/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2020 ARM Ltd.
 */
#ifndef __ASM_MTE_KASAN_H
#define __ASM_MTE_KASAN_H

#include <linux/bits.h>
#include <linux/const.h>
#include <linux/kasan-tags.h>

#include <asm/mte-def.h>

#define __KASAN_TAG_MTE_MASK		GENMASK(MTE_TAG_SIZE - 1, 0)
/*
 * KASAN always uses a whole byte for its tags. With CONFIG_KASAN_HW_TAGS it
 * only uses tags in the range 0xF0-0xFF, which we map to MTE tags 0x0-0xF.
 */
#define __kasan_tag_to_mte(tag)		((tag) & __KASAN_TAG_MTE_MASK)
#define __kasan_tag_from_mte(tag)	((KASAN_TAG_MIN & ~__KASAN_TAG_MTE_MASK) | (tag))

#ifdef CONFIG_KASAN_HW_TAGS
#define KASAN_GCR_INCL \
	GENMASK(__kasan_tag_to_mte(KASAN_TAG_MAX), __kasan_tag_to_mte(KASAN_TAG_MIN))
#else
#define KASAN_GCR_INCL		UL(0)
#endif

#ifndef __ASSEMBLER__

#include <linux/bitfield.h>
#include <linux/types.h>

#include <asm/mte.h>
#include <asm/sysreg.h>

#define KASAN_TAG_MTE_MASK		GENMASK_U8(MTE_TAG_SIZE - 1, 0)

static __always_inline u8 kasan_tag_to_mte(u8 tag)
{
	return u8_get_bits(tag, KASAN_TAG_MTE_MASK);
}

static __always_inline u8 kasan_tag_from_mte(u8 tag)
{
	return u8_replace_bits(KASAN_TAG_MIN, tag, KASAN_TAG_MTE_MASK);
}

#ifdef CONFIG_ARM64_MTE

/*
 * These functions are meant to be only used from KASAN runtime through
 * the arch_*() interface defined in asm/memory.h.
 * These functions don't include system_supports_mte() checks,
 * as KASAN only calls them when MTE is supported and enabled.
 */

static inline void mte_disable_tco(void)
{
	set_pstate_tco(0);
}

static inline void mte_enable_tco(void)
{
	set_pstate_tco(1);
}

/* Get allocation tag for the address. */
static inline u8 mte_get_mem_tag(void *addr)
{
	return kasan_tag_from_mte(__mte_tag_of(__ldg((u64)addr)));
}

/* Generate a random tag. */
static inline void *mte_set_random_tag(const void *addr)
{
	/* Writes the random MTE tag in bits [59:56]. */
	addr = (const void *)__irg((u64)addr);

	/* Sets bits [63:60] as KASAN expects. */
	return (void *)__tag_set(addr, kasan_tag_from_mte(mte_tag_of(addr)));
}

static inline void mte_set_mem_tag_range(void *addr, size_t size, u8 tag,
					 bool zero)
{
	if (zero)
		mte_tag_and_zero_range(addr, size, kasan_tag_to_mte(tag));
	else
		mte_tag_range(addr, size, kasan_tag_to_mte(tag));
}

void mte_enable_kernel_sync(void);
void mte_enable_kernel_async(void);
void mte_enable_kernel_asymm(void);
int mte_enable_kernel_store_only(void);

#else /* CONFIG_ARM64_MTE */

static inline void mte_disable_tco(void)
{
}

static inline void mte_enable_tco(void)
{
}

static inline u8 mte_get_mem_tag(void *addr)
{
	return 0xFF;
}

static inline void *mte_set_random_tag(const void *addr)
{
	return (void *)__tag_set(addr, 0xFF);
}

static inline void mte_set_mem_tag_range(void *addr, size_t size,
						u8 tag, bool init)
{
}

static inline void mte_enable_kernel_sync(void)
{
}

static inline void mte_enable_kernel_async(void)
{
}

static inline void mte_enable_kernel_asymm(void)
{
}

static inline int mte_enable_kernel_store_only(void)
{
	return -EINVAL;
}

#endif /* CONFIG_ARM64_MTE */

#endif /* __ASSEMBLER__ */

#endif /* __ASM_MTE_KASAN_H  */
