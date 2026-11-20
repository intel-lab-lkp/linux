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
	u16 nr_clean;		/* zeroed available blocks in @clean_bitmap */
	u16 nr_dirty;		/* dirty available blocks in @dirty_bitmap */
	u8 on_list;		/* current placement in @pa (PISA_LIST_*) */
	bool drain;		/* sparse old page draining back to @idle */
	u32 slot;		/* dense index in @pisa_meta_array and IOVA windows */
	struct pisa_alloc *pa;	/* NULL for reservoir pages */
	struct list_head list;	/* node in @pa lists or pisa_node.pages */

	union {
		struct llist_node llnode; /* node in lockless pisa_free_list */
		struct rcu_head rcu;
	};
	unsigned long alloc_jiffies;	/* jiffies when page entered/re-entered use */

	DECLARE_BITMAP(clean_bitmap, _PISA_MAX_BLOCKS) ____cacheline_aligned;
	DECLARE_BITMAP(dirty_bitmap, _PISA_MAX_BLOCKS) ____cacheline_aligned;
} __aligned(_PISA_META_SIZE);

static_assert(sizeof(struct pisa_meta) == _PISA_META_SIZE);

extern struct pisa_meta *pisa_meta_array;
extern unsigned int pisa_nr_slots;

struct pisa_meta *pisa_meta_of_pfn(unsigned long pfn);
bool pisa_quarantine_page(struct pisa_meta *meta);
void pisa_schedule_reclaim(void);

#endif /* CONFIG_PISA */

#if defined(CONFIG_PISA) && defined(CONFIG_IOMMU_DMA)

void pisa_unmap_all_domains(struct pisa_meta *meta);

#else /* !CONFIG_PISA || !CONFIG_IOMMU_DMA */

static inline void pisa_unmap_all_domains(struct pisa_meta *meta) {}

#endif /* CONFIG_PISA && CONFIG_IOMMU_DMA */
#endif /* _LINUX_PISA_IOMMU_H */
