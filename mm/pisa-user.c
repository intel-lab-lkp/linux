// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * PISA user and page-cache folios: allocate or migrate order-0 folios into
 * per-node PISA allocators so zero-copy TX and block I/O use the PISA IOMMU mappings.
 */
#include <linux/blkdev.h>
#include <linux/device.h>
#include <linux/pisa.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/huge_mm.h>
#include <linux/iommu.h>
#include <linux/jiffies.h>
#include <linux/migrate.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/nodemask.h>
#include <linux/pagemap.h>
#include <linux/pagewalk.h>
#include <linux/folio_batch.h>
#include <linux/sched/clock.h>
#include <linux/seq_file.h>
#include <linux/swap.h>
#include <linux/uio.h>

#include "pisa-priv.h"

/* Soft cap on user (PTE) pages held in PISA blocks, in PISA pages (0 = disabled). */
static unsigned long pisa_user_max_pages __read_mostly;
DEFINE_STATIC_KEY_FALSE(pisa_user_key);

/*
 * Scrub-time migration of old sparse user_pa PISA pages when usage is below
 * pisa.target_usage_percent (0 = off, 1 = compact in allocator, 2 = demote to the buddy allocator).
 */
unsigned int pisa_scrub_migrate __read_mostly;

static int pisa_scrub_migrate_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_uint_minmax(val, kp, 0, 2);

	if (pisa_enabled() && !ret && pisa_scrub_migrate)
		pisa_schedule_scrub_all();
	return ret;
}

static const struct kernel_param_ops pisa_scrub_migrate_ops = {
	.set = pisa_scrub_migrate_set,
	.get = param_get_uint,
};
module_param_cb(scrub_migrate, &pisa_scrub_migrate_ops, &pisa_scrub_migrate, 0644);

/* Statistics, see pisa_user_show(). */
struct pisa_user_stats {
	atomic64_t	in;		/* pages migrated into PISA blocks */
	atomic64_t	in_fail;	/* ... isolated but not migrated */
	atomic64_t	out;		/* pages migrated back to ordinary pages */
	atomic64_t	out_fail;	/* ... isolated but not migrated */
	atomic64_t	no_budget;	/* pages not moved in: cap reached */
	atomic64_t	busy;		/* pages skipped: referenced elsewhere */
	atomic64_t	large;		/* pages skipped: large anon folio not split */
	atomic64_t	copy;		/* TCP chunks copied: page not in PISA */
};

static struct pisa_user_stats pisa_user_stats;

/* Called by zerocopy_fill_skb_from_iter() when it asks TCP to copy. */
void pisa_stats_inc_user_copy(void)
{
	pisa_stat_atomic_inc(pisa_user_stats.copy);
}

/* Create per-node user allocators and enable pisa_user_key (serialized by param_lock/init). */
static int pisa_user_init(void)
{
	static const char * const dir_names[3] = { "bi", "tx", "rx" };
	int nid;

	if (pisa_user_enabled())
		return 0;
	if (pisa_meta_init())
		return -ENOMEM;
	for_each_node_state(nid, N_MEMORY) {
		for (unsigned int dir = 0; dir < ARRAY_SIZE(pisa_nodes[nid].user_pa); dir++) {
			if (!pisa_alloc_ensure(&pisa_nodes[nid].user_pa[dir], nid, 0,
					       dir, true, "user_%s_n%d", dir_names[dir], nid))
				return -ENOMEM;
		}
	}
	static_branch_enable(&pisa_user_key);
	return 0;
}

static int pisa_user_max_set(const char *val, const struct kernel_param *kp)
{
	unsigned long max_pages;
	int ret;

	ret = kstrtoul(val, 0, &max_pages);
	if (ret)
		return ret;
	WRITE_ONCE(pisa_user_max_pages, max_pages);
	if (!max_pages) {
		static_branch_disable(&pisa_user_key);
	} else if (pisa_nodes[first_memory_node].pa[0][0] && pisa_user_init()) {
		WRITE_ONCE(pisa_user_max_pages, 0);
		return -ENOMEM;
	}
	return 0;
}

static const struct kernel_param_ops pisa_user_max_ops = {
	.set = pisa_user_max_set,
	.get = param_get_ulong,
};
module_param_cb(user_max_pages, &pisa_user_max_ops, &pisa_user_max_pages, 0644);

