// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * Copyright 2020 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Christian König
 */

/* Pooling of allocated pages is necessary because changing the caching
 * attributes on x86 of the linear mapping requires a costly cross CPU TLB
 * invalidate for those addresses.
 *
 * Additional to that allocations from the DMA coherent API are pooled as well
 * cause they are rather slow compared to alloc_pages+map.
 */

#include <linux/export.h>
#include <linux/module.h>
#include <linux/dma-mapping.h>
#include <linux/debugfs.h>
#include <linux/highmem.h>
#include <linux/sched/mm.h>

#ifdef CONFIG_X86
#include <asm/set_memory.h>
#endif

#include <drm/ttm/ttm_backup.h>
#include <drm/ttm/ttm_pool.h>
#include <drm/ttm/ttm_tt.h>
#include <drm/ttm/ttm_bo.h>

#include "ttm_module.h"
#include "ttm_pool_internal.h"

#ifdef CONFIG_FAULT_INJECTION
#include <linux/fault-inject.h>
static DECLARE_FAULT_ATTR(backup_fault_inject);
static DECLARE_FAULT_ATTR(beneficial_order_fault_inject);

/*
 * Exposed to ttm_backup.c so a mid-compound subpage can be made to fail
 * with -ENOMEM, exercising the reactive split-and-retry fallback in
 * ttm_pool_backup() for high-order backups.
 */
bool ttm_backup_fault_inject_folio(void)
{
	return should_fail(&backup_fault_inject, 1);
}
#else
#define should_fail(...) false

bool ttm_backup_fault_inject_folio(void)
{
	return false;
}
#endif

/**
 * struct ttm_pool_dma - Helper object for coherent DMA mappings
 *
 * @addr: original DMA address returned for the mapping
 * @vaddr: original vaddr return for the mapping and order in the lower bits
 */
struct ttm_pool_dma {
	dma_addr_t addr;
	unsigned long vaddr;
};

/**
 * struct ttm_pool_alloc_state - Current state of the tt page allocation process
 * @pages: Pointer to the next tt page pointer to populate.
 * @caching_divide: Pointer to the first page pointer whose page has a staged but
 * not committed caching transition from write-back to @tt_caching.
 * @dma_addr: Pointer to the next tt dma_address entry to populate if any.
 * @remaining_pages: Remaining pages to populate.
 * @tt_caching: The requested cpu-caching for the pages allocated.
 * @defrag_bytes_remaining: Byte budget for newly (re)allocated pages on a
 * defragmentation move, seeded from ttm_operation_ctx::defrag_bytes_remaining.
 * Pages harvested (borrowed) from the old tt are free and do not count; once
 * this drops to zero the allocator stops upgrading and harvests the remainder.
 * On completion it holds the unused budget. 0 means unlimited (no defrag cap).
 * @nr_suboptimal_pages: Number of pages backed below the pool's beneficial
 * order that a defrag move could upgrade (see ttm_pool_account_chunk()).
 * Recorded by the pool allocator after populate; a defrag pass reads it to size
 * its out-of-lock preallocation exactly.
 * @first_page: The tt's first page pointer, to derive the current offset.
 * @num_pages: Number of pages in the tt.
 * @beneficial_order: The pool's beneficial order.
 */
struct ttm_pool_alloc_state {
	struct page **pages;
	struct page **caching_divide;
	dma_addr_t *dma_addr;
	pgoff_t remaining_pages;
	enum ttm_caching tt_caching;
	s64 defrag_bytes_remaining;
	u32 nr_suboptimal_pages;
	struct page **first_page;
	pgoff_t num_pages;
	unsigned int beneficial_order;
};

/**
 * struct ttm_pool_tt_restore - State representing restore from backup
 * @pool: The pool used for page allocation while restoring.
 * @snapshot_alloc: A snapshot of the most recent struct ttm_pool_alloc_state.
 * @alloced_page: Pointer to the page most recently allocated from a pool or system.
 * @first_dma: The dma address corresponding to @alloced_page if dma_mapping
 * is requested.
 * @alloced_pages: The number of allocated pages present in the struct ttm_tt
 * page vector from this restore session.
 * @restored_pages: The number of 4K pages restored for @alloced_page (which
 * is typically a multi-order page).
 * @page_caching: The struct ttm_tt requested caching
 * @order: The order of @alloced_page.
 *
 * Recovery from backup might fail when we've recovered less than the
 * full ttm_tt. In order not to loose any data (yet), keep information
 * around that allows us to restart a failed ttm backup recovery.
 */
struct ttm_pool_tt_restore {
	struct ttm_pool *pool;
	struct ttm_pool_alloc_state snapshot_alloc;
	struct page *alloced_page;
	dma_addr_t first_dma;
	pgoff_t alloced_pages;
	pgoff_t restored_pages;
	enum ttm_caching page_caching;
	unsigned int order;
};

static unsigned long page_pool_size;

MODULE_PARM_DESC(page_pool_size, "Number of pages in the WC/UC/DMA pool per NUMA node");
module_param(page_pool_size, ulong, 0644);

static unsigned long pool_node_limit[MAX_NUMNODES];
static atomic_long_t allocated_pages[MAX_NUMNODES];

static struct ttm_pool_type global_write_combined[NR_PAGE_ORDERS];
static struct ttm_pool_type global_uncached[NR_PAGE_ORDERS];

static struct ttm_pool_type global_dma32_write_combined[NR_PAGE_ORDERS];
static struct ttm_pool_type global_dma32_uncached[NR_PAGE_ORDERS];

static spinlock_t shrinker_lock;
static struct list_head shrinker_list;
static struct shrinker *mm_shrinker;
static DECLARE_RWSEM(pool_shrink_rwsem);

static int ttm_pool_nid(struct ttm_pool *pool)
{
	int nid = NUMA_NO_NODE;
	if (pool)
		nid = pool->nid;
	if (nid == NUMA_NO_NODE)
		nid = numa_node_id();
	return nid;
}

/* Allocate pages of size 1 << order with the given gfp_flags */
static struct page *ttm_pool_alloc_page(struct ttm_pool *pool, gfp_t gfp_flags,
					unsigned int order,
					bool beneficial_reclaim_backoff)
{
	const unsigned int beneficial_order = ttm_pool_beneficial_order(pool);
	unsigned long attr = DMA_ATTR_FORCE_CONTIGUOUS;
	struct ttm_pool_dma *dma;
	struct page *p;
	void *vaddr;

	/* Don't set the __GFP_COMP flag for higher order allocations.
	 * Mapping pages directly into an userspace process and calling
	 * put_page() on a TTM allocated page is illegal.
	 */
	if (order)
		gfp_flags |= __GFP_NOMEMALLOC | __GFP_NORETRY | __GFP_NOWARN |
			__GFP_THISNODE;

	/*
	 * Do not add latency to the allocation path for allocations orders
	 * device tolds us do not bring them additional performance gains.
	 */
	if (order && beneficial_order &&
	    (beneficial_reclaim_backoff || order != beneficial_order))
		gfp_flags &= ~__GFP_RECLAIM;

	if (!beneficial_reclaim_backoff &&
	    beneficial_order && order == beneficial_order) {
		gfp_flags &= ~__GFP_NORETRY;
		gfp_flags |= __GFP_RETRY_MAYFAIL;
	}

	if (!ttm_pool_uses_dma_alloc(pool)) {
		p = alloc_pages_node(pool->nid, gfp_flags, order);
		if (p) {
			p->private = order;
			mod_lruvec_page_state(p, NR_GPU_ACTIVE, 1 << order);
		}
		return p;
	}

	dma = kmalloc_obj(*dma);
	if (!dma)
		return NULL;

	if (order)
		attr |= DMA_ATTR_NO_WARN;

	vaddr = dma_alloc_attrs(pool->dev, (1ULL << order) * PAGE_SIZE,
				&dma->addr, gfp_flags, attr);
	if (!vaddr)
		goto error_free;

	/* TODO: This is an illegal abuse of the DMA API, but we need to rework
	 * TTM page fault handling and extend the DMA API to clean this up.
	 */
	if (is_vmalloc_addr(vaddr))
		p = vmalloc_to_page(vaddr);
	else
		p = virt_to_page(vaddr);

	dma->vaddr = (unsigned long)vaddr | order;
	p->private = (unsigned long)dma;
	return p;

error_free:
	kfree(dma);
	return NULL;
}

static void __free_pages_gpu_account(struct page *p, unsigned int order,
				     bool reclaim)
{
	mod_lruvec_page_state(p, reclaim ? NR_GPU_RECLAIM : NR_GPU_ACTIVE,
			      -(1 << order));
	__free_pages(p, order);
}

/* Reset the caching and pages of size 1 << order */
static void ttm_pool_free_page(struct ttm_pool *pool, enum ttm_caching caching,
			       unsigned int order, struct page *p, bool reclaim)
{
	unsigned long attr = DMA_ATTR_FORCE_CONTIGUOUS;
	struct ttm_pool_dma *dma;
	void *vaddr;

#ifdef CONFIG_X86
	/* We don't care that set_pages_wb is inefficient here. This is only
	 * used when we have to shrink and CPU overhead is irrelevant then.
	 */
	if (caching != ttm_cached && !PageHighMem(p))
		set_pages_wb(p, 1 << order);
#endif

	if (!pool || !ttm_pool_uses_dma_alloc(pool)) {
		__free_pages_gpu_account(p, order, reclaim);
		return;
	}

	if (order)
		attr |= DMA_ATTR_NO_WARN;

	dma = (void *)p->private;
	vaddr = (void *)(dma->vaddr & PAGE_MASK);
	dma_free_attrs(pool->dev, (1UL << order) * PAGE_SIZE, vaddr, dma->addr,
		       attr);
	kfree(dma);
}

/* Apply any cpu-caching deferred during page allocation */
static int ttm_pool_apply_caching(struct ttm_pool_alloc_state *alloc)
{
#ifdef CONFIG_X86
	unsigned int num_pages = alloc->pages - alloc->caching_divide;

	if (!num_pages)
		return 0;

	switch (alloc->tt_caching) {
	case ttm_cached:
		break;
	case ttm_write_combined:
		return set_pages_array_wc(alloc->caching_divide, num_pages);
	case ttm_uncached:
		return set_pages_array_uc(alloc->caching_divide, num_pages);
	}
#endif
	alloc->caching_divide = alloc->pages;
	return 0;
}

/* DMA Map pages of 1 << order size and return the resulting dma_address. */
static int ttm_pool_map(struct ttm_pool *pool, unsigned int order,
			struct page *p, dma_addr_t *dma_addr)
{
	dma_addr_t addr;

	if (ttm_pool_uses_dma_alloc(pool)) {
		struct ttm_pool_dma *dma = (void *)p->private;

		addr = dma->addr;
	} else {
		size_t size = (1ULL << order) * PAGE_SIZE;

		addr = dma_map_page(pool->dev, p, 0, size, DMA_BIDIRECTIONAL);
		if (dma_mapping_error(pool->dev, addr))
			return -EFAULT;
	}

