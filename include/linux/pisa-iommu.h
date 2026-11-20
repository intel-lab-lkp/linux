/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA page metadata, shared by mm/pisa-*.c and drivers/iommu/pisa-map.c. */
#ifndef _LINUX_PISA_IOMMU_H
#define _LINUX_PISA_IOMMU_H

#include <linux/bitmap.h>
#include <linux/dma-direct.h>
#include <linux/iommu.h>
#include <linux/list.h>
#include <linux/llist.h>
#include <linux/pisa.h>

struct pisa_alloc;
struct seq_file;

#ifdef CONFIG_PISA

/* PISA page byte size and alignment mask. */
#define PISA_SIZE		(1UL << PISA_SHIFT)
#define PISA_MASK		(~(PISA_SIZE - 1))

/*
 * Can @domain map a PISA page? One leaf PTE of PISA_SIZE is best, but smaller
 * IOMMU pages that divide PISA_SIZE work too.
 */
static inline bool pisa_domain_pgsize_ok(const struct iommu_domain *domain)
{
	return domain->pgsize_bitmap &&
	       IS_ALIGNED(PISA_SIZE, 1UL << __ffs(domain->pgsize_bitmap));
}

/* size of struct pisa_meta (256B, power of 2) and max blocks per PISA page. */
#define _PISA_META_SHIFT	8
#define _PISA_META_SIZE		(1U << _PISA_META_SHIFT)
#define _PISA_MAX_BLOCKS	512U

/* Max simultaneous PISA IOMMU domains (bit index in pisa_meta.domains_mapped). */
#define PISA_MAX_DOMAINS	128

/* Sentinel values of pisa_iova.domain_idx below PISA_IDX_FIRST. */
enum {
	PISA_IDX_NONE,		/* not attempted yet */
	PISA_IDX_NOHUGE,	/* @domain can never use PISA */
	PISA_IDX_NOIOVA,	/* no IOVA range for the window */
	PISA_IDX_NOIDX,		/* all domain indices were in use */
	PISA_IDX_FIRST,		/* first valid domain index */
};

/* Metadata for a single PISA page in @pisa_meta_array (indexed by @slot). */
struct pisa_meta {
	unsigned long flags;	/* PISA_ACTIVE / PISA_QUARANTINED / PISA_DECRYPTED */
	unsigned long base_pfn;	/* base PFN of this PISA page */
	u8 prot;		/* owning @pa's IOMMU_READ/WRITE protection bits */
	u16 nr_clean;		/* zeroed available blocks in @clean_bitmap */
	u16 nr_dirty;		/* dirty available blocks in @dirty_bitmap */
	u8 on_list;		/* current placement in @pa (PISA_LIST_*) */
	bool drain;		/* sparse old page draining back to @idle */
	u32 slot;		/* dense index in @pisa_meta_array and IOVA windows */
	u16 nr_scrub;		/* blocks being zeroed by the scrubber, in neither bitmap */

	DECLARE_BITMAP(domains_mapped, PISA_MAX_DOMAINS);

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
extern unsigned long *pisa_slot_bitmap;

struct pisa_meta *pisa_meta_of_pfn(unsigned long pfn);
bool pisa_quarantine_page(struct pisa_meta *meta);
void pisa_schedule_reclaim(void);

/* Physical address for IOMMU PTE of @meta at @phys (shared alias if decrypted). */
static inline phys_addr_t pisa_pte_phys(const struct pisa_meta *meta, phys_addr_t phys)
{
	return (meta->flags & PISA_DECRYPTED) ? dma_addr_unencrypted(phys) : phys;
}

/* IOVA of @phys inside active RAM page @meta in @pi. */
static inline dma_addr_t pisa_phys_to_iova(const struct pisa_iova *pi,
					   const struct pisa_meta *meta, phys_addr_t phys)
{
	return pi->base + ((dma_addr_t)meta->slot << PISA_SHIFT) +
	       (phys & (PISA_SIZE - 1));
}

/* One name/value pair of a debugfs statistics line. */
struct pisa_kv {
	const char *name;
	s64 val;
};

void __pisa_seq_kv(struct seq_file *s, const char *title,
		   const struct pisa_kv *st, unsigned int n);

/* Print @title and fixed-width name/value pairs to debugfs seq_file @s. */
#define pisa_seq_kv(s, title, ...)					\
do {									\
	const struct pisa_kv __st[] = { __VA_ARGS__ };			\
									\
	__pisa_seq_kv(s, title, __st, ARRAY_SIZE(__st));		\
} while (0)

#endif /* CONFIG_PISA */

#if defined(CONFIG_PISA) && defined(CONFIG_IOMMU_DMA)

/* Bumped under pisa_domains_lock whenever a domain index is released. */
extern unsigned int pisa_domains_generation;

void pisa_unmap_all_domains(struct pisa_meta *meta);
int pisa_dev_dma_domain(struct device *dev, struct iommu_domain **domain);
void pisa_domains_show(struct seq_file *s);
int pisa_iova_declined(const struct pisa_iova *pi);

#else /* !CONFIG_PISA || !CONFIG_IOMMU_DMA */

static inline void pisa_unmap_all_domains(struct pisa_meta *meta) {}
static inline void pisa_domains_show(struct seq_file *s) {}
static inline int pisa_iova_declined(const struct pisa_iova *pi) { return -EOPNOTSUPP; }

static inline int pisa_dev_dma_domain(struct device *dev, struct iommu_domain **domain)
{
	*domain = NULL;
	return 0;
}

#endif /* CONFIG_PISA && CONFIG_IOMMU_DMA */
#endif /* _LINUX_PISA_IOMMU_H */