/*
 * Initialize per-node user allocators if pisa.user_max_pages was set on
 * the kernel command line before pisa_init() ran.
 */
void __init pisa_user_boot_enable(void)
{
	if (READ_ONCE(pisa_user_max_pages))
		pisa_user_init();
}

/* User pages currently held in PISA blocks. */
/* Blocks in use; @exact leaves out the free ones held in per-CPU caches (slower). */
static unsigned long pisa_user_in_use(bool exact)
{
	unsigned long used = 0, n;
	int nid;

	for_each_node_state(nid, N_MEMORY) {
		for (unsigned int dir = 0; dir < ARRAY_SIZE(pisa_nodes[nid].user_pa); dir++) {
			struct pisa_alloc *pa;

			/* Pairs with smp_store_release() in pisa_user_init(). */
			pa = smp_load_acquire(&pisa_nodes[nid].user_pa[dir]);
			if (!pa)
				continue;
			n = READ_ONCE(pa->blocks_in_use);
			if (exact)
				n -= min(n, pisa_pcp_cached(pa));
			used += n;
		}
	}
	return used;
}

/* Pages that can still be moved in before reaching pisa.user_max_pages. */
static long pisa_user_budget(void)
{
	unsigned long max = READ_ONCE(pisa_user_max_pages) << PISA_ORDER;
	long budget = (long)(max - pisa_user_in_use(false));

	/* Free blocks in per-CPU caches count as in use: recount before refusing. */
	if (budget <= 0)
		budget = (long)(max - pisa_user_in_use(true));
	return budget;
}

/*
 * Return true if @folio should be migrated into (@to_pisa) or out of PISA
 * memory, promoting existing PISA folios to DMA_BIDIRECTIONAL when needed.
 */
static bool pisa_user_want_dir(struct folio *folio, bool to_pisa,
			       enum dma_data_direction dir, bool allow_file)
{
	unsigned long pfn = folio_pfn(folio);

	if (is_zero_folio(folio) || folio_is_zone_device(folio) ||
	    folio_test_ksm(folio) || is_huge_zero_folio(folio))
		return false;
	if (folio_test_large(folio) && (!to_pisa || !folio_test_anon(folio)))
		return false;
	if (folio_test_anon(folio)) {
		if (folio_maybe_mapped_shared(folio))
			return false;
	} else if (!allow_file || !folio_mapping(folio) ||
		   folio_test_locked(folio) || folio_test_writeback(folio)) {
		return false;
	}

	if (!to_pisa)
		return is_pisa_pfn(pfn);
	if (!is_pisa_pfn(pfn)) {
		struct address_space *mapping;
		bool movable;

		if (folio_test_anon(folio))
			return true;
		/* Only file folios whose mapping allows movable pages. */
		rcu_read_lock();
		mapping = folio_mapping(folio);
		movable = mapping && (mapping_gfp_mask(mapping) & __GFP_MOVABLE);
		rcu_read_unlock();
		return movable;
	}

	if (dir == DMA_TO_DEVICE || dir == DMA_FROM_DEVICE) {
		int need = (dir == DMA_FROM_DEVICE) ? IOMMU_WRITE : IOMMU_READ;

		return (READ_ONCE(pisa_meta_of_pfn(pfn)->prot) & need) != need;
	}
	return false;
}

/* Return true if @folio has references beyond its mappings, swap cache, and @extra. */
static bool pisa_user_busy(struct folio *folio, int extra)
{
	return folio_ref_count(folio) > folio_expected_ref_count(folio) + extra;
}

/*
 * Return true if @folio has references or pins beyond its mappings, swap
 * cache, and the @refs entries in the caller's GUP batch.
 */
static bool pisa_user_batch_busy(struct folio *folio, int refs, bool pinned)
{
	int extra = (pinned && !folio_has_pincount(folio)) ?
		    refs * GUP_PIN_COUNTING_BIAS : refs;

	if (folio_has_pincount(folio) &&
	    atomic_read(&folio->_pincount) > (pinned ? refs : 0))
		return true;
	return pisa_user_busy(folio, extra);
}

struct pisa_user_mtc {
	gfp_t			gfp;
	long			budget;
	enum dma_data_direction	dir;
	bool			same_alloc;
};

