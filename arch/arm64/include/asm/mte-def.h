/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2020 ARM Ltd.
 */
#ifndef __ASM_MTE_DEF_H
#define __ASM_MTE_DEF_H

#define MTE_GRANULE_SIZE	UL(16)
#define MTE_GRANULE_MASK	(~(MTE_GRANULE_SIZE - 1))
#define MTE_GRANULES_PER_PAGE	(PAGE_SIZE / MTE_GRANULE_SIZE)
#define MTE_TAG_SHIFT		56
#define MTE_TAG_SIZE		4
#define MTE_TAG_MASK		GENMASK((MTE_TAG_SHIFT + (MTE_TAG_SIZE - 1)), MTE_TAG_SHIFT)
#define MTE_PAGE_TAG_STORAGE	(MTE_GRANULES_PER_PAGE * MTE_TAG_SIZE / 8)

#define __MTE_PREAMBLE		ARM64_ASM_PREAMBLE ".arch_extension memtag\n"

#ifndef __ASSEMBLER__

#include <linux/bitfield.h>
#include <linux/types.h>

#define __mte_tag_of(addr)	FIELD_GET(MTE_TAG_MASK, addr)
#define __mte_tagged(addr, tag)	u64_replace_bits(addr, tag, MTE_TAG_MASK)

static __always_inline u8 mte_tag_of(const void *ptr)
{
	return __mte_tag_of((u64)ptr);
}

static __always_inline void *mte_tagged(const void *ptr, u8 tag)
{
	return (void *)__mte_tagged((u64)ptr, tag);
}

#endif /* __ASSEMBLER__ */

#endif /* __ASM_MTE_DEF_H  */