	*dma_addr = addr;

	return 0;
}

/* Unmap pages of 1 << order size */
static void ttm_pool_unmap(struct ttm_pool *pool, dma_addr_t dma_addr,
			   unsigned int num_pages)
{
	/* Unmapped while freeing the page */
	if (ttm_pool_uses_dma_alloc(pool))
		return;

	dma_unmap_page(pool->dev, dma_addr, (long)num_pages << PAGE_SHIFT,
		       DMA_BIDIRECTIONAL);
}

/* Give pages into a specific pool_type */
static void ttm_pool_type_give(struct ttm_pool_type *pt, struct page *p)
{
	unsigned int i, num_pages = 1 << pt->order;
	int nid = page_to_nid(p);

	for (i = 0; i < num_pages; ++i) {
		if (PageHighMem(p))
			clear_highpage(p + i);
		else
			clear_page(page_address(p + i));
	}

	INIT_LIST_HEAD(&p->lru);
	rcu_read_lock();
	list_lru_add(&pt->pages, &p->lru, nid, NULL);
	rcu_read_unlock();

	atomic_long_add(num_pages, &allocated_pages[nid]);
	mod_lruvec_page_state(p, NR_GPU_ACTIVE, -num_pages);
	mod_lruvec_page_state(p, NR_GPU_RECLAIM, num_pages);
}

static enum lru_status take_one_from_lru(struct list_head *item,
					 struct list_lru_one *list,
					 void *cb_arg)
{
	struct page **out_page = cb_arg;
	struct page *p = container_of(item, struct page, lru);
	list_lru_isolate(list, item);

	*out_page = p;
	return LRU_REMOVED;
}

/* Take pages from a specific pool_type, return NULL when nothing available */
static struct page *ttm_pool_type_take(struct ttm_pool_type *pt, int nid)
{
	int ret;
	struct page *p = NULL;
	unsigned long nr_to_walk = 1;

	ret = list_lru_walk_node(&pt->pages, nid, take_one_from_lru, (void *)&p, &nr_to_walk);
	if (ret == 1 && p) {
		atomic_long_sub(1 << pt->order, &allocated_pages[nid]);
		mod_lruvec_page_state(p, NR_GPU_ACTIVE, (1 << pt->order));
		mod_lruvec_page_state(p, NR_GPU_RECLAIM, -(1 << pt->order));
	}
	return p;
}

/* Initialize and add a pool type to the global shrinker list */
static void ttm_pool_type_init(struct ttm_pool_type *pt, struct ttm_pool *pool,
			       enum ttm_caching caching, unsigned int order)
{
	pt->pool = pool;
	pt->caching = caching;
	pt->order = order;
	list_lru_init(&pt->pages);

	spin_lock(&shrinker_lock);
	list_add_tail(&pt->shrinker_list, &shrinker_list);
	spin_unlock(&shrinker_lock);
}

static enum lru_status pool_move_to_dispose_list(struct list_head *item,
						 struct list_lru_one *list,
						 void *cb_arg)
{
	struct list_head *dispose = cb_arg;

	list_lru_isolate_move(list, item, dispose);

	return LRU_REMOVED;
}

static void ttm_pool_dispose_list(struct ttm_pool_type *pt,
				  struct list_head *dispose)
{
	while (!list_empty(dispose)) {
		struct page *p;
		p = list_first_entry(dispose, struct page, lru);
		list_del_init(&p->lru);
		atomic_long_sub(1 << pt->order, &allocated_pages[page_to_nid(p)]);
		ttm_pool_free_page(pt->pool, pt->caching, pt->order, p, true);
	}
}

/* Remove a pool_type from the global shrinker list and free all pages */
static void ttm_pool_type_fini(struct ttm_pool_type *pt)
{
	LIST_HEAD(dispose);

	spin_lock(&shrinker_lock);
	list_del(&pt->shrinker_list);
	spin_unlock(&shrinker_lock);

	list_lru_walk(&pt->pages, pool_move_to_dispose_list, &dispose, LONG_MAX);
	ttm_pool_dispose_list(pt, &dispose);
}

/* Return the pool_type to use for the given caching and order */
static struct ttm_pool_type *ttm_pool_select_type(struct ttm_pool *pool,
						  enum ttm_caching caching,
						  unsigned int order)
{
	if (ttm_pool_uses_dma_alloc(pool))
		return &pool->caching[caching].orders[order];

#ifdef CONFIG_X86
	switch (caching) {
	case ttm_write_combined:
		if (ttm_pool_uses_dma32(pool))
			return &global_dma32_write_combined[order];

		return &global_write_combined[order];
	case ttm_uncached:
		if (ttm_pool_uses_dma32(pool))
			return &global_dma32_uncached[order];

		return &global_uncached[order];
	default:
		break;
	}
#endif

	return NULL;
}

/* Free pages using the per-node shrinker list */
static unsigned int ttm_pool_shrink(int nid, unsigned long num_to_free)
{
	LIST_HEAD(dispose);
	struct ttm_pool_type *pt;
	unsigned int num_pages;

	down_read(&pool_shrink_rwsem);
	spin_lock(&shrinker_lock);
	pt = list_first_entry(&shrinker_list, typeof(*pt), shrinker_list);
	list_move_tail(&pt->shrinker_list, &shrinker_list);
	spin_unlock(&shrinker_lock);

	num_pages = list_lru_walk_node(&pt->pages, nid, pool_move_to_dispose_list, &dispose, &num_to_free);
	num_pages *= 1 << pt->order;

	ttm_pool_dispose_list(pt, &dispose);
	up_read(&pool_shrink_rwsem);

	return num_pages;
}

/**
 * ttm_pool_page_order_nodma() - Allocation order of a non-dma_alloc TTM page
 * @p: The page to query.
 *
 * Return the allocation order that the TTM pool allocator recorded in
 * @p->private at allocation time. This only works for pages that were
 * allocated from a pool which does *not* use dma_alloc (i.e. pages backed by
 * alloc_pages_node()), where TTM stores the order directly in page->private.
 *
 * For dma_alloc pools, page->private instead holds a struct ttm_pool_dma
 * pointer and this helper must not be used. Whether a TTM device uses
 * dma_alloc is fixed at ttm device init time, so callers are expected to know
 * from their TTM device configuration that their pages are not dma_alloc
 * backed before using this helper.
 *
 * Return: The allocation order of the page.
 */
unsigned int ttm_pool_page_order_nodma(const struct page *p)
{
	return p->private;
}
EXPORT_SYMBOL(ttm_pool_page_order_nodma);

/* Return the allocation order based for a page */
static unsigned int ttm_pool_page_order(struct ttm_pool *pool, struct page *p)
{
	if (ttm_pool_uses_dma_alloc(pool)) {
		struct ttm_pool_dma *dma = (void *)p->private;

		return dma->vaddr & ~PAGE_MASK;
	}

	return ttm_pool_page_order_nodma(p);
}

/*
 * Split larger pages so that we can free each PAGE_SIZE page as soon
 * as it has been backed up, in order to avoid memory pressure during
 * reclaim.
 */
static void ttm_pool_split_for_swap(struct ttm_pool *pool, struct page *p)
{
	unsigned int order = ttm_pool_page_order(pool, p);
	pgoff_t nr;

	if (!order)
		return;

	split_page(p, order);
	nr = 1UL << order;
	while (nr--)
		(p++)->private = 0;
}

/**
 * DOC: Partial backup and restoration of a struct ttm_tt.
 *
 * Swapout using ttm_backup_backup_folio() and swapin using
 * ttm_backup_copy_page() may fail.
 * The former most likely due to lack of swap-space or memory, the latter due
 * to lack of memory or because of signal interruption during waits.
 *
 * Backup failure is easily handled by using a ttm_tt pages vector that holds
 * both backup handles and page pointers. This has to be taken into account when
 * restoring such a ttm_tt from backup, and when freeing it while backed up.
 * When restoring, for simplicity, new pages are actually allocated from the
 * pool and the contents of any old pages are copied in and then the old pages
 * are released.
 *
 * For restoration failures, the struct ttm_pool_tt_restore holds sufficient state
 * to be able to resume an interrupted restore, and that structure is freed once
 * the restoration is complete. If the struct ttm_tt is destroyed while there
 * is a valid struct ttm_pool_tt_restore attached, that is also properly taken
 * care of.
 */

/* Is restore ongoing for the currently allocated page? */
static bool ttm_pool_restore_valid(const struct ttm_pool_tt_restore *restore)
{
	return restore && restore->restored_pages < (1 << restore->order);
}

/* DMA unmap and free a multi-order page, either to the relevant pool or to system. */
static pgoff_t ttm_pool_unmap_and_free(struct ttm_pool *pool, struct page *page,
				       const dma_addr_t *dma_addr, enum ttm_caching caching)
{
	struct ttm_pool_type *pt = NULL;
	unsigned int order;
	pgoff_t nr;

	if (pool) {
		order = ttm_pool_page_order(pool, page);
		nr = (1UL << order);
		if (dma_addr)
			ttm_pool_unmap(pool, *dma_addr, nr);

		pt = ttm_pool_select_type(pool, caching, order);
	} else {
		order = page->private;
		nr = (1UL << order);
	}

	if (pt)
		ttm_pool_type_give(pt, page);
	else
		ttm_pool_free_page(pool, caching, order, page, false);

	return nr;
}

/*
 * Account a chunk of @nr pages about to be committed at the current offset.
 * Only chunks below the beneficial order that sit in a beneficial-order aligned
 * region fully inside the tt count as sub-optimal: the unaligned trailing tail
 * can never be backed at the beneficial order, so counting it would make a
 * defrag pass preallocate a chunk it can never consume.
 *
 * Called from the commit step itself (before any restore snapshot is taken), so
 * the count can never be lost when an interrupted restore is resumed.
 */
static void ttm_pool_account_chunk(struct ttm_pool_alloc_state *alloc,
				   pgoff_t nr)
{
	pgoff_t bnr = 1UL << alloc->beneficial_order;
	pgoff_t off = alloc->pages - alloc->first_page;

	if (alloc->beneficial_order && nr < bnr &&
	    round_down(off, bnr) + bnr <= alloc->num_pages)
		alloc->nr_suboptimal_pages += nr;
}

/* Populate the page-array using the most recent allocated multi-order page. */
static void ttm_pool_allocated_page_commit(struct page *allocated,
					   dma_addr_t first_dma,
					   struct ttm_pool_alloc_state *alloc,
					   pgoff_t nr)
{
	pgoff_t i;

	ttm_pool_account_chunk(alloc, nr);

	for (i = 0; i < nr; ++i)
		*alloc->pages++ = allocated++;

	alloc->remaining_pages -= nr;

	if (!alloc->dma_addr)
		return;

	for (i = 0; i < nr; ++i) {
		*alloc->dma_addr++ = first_dma;
		first_dma += PAGE_SIZE;
	}
}