/* new_folio_t for migration into PISA memory. */
static struct folio *pisa_user_new_folio(struct folio *src, unsigned long private)
{
	struct pisa_user_mtc *mtc = (void *)private;
	bool already_pisa = is_pisa_pfn(folio_pfn(src));
	enum dma_data_direction dir = mtc->dir;
	int nid = folio_nid(src);
	struct page *page;

	/* Callers split large folios first (see pisa_user_split()); none is expected here. */
	if ((!already_pisa && mtc->budget <= 0) || folio_test_large(src))
		return NULL;
	if (already_pisa && !mtc->same_alloc)
		dir = DMA_BIDIRECTIONAL;
	page = pisa_alloc(pisa_nodes[nid].user_pa[dir], mtc->gfp);
	if (!page)
		return NULL;
	/* Charged for every destination, so that pisa_user_put_folio() can undo it. */
	mtc->budget--;
	return page_folio(page);
}

/* free_folio_t: give back an unused destination block and the budget it was charged. */
static void pisa_user_put_folio(struct folio *dst, unsigned long private)
{
	struct pisa_user_mtc *mtc = (void *)private;

	mtc->budget++;
	folio_put(dst);
}

/* new_folio_t for migration out of PISA memory: allocators never serve these. */
static struct folio *pisa_user_old_folio(struct folio *src, unsigned long private)
{
	struct address_space *mapping = folio_mapping(src);
	gfp_t gfp = GFP_HIGHUSER_MOVABLE;

	/* A file folio goes back to memory that its mapping allows. */
	if (!folio_test_anon(src) && mapping)
		gfp = mapping_gfp_constraint(mapping, gfp);
	return __folio_alloc_node(gfp | __GFP_NOWARN, 0, folio_nid(src));
}

/* Migrate the isolated folios on @list; failures are put back. */
static unsigned int pisa_user_migrate_dir(struct list_head *list, bool to_pisa,
					  enum dma_data_direction dir,
					  bool same_alloc, gfp_t gfp)
{
	struct pisa_user_mtc mtc = {
		.gfp = gfp,
		.budget = LONG_MAX,
		.dir = dir,
		.same_alloc = same_alloc,
	};
	enum migrate_mode mode = MIGRATE_SYNC;
	unsigned int nr = 0, done = 0;
	struct folio *folio;

	if (list_empty(list))
		return 0;
	if (to_pisa) {
		mtc.budget = pisa_user_budget();
		if (!gfpflags_allow_blocking(gfp))
			mode = MIGRATE_ASYNC;
	}
	list_for_each_entry(folio, list, lru)
		nr += folio_nr_pages(folio);
	if (migrate_pages(list, to_pisa ? pisa_user_new_folio : pisa_user_old_folio,
			  to_pisa ? pisa_user_put_folio : NULL, (unsigned long)&mtc,
			  mode, MR_SYSCALL, &done))
		putback_movable_pages(list);
	if (to_pisa) {
		pisa_stat_atomic_add(pisa_user_stats.in, done);
		pisa_stat_atomic_add(pisa_user_stats.in_fail, nr - done);
	} else {
		pisa_stat_atomic_add(pisa_user_stats.out, done);
		pisa_stat_atomic_add(pisa_user_stats.out_fail, nr - done);
	}
	return done;
}

/*
 * Split large anon @folio to order 0, with the caller holding the only extra
 * reference. Zero-filled subpages stay mapped instead of being replaced by the
 * shared zeropage, so that a GUP for write that follows (e.g. an O_DIRECT
 * read) finds them. After-split folios go to @list, or to the LRU if NULL.
 */
static bool pisa_user_split(struct folio *folio, struct list_head *list, bool can_wait)
{
	int ret;

	if (can_wait)
		folio_lock(folio);
	else if (!folio_trylock(folio))
		return false;
	ret = split_folio_to_list_keep_zero(folio, list);
	folio_unlock(folio);
	return !ret;
}

/*
 * Split isolated large @folio and move to @out the subpages found in @pages.
 * The others, or all of @folio if @split is false or the split fails, go back
 * to the LRU. Returns the number of subpages moved to @out.
 */
static unsigned int pisa_user_split_isolated(struct folio *folio, struct list_head *out,
					     struct page **pages, unsigned int nr, bool split)
{
	const struct page *lo = NULL, *hi = NULL;
	unsigned int kept = 0, skipped = 0;
	struct folio *f, *next;
	LIST_HEAD(pieces);

