/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA hooks for mm and the block layer. */
#ifndef _LINUX_PISA_MM_H
#define _LINUX_PISA_MM_H

#include <linux/pisa.h>

#ifdef CONFIG_PISA

unsigned long __pisa_alloc_pages_bulk(gfp_t gfp, unsigned int order,
				      int preferred_nid, int nr_pages,
				      struct page **page_array, bool frozen);
bool __pisa_free_page(struct page *page, unsigned int order);
int pisa_madvise(struct vm_area_struct *vma, unsigned long start,
		 unsigned long end, bool to_pisa);

/*
 * ============================================================================
 * MM hooks (every hook starts inline with a static-key check)
 * ============================================================================
 */

/* Hook for alloc_pages_bulk_noprof() (guarded by @pisa_key). */
static inline unsigned long
pisa_alloc_pages_bulk(gfp_t *gfp, unsigned int order, int preferred_nid,
		      nodemask_t *nodemask, int nr_pages,
		      struct page **page_array, bool frozen)
{
	unsigned long nr = 0;

	if (likely(!(*gfp & __GFP_PISA)))
		return 0;
	if (pisa_enabled() && !nodemask)
		nr = __pisa_alloc_pages_bulk(*gfp, order, preferred_nid,
					     nr_pages, page_array, frozen);
	*gfp &= ~__GFP_PISA_RW;
	return nr;
}

/* Hook for __alloc_frozen_pages_noprof() (guarded by @pisa_key). */
static inline struct page *
pisa_alloc_pages(gfp_t *gfp, unsigned int order, int preferred_nid,
		 nodemask_t *nodemask)
{
	struct page *page = NULL;

	pisa_alloc_pages_bulk(gfp, order, preferred_nid, nodemask, 1, &page, true);
	return page;
}

/* Hook for __free_pages_prepare() (guarded by @pisa_key). */
static inline bool pisa_free_page(struct page *page, unsigned int order)
{
	if (!pisa_enabled())
		return false;
	guard(rcu)();
	return is_pisa_page(page) && __pisa_free_page(page, order);
}

#else /* !CONFIG_PISA */

static inline unsigned long
pisa_alloc_pages_bulk(gfp_t *gfp, unsigned int order, int preferred_nid,
		      nodemask_t *nodemask, int nr_pages,
		      struct page **page_array, bool frozen)
{
	return 0;
}

static inline struct page *
pisa_alloc_pages(gfp_t *gfp, unsigned int order, int preferred_nid,
		 nodemask_t *nodemask)
{
	return NULL;
}

static inline bool pisa_free_page(struct page *page, unsigned int order)
{
	return false;
}

static inline int pisa_madvise(struct vm_area_struct *vma, unsigned long start,
			       unsigned long end, bool to_pisa)
{
	return -EINVAL;
}

#endif /* CONFIG_PISA */
#endif /* _LINUX_PISA_MM_H */
