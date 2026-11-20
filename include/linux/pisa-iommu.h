/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA page metadata, shared by mm/pisa-*.c and drivers/iommu/pisa-map.c. */
#ifndef _LINUX_PISA_IOMMU_H
#define _LINUX_PISA_IOMMU_H

#include <linux/bitmap.h>
#include <linux/dma-direct.h>
#include <linux/list.h>
#include <linux/llist.h>
#include <linux/pisa.h>

struct pisa_alloc;

#ifdef CONFIG_PISA

/* PISA page byte size and alignment mask. */
#define PISA_SIZE		(1UL << PISA_SHIFT)
#define PISA_MASK		(~(PISA_SIZE - 1))

/* size of struct pisa_meta (256B, power of 2) and max blocks per PISA page. */
#define _PISA_META_SHIFT	8
#define _PISA_META_SIZE		(1U << _PISA_META_SHIFT)
#define _PISA_MAX_BLOCKS	512U

/* Metadata for a single PISA page in @pisa_meta_array (indexed by @slot). */
struct pisa_meta {
	unsigned long flags;	/* PISA_ACTIVE / PISA_QUARANTINED / PISA_DECRYPTED */
	unsigned long base_pfn;	/* base PFN of this PISA page */
	u32 slot;		/* dense index in @pisa_meta_array and IOVA windows */
	struct list_head list;	/* node in @pa lists or pisa_node.pages */
} __aligned(_PISA_META_SIZE);

static_assert(sizeof(struct pisa_meta) == _PISA_META_SIZE);

extern struct pisa_meta *pisa_meta_array;

struct pisa_meta *pisa_meta_of_pfn(unsigned long pfn);

#endif /* CONFIG_PISA */
#endif /* _LINUX_PISA_IOMMU_H */