	/* @folio is held isolated, so page_folio() of its subpages is stable. */
	for (unsigned int i = 0; i < nr; i++) {
		if (page_folio(pages[i]) != folio)
			continue;
		if (!lo || pages[i] < lo)
			lo = pages[i];
		if (!hi || pages[i] > hi)
			hi = pages[i];
		skipped++;
	}
	list_move(&folio->lru, &pieces);
	if (!split) {
		pisa_stat_atomic_add(pisa_user_stats.no_budget, skipped);
	} else if (!pisa_user_split(folio, &pieces, false)) {
		pisa_stat_atomic_add(pisa_user_stats.large, skipped);
	} else {
		list_for_each_entry_safe(f, next, &pieces, lru) {
			if (!folio_test_large(f) && &f->page >= lo && &f->page <= hi) {
				list_move_tail(&f->lru, out);
				kept++;
			}
		}
	}
	putback_movable_pages(&pieces);
	return kept;
}

/**
 * pisa_upgrade_user_pages - Migrate extracted user @pages into PISA for @dir
 * @iter: Iterator from which @pages were just extracted
 * @pages: Extracted page array
 * @size: Number of bytes extracted from @iter
 * @offset: Byte offset within @pages[0]
 * @dir: I/O direction (DMA_TO_DEVICE or DMA_FROM_DEVICE)
 * @pinned: true if @pages are FOLL_PIN-pinned, false if refcounted (+1)
 *
 * Return: false if no pages were isolated (@pages and @iter are untouched);
 * true otherwise, so the caller must re-extract @pages from the reverted @iter.
 */
bool pisa_upgrade_user_pages(struct iov_iter *iter, struct page **pages,
			     size_t size, size_t offset,
			     enum dma_data_direction dir, bool pinned)
{
	unsigned int nr = DIV_ROUND_UP(offset + size, PAGE_SIZE);
	unsigned int want = 0, need_budget = 0;
	struct folio *f, *next;
	bool drained = false, no_budget = false;
	LIST_HEAD(small);
	LIST_HEAD(list);
	long budget;

	if (!pisa_user_enabled())
		return false;
	/*
	 * First pass: check if any page needs migration and whether budget is
	 * available before draining per-CPU LRU caches or isolating folios.
	 */
	for (unsigned int i = 0; i < nr; i++) {
		struct folio *folio = page_folio(pages[i]);

		if (pisa_user_want_dir(folio, true, dir, false)) {
			want++;
			need_budget += !is_pisa_pfn(folio_pfn(folio));
		}
	}
	if (!want)
		return false;
	if (need_budget && pisa_user_budget() <= 0) {
		pisa_stat_atomic_add(pisa_user_stats.no_budget, need_budget);
		if (want == need_budget)
			return false;
		no_budget = true;
	}
	for (unsigned int i = 0; i < nr; i++) {
		struct folio *folio = page_folio(pages[i]);
		unsigned int refs = 0;

		if (!pisa_user_want_dir(folio, true, dir, false))
			continue;
		/* Out of budget: only PISA folios that need another direction. */
		if (no_budget && !is_pisa_pfn(folio_pfn(folio)))
			continue;
		/* Drain per-CPU LRU batches once so freshly faulted folios can be isolated. */
		if (!drained && !folio_test_lru(folio)) {
			lru_add_drain();
			drained = true;
		}
		if (!folio_test_lru(folio))
			continue;
		for (unsigned int j = 0; j < nr; j++)
			refs += page_folio(pages[j]) == folio;
		if (pisa_user_batch_busy(folio, refs, pinned)) {
			pisa_stat_atomic_inc(pisa_user_stats.busy);
			continue;
		}
		if (isolate_folio_to_list(folio, &list))
			list_move_tail(&folio->lru, &list);
	}
	if (list_empty(&list))
		return false;
	/*
	 * Release the caller's references/pins on @pages before migrating
	 * (migrate_pages() rejects folios with extra references).
	 */
	if (pinned) {
		unpin_user_pages(pages, nr);
	} else {
		for (unsigned int i = 0; i < nr; i++)
			put_page(pages[i]);
	}
	/*
	 * Split large folios while budget remains and keep only their subpages
	 * that are in @pages: migrate_pages() would split them regardless of
	 * the budget, migrate every subpage and drop the zero-filled ones.
	 */
	budget = pisa_user_budget();
	list_for_each_entry_safe(f, next, &list, lru) {
		if (folio_test_large(f))
			budget -= pisa_user_split_isolated(f, &small, pages, nr, budget > 0);
		else
			budget -= !is_pisa_pfn(folio_pfn(f));
	}
	list_splice_tail(&small, &list);
	pisa_user_migrate_dir(&list, true, dir, false,
			      GFP_NOWAIT | __GFP_HARDWALL | __GFP_NOWARN);
	/* Rewind @iter so the caller re-extracts the updated page pointers. */
	iov_iter_revert(iter, size);
	return true;
}