/*
 * When restoring, restore backed-up content to the newly allocated page and
 * if successful, populate the page-table and dma-address arrays.
 */
static int ttm_pool_restore_commit(struct ttm_pool_tt_restore *restore,
				   struct file *backup,
				   const struct ttm_operation_ctx *ctx,
				   struct ttm_pool_alloc_state *alloc)

{
	pgoff_t i, nr = 1UL << restore->order;
	struct page **first_page = alloc->pages;
	struct page *p;
	int ret = 0;

	for (i = restore->restored_pages; i < nr; ++i) {
		p = first_page[i];
		if (ttm_backup_page_ptr_is_handle(p)) {
			unsigned long handle = ttm_backup_page_ptr_to_handle(p);
			gfp_t additional_gfp = ctx->gfp_retry_mayfail ?
				__GFP_RETRY_MAYFAIL | __GFP_NOWARN : 0;

			if (IS_ENABLED(CONFIG_FAULT_INJECTION) && ctx->interruptible &&
			    should_fail(&backup_fault_inject, 1)) {
				ret = -EINTR;
				break;
			}

			if (handle == 0) {
				restore->restored_pages++;
				continue;
			}

			ret = ttm_backup_copy_page(backup, restore->alloced_page + i,
						   handle, ctx->interruptible,
						   additional_gfp);
			if (ret)
				break;

			ttm_backup_drop(backup, handle);
		} else if (p) {
			/*
			 * We could probably avoid splitting the old page
			 * using clever logic, but ATM we don't care, as
			 * we prioritize releasing memory ASAP. Note that
			 * here, the old retained page is always write-back
			 * cached.
			 */
			ttm_pool_split_for_swap(restore->pool, p);
			copy_highpage(restore->alloced_page + i, p);
			__free_pages_gpu_account(p, 0, false);
		}

		restore->restored_pages++;
		first_page[i] = ttm_backup_handle_to_page_ptr(0);
	}

	if (ret) {
		if (!restore->restored_pages) {
			dma_addr_t *dma_addr = alloc->dma_addr ? &restore->first_dma : NULL;

			ttm_pool_unmap_and_free(restore->pool, restore->alloced_page,
						dma_addr, restore->page_caching);
			restore->restored_pages = nr;
		}
		return ret;
	}

	ttm_pool_allocated_page_commit(restore->alloced_page, restore->first_dma,
				       alloc, nr);
	if (restore->page_caching == alloc->tt_caching || PageHighMem(restore->alloced_page))
		alloc->caching_divide = alloc->pages;
	restore->snapshot_alloc = *alloc;
	restore->alloced_pages += nr;

	return 0;
}

/* If restoring, save information needed for ttm_pool_restore_commit(). */
static void
ttm_pool_page_allocated_restore(struct ttm_pool *pool, unsigned int order,
				struct page *p,
				enum ttm_caching page_caching,
				dma_addr_t first_dma,
				struct ttm_pool_tt_restore *restore,
				const struct ttm_pool_alloc_state *alloc)
{
	restore->pool = pool;
	restore->order = order;
	restore->restored_pages = 0;
	restore->page_caching = page_caching;
	restore->first_dma = first_dma;
	restore->alloced_page = p;
	restore->snapshot_alloc = *alloc;
}

/*
 * Called when we got a page, either from a pool or newly allocated.
 * if needed, dma map the page and populate the dma address array.
 * Populate the page address array.
 * If the caching is consistent, update any deferred caching. Otherwise
 * stage this page for an upcoming deferred caching update.
 */
static int ttm_pool_page_allocated(struct ttm_pool *pool, unsigned int order,
				   struct page *p, enum ttm_caching page_caching,
				   struct ttm_pool_alloc_state *alloc,
				   struct ttm_pool_tt_restore *restore)
{
	bool caching_consistent;
	dma_addr_t first_dma;
	int r = 0;

	caching_consistent = (page_caching == alloc->tt_caching) || PageHighMem(p);

	if (caching_consistent) {
		r = ttm_pool_apply_caching(alloc);
		if (r)
			return r;
	}

	if (alloc->dma_addr) {
		r = ttm_pool_map(pool, order, p, &first_dma);
		if (r)
			return r;
	}

	if (restore) {
		ttm_pool_page_allocated_restore(pool, order, p, page_caching,
						first_dma, restore, alloc);
	} else {
		ttm_pool_allocated_page_commit(p, first_dma, alloc, 1UL << order);

		if (caching_consistent)
			alloc->caching_divide = alloc->pages;
	}

	return 0;
}

/**
 * ttm_pool_free_range() - Free a range of TTM pages
 * @pool: The pool used for allocating.
 * @tt: The struct ttm_tt holding the page pointers.
 * @caching: The page caching mode used by the range.
 * @start_page: index for first page to free.
 * @end_page: index for last page to free + 1.
 *
 * During allocation the ttm_tt page-vector may be populated with ranges of
 * pages with different attributes if allocation hit an error without being
 * able to completely fulfill the allocation. This function can be used
 * to free these individual ranges.
 */
static void ttm_pool_free_range(struct ttm_pool *pool, struct ttm_tt *tt,
				enum ttm_caching caching,
				pgoff_t start_page, pgoff_t end_page)
{
	struct page **pages = &tt->pages[start_page];
	struct file *backup = tt->backup;
	pgoff_t i, nr;

	for (i = start_page; i < end_page; i += nr, pages += nr) {
		struct page *p = *pages;

		nr = 1;
		if (ttm_backup_page_ptr_is_handle(p)) {
			unsigned long handle = ttm_backup_page_ptr_to_handle(p);

			if (handle != 0)
				ttm_backup_drop(backup, handle);
		} else if (p) {
			dma_addr_t *dma_addr = tt->dma_address ?
				tt->dma_address + i : NULL;

			nr = ttm_pool_unmap_and_free(pool, p, dma_addr, caching);
		}
	}
}

static void ttm_pool_alloc_state_init(struct ttm_pool *pool,
				      const struct ttm_tt *tt,
				      struct ttm_pool_alloc_state *alloc)
{
	alloc->pages = tt->pages;
	alloc->caching_divide = tt->pages;
	alloc->dma_addr = tt->dma_address;
	alloc->remaining_pages = tt->num_pages;
	alloc->tt_caching = tt->caching;
	alloc->defrag_bytes_remaining = 0;
	alloc->nr_suboptimal_pages = 0;
	alloc->first_page = tt->pages;
	alloc->num_pages = tt->num_pages;
	alloc->beneficial_order = ttm_pool_beneficial_order(pool);
}

/*
 * Find a suitable allocation order based on highest desired order
 * and number of remaining pages
 */
static unsigned int ttm_pool_alloc_find_order(unsigned int highest,
					      const struct ttm_pool_alloc_state *alloc)
{
	return min_t(unsigned int, highest, __fls(alloc->remaining_pages));
}

/*
 * Defragmentation page harvesting.
 *
 * A defrag move relocates a populated tt into a freshly allocated one in order
 * to upgrade sub-beneficial-order chunks to the device's beneficial order.
 * Chunks in the old tt (ctx->defrag_old_tt) that are ALREADY at the beneficial
 * order do not need to be reallocated: their physical pages can simply be
 * transferred ("harvested") into the new tt at the same offset, avoiding the
 * alloc/free churn that is significant for large buffers.
 *
 * Harvesting only borrows the pages: the new tt simply references the old tt's
 * pages, which remain owned by the old tt. This keeps the unwind paths simple -
 * if the (re)allocation or the move later fails, the new tt is torn down without
 * freeing the borrowed pages and the old tt is restored fully intact. Ownership
 * of the shared pages is transferred to the new tt only once the move has
 * committed, via ttm_tt_defrag_disown_borrowed() (see ttm_tt.c).
 */

/*
 * Return the allocation order of the old tt chunk whose head sits at @off, or 0
 * if the slot is empty / backed up. @cursor monotonically tracks the old chunk
 * boundary and must be advanced past every offset that has already been
 * queried; a page order may only be read from a chunk head page, hence the lazy
 * walk.
 *
 * Old tt chunks are self-aligned (see __ttm_pool_alloc()) and defrag only ever
 * advances @off by whole old chunks or by fresh chunks at least as large as the
 * old chunks they replace, so @off is always an old chunk boundary. Should that
 * invariant ever break, borrowing from @off would split an old chunk (treating
 * its tail pages as order-0 chunks) and corrupt page ownership between the old
 * and new tt, so fail the move instead.
 *
 * Returns: the old chunk order, or -EINVAL if @off is not an old chunk head.
 */
static int ttm_pool_defrag_old_order(struct ttm_pool *pool,
				     struct ttm_tt *old_tt,
				     pgoff_t off, pgoff_t *cursor)
{
	struct page *p;

	while (*cursor < off) {
		p = old_tt->pages[*cursor];
		*cursor += (!p || ttm_backup_page_ptr_is_handle(p)) ? 1 :
			   1UL << ttm_pool_page_order(pool, p);
	}

	if (WARN_ON_ONCE(*cursor != off))
		return -EINVAL;

	p = old_tt->pages[off];
	if (!p || ttm_backup_page_ptr_is_handle(p))
		return 0;

	return ttm_pool_page_order(pool, p);
}

/*
 * Borrow an already beneficial-order chunk from the old tt into @alloc. The
 * pages stay owned by the old tt until the move commits.
 */
static int ttm_pool_harvest_page(struct ttm_tt *old_tt, unsigned int order,
				 pgoff_t off, struct ttm_pool_alloc_state *alloc)
{
	pgoff_t nr = 1UL << order;
	int r;

	/*
	 * A harvested chunk keeps the (same) bo's caching, so the deferred
	 * caching range is consistent here; flush it before committing, exactly
	 * like the caching-consistent path in ttm_pool_page_allocated().
	 */
	r = ttm_pool_apply_caching(alloc);
	if (r)
		return r;

	/*
	 * The borrowed chunk's page pointers (consecutive struct pages of one
	 * compound allocation) and dma addresses already sit contiguously in
	 * the old tt at @off. Copy the whole run with memcpy() instead of the
	 * per-page increment loop in ttm_pool_allocated_page_commit(): for a
	 * large defrag the borrowed pages dominate the new tt, so this turns
	 * the populate fill from O(num_pages) individual stores into a handful
	 * of bulk copies.
	 */
	ttm_pool_account_chunk(alloc, nr);
	memcpy(alloc->pages, &old_tt->pages[off], nr * sizeof(*alloc->pages));
	alloc->pages += nr;
	alloc->remaining_pages -= nr;

	if (alloc->dma_addr) {
		memcpy(alloc->dma_addr, &old_tt->dma_address[off],
		       nr * sizeof(*alloc->dma_addr));
		alloc->dma_addr += nr;
	}

	alloc->caching_divide = alloc->pages;

	return 0;
}

