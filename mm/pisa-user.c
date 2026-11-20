// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * PISA user and page-cache folios: allocate or migrate order-0 folios into
 * per-node PISA allocators so zero-copy TX and block I/O use the PISA IOMMU mappings.
 */
#include <linux/pisa.h>
#include <linux/gfp.h>
#include <linux/huge_mm.h>
#include <linux/migrate.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/nodemask.h>
#include <linux/pagewalk.h>
#include <linux/swap.h>
#include <linux/uio.h>

#include "pisa-priv.h"

/* Soft cap on user (PTE) pages held in PISA blocks, in PISA pages (0 = disabled). */
static unsigned long pisa_user_max_pages __read_mostly;
DEFINE_STATIC_KEY_FALSE(pisa_user_key);

/* Create per-node user allocators and enable pisa_user_key (serialized by param_lock/init). */
static int pisa_user_init(void)
{
	int nid;

	if (pisa_user_enabled())
		return 0;
	if (pisa_meta_init())
		return -ENOMEM;
	for_each_node_state(nid, N_MEMORY) {
		if (!pisa_alloc_ensure(&pisa_nodes[nid].user_pa, nid, 0,
				       DMA_TO_DEVICE, false, "user_tx_n%d", nid))
			return -ENOMEM;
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
static unsigned long pisa_user_in_use(void)
{
	unsigned long used = 0;
	int nid;

	for_each_node_state(nid, N_MEMORY) {
		/* Pairs with smp_store_release() in pisa_user_init(). */
		const struct pisa_alloc *pa = smp_load_acquire(&pisa_nodes[nid].user_pa);

		used += pa ? READ_ONCE(pa->blocks_in_use) : 0;
	}
	return used;
}

/* Pages that can still be moved in before reaching pisa.user_max_pages. */
static long pisa_user_budget(void)
{
	return (long)((READ_ONCE(pisa_user_max_pages) << PISA_ORDER) - pisa_user_in_use());
}

/* Is @folio worth moving into (@to_pisa) or out of PISA memory? */
static bool pisa_user_want(struct folio *folio, bool to_pisa)
{
	if (!folio_test_anon(folio) || folio_is_zone_device(folio) ||
	    folio_test_ksm(folio) || is_huge_zero_folio(folio) ||
	    (folio_test_large(folio) && !to_pisa) ||
	    folio_maybe_mapped_shared(folio))
		return false;
	return is_pisa_pfn(folio_pfn(folio)) != to_pisa;
}

/* Return true if @folio has references beyond its mappings, swap cache, and @extra. */
static bool pisa_user_busy(struct folio *folio, int extra)
{
	return folio_ref_count(folio) > folio_expected_ref_count(folio) + extra;
}

struct pisa_user_mtc {
	gfp_t	gfp;
	long	budget;
};

/* new_folio_t for migration into PISA memory. */
static struct folio *pisa_user_new_folio(struct folio *src, unsigned long private)
{
	struct pisa_user_mtc *mtc = (void *)private;
	int nid = folio_nid(src);
	struct page *page;

	/* Callers split large folios first (see pisa_user_split()); none is expected here. */
	if (mtc->budget <= 0 || folio_test_large(src))
		return NULL;
	page = pisa_alloc(pisa_nodes[nid].user_pa, mtc->gfp);
	if (!page)
		return NULL;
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
	return __folio_alloc_node(GFP_HIGHUSER_MOVABLE | __GFP_NOWARN, 0, folio_nid(src));
}

/* Migrate the isolated folios on @list; failures are put back. */
static void pisa_user_migrate(struct list_head *list, bool to_pisa, gfp_t gfp)
{
	struct pisa_user_mtc mtc = { .gfp = gfp, .budget = LONG_MAX };
	enum migrate_mode mode = MIGRATE_SYNC;

	if (list_empty(list))
		return;
	if (to_pisa) {
		mtc.budget = pisa_user_budget();
		if (!gfpflags_allow_blocking(gfp))
			mode = MIGRATE_ASYNC;
	}
	if (migrate_pages(list, to_pisa ? pisa_user_new_folio : pisa_user_old_folio,
			  to_pisa ? pisa_user_put_folio : NULL, (unsigned long)&mtc,
			  mode, MR_SYSCALL, NULL))
		putback_movable_pages(list);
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
	unsigned int kept = 0;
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
	}
	list_move(&folio->lru, &pieces);
	if (split && pisa_user_split(folio, &pieces, false)) {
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
 * pisa_upgrade_user_pages - Migrate extracted user @pages into PISA
 * @iter: Iterator from which @pages were just extracted
 * @pages: Extracted page array, one reference each
 * @size: Number of bytes extracted from @iter
 * @offset: Byte offset within @pages[0]
 *
 * Return: false if no pages were isolated (@pages and @iter are untouched);
 * true otherwise, so the caller must re-extract @pages from the reverted @iter.
 */
bool pisa_upgrade_user_pages(struct iov_iter *iter, struct page **pages,
			     size_t size, size_t offset)
{
	unsigned int nr = DIV_ROUND_UP(offset + size, PAGE_SIZE);
	unsigned int want = 0;
	struct folio *f, *next;
	bool drained = false;
	LIST_HEAD(small);
	LIST_HEAD(list);
	long budget;

	if (!pisa_user_enabled())
		return false;
	/*
	 * First pass: check if any page needs migration and whether budget is
	 * available before draining per-CPU LRU caches or isolating folios.
	 */
	for (unsigned int i = 0; i < nr; i++)
		want += pisa_user_want(page_folio(pages[i]), true);
	if (!want || pisa_user_budget() <= 0)
		return false;
	for (unsigned int i = 0; i < nr; i++) {
		struct folio *folio = page_folio(pages[i]);
		unsigned int refs = 0;

		if (!pisa_user_want(folio, true))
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
		/* The references from iov_iter_get_pages2() are expected. */
		if (folio_maybe_dma_pinned(folio) || pisa_user_busy(folio, refs))
			continue;
		if (isolate_folio_to_list(folio, &list))
			list_move_tail(&folio->lru, &list);
	}
	if (list_empty(&list))
		return false;
	/*
	 * Release the caller's references on @pages before migrating
	 * (migrate_pages() rejects folios with extra references).
	 */
	for (unsigned int i = 0; i < nr; i++)
		put_page(pages[i]);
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
	pisa_user_migrate(&list, true,
			  GFP_NOWAIT | __GFP_HARDWALL | __GFP_NOWARN);
	/* Rewind @iter so the caller re-extracts the updated page pointers. */
	iov_iter_revert(iter, size);
	return true;
}

#define PISA_USER_BATCH	512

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
			bool want = pisa_user_want(folio, to_pisa) && folio_test_lru(folio);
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
			}
		}
		if (w->n >= PISA_USER_BATCH) {
			pisa_user_migrate(&w->list, to_pisa, PISA_MADVISE_GFP);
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
	pisa_user_migrate(&w.list, to_pisa, PISA_MADVISE_GFP);
	return ret < 0 ? ret : 0;
}