/* Is @page, referenced by the caller, PISA memory that devices can read (usable for TX)? */
bool pisa_page_tx_ok(const struct page *page)
{
	unsigned long pfn = page_to_pfn(page);

	return is_pisa_pfn(pfn) && (READ_ONCE(pisa_meta_of_pfn(pfn)->prot) & IOMMU_READ);
}

/* Migrate the single-page segments already added to @bio; the caller then extracts them again. */
bool __pisa_bio_migrate_pages(struct bio *bio, struct iov_iter *iter,
			      enum dma_data_direction dir)
{
	ssize_t size = bio->bi_iter.bi_size;
	struct page *bv_pages[64];

	if (!bio->bi_vcnt || bio->bi_vcnt > ARRAY_SIZE(bv_pages))
		return false;
	for (unsigned int i = 0; i < bio->bi_vcnt; i++) {
		const struct bio_vec *bv = &bio->bi_io_vec[i];

		/* Only segments that lie within one page. */
		if ((bv->bv_offset + bv->bv_len - 1) / PAGE_SIZE != bv->bv_offset / PAGE_SIZE)
			return false;
		bv_pages[i] = bv->bv_page;
	}
	if (!pisa_upgrade_user_pages(iter, bv_pages, size,
				     (size_t)bio->bi_vcnt * PAGE_SIZE - size,
				     dir, true))
		return false;
	bio->bi_vcnt = 0;
	bio->bi_iter.bi_size = 0;
	return true;
}

/*
 * Return true if @bdev (or one of its parent devices) has opted into PISA for
 * @dir (pisa_rx_bufs for reads, pisa_tx_bufs for writes).
 */
bool pisa_bdev_enabled(const struct block_device *bdev,
		       enum dma_data_direction dir)
{
	if (!bdev || !bdev->bd_disk)
		return false;
	for (struct device *dev = disk_to_dev(bdev->bd_disk); dev; dev = dev->parent) {
		if (dir == DMA_FROM_DEVICE ?
		    READ_ONCE(dev->pisa_rx_bufs) :
		    READ_ONCE(dev->pisa_tx_bufs))
			return true;
	}
	return false;
}

static bool pisa_mapping_enabled(const struct address_space *mapping,
				 enum dma_data_direction dir)
{
	struct super_block *sb;

	if (!mapping || !mapping->host || !mapping->host->i_sb)
		return false;
	sb = mapping->host->i_sb;
	return pisa_bdev_enabled(sb_is_blkdev_sb(sb) ?
				 I_BDEV(mapping->host) : sb->s_bdev, dir);
}

/**
 * __pisa_filemap_alloc - Allocate an order-0 page-cache folio from a PISA user allocator
 * @mapping: Page-cache address_space
 * @gfp: GFP flags (__GFP_WRITE indicates buffered write path)
 *
 * Return: Newly allocated order-0 folio, or NULL on failure.
 */
struct folio *__pisa_filemap_alloc(const struct address_space *mapping,
				   gfp_t gfp)
{
	bool is_write = gfp & __GFP_WRITE;
	enum dma_data_direction dir = is_write ? DMA_TO_DEVICE : DMA_FROM_DEVICE;
	struct page *page;
	int nid;

	/* User PISA pages are compacted by migration: no unmovable folios in them. */
	if (!(gfp & __GFP_MOVABLE))
		return NULL;
	if (!pisa_mapping_enabled(mapping, dir))
		return NULL;
	if (pisa_mapping_enabled(mapping, is_write ? DMA_FROM_DEVICE : DMA_TO_DEVICE))
		dir = DMA_BIDIRECTIONAL;
	if (pisa_user_budget() <= 0)
		return NULL;
	nid = pisa_sanitize_nid(numa_node_id());
	page = pisa_alloc(pisa_nodes[nid].user_pa[dir], gfp);
	if (!page)
		return NULL;
	return page_folio(page);
}