static int ttm_pool_harvest_remaining(struct ttm_pool *pool,
				      struct ttm_tt *old_tt, pgoff_t off,
				      pgoff_t *cursor,
				      struct ttm_pool_alloc_state *alloc,
				      bool *suboptimal)
{
	unsigned int beneficial = ttm_pool_beneficial_order(pool);
	pgoff_t bnr = 1UL << beneficial;
	pgoff_t num_pages = off + alloc->remaining_pages;

	/*
	 * @off is always an old-tt chunk head here, never a tail page. This
	 * holds because:
	 *  - Old chunks are self-aligned: the order walk in __ttm_pool_alloc()
	 *    is non-increasing and starts at an order the current offset is
	 *    aligned to, so an order-k chunk sits at a 2^k-aligned offset.
	 *  - Fresh defrag allocations are only made where the old chunk is
	 *    below the beneficial order, at an order >= the beneficial order
	 *    and aligned to it, so they cover whole old chunks and never stop
	 *    in the middle of one; old chunks at or above the beneficial order
	 *    are always harvested whole by ttm_pool_iter_reuse_old().
	 * ttm_pool_defrag_old_order() verifies this against @cursor and fails
	 * the move rather than ever borrowing a tail page.
	 */
	while (alloc->remaining_pages) {
		int order = ttm_pool_defrag_old_order(pool, old_tt, off,
						      cursor);
		pgoff_t nr;
		int r;

		if (order < 0)
			return order;
		nr = 1UL << order;

		/*
		 * Only report a sub-optimal backing when a chunk we cannot
		 * upgrade (out of budget/prealloc) sits in a beneficial-order
		 * aligned region that fully fits in the tt: that region could
		 * have been upgraded with more budget. A chunk below the
		 * beneficial order is expected for the unaligned tail (the last
		 * partial beneficial-order region) and for already beneficial-
		 * order harvests - neither leaves real defrag work, so they must
		 * not flag the tt for re-queue.
		 */
		if (suboptimal && beneficial && order < beneficial &&
		    round_down(off, bnr) + bnr <= num_pages)
			*suboptimal = true;

		r = ttm_pool_harvest_page(old_tt, order, off, alloc);
		if (r)
			return r;

		off += nr;
	}

	return 0;
}

unsigned int ttm_pool_prealloc_order(struct ttm_pool *pool)
{
	return ttm_pool_beneficial_order(pool);
}
EXPORT_SYMBOL(ttm_pool_prealloc_order);

/*
 * Build the gfp flags used for the high-order, possibly reclaiming, beneficial
 * order page allocations, matching the in-line defrag alloc path.
 */
static gfp_t ttm_pool_prealloc_gfp(struct ttm_pool *pool)
{
	gfp_t gfp = GFP_USER;

	/*
	 * No highmem: prealloc applies caching in bulk via set_pages_array_*()
	 * on the kernel mapping, so the pages must be permanently mapped.
	 */
	if (ttm_pool_uses_dma32(pool))
		gfp |= GFP_DMA32;

	return gfp;
}

/*
 * Apply a tt's cpu-caching to a batch of freshly system-allocated (write-back)
 * prealloc pages in one shot. @cpages is an unpacked array of @ncpages
 * individual 4K pages (the constituent pages of the mixed-order chunks, expanded
 * so set_pages_array_*() sees one entry per page), since the packed prealloc bag
 * holds multi-order chunks. Prealloc pages are never highmem (see
 * ttm_pool_prealloc_gfp), so their kernel mapping is valid. No-op for cached
 * pages and on non-x86. Returns non-zero if the caching change failed (the
 * caller drops the whole bag and falls back to in-line allocation).
 */
static int ttm_pool_prealloc_apply_caching(enum ttm_caching caching,
					   struct page **cpages,
					   unsigned int ncpages)
{
#ifdef CONFIG_X86
	if (!ncpages)
		return 0;

	switch (caching) {
	case ttm_cached:
		break;
	case ttm_write_combined:
		return set_pages_array_wc(cpages, ncpages);
	case ttm_uncached:
		return set_pages_array_uc(cpages, ncpages);
	}
#endif
	return 0;
}

/* Expand an @order chunk into its constituent 4K pages for bulk caching. */
static void ttm_pool_prealloc_stage_caching(struct page **cpages,
					    unsigned int *ncpages,
					    struct page *p, unsigned int order)
{
	unsigned int i, nr = 1u << order;

	for (i = 0; i < nr; i++)
		cpages[(*ncpages)++] = p + i;
}

/**
 * ttm_pool_prealloc_fill() - Preallocate beneficial-order pages outside any lock
 * @pool: The pool to allocate from.
 * @tt_caching: The requested cpu-caching for the pages allocated.
 * @pp: Prealloc bag to fill; @pp->order is set to the beneficial order.
 * @count: Number of beneficial-order chunks to attempt.
 *
 * Allocate up to @count beneficial-order chunks, parking them in @pp for a
 * later __ttm_pool_alloc() defrag move to consume under the dma-resv lock. May
 * sleep/reclaim freely as it runs unlocked. A short fill is fine: once the bag
 * is drained the move harvests the remainder of the old tt as-is (never
 * allocating in-line under the lock) and leaves the tt flagged for a later
 * pass. A move that ends up allocating no chunk at all fails with -ENOMEM.
 * DMA-alloc pools are not supported (count stays 0). Returns 0 (release with
 * ttm_pool_prealloc_fini()).
 */
int ttm_pool_prealloc_fill(struct ttm_pool *pool, enum ttm_caching tt_caching,
			   struct ttm_pool_prealloc *pp, unsigned int count)
{
	unsigned int order = ttm_pool_beneficial_order(pool);
	gfp_t gfp = ttm_pool_prealloc_gfp(pool);
	struct page **cpages = NULL;
	unsigned int ncpages = 0;
	int r;

	pp->pages = NULL;
	pp->order = order;
	pp->caching = tt_caching;
	pp->count = 0;
	pp->used = 0;
	pp->full = false;

	/* Nothing to gain without a beneficial order or for DMA-alloc pools. */
	if (!order || !count || ttm_pool_uses_dma_alloc(pool))
		return 0;

	pp->pages = kvzalloc_objs(*pp->pages, count);
	if (!pp->pages)
		return 0;

	/*
	 * Every chunk is a fresh write-back system page of @order that needs a
	 * caching change; collect their constituent pages into an unpacked
	 * scratch array and issue a single set_pages_array_*() after the fill.
	 * Cached tts need no change (and non-x86 handles caching at map time).
	 */
	if (IS_ENABLED(CONFIG_X86) && tt_caching != ttm_cached) {
		cpages = kvzalloc_objs(*cpages, (size_t)count << order);
		if (!cpages) {
			kvfree(pp->pages);
			pp->pages = NULL;
			return 0;
		}
	}

	while (pp->count < count) {
		struct page *p = ttm_pool_alloc_page(pool, gfp, order, false);

		if (!p)
			break;

		pp->pages[pp->count++] = p;
		if (cpages)
			ttm_pool_prealloc_stage_caching(cpages, &ncpages, p,
							order);
	}

	/*
	 * Apply the requested caching to every collected page in one shot. On
	 * failure the pages' caching is indeterminate, so drop the whole bag
	 * (freeing restores write-back) and let the consumer allocate in-line.
	 */
	r = ttm_pool_prealloc_apply_caching(tt_caching, cpages, ncpages);
	kvfree(cpages);
	if (r) {
		unsigned int i;

		for (i = 0; i < pp->count; i++)
			ttm_pool_free_page(pool, tt_caching, order,
					   pp->pages[i], false);
		pp->count = 0;
	}

	return 0;
}
EXPORT_SYMBOL(ttm_pool_prealloc_fill);

/*
 * Acquire a single *@order chunk, trying a same-order pool page first (already
 * carries @caching) then a fresh system allocation (write-back). Runs unlocked.
 * When @beneficial_reclaim_backoff is set, higher-order system allocations skip
 * aggressive reclaim/compaction (see ttm_pool_alloc_page()).
 *
 * A fresh system page is write-back and needs the tt's caching applied later in
 * bulk; *@need_caching is set true for it and false for a (pre-cached) pool
 * page.
 *
 * On a genuine failure *@order is left untouched (the caller lowers it by one
 * and retries). Fault injection instead pretends allocation at (or above) the
 * beneficial order failed and lowers *@order to the beneficial order, so the
 * caller's next attempt lands below it - mirroring the in-line acquire path's
 * fail_beneficial jump and exercising the beneficial_order_failed tracking
 * without driving the system into real fragmentation.
 *
 * @pool_miss is a bitmask of orders whose pool type was found empty earlier in
 * this fill; those orders skip the pool probe, as ttm_pool_type_take() takes
 * the list_lru lock even on an empty list (mirrors the in-line acquire path's
 * allow_pools). A miss here sets the order's bit.
 *
 * Returns NULL if no page of *@order could be obtained.
 */
static struct page *ttm_pool_take_page(struct ttm_pool *pool,
				       enum ttm_caching caching,
				       unsigned int *order, gfp_t gfp,
				       bool *need_caching,
				       unsigned long *pool_miss,
				       bool beneficial_reclaim_backoff)
{
	unsigned int beneficial = ttm_pool_beneficial_order(pool);
	struct ttm_pool_type *pt;
	struct page *p;

	*need_caching = false;

	if (IS_ENABLED(CONFIG_FAULT_INJECTION) && beneficial &&
	    *order >= beneficial &&
	    should_fail(&beneficial_order_fault_inject, 1)) {
		*order = beneficial;
		return NULL;
	}

	pt = ttm_pool_select_type(pool, caching, *order);
	if (pt && !(*pool_miss & BIT(*order))) {
		p = ttm_pool_type_take(pt, ttm_pool_nid(pool));
		if (p)
			return p;	/* pool page already carries @caching */
		*pool_miss |= BIT(*order);
	}

	p = ttm_pool_alloc_page(pool, gfp, *order, beneficial_reclaim_backoff);
	if (!p)
		return NULL;

	/* Fresh system page is write-back; caller applies @caching in bulk. */
	*need_caching = true;
	return p;
}

/**
 * ttm_pool_prealloc_fill_full() - Preallocate a whole tt's backing outside any
 * lock
 * @pool: The pool to allocate from.
 * @tt_caching: The requested cpu-caching for the pages allocated.
 * @pp: Prealloc bag to fill; marked @full and tiled with mixed-order chunks.
 * @num_pages: Number of 4K pages the tt needs backed.
 * @beneficial_reclaim_backoff: Do not perform aggressive reclaim at the
 * beneficial order.
 *
 * Unlike ttm_pool_prealloc_fill() (which parks a bag of interchangeable
 * beneficial-order defrag chunks), this allocates the ENTIRE backing for a tt
 * of @num_pages pages up front, at whatever mix of orders is available (pool
 * pages included), so that the subsequent __ttm_pool_alloc() under the dma-resv
 * lock merely installs the pages without stalling in reclaim/compaction. The
 * chunk orders mirror the in-line allocator's order walk; each chunk's order is
 * recorded on the page itself and read back at consume time.
 *
 * May sleep/reclaim freely as it runs unlocked. When
 * @beneficial_reclaim_backoff is set, higher-order chunks are taken without
 * aggressive reclaim/compaction: the caller relies on a background
 * defragmenter to upgrade to beneficial-order pages in place later, so there
 * is no need to stall the user context reclaiming for contiguity here. A short
 * fill is fine: the pool falls back to in-line allocation for the shortfall.
 * DMA-alloc pools are not supported (the bag stays empty). Returns 0 (release
 * with ttm_pool_prealloc_fini()).
 */
