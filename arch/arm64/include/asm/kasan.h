/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_KASAN_H
#define __ASM_KASAN_H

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
#include <linux/linkage.h>
#include <linux/types.h>

#include <asm/memory.h>
#include <asm/mte.h>
#include <asm/pgtable-types.h>
#include <asm/sysreg.h>

#define arch_kasan_set_tag(addr, tag)	__tag_set(addr, tag)
#define arch_kasan_reset_tag(addr)	__tag_reset(addr)
#define arch_kasan_get_tag(addr)	__tag_get(addr)

#define KASAN_TAG_MTE_MASK		GENMASK_U8(MTE_TAG_SIZE - 1, 0)

static __always_inline u8 kasan_tag_to_mte(u8 tag)
{
	return u8_get_bits(tag, KASAN_TAG_MTE_MASK);
}

static __always_inline u8 kasan_tag_from_mte(u8 tag)
{
	return u8_replace_bits(KASAN_TAG_MIN, tag, KASAN_TAG_MTE_MASK);
}

#if defined(CONFIG_KASAN_GENERIC) || defined(CONFIG_KASAN_SW_TAGS)

asmlinkage void kasan_early_init(void);
void kasan_init(void);

#else
static inline void kasan_init(void) { }
#endif

#ifdef CONFIG_KASAN_HW_TAGS

#define KASAN_GRANULE_SIZE	MTE_GRANULE_SIZE

static __always_inline void arch_enable_tag_checks_sync(void)
{
	mte_enable_kernel_sync();
}

static __always_inline void arch_enable_tag_checks_async(void)
{
	mte_enable_kernel_async();
}

static __always_inline void arch_enable_tag_checks_asymm(void)
{
	mte_enable_kernel_asymm();
}

static __always_inline int arch_enable_tag_checks_write_only(void)
{
	return mte_enable_kernel_store_only();
}

static __always_inline void arch_suppress_tag_checks_stop(void)
{
	set_pstate_tco(0);
}

static __always_inline void arch_suppress_tag_checks_start(void)
{
	set_pstate_tco(1);
}

static __always_inline bool arch_flush_async_tag_fault(void)
{
	return mte_get_reset_tfsr();
}

static __always_inline u8 arch_get_mem_tag(void *addr)
{
	return kasan_tag_from_mte(__mte_tag_of(__ldg((u64)addr)));
}

static __always_inline void *arch_set_random_tag(const void *addr)
{
	/* Writes the random MTE tag in bits [59:56]. */
	addr = (const void *)__irg((u64)addr);

	/* Sets bits [63:60] as KASAN expects. */
	return (void *)__tag_set(addr, kasan_tag_from_mte(mte_tag_of(addr)));
}

static __always_inline void arch_set_mem_tag_range(void *addr, size_t size,
						   u8 tag, bool zero)
{
	if (zero)
		mte_tag_and_zero_range(addr, size, kasan_tag_to_mte(tag));
	else
		mte_tag_range(addr, size, kasan_tag_to_mte(tag));
}

#endif /* CONFIG_KASAN_HW_TAGS */

#endif
#endif