static bool pisa_folio_upgrade(struct folio *folio, enum dma_data_direction dir,
			       struct folio_batch *fbatch)
{
	LIST_HEAD(list);

	if (!pisa_user_want_dir(folio, true, dir, true) ||
	    (!is_pisa_pfn(folio_pfn(folio)) && pisa_user_budget() <= 0))
		return false;
	if (!folio_test_lru(folio))
		lru_add_drain();
	if (pisa_user_busy(folio, 1) || !isolate_folio_to_list(folio, &list))
		return false;
	/* Drop caller's reference so migrate_pages() sees only expected refs. */
	if (fbatch)
		folio_batch_release(fbatch);
	else
		folio_put(folio);
	pisa_user_migrate_dir(&list, true, dir, false,
			      GFP_NOWAIT | __GFP_HARDWALL | __GFP_NOWARN);
	return true;
}

bool __pisa_filemap_upgrade(const struct address_space *mapping,
			    struct folio *folio)
{
	return pisa_mapping_enabled(mapping, DMA_TO_DEVICE) &&
	       pisa_folio_upgrade(folio, DMA_TO_DEVICE, NULL);
}

bool __pisa_writeback_upgrade(const struct address_space *mapping,
			      struct folio *folio, pgoff_t *index,
			      struct folio_batch *fbatch)
{
	pgoff_t idx;

	if (!pisa_mapping_enabled(mapping, DMA_TO_DEVICE))
		return false;
	idx = folio->index;
	if (!pisa_folio_upgrade(folio, DMA_TO_DEVICE, fbatch))
		return false;
	*index = idx;
	return true;
}

#define PISA_USER_BATCH	512

/* Under RCU: is @pfn still a block of @target, and @target still owned by @pa? */
static bool pisa_user_block_of(unsigned long pfn, const struct pisa_meta *target,
			       const struct pisa_alloc *pa)
{
	return is_pisa_pfn(pfn) && pisa_meta_of_pfn(pfn) == target &&
	       READ_ONCE(target->pa) == pa;
}