int ttm_pool_prealloc_fill_full(struct ttm_pool *pool,
				enum ttm_caching tt_caching,
				struct ttm_pool_prealloc *pp,
				unsigned int num_pages,
				bool beneficial_reclaim_backoff)
{
	gfp_t gfp = ttm_pool_prealloc_gfp(pool) | __GFP_ZERO |
		__GFP_RETRY_MAYFAIL | __GFP_NOWARN;
	unsigned int highest = MAX_PAGE_ORDER;
	unsigned int remaining = num_pages;
	struct page **cpages = NULL;
	unsigned int ncpages = 0;
	unsigned long pool_miss = 0;
	int r;

	BUILD_BUG_ON(MAX_PAGE_ORDER >= BITS_PER_LONG);

	pp->pages = NULL;
	pp->order = 0;
	pp->caching = tt_caching;
	pp->count = 0;
	pp->used = 0;
	pp->full = true;

	/* Caching is applied on the kernel mapping, so DMA-alloc is unsupported. */
	if (!num_pages || ttm_pool_uses_dma_alloc(pool))
		return 0;

	/* Worst case is one order-0 chunk per page. */
	pp->pages = kvzalloc_objs(*pp->pages, num_pages);
	if (!pp->pages)
		return 0;

	/*
	 * Fresh write-back chunks get their caching changed in a single
	 * set_pages_array_*() after the fill; collect their constituent pages
	 * into an unpacked scratch array (one entry per 4K page) since the
	 * packed bag holds mixed-order chunks. Cached tts and pool pages need
	 * no change (and non-x86 handles caching at map time).
	 */
	if (IS_ENABLED(CONFIG_X86) && tt_caching != ttm_cached) {
		cpages = kvzalloc_objs(*cpages, num_pages);
		if (!cpages) {
			kvfree(pp->pages);
			pp->pages = NULL;
			return 0;
		}
	}

	while (remaining) {
		unsigned int order = min_t(unsigned int, highest,
					   __fls(remaining));
		bool need_caching;
		struct page *p;

		for (;;) {
			p = ttm_pool_take_page(pool, tt_caching, &order, gfp,
					       &need_caching, &pool_miss,
					       beneficial_reclaim_backoff);
			if (p)
				break;
			if (!order)
				goto apply_caching;	/* short fill */
			/*
			 * Genuine failure: retry one order down. A fault
			 * injection lowered @order to the beneficial order
			 * above, so this drops it below - landing on a
			 * sub-optimal (defrag-worthy) chunk.
			 */
			order--;
		}

		pp->pages[pp->count++] = p;
		if (cpages && need_caching)
			ttm_pool_prealloc_stage_caching(cpages, &ncpages, p,
							order);
		remaining -= 1u << order;
		highest = order;
	}

apply_caching:
	/*
	 * Apply the requested caching to every collected page in one shot. On
	 * failure the pages' caching is indeterminate, so drop the whole bag
	 * (freeing restores write-back) and let the consumer allocate in-line.
	 */
	r = ttm_pool_prealloc_apply_caching(tt_caching, cpages, ncpages);
	kvfree(cpages);
	if (r) {
		unsigned int i;

		for (i = 0; i < pp->count; i++) {
			struct page *p = pp->pages[i];

			ttm_pool_free_page(pool, tt_caching,
					   ttm_pool_page_order_nodma(p), p,
					   false);
		}
		pp->count = 0;
	}

	return 0;
}
EXPORT_SYMBOL(ttm_pool_prealloc_fill_full);

/**
 * ttm_pool_prealloc_fini() - Release unconsumed preallocated pages
 * @pool: The pool the pages came from.
 * @pp: Prealloc bag to drain. Consumed pages (< @used) are now owned by the tt.
 */
void ttm_pool_prealloc_fini(struct ttm_pool *pool, struct ttm_pool_prealloc *pp)
{
	unsigned int i;

	for (i = pp->used; i < pp->count; ++i) {
		struct page *p = pp->pages[i];
		unsigned int order = pp->full ?
			ttm_pool_page_order_nodma(p) : pp->order;

		ttm_pool_free_page(pool, pp->caching, order, p, false);
	}
	kvfree(pp->pages);
	pp->pages = NULL;
	pp->count = 0;
	pp->used = 0;
}
EXPORT_SYMBOL(ttm_pool_prealloc_fini);

/**
 * enum ttm_pool_iter_action - Outcome of a per-order allocation phase
 * @TTM_POOL_ITER_FILL: A page (@it->p) was acquired; proceed to fill it in.
 * @TTM_POOL_ITER_RETRY: Loop state was adjusted (e.g. order lowered or a chunk
 *	harvested); re-enter the loop body for the next order.
 * @TTM_POOL_ITER_STOP: The allocation is complete; stop the loop.
 *
 * Phase helpers return one of these (>= 0) on success, or a negative errno on
 * failure (the caller then unwinds via error_free_all).
 */
enum ttm_pool_iter_action {
	TTM_POOL_ITER_FILL,
	TTM_POOL_ITER_RETRY,
	TTM_POOL_ITER_STOP,
};

/*
 * struct ttm_pool_alloc_iter - Working state for the __ttm_pool_alloc() loop
 *
 * Bundles the immutable inputs and the mutable per-order state that the
 * allocation phase helpers share, so the main loop reads as a short sequence
 * of named phases rather than one deeply nested block.
 */
struct ttm_pool_alloc_iter {
	/* Immutable for the duration of the allocation. */
	struct ttm_pool *pool;
	struct ttm_tt *tt;
	const struct ttm_operation_ctx *ctx;
	struct ttm_pool_alloc_state *alloc;
	struct ttm_tt *defrag_old_tt;
	struct ttm_pool_prealloc *prealloc;
	unsigned int beneficial_order;
	gfp_t gfp_flags;
	bool defrag_capped;

	/* Mutated as the loop walks the orders. */
	unsigned int order;
	enum ttm_caching page_caching;
	bool allow_pools;
	bool fail_beneficial;
	unsigned int alloc_count;
	pgoff_t old_cursor;
	struct page *p;
};

/*
 * Defrag move budget exhausted, or the out-of-lock prealloc bag ran dry: the
 * upgrade can make no further progress this pass. Snapshot @defrag_capped is
 * set only when a byte budget was in force at entry.
 */
static bool ttm_pool_iter_defrag_exhausted(const struct ttm_pool_alloc_iter *it)
{
	const struct ttm_pool_prealloc *pp = it->prealloc;

	if (!it->defrag_old_tt)
		return false;
	if (it->defrag_capped && it->alloc->defrag_bytes_remaining <= 0)
		return true;

	return pp && pp->used >= pp->count;
}

/*
 * Complete the new tt by harvesting the rest of the old tt as-is (borrowing its
 * pages, including any still below beneficial order). Never fall back to in-lock
 * reclaim for the shortfall - that would reintroduce the stall we preallocated
 * to avoid. Only re-queue (flag) the tt when the harvested remainder is
 * genuinely sub-optimal; if every remaining old chunk was already at beneficial
 * order the move fully upgraded the object.
 */
static int ttm_pool_iter_harvest_rest(struct ttm_pool_alloc_iter *it)
{
	pgoff_t off = it->tt->num_pages - it->alloc->remaining_pages;
	bool suboptimal = false;
	int r;

	r = ttm_pool_harvest_remaining(it->pool, it->defrag_old_tt, off,
				       &it->old_cursor, it->alloc, &suboptimal);
	if (r)
		return r;

	if (suboptimal)
		it->tt->page_flags |= TTM_TT_FLAG_BENEFICIAL_ORDER_FAILED;

	return 0;
}

/*
 * Defrag move: reuse an already beneficial-order chunk from the old tt at this
 * offset rather than reallocating it. Harvest whatever order the old chunk has
 * (>= beneficial order), which may exceed the order the new tt would otherwise
 * pick. An order below beneficial_order is only reused for the unaligned tail
 * (where there is no benefit to reallocating). Only borrows the pages; the alloc
 * unwind path can drop them again.
 *
 * Returns TTM_POOL_ITER_RETRY when a chunk was harvested, TTM_POOL_ITER_FILL to
 * fall back to a fresh allocation, or a negative errno.
 */
static int ttm_pool_iter_reuse_old(struct ttm_pool_alloc_iter *it)
{
	int harvest_order;
	pgoff_t off;
	int r;

	if (!it->defrag_old_tt || !it->beneficial_order)
		return TTM_POOL_ITER_FILL;

	off = it->tt->num_pages - it->alloc->remaining_pages;
	harvest_order = ttm_pool_defrag_old_order(it->pool, it->defrag_old_tt,
						  off, &it->old_cursor);
	if (harvest_order < 0)
		return harvest_order;

	if (harvest_order < it->beneficial_order &&
	    it->order >= it->beneficial_order)
		return TTM_POOL_ITER_FILL;

	it->order = harvest_order;
	r = ttm_pool_harvest_page(it->defrag_old_tt, it->order, off,
				  it->alloc);
	if (r)
		return r;

	it->page_caching = it->tt->caching;
	it->allow_pools = true;

	return TTM_POOL_ITER_RETRY;
}

/*
 * Acquire a single page for the current order, leaving it in @it->p (NULL on
 * failure). Tries, in order: a chunk from a full out-of-lock prealloc (populate
 * of the whole tt), a beneficial-order page preallocated outside the dma-resv
 * lock (defrag), a same-order pool page, then a fresh system allocation. Fault
 * injection can force the beneficial-order paths to "fail".
 */
