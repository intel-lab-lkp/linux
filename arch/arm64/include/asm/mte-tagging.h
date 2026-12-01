/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * MTE tagging helpers.
 *
 * Header dedicated to tagging functions, pulled out of <asm/mte.h> to simplify
 * the header dependency graph and intended to mostly be included from .c files.
 */
#ifndef __ASM_MTE_TAGGING_H
#define __ASM_MTE_TAGGING_H

#include <asm/mte.h>

#ifdef CONFIG_ARM64_MTE

void __mte_tag_page(void *p, u64 t);
static __always_inline void mte_tag_pages(void *addr, unsigned long npages,
					  u8 tag)
{
	u64 tags = 0x1111111111111111ULL * tag;

	do {
		__mte_tag_page(addr, tags);
		addr += PAGE_SIZE;
	} while (--npages);
}

void __mte_tag_clear_page(void *p);
static __always_inline void mte_tag_clear_pages(void *addr,
						unsigned long npages, u8 tag)
{
	addr = mte_tagged(addr, tag);
	do {
		__mte_tag_clear_page(addr);
		addr += PAGE_SIZE;
	} while (--npages);
}

#else /* CONFIG_ARM64_MTE */

static inline void mte_tag_pages(void *addr, unsigned long n, u8 tag) { }
static inline void mte_tag_clear_pages(void *addr, unsigned long n, u8 tag) { }

#endif /* CONFIG_ARM64_MTE */

static __always_inline void mte_clear_pages(void *addr, unsigned long npages)
{
	mte_tag_clear_pages(addr, npages, 0);
}

#define mte_clear_page_tags(p)		mte_tag_page(p, 0)
static __always_inline void mte_tag_page(void *addr, u8 tag)
{
	mte_tag_pages(addr, 1, tag);
}

static __always_inline void mte_tag_clear_page(void *addr, u8 tag)
{
	mte_tag_clear_pages(addr, 1, tag);
}

#define mte_zero_clear_page_tags(p)	mte_clear_page(p)
static __always_inline void mte_clear_page(void *addr)
{
	mte_clear_pages(addr, 1);
}

#endif /* __ASM_MTE_TAGGING_H */