static unsigned long pisa_user_scrub_alloc(struct pisa_alloc *pa,
					   enum dma_data_direction dir,
					   unsigned int mode,
					   unsigned long budget)
{
	unsigned int target_pct = READ_ONCE(pisa_target_usage_percent);
	unsigned int old_ms = READ_ONCE(pisa_old_ms);
	unsigned long bpp = PISA_BLOCKS(0), in_use;
	unsigned long max_age, base_pfn = 0, flags;
	DECLARE_BITMAP(inuse_map, _PISA_MAX_BLOCKS);
	struct list_head *lists[] = { &pa->partial_dirty, &pa->partial };
	struct pisa_meta *meta, *target = NULL;
	unsigned int idx, count = 0;
	unsigned long migrated = 0;
	LIST_HEAD(list);
	long held;

	if (!target_pct || !old_ms)
		return 0;

	pisa_pcp_drain(pa);

	held = pisa_alloc_held_pages(pa);
	in_use = READ_ONCE(pa->blocks_in_use);
	if (held <= 0 || in_use * 100 >= (unsigned long)held * bpp * target_pct)
		return 0;

	max_age = msecs_to_jiffies(min(old_ms, PISA_OLD_MS_MAX));

	spin_lock_irqsave(&pa->lock, flags);
	for (unsigned int i = 0; i < ARRAY_SIZE(lists) && !target; i++) {
		list_for_each_entry_reverse(meta, lists[i], list) {
			if (pisa_meta_avail(meta) < (bpp >> 1))
				break;
			/* Compaction needs a sparse page and another partial page to fill. */
			if (mode == 1 && (!(meta->on_list & PISA_LIST_SPARSE) ||
					  (list_is_first(&meta->list, lists[i]) &&
					   list_empty(lists[!i]))))
				break;
			if (time_after(jiffies, meta->alloc_jiffies + max_age)) {
				target = meta;
				break;
			}
		}
	}
	if (target) {
		/*
		 * Compaction: park @target on @pa->full, so that the blocks
		 * freed from it are neither cached nor handed out again while
		 * its folios move to other pages of @pa.
		 */
		if (mode == 1) {
			WRITE_ONCE(target->on_list, PISA_LIST_FULL | PISA_LIST_HOLD);
			list_move(&target->list, &pa->full);
		}
		base_pfn = pisa_meta_to_pfn(target);
		bitmap_or(inuse_map, target->clean_bitmap, target->dirty_bitmap, bpp);
		bitmap_complement(inuse_map, inuse_map, bpp);
	}
	spin_unlock_irqrestore(&pa->lock, flags);

	if (!target)
		return 0;

	for_each_set_bit(idx, inuse_map, bpp) {
		unsigned long pfn = base_pfn + idx;
		struct folio *folio;

		rcu_read_lock();
		if (!pisa_user_block_of(pfn, target, pa)) {
			rcu_read_unlock();
			break;
		}
		folio = page_folio(pfn_to_page(pfn));
		if (!folio_try_get(folio)) {
			rcu_read_unlock();
			continue;
		}
		if (!pisa_user_block_of(pfn, target, pa) ||
		    folio != page_folio(pfn_to_page(pfn))) {
			rcu_read_unlock();
			folio_put(folio);
			continue;
		}
		rcu_read_unlock();

		if (!pisa_user_want_dir(folio, false, dir, true) ||
		    pisa_user_busy(folio, 1) ||
		    !isolate_folio_to_list(folio, &list)) {
			folio_put(folio);
			continue;
		}
		folio_put(folio);
		if (++count >= min_t(unsigned long, budget, PISA_USER_BATCH))
			break;
	}

	if (!list_empty(&list)) {
		migrated = pisa_user_migrate_dir(&list, mode == 1, dir, true,
						 GFP_KERNEL | __GFP_NOWARN);
		pisa_pcp_drain(pa);
	}

	if (mode == 1) {
		bool should_release;

		/* Put @target back on the list that its free blocks call for. */
		spin_lock_irqsave(&pa->lock, flags);
		WRITE_ONCE(target->on_list, PISA_LIST_FULL);
		should_release = pisa_place_meta(target);
		spin_unlock_irqrestore(&pa->lock, flags);
		if (should_release)
			pisa_schedule_reclaim();
	}

	/* Nothing moved: do not pick @target again before it ages. */
	if (!migrated && READ_ONCE(target->pa) == pa)
		WRITE_ONCE(target->alloc_jiffies, jiffies);

	return migrated;
}

bool pisa_user_scrub_node(int nid)
{
	unsigned long budget = READ_ONCE(pisa_scrub_max) ?: 512;
	unsigned int mode = READ_ONCE(pisa_scrub_migrate);
	unsigned int n_dirs = ARRAY_SIZE(pisa_nodes[nid].user_pa);
	u64 deadline = local_clock() + PISA_SCRUB_RUN_NS;
	bool progress = false;

	if (!mode || mode > 2)
		return false;

	for (unsigned int i = 0; i < n_dirs; i++) {
		unsigned int dir = pisa_nodes[nid].scrub_dir++ % n_dirs;
		/* Pairs with smp_store_release() in pisa_user_init(). */
		struct pisa_alloc *pa = smp_load_acquire(&pisa_nodes[nid].user_pa[dir]);
		unsigned long n;

		if (!pa)
			continue;
		n = pisa_user_scrub_alloc(pa, dir, mode, budget);
		if (n >= budget || local_clock() >= deadline)
			return true;
		if (n) {
			budget -= n;
			progress = true;
			cond_resched();
		}
	}
	return progress;
}

struct pisa_madvise_walk {
	struct list_head	list;	/* isolated folios waiting to be migrated */
	unsigned int		n;	/* pages on @list */
	bool			to_pisa;
};

#define PISA_MADVISE_GFP	(GFP_USER | __GFP_NOWARN)

/* Isolate the wanted folios mapped in one PMD's range, splitting the large ones first. */
static int pisa_madvise_pmd_entry(pmd_t *pmd, unsigned long addr, unsigned long end,
				  struct mm_walk *walk)
{
	struct pisa_madvise_walk *w = walk->private;
	bool to_pisa = w->to_pisa;
	struct folio_walk fw;
	struct folio *folio;