static void ttm_pool_iter_acquire_page(struct ttm_pool_alloc_iter *it)
{
	struct ttm_pool_prealloc *pp = it->prealloc;
	struct ttm_pool_type *pt;

	it->p = NULL;

	/*
	 * Full prealloc: the entire backing was allocated (pool + system, at
	 * mixed orders) outside the dma-resv lock. Install the next chunk as-is,
	 * taking its order from the page. Allocates in-line once the
	 * best-effort bag is drained.
	 */
	if (pp && pp->full && pp->used < pp->count) {
		it->fail_beneficial = false;
		it->p = pp->pages[pp->used++];
		it->order = ttm_pool_page_order_nodma(it->p);
		it->page_caching = it->tt->caching;

		/*
		 * The full prealloc tiles at whatever orders were available
		 * without stalling in reclaim. A sub-beneficial chunk only
		 * means a sub-optimal backing (defrag-worthy) when it sits in a
		 * beneficial-order aligned region that fully fits in the tt -
		 * that region could have been a beneficial-order page. A low
		 * order in the unaligned trailing tail is expected and must not
		 * flag the tt (mirrors ttm_pool_harvest_remaining()).
		 */
		if (it->beneficial_order && it->order < it->beneficial_order) {
			pgoff_t bnr = 1UL << it->beneficial_order;
			pgoff_t off = it->tt->num_pages -
				      it->alloc->remaining_pages;

			if (round_down(off, bnr) + bnr <= it->tt->num_pages)
				it->tt->page_flags |=
					TTM_TT_FLAG_BENEFICIAL_ORDER_FAILED;
		}
		return;
	}

	/*
	 * Fault injection: pretend allocation at (or above) the device's
	 * beneficial order failed, forcing a sub-optimal backing. Exercises the
	 * beneficial_order_failed tracking and the driver defrag path without
	 * driving the system into real fragmentation.
	 */
	it->fail_beneficial = IS_ENABLED(CONFIG_FAULT_INJECTION) &&
		it->beneficial_order && it->order >= it->beneficial_order &&
		should_fail(&beneficial_order_fault_inject, 1);

	/*
	 * Defrag move: consume a beneficial-order page preallocated outside the
	 * dma-resv lock instead of allocating one in-line (which may stall in
	 * reclaim/compaction). Allocates in-line once the bag is empty.
	 */
	if (pp && !it->fail_beneficial && it->order >= it->beneficial_order &&
	    pp->used < pp->count) {
		it->order = it->beneficial_order;
		it->p = pp->pages[pp->used++];
		it->page_caching = it->tt->caching;
	}

	pt = ttm_pool_select_type(it->pool, it->page_caching, it->order);
	if (!it->p && pt && it->allow_pools && !it->fail_beneficial)
		it->p = ttm_pool_type_take(pt, ttm_pool_nid(it->pool));

	/*
	 * If that fails or previously failed, allocate from system. Note that
	 * this also disallows additional pool allocations using write-back
	 * cached pools of the same order.
	 */
	if (!it->p && !it->fail_beneficial) {
		it->page_caching = ttm_cached;
		it->allow_pools = false;
		it->p = ttm_pool_alloc_page(it->pool, it->gfp_flags, it->order,
					    it->ctx->beneficial_reclaim_backoff);
	}
}

/*
 * The current order could not be satisfied. Lower it and retry, recording a
 * sub-optimal backing (so the driver can later re-defrag) when we drop below
 * the beneficial order. For a defrag move that has already made partial
 * progress, harvest the remaining old pages and stop instead.
 *
 * Returns TTM_POOL_ITER_RETRY, TTM_POOL_ITER_STOP, or a negative errno.
 */
static int ttm_pool_iter_lower_order(struct ttm_pool_alloc_iter *it)
{
	bool at_beneficial = it->beneficial_order &&
			     it->order == it->beneficial_order;

	if (!it->order)
		return -ENOMEM;

	if (it->fail_beneficial || at_beneficial) {
		it->tt->page_flags |= TTM_TT_FLAG_BENEFICIAL_ORDER_FAILED;

		if (it->alloc_count && it->defrag_old_tt) {
			pgoff_t off = it->tt->num_pages -
				      it->alloc->remaining_pages;
			int r;

			r = ttm_pool_harvest_remaining(it->pool,
						       it->defrag_old_tt, off,
						       &it->old_cursor,
						       it->alloc, NULL);
			if (r)
				return r;

			return TTM_POOL_ITER_STOP;
		} else if (it->defrag_old_tt) {
			/*
			 * If we are defragmenting, we only want
			 * beneficial_order, so any failure is treated as
			 * -ENOMEM.
			 */
			return -ENOMEM;
		}
	}

	if (it->fail_beneficial)
		it->order = it->beneficial_order - 1;
	else
		it->order--;
	it->page_caching = it->tt->caching;
	it->allow_pools = true;

	return TTM_POOL_ITER_RETRY;
}

static int __ttm_pool_alloc(struct ttm_pool *pool, struct ttm_tt *tt,
			    const struct ttm_operation_ctx *ctx,
			    struct ttm_pool_alloc_state *alloc,
			    struct ttm_pool_tt_restore *restore)
{
	struct ttm_pool_alloc_iter it = {
		.pool = pool,
		.tt = tt,
		.ctx = ctx,
		.alloc = alloc,
		.defrag_old_tt = restore ? NULL : ctx->defrag_old_tt,
		.prealloc = restore ? NULL : ctx->prealloc,
		.beneficial_order = ttm_pool_beneficial_order(pool),
		.page_caching = tt->caching,
		.allow_pools = true,
	};
	pgoff_t off = tt->num_pages - alloc->remaining_pages;
	unsigned int start_order = MAX_PAGE_ORDER;
	gfp_t gfp_flags = GFP_USER;
	pgoff_t caching_divide;
	int r;

	WARN_ON(!alloc->remaining_pages || ttm_tt_is_populated(tt));
	WARN_ON(alloc->dma_addr && !pool->dev);

	if (tt->page_flags & TTM_TT_FLAG_ZERO_ALLOC)
		gfp_flags |= __GFP_ZERO;

	if (ctx->gfp_retry_mayfail)
		gfp_flags |= __GFP_RETRY_MAYFAIL | __GFP_NOWARN;

	if (ttm_pool_uses_dma32(pool))
		gfp_flags |= GFP_DMA32;
	else
		gfp_flags |= GFP_HIGHUSER;

	it.gfp_flags = gfp_flags;
	it.defrag_capped = it.defrag_old_tt && alloc->defrag_bytes_remaining > 0;

	/*
	 * Keep chunks self-aligned (an order-k chunk at a 2^k-aligned offset):
	 * the order walk below is non-increasing, so that holds as long as it
	 * starts at an order @off is aligned to. @off is only non-zero when
	 * resuming an interrupted restore, which would otherwise restart at
	 * MAX_PAGE_ORDER and could place a large chunk at an unaligned offset.
	 * Defrag relies on this to borrow whole old chunks.
	 */
	if (off)
		start_order = min_t(unsigned int, start_order, __ffs(off));

	for (it.order = ttm_pool_alloc_find_order(start_order, alloc);
	     alloc->remaining_pages;
	     it.order = ttm_pool_alloc_find_order(it.order, alloc)) {
		/*
		 * Out of defrag budget/prealloc: harvest the rest of the old tt
		 * as-is and stop (the tt is re-queued if the remainder is still
		 * sub-optimal).
		 */
		if (ttm_pool_iter_defrag_exhausted(&it)) {
			r = ttm_pool_iter_harvest_rest(&it);
			if (r)
				goto error_free_all;
			break;
		}

		/* Reuse an already beneficial-order chunk from the old tt. */
		r = ttm_pool_iter_reuse_old(&it);
		if (r < 0)
			goto error_free_all;
		if (r == TTM_POOL_ITER_RETRY)
			continue;

		/* Acquire a page (prealloc / pool / system) for this order. */
		ttm_pool_iter_acquire_page(&it);
		if (!it.p) {
			r = ttm_pool_iter_lower_order(&it);
			if (r < 0)
				goto error_free_all;
			if (r == TTM_POOL_ITER_RETRY)
				continue;
			break;	/* TTM_POOL_ITER_STOP */
		}

		r = ttm_pool_page_allocated(pool, it.order, it.p,
					    it.page_caching, alloc, restore);
		if (r)
			goto error_free_page;

		if (ttm_pool_restore_valid(restore)) {
			r = ttm_pool_restore_commit(restore, tt->backup, ctx,
						    alloc);
			if (r)
				goto error_free_all;
		}

		/*
		 * Charge a newly (re)allocated chunk against the defrag move
		 * budget. Harvested chunks borrow the old tt's pages for free
		 * and never reach here.
		 */
		if (it.defrag_capped)
			alloc->defrag_bytes_remaining -=
				(s64)(1UL << it.order) << PAGE_SHIFT;

		it.alloc_count++;
	}

	/*
	 * A defrag move that (re)allocated nothing - e.g. an empty or
	 * unconsumable prealloc bag - would merely re-borrow the whole old tt.
	 * Fail it rather than commit a zero-progress move that still unmaps
	 * user mappings and triggers driver move/rebind work.
	 */
	if (it.defrag_old_tt && !it.alloc_count) {
		r = -ENOMEM;
		goto error_free_all;
	}

	r = ttm_pool_apply_caching(alloc);
	if (r)
		goto error_free_all;

	kfree(tt->restore);
	tt->restore = NULL;

	return 0;

error_free_page:
	ttm_pool_free_page(pool, it.page_caching, it.order, it.p, false);

error_free_all:
	if (tt->restore)
		return r;

	/*
	 * Drop any pages borrowed from the old tt during a defrag move: they are
	 * still owned by the old tt and must not be freed here.
	 */
	ttm_tt_defrag_disown_borrowed(tt, it.defrag_old_tt);

	caching_divide = alloc->caching_divide - tt->pages;
	ttm_pool_free_range(pool, tt, tt->caching, 0, caching_divide);
	ttm_pool_free_range(pool, tt, ttm_cached, caching_divide,
			    tt->num_pages - alloc->remaining_pages);

	return r;
}

/**
 * ttm_pool_alloc - Fill a ttm_tt object
 *
 * @pool: ttm_pool to use
 * @tt: ttm_tt object to fill
 * @ctx: operation context
 *
 * Fill the ttm_tt object with pages and also make sure to DMA map them when
 * necessary.
 *
 * Returns: 0 on successe, negative error code otherwise.
 */
int ttm_pool_alloc(struct ttm_pool *pool, struct ttm_tt *tt,
		   struct ttm_operation_ctx *ctx)
{
	struct ttm_pool_alloc_state alloc;
	int ret;

	if (WARN_ON(ttm_tt_is_backed_up(tt)) ||
	    WARN_ON(ctx->defrag_bytes_remaining < 0) ||
	    WARN_ON(ctx->prealloc && ctx->prealloc->caching != tt->caching))
		return -EINVAL;

	tt->page_flags &= ~TTM_TT_FLAG_BENEFICIAL_ORDER_FAILED;
	ttm_pool_alloc_state_init(pool, tt, &alloc);
	alloc.defrag_bytes_remaining = ctx->defrag_bytes_remaining;

	ret = __ttm_pool_alloc(pool, tt, ctx, &alloc, NULL);

	/* Report the unused defrag budget back to the caller. */
	ctx->defrag_bytes_remaining = alloc.defrag_bytes_remaining;

	if (!ret)
		tt->nr_suboptimal_pages = alloc.nr_suboptimal_pages;

	return ret;
}
EXPORT_SYMBOL(ttm_pool_alloc);

/**
 * ttm_pool_restore_and_alloc - Fill a ttm_tt, restoring previously backed-up
 * content.
 *
 * @pool: ttm_pool to use
 * @tt: ttm_tt object to fill
 * @ctx: operation context
 *
 * Fill the ttm_tt object with pages and also make sure to DMA map them when
 * necessary. Read in backed-up content.
 *
 * Returns: 0 on successe, negative error code otherwise.
 */
