/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA hooks for mm and the block layer. */
#ifndef _LINUX_PISA_MM_H
#define _LINUX_PISA_MM_H

#include <linux/bio.h>
#include <linux/pisa.h>

struct address_space;
struct folio_batch;

#ifdef CONFIG_PISA

unsigned long __pisa_alloc_pages_bulk(gfp_t gfp, unsigned int order,
				      int preferred_nid, int nr_pages,
				      struct page **page_array, bool frozen);
struct folio *__pisa_alloc_folio(gfp_t gfp, unsigned int order, int nid);
int pisa_slab_cache_init(unsigned int order);
bool __pisa_free_page(struct page *page, unsigned int order);
bool __pisa_bio_migrate_pages(struct bio *bio, struct iov_iter *iter,
			      enum dma_data_direction dir);
bool pisa_bdev_enabled(const struct block_device *bdev,
		       enum dma_data_direction dir);
struct folio *__pisa_filemap_alloc(const struct address_space *mapping,
				   gfp_t gfp);
bool __pisa_filemap_upgrade(const struct address_space *mapping,
			    struct folio *folio);
bool __pisa_writeback_upgrade(const struct address_space *mapping,
			      struct folio *folio, pgoff_t *index,
			      struct folio_batch *fbatch);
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

/* Hook for SLAB_CACHE_PISA_RO in alloc_slab_page() (guarded by @pisa_key). */
static inline struct folio *
pisa_alloc_folio(gfp_t gfp, unsigned int order, int nid)
{
	return pisa_enabled() ? __pisa_alloc_folio(gfp, order, nid) : NULL;
}

/* Hook for __free_pages_prepare() (guarded by @pisa_key). */
static inline bool pisa_free_page(struct page *page, unsigned int order)
{
	if (!pisa_enabled())
		return false;
	guard(rcu)();
	return is_pisa_page(page) && __pisa_free_page(page, order);
}

/*
 * Hook for bio_iov_iter_get_pages() O_DIRECT migration (@pisa_user_key).
 * Returns false if @bio and @iter were left untouched; returns true if the
 * pages were unpinned, migrated to PISA, and @iter rewound for re-extraction.
 */
static inline bool pisa_bio_migrate_pages(struct bio *bio, struct iov_iter *iter)
{
	enum dma_data_direction dir;

	if (!pisa_user_enabled() || !bio->bi_iter.bi_size ||
	    !bio_flagged(bio, BIO_PAGE_PINNED))
		return false;
	dir = op_is_write(bio_op(bio)) ? DMA_TO_DEVICE : DMA_FROM_DEVICE;
	return pisa_bdev_enabled(bio->bi_bdev, dir) &&
	       __pisa_bio_migrate_pages(bio, iter, dir);
}

/* Hook for __filemap_get_folio_mpol() and ractl_alloc_folio() (@pisa_user_key). */
#define pisa_filemap_alloc_folio(gfp, order, policy, mapping)		\
	((pisa_user_enabled() && !(order) ?				\
	  __pisa_filemap_alloc(mapping, gfp) : NULL) ?:			\
	 filemap_alloc_folio(gfp, order, policy))

/* Hook for __filemap_get_folio_mpol() existing folio upgrade (@pisa_user_key). */
static inline bool pisa_filemap_upgrade(const struct address_space *mapping,
					struct folio *folio, bool write_wait)
{
	return pisa_user_enabled() && write_wait &&
	       __pisa_filemap_upgrade(mapping, folio);
}

/* Hook for writeback_get_folio() upgrade (guarded by @pisa_user_key). */
static inline bool pisa_writeback_upgrade(const struct address_space *mapping,
					  struct folio *folio, pgoff_t *index,
					  struct folio_batch *fbatch)
{
	return pisa_user_enabled() &&
	       __pisa_writeback_upgrade(mapping, folio, index, fbatch);
}

/*
 * Hook for the paths that build a user PTE for a page that may be a decrypted
 * PISA page (CoCo guests, @pisa_decrypt_key). Not tied to @pisa_user_key: RX
 * buffers and coherent memory are mapped to user space too, and decrypted user
 * pages outlive pisa.user_max_pages=0.
 */
static inline pgprot_t pisa_pgprot_decrypted(const struct page *page, pgprot_t prot)
{
	if (pisa_decrypt_enabled() &&
	    (pisa_pfn_flags(page_to_pfn(page)) & (PISA_ACTIVE | PISA_DECRYPTED)) ==
	    (PISA_ACTIVE | PISA_DECRYPTED))
		return pgprot_decrypted(prot);
	return prot;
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

static inline struct folio *
pisa_alloc_folio(gfp_t gfp, unsigned int order, int nid)
{
	return NULL;
}

static inline int pisa_slab_cache_init(unsigned int order)
{
	return 0;
}

static inline bool pisa_free_page(struct page *page, unsigned int order)
{
	return false;
}

static inline bool pisa_bio_migrate_pages(struct bio *bio, struct iov_iter *iter)
{
	return false;
}

#define pisa_filemap_alloc_folio(gfp, order, policy, mapping)		\
	filemap_alloc_folio(gfp, order, policy)

static inline bool pisa_filemap_upgrade(const struct address_space *mapping,
					struct folio *folio, bool write_wait)
{
	return false;
}

static inline bool pisa_writeback_upgrade(const struct address_space *mapping,
					  struct folio *folio, pgoff_t *index,
					  struct folio_batch *fbatch)
{
	return false;
}

static inline pgprot_t pisa_pgprot_decrypted(const struct page *page, pgprot_t prot)
{
	return prot;
}

static inline int pisa_madvise(struct vm_area_struct *vma, unsigned long start,
			       unsigned long end, bool to_pisa)
{
	return -EINVAL;
}

#endif /* CONFIG_PISA */
#endif /* _LINUX_PISA_MM_H */