	while (addr < end) {
		unsigned long nr = 1;

		if (fatal_signal_pending(current))
			return -EINTR;
		/* Stop the walk, without an error, once the cap is reached. */
		if (to_pisa && pisa_user_budget() <= (long)w->n)
			return 1;
		folio = folio_walk_start(&fw, walk->vma, addr, 0);
		if (folio) {
			bool want = pisa_user_want_dir(folio, to_pisa, DMA_TO_DEVICE, false) &&
				    folio_test_lru(folio);
			bool busy = want && pisa_user_busy(folio, 0);
			bool split = want && !busy && folio_test_large(folio);

			/* A PMD mapping covers the rest of the range, a PTE maps one page. */
			if (fw.level != FW_LEVEL_PTE)
				nr = (end - addr) >> PAGE_SHIFT;
			if (split) {
				folio_get(folio);
			} else if (want && !busy && isolate_folio_to_list(folio, &w->list)) {
				list_move_tail(&folio->lru, &w->list);
				w->n++;
			}
			folio_walk_end(&fw, walk->vma);
			if (split) {
				split = pisa_user_split(folio, NULL, true);
				folio_put(folio);
				/* Look at @addr again: it now maps an order-0 folio. */
				if (split)
					continue;
				pisa_stat_atomic_add(pisa_user_stats.large, nr);
			} else if (busy) {
				pisa_stat_atomic_add(pisa_user_stats.busy, nr);
			}
		}
		if (w->n >= PISA_USER_BATCH) {
			pisa_user_migrate_dir(&w->list, to_pisa, DMA_TO_DEVICE, false,
					      PISA_MADVISE_GFP);
			w->n = 0;
		}
		addr += nr << PAGE_SHIFT;
		cond_resched();
	}
	return 0;
}

static const struct mm_walk_ops pisa_madvise_walk_ops = {
	.pmd_entry	= pisa_madvise_pmd_entry,
	.walk_lock	= PGWALK_RDLOCK,
};

/**
 * pisa_madvise - MADV_PISA / MADV_NOPISA on [@start, @end) of @vma
 * @vma: VMA, with the mmap lock held for reading
 * @start: Start address
 * @end: End address
 * @to_pisa: true to move present pages into PISA, false to move them out
 *
 * Return: 0, -EINVAL for unsupported mappings, or -EOPNOTSUPP if disabled.
 */
int pisa_madvise(struct vm_area_struct *vma, unsigned long start, unsigned long end, bool to_pisa)
{
	struct pisa_madvise_walk w = { .list = LIST_HEAD_INIT(w.list), .to_pisa = to_pisa };
	int ret;

	if (vma->vm_flags & (VM_SHARED | VM_IO | VM_PFNMAP | VM_HUGETLB))
		return -EINVAL;
	if (to_pisa && !pisa_user_enabled())
		return -EOPNOTSUPP;
	if (!pisa_enabled() && !to_pisa)
		return 0;
	lru_add_drain();
	/* The page walker skips the unpopulated page-table levels of sparse mappings. */
	ret = walk_page_range_vma(vma, start, end, &pisa_madvise_walk_ops, &w);
	pisa_user_migrate_dir(&w.list, to_pisa, DMA_TO_DEVICE, false, PISA_MADVISE_GFP);
	return ret < 0 ? ret : 0;
}

/* Print user page state and migration statistics to debugfs seq_file @s. */
void pisa_user_show(struct seq_file *s)
{
	char pages[16];

	snprintf(pages, sizeof(pages), "pages_%luK", PAGE_SIZE >> 10);
	seq_puts(s, "user\n");
	pisa_seq_kv(s, pages, { "in_use", pisa_user_in_use(true) },
		    { "max", pisa_user_max_pages << PISA_ORDER });
	pisa_seq_kv(s, "migrate",
		    { "in", pisa_stat_atomic_read(pisa_user_stats.in) },
		    { "in_fail", pisa_stat_atomic_read(pisa_user_stats.in_fail) },
		    { "out", pisa_stat_atomic_read(pisa_user_stats.out) },
		    { "out_fail", pisa_stat_atomic_read(pisa_user_stats.out_fail) });
	pisa_seq_kv(s, "skipped",
		    { "no_budget", pisa_stat_atomic_read(pisa_user_stats.no_budget) },
		    { "busy", pisa_stat_atomic_read(pisa_user_stats.busy) },
		    { "large", pisa_stat_atomic_read(pisa_user_stats.large) },
		    { "copy", pisa_stat_atomic_read(pisa_user_stats.copy) });
}