int ttm_pool_restore_and_alloc(struct ttm_pool *pool, struct ttm_tt *tt,
			       const struct ttm_operation_ctx *ctx)
{
	struct ttm_pool_tt_restore *restore = tt->restore;
	struct ttm_pool_alloc_state alloc;
	int ret;

	if (WARN_ON(!ttm_tt_is_backed_up(tt)))
		return -EINVAL;

	if (!restore) {
		gfp_t gfp = GFP_KERNEL | __GFP_NOWARN;

		tt->page_flags &= ~TTM_TT_FLAG_BENEFICIAL_ORDER_FAILED;
		ttm_pool_alloc_state_init(pool, tt, &alloc);
		if (ctx->gfp_retry_mayfail)
			gfp |= __GFP_RETRY_MAYFAIL;

		restore = kzalloc_obj(*restore, gfp);
		if (!restore)
			return -ENOMEM;

		restore->snapshot_alloc = alloc;
		restore->pool = pool;
		restore->restored_pages = 1;

		tt->restore = restore;
	} else {
		alloc = restore->snapshot_alloc;

		/*
		 * An interrupted pass may have flagged a lower-order chunk that
		 * was never committed; resync the flag with the snapshot, the
		 * resumed pass re-flags if it falls back again.
		 */
		if (!alloc.nr_suboptimal_pages)
			tt->page_flags &= ~TTM_TT_FLAG_BENEFICIAL_ORDER_FAILED;

		if (ttm_pool_restore_valid(restore)) {
			ret = ttm_pool_restore_commit(restore, tt->backup,
						      ctx, &alloc);

			if (ret)
				return ret;
		}
		if (!alloc.remaining_pages) {
			ret = ttm_pool_apply_caching(&alloc);
			if (ret)
				return ret;

			kfree(tt->restore);
			tt->restore = NULL;

			tt->nr_suboptimal_pages = alloc.nr_suboptimal_pages;
			return 0;
		}
	}

	ret = __ttm_pool_alloc(pool, tt, ctx, &alloc, restore);
	if (!ret)
		tt->nr_suboptimal_pages = alloc.nr_suboptimal_pages;

	return ret;
}

/**
 * ttm_pool_free - Free the backing pages from a ttm_tt object
 *
 * @pool: Pool to give pages back to.
 * @tt: ttm_tt object to unpopulate
 *
 * Give the packing pages back to a pool or free them
 */
void ttm_pool_free(struct ttm_pool *pool, struct ttm_tt *tt)
{
	int nid = ttm_pool_nid(pool);

	ttm_pool_free_range(pool, tt, tt->caching, 0, tt->num_pages);

	while (atomic_long_read(&allocated_pages[nid]) > pool_node_limit[nid]) {
		unsigned long diff = atomic_long_read(&allocated_pages[nid]) - pool_node_limit[nid];
		ttm_pool_shrink(nid, diff);
	}
}
EXPORT_SYMBOL(ttm_pool_free);

/**
 * ttm_pool_drop_backed_up() - Release content of a swapped-out struct ttm_tt
 * @tt: The struct ttm_tt.
 *
 * Release handles with associated content or any remaining pages of
 * a backed-up struct ttm_tt.
 */
void ttm_pool_drop_backed_up(struct ttm_tt *tt)
{
	struct ttm_pool_tt_restore *restore;
	pgoff_t start_page = 0;

	WARN_ON(!ttm_tt_is_backed_up(tt));

	restore = tt->restore;

	/*
	 * Unmap and free any uncommitted restore page.
	 * any tt page-array backup entries already read back has
	 * been cleared already
	 */
	if (ttm_pool_restore_valid(restore)) {
		dma_addr_t *dma_addr = tt->dma_address ? &restore->first_dma : NULL;

		ttm_pool_unmap_and_free(restore->pool, restore->alloced_page,
					dma_addr, restore->page_caching);
		restore->restored_pages = 1UL << restore->order;
	}

	/*
	 * If a restore is ongoing, part of the tt pages may have a
	 * caching different than writeback.
	 */
	if (restore) {
		pgoff_t mid = restore->snapshot_alloc.caching_divide - tt->pages;

		start_page = restore->alloced_pages;
		WARN_ON(mid > start_page);
		/* Pages that might be dma-mapped and non-cached */
		ttm_pool_free_range(restore->pool, tt, tt->caching,
				    0, mid);
		/* Pages that might be dma-mapped but cached */
		ttm_pool_free_range(restore->pool, tt, ttm_cached,
				    mid, restore->alloced_pages);
		kfree(restore);
		tt->restore = NULL;
	}

	ttm_pool_free_range(NULL, tt, ttm_cached, start_page, tt->num_pages);
}

/**
 * ttm_pool_backup() - Back up or purge a struct ttm_tt
 * @pool: The pool used when allocating the struct ttm_tt.
 * @tt: The struct ttm_tt.
 * @flags: Flags to govern the backup behaviour.
 *
 * Back up or purge a struct ttm_tt. If @purge is true, then
 * all pages will be freed directly to the system rather than to the pool
 * they were allocated from, making the function behave similarly to
 * ttm_pool_free(). If @purge is false the pages will be backed up instead,
 * exchanged for handles.
 * A subsequent call to ttm_pool_restore_and_alloc() will then read back the content and
 * a subsequent call to ttm_pool_drop_backed_up() will drop it.
 * If backup of a page fails for whatever reason, @ttm will still be
 * partially backed up, retaining those pages for which backup fails.
 * In that case, this function can be retried, possibly after freeing up
 * memory resources.
 *
 * Return: Number of pages actually backed up or freed, or negative
 * error code on error.
 */
long ttm_pool_backup(struct ttm_pool *pool, struct ttm_tt *tt,
		     const struct ttm_backup_flags *flags)
{
	struct file *backup = tt->backup;
	struct page *page;
	gfp_t alloc_gfp;
	gfp_t gfp;
	int ret = 0;
	pgoff_t shrunken = 0;
	pgoff_t i, j, num_pages, npages;
	pgoff_t nr_backed;

	if (WARN_ON(ttm_tt_is_backed_up(tt)))
		return -EINVAL;

	if ((!ttm_backup_bytes_avail() && !flags->purge) ||
	    ttm_pool_uses_dma_alloc(pool) || ttm_tt_is_backed_up(tt))
		return -EBUSY;

#ifdef CONFIG_X86
	/* Anything returned to the system needs to be cached. Walk allocations
	 * skipping NULL pages and issue set_pages_array_wb() per contiguous run.
	 */
	if (tt->caching != ttm_cached) {
		pgoff_t run_start = 0, run_count = 0;

		for (i = 0; i < tt->num_pages; i += num_pages) {
			page = tt->pages[i];
			if (unlikely(!page || ttm_backup_page_ptr_is_handle(page))) {
				if (run_count) {
					set_pages_array_wb(&tt->pages[run_start],
							   run_count);
					run_count = 0;
				}
				num_pages = 1;
				continue;
			}
			num_pages = 1UL << ttm_pool_page_order(pool, page);
			if (!run_count)
				run_start = i;
			run_count += num_pages;
		}
		if (run_count)
			set_pages_array_wb(&tt->pages[run_start], run_count);
	}
#endif

	if (tt->dma_address || flags->purge) {
		for (i = 0; i < tt->num_pages; i += num_pages) {
			unsigned int order;

			page = tt->pages[i];
			if (unlikely(!page || ttm_backup_page_ptr_is_handle(page))) {
				num_pages = 1;
				continue;
			}

			order = ttm_pool_page_order(pool, page);
			num_pages = 1UL << order;
			if (tt->dma_address)
				ttm_pool_unmap(pool, tt->dma_address[i],
					       num_pages);
			if (flags->purge) {
				shrunken += num_pages;
				page->private = 0;
				__free_pages_gpu_account(page, order, false);
				memset(tt->pages + i, 0,
				       num_pages * sizeof(*tt->pages));
			}
		}
	}

	if (flags->purge)
		return shrunken;

	if (ttm_pool_uses_dma32(pool))
		gfp = GFP_DMA32;
	else
		gfp = GFP_HIGHUSER;

	alloc_gfp = GFP_KERNEL | __GFP_HIGH | __GFP_NOWARN | __GFP_RETRY_MAYFAIL;

	num_pages = tt->num_pages;

	/* Pretend doing fault injection by shrinking only half of the pages. */
	if (IS_ENABLED(CONFIG_FAULT_INJECTION) && should_fail(&backup_fault_inject, 1))
		num_pages = DIV_ROUND_UP(num_pages, 2);

	for (i = 0; i < num_pages; i += npages) {
		unsigned int order;
		s64 handle;

		npages = 1;
		page = tt->pages[i];
		if (unlikely(!page))
			continue;

		/* Already-handled entry from a previous attempt. */
		if (unlikely(ttm_backup_page_ptr_is_handle(page)))
			continue;

		order = ttm_pool_page_order(pool, page);
		npages = 1UL << order;

		/*
		 * We don't allow dipping kernel reserves for high order backup
		 */
		if (order)
			alloc_gfp |= __GFP_NOMEMALLOC;
		else
			alloc_gfp &= ~__GFP_NOMEMALLOC;

		/*
		 * Back up the compound atomically at its native order. If
		 * fault injection truncated num_pages mid-compound, skip
		 * the partial tail rather than splitting.
		 */
		if (unlikely(i + npages > num_pages))
			break;

		handle = ttm_backup_backup_folio(backup, page_folio(page),
						 order, flags->writeback, i,
						 gfp, alloc_gfp,
						 &nr_backed);
		/*
		 * Zero progress on this compound (whether order 0 or a
		 * high-order compound that failed before backing up even
		 * its first subpage) is unrecoverable: bail out rather than
		 * looping forever with npages == nr_backed == 0 below.
		 */
		if (unlikely(handle < 0 && !nr_backed)) {
			ret = handle;
			break;
		}

		for (j = 0; j < nr_backed; j++)
			tt->pages[i + j] = ttm_backup_handle_to_page_ptr(handle + j);

		shrunken += nr_backed;

		if (unlikely(nr_backed < npages)) {
			/*
			 * Partial OOM backup: split the compound and free the
			 * subpages whose content is now in shmem. Continue the
			 * loop from the first un-backed order-0 page.
			 */
			ttm_pool_split_for_swap(pool, page);
			for (j = 0; j < nr_backed; j++)
				__free_pages_gpu_account(page + j, 0, false);
			npages = nr_backed;
			continue;
		}

		/* Fully backed up: free at native order. */
		page->private = 0;
		__free_pages_gpu_account(page, order, false);
	}

	return shrunken ? shrunken : ret;
}

/**
 * ttm_pool_init - Initialize a pool
 *
 * @pool: the pool to initialize
 * @dev: device for DMA allocations and mappings
 * @nid: NUMA node to use for allocations
 * @alloc_flags: TTM_ALLOCATION_POOL_* flags
 *
 * Initialize the pool and its pool types.
 */
