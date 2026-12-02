/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef __MM_MM_INIT_H
#define __MM_MM_INIT_H

#include <linux/bits.h>
#include <linux/types.h>

extern bool mirrored_kernelcore;

struct memblock_contig_range {
	phys_addr_t base;
	phys_addr_t size;
	int nid;
};

#define MEMBLOCK_CONTIG_TOP_DOWN		BIT(0)
#define MEMBLOCK_CONTIG_ALLOW_PARTIAL		BIT(1)
#define MEMBLOCK_CONTIG_INCLUDE_HOTPLUG		BIT(2)

int memblock_reserve_contig_multi(phys_addr_t total_size, phys_addr_t align,
				  phys_addr_t size_align, phys_addr_t min_addr,
				  int nid, unsigned int flags,
				  struct memblock_contig_range *ranges,
				  int max_ranges);

static inline void memblock_free_pages(unsigned long pfn, unsigned int order)
{
}

static inline void accept_memory(phys_addr_t start, unsigned long size)
{
}

unsigned long free_reserved_area(void *start, void *end, int poison, const char *s);
void free_reserved_page(struct page *page);

static inline bool deferred_pages_enabled(void)
{
	return false;
}

static inline void init_deferred_page(unsigned long pfn, int nid)
{
}
#endif /* __MM_MM_INIT_H */