void ttm_pool_init(struct ttm_pool *pool, struct device *dev,
		   int nid, unsigned int alloc_flags)
{
	unsigned int i, j;

	WARN_ON(!dev && ttm_pool_uses_dma_alloc(pool));

	pool->dev = dev;
	pool->nid = nid;
	pool->alloc_flags = alloc_flags;

	for (i = 0; i < TTM_NUM_CACHING_TYPES; ++i) {
		for (j = 0; j < NR_PAGE_ORDERS; ++j) {
			struct ttm_pool_type *pt;

			/* Initialize only pool types which are actually used */
			pt = ttm_pool_select_type(pool, i, j);
			if (pt != &pool->caching[i].orders[j])
				continue;

			ttm_pool_type_init(pt, pool, i, j);
		}
	}
}
EXPORT_SYMBOL(ttm_pool_init);

/**
 * ttm_pool_synchronize_shrinkers - Wait for all running shrinkers to complete.
 *
 * This is useful to guarantee that all shrinker invocations have seen an
 * update, before freeing memory, similar to rcu.
 */
static void ttm_pool_synchronize_shrinkers(void)
{
	down_write(&pool_shrink_rwsem);
	up_write(&pool_shrink_rwsem);
}

/**
 * ttm_pool_fini - Cleanup a pool
 *
 * @pool: the pool to clean up
 *
 * Free all pages in the pool and unregister the types from the global
 * shrinker.
 */
void ttm_pool_fini(struct ttm_pool *pool)
{
	unsigned int i, j;

	for (i = 0; i < TTM_NUM_CACHING_TYPES; ++i) {
		for (j = 0; j < NR_PAGE_ORDERS; ++j) {
			struct ttm_pool_type *pt;

			pt = ttm_pool_select_type(pool, i, j);
			if (pt != &pool->caching[i].orders[j])
				continue;

			ttm_pool_type_fini(pt);
		}
	}

	/* We removed the pool types from the LRU, but we need to also make sure
	 * that no shrinker is concurrently freeing pages from the pool.
	 */
	ttm_pool_synchronize_shrinkers();
}
EXPORT_SYMBOL(ttm_pool_fini);

/* Free average pool number of pages.  */
#define TTM_SHRINKER_BATCH ((1 << (MAX_PAGE_ORDER / 2)) * NR_PAGE_ORDERS)

static unsigned long ttm_pool_shrinker_scan(struct shrinker *shrink,
					    struct shrink_control *sc)
{
	unsigned long num_freed = 0;

	do
		num_freed += ttm_pool_shrink(sc->nid, sc->nr_to_scan);
	while (num_freed < sc->nr_to_scan &&
	       atomic_long_read(&allocated_pages[sc->nid]));

	sc->nr_scanned = num_freed;

	return num_freed ?: SHRINK_STOP;
}

/* Return the number of pages available or SHRINK_EMPTY if we have none */
static unsigned long ttm_pool_shrinker_count(struct shrinker *shrink,
					     struct shrink_control *sc)
{
	unsigned long num_pages = atomic_long_read(&allocated_pages[sc->nid]);

	return num_pages ? num_pages : SHRINK_EMPTY;
}

#ifdef CONFIG_DEBUG_FS
/* Count the number of pages available in a pool_type */
static unsigned int ttm_pool_type_count(struct ttm_pool_type *pt)
{
	return list_lru_count(&pt->pages);
}

/* Print a nice header for the order */
static void ttm_pool_debugfs_header(struct seq_file *m)
{
	unsigned int i;

	seq_puts(m, "\t ");
	for (i = 0; i < NR_PAGE_ORDERS; ++i)
		seq_printf(m, " ---%2u---", i);
	seq_puts(m, "\n");
}

/* Dump information about the different pool types */
static void ttm_pool_debugfs_orders(struct ttm_pool_type *pt,
				    struct seq_file *m)
{
	unsigned int i;

	for (i = 0; i < NR_PAGE_ORDERS; ++i)
		seq_printf(m, " %8u", ttm_pool_type_count(&pt[i]));
	seq_puts(m, "\n");
}

/* Dump the total amount of allocated pages */
static void ttm_pool_debugfs_footer(struct seq_file *m)
{
	int nid;

	for_each_node(nid) {
		seq_printf(m, "\ntotal node%d\t: %8lu of %8lu\n", nid,
			   atomic_long_read(&allocated_pages[nid]), pool_node_limit[nid]);
	}
}

/* Dump the information for the global pools */
static int ttm_pool_debugfs_globals_show(struct seq_file *m, void *data)
{
	ttm_pool_debugfs_header(m);

	spin_lock(&shrinker_lock);
	seq_puts(m, "wc\t:");
	ttm_pool_debugfs_orders(global_write_combined, m);
	seq_puts(m, "uc\t:");
	ttm_pool_debugfs_orders(global_uncached, m);
	seq_puts(m, "wc 32\t:");
	ttm_pool_debugfs_orders(global_dma32_write_combined, m);
	seq_puts(m, "uc 32\t:");
	ttm_pool_debugfs_orders(global_dma32_uncached, m);
	spin_unlock(&shrinker_lock);

	ttm_pool_debugfs_footer(m);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ttm_pool_debugfs_globals);

/**
 * ttm_pool_debugfs - Debugfs dump function for a pool
 *
 * @pool: the pool to dump the information for
 * @m: seq_file to dump to
 *
 * Make a debugfs dump with the per pool and global information.
 */
int ttm_pool_debugfs(struct ttm_pool *pool, struct seq_file *m)
{
	unsigned int i;

	if (!ttm_pool_uses_dma_alloc(pool)) {
		seq_puts(m, "unused\n");
		return 0;
	}

	ttm_pool_debugfs_header(m);

	spin_lock(&shrinker_lock);
	for (i = 0; i < TTM_NUM_CACHING_TYPES; ++i) {
		if (!ttm_pool_select_type(pool, i, 0))
			continue;
		seq_puts(m, "DMA ");
		switch (i) {
		case ttm_cached:
			seq_puts(m, "\t:");
			break;
		case ttm_write_combined:
			seq_puts(m, "wc\t:");
			break;
		case ttm_uncached:
			seq_puts(m, "uc\t:");
			break;
		}
		ttm_pool_debugfs_orders(pool->caching[i].orders, m);
	}
	spin_unlock(&shrinker_lock);

	ttm_pool_debugfs_footer(m);
	return 0;
}
EXPORT_SYMBOL(ttm_pool_debugfs);

/* Test the shrinker functions and dump the result */
static int ttm_pool_debugfs_shrink_show(struct seq_file *m, void *data)
{
	struct shrink_control sc = {
		.gfp_mask = GFP_NOFS,
		.nr_to_scan = TTM_SHRINKER_BATCH,
	};
	unsigned long count, scanned;
	int nid;

	fs_reclaim_acquire(GFP_KERNEL);
	for_each_node(nid) {
		sc.nid = nid;
		count = ttm_pool_shrinker_count(mm_shrinker, &sc);
		scanned = ttm_pool_shrinker_scan(mm_shrinker, &sc);

		/* Convert shrinker API sentinel values to 0 for debugfs output */
		if (count == SHRINK_EMPTY)
			count = 0;
		if (scanned == SHRINK_STOP)
			scanned = 0;

		seq_printf(m, "%d: %lu/%lu\n", nid, count, scanned);
	}
	fs_reclaim_release(GFP_KERNEL);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ttm_pool_debugfs_shrink);

#endif

static inline u64 ttm_get_node_memory_size(int nid)
{
	/*
	 * This is directly using si_meminfo_node implementation as the
	 * function is not exported.
	 */
	int zone_type;
	u64 managed_pages = 0;

	pg_data_t *pgdat = NODE_DATA(nid);

	for (zone_type = 0; zone_type < MAX_NR_ZONES; zone_type++)
		managed_pages +=
			zone_managed_pages(&pgdat->node_zones[zone_type]);
	return managed_pages * PAGE_SIZE;
}

/**
 * ttm_pool_mgr_init - Initialize globals
 *
 * Initialize the global locks and lists for the MM shrinker.
 */
int ttm_pool_mgr_init(void)
{
	unsigned int i;

	int nid;
	for_each_node(nid) {
		if (!page_pool_size) {
			u64 node_size = ttm_get_node_memory_size(nid);
			pool_node_limit[nid] = (node_size >> PAGE_SHIFT) / 2;
		} else {
			pool_node_limit[nid] = page_pool_size;
		}
	}

	spin_lock_init(&shrinker_lock);
	INIT_LIST_HEAD(&shrinker_list);

	for (i = 0; i < NR_PAGE_ORDERS; ++i) {
		ttm_pool_type_init(&global_write_combined[i], NULL,
				   ttm_write_combined, i);
		ttm_pool_type_init(&global_uncached[i], NULL, ttm_uncached, i);

		ttm_pool_type_init(&global_dma32_write_combined[i], NULL,
				   ttm_write_combined, i);
		ttm_pool_type_init(&global_dma32_uncached[i], NULL,
				   ttm_uncached, i);
	}

#ifdef CONFIG_DEBUG_FS
	debugfs_create_file("page_pool", 0444, ttm_debugfs_root, NULL,
			    &ttm_pool_debugfs_globals_fops);
	debugfs_create_file("page_pool_shrink", 0400, ttm_debugfs_root, NULL,
			    &ttm_pool_debugfs_shrink_fops);
#ifdef CONFIG_FAULT_INJECTION
	fault_create_debugfs_attr("backup_fault_inject", ttm_debugfs_root,
				  &backup_fault_inject);
	fault_create_debugfs_attr("beneficial_order_fault_inject",
				  ttm_debugfs_root,
				  &beneficial_order_fault_inject);
#endif
#endif

	mm_shrinker = shrinker_alloc(SHRINKER_NUMA_AWARE, "drm-ttm_pool");
	if (!mm_shrinker)
		return -ENOMEM;

	mm_shrinker->count_objects = ttm_pool_shrinker_count;
	mm_shrinker->scan_objects = ttm_pool_shrinker_scan;
	mm_shrinker->batch = TTM_SHRINKER_BATCH;
	mm_shrinker->seeks = 1;

	shrinker_register(mm_shrinker);

	return 0;
}

/**
 * ttm_pool_mgr_fini - Finalize globals
 *
 * Cleanup the global pools and unregister the MM shrinker.
 */
void ttm_pool_mgr_fini(void)
{
	unsigned int i;

	for (i = 0; i < NR_PAGE_ORDERS; ++i) {
		ttm_pool_type_fini(&global_write_combined[i]);
		ttm_pool_type_fini(&global_uncached[i]);

		ttm_pool_type_fini(&global_dma32_write_combined[i]);
		ttm_pool_type_fini(&global_dma32_uncached[i]);
	}

	shrinker_free(mm_shrinker);
	WARN_ON(!list_empty(&shrinker_list));
}
