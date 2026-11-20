// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * PISA streaming page allocator, async page reclaim, shrinker, and debugfs.
 * See Documentation/core-api/pisa.rst for the architecture overview.
 */

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/cache.h>
#include <linux/dma-mapping.h>
#include <linux/pisa.h>
#include <linux/export.h>
#include <linux/gfp.h>
#include <linux/kasan.h>
#include <linux/list.h>
#include <linux/llist.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/page_table_check.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmstat.h>
#include <linux/workqueue.h>

#include "pisa-priv.h"

/* Idle PISA pages over the allocator watermark queued locklessly for release. */
LLIST_HEAD(pisa_free_list);

/* Dedicated WQ_MEM_RECLAIM workqueue, can run without allocations. */
static struct workqueue_struct *pisa_wq __ro_after_init;

/* Max completely idle PISA pages kept per allocator before async release (at least 1). */
static unsigned int pisa_max_idle __read_mostly = 1;

/* Grace period in ms before releasing idle PISA pages above @pisa_max_idle (0 = immediate). */
unsigned int pisa_idle_ms __read_mostly = 200;
module_param_named(idle_ms, pisa_idle_ms, uint, 0644);

/* All live allocators, protected by pisa_allocs_lock. */
static LIST_HEAD(pisa_allocs);
static DEFINE_RWLOCK(pisa_allocs_lock);

/* Allocators copy pisa_max_idle at creation: update the existing ones too. */
static int pisa_max_idle_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_uint_minmax(val, kp, 1, UINT_MAX);
	struct pisa_alloc *pa;

	if (ret)
		return ret;
	scoped_guard(read_lock, &pisa_allocs_lock) {
		list_for_each_entry(pa, &pisa_allocs, node) {
			guard(spinlock_irqsave)(&pa->lock);
			WRITE_ONCE(pa->max_idle_pages, pisa_max_idle);
			/* Pages that the new cap makes excess start their grace period now. */
			if (pa->num_idle_pages > pisa_max_idle)
				WRITE_ONCE(pa->idle_jiffies, jiffies);
		}
	}
	/* Release pages that a lower cap made excess (once initialized). */
	if (pisa_enabled())
		pisa_schedule_reclaim();
	return 0;
}

static const struct kernel_param_ops pisa_max_idle_ops = {
	.set = pisa_max_idle_set,
	.get = param_get_uint,
};
module_param_cb(max_idle, &pisa_max_idle_ops, &pisa_max_idle, 0644);

static void pisa_reclaim_work_fn(struct work_struct *work);

/* Asynchronous reclaim worker for pisa_free_list and expired idle pages. */
static DECLARE_DELAYED_WORK(pisa_reclaim_work, pisa_reclaim_work_fn);

static void pisa_reclaim_work_fn(struct work_struct *work)
{
	unsigned long grace = msecs_to_jiffies(READ_ONCE(pisa_idle_ms));
	unsigned long next_delay = MAX_JIFFY_OFFSET;
	struct pisa_meta *meta, *tmp;
	struct llist_node *node;
	struct pisa_alloc *pa;

	read_lock(&pisa_allocs_lock);
	list_for_each_entry(pa, &pisa_allocs, node) {
		unsigned long expire = READ_ONCE(pa->idle_jiffies) + grace;
		unsigned long now = jiffies, flags;

		if (READ_ONCE(pa->num_idle_pages) <= READ_ONCE(pa->max_idle_pages))
			continue;
		if (grace && time_before(now, expire)) {
			next_delay = min(next_delay, expire - now);
			continue;
		}
		spin_lock_irqsave(&pa->lock, flags);
		while ((!grace || time_after_eq(now, pa->idle_jiffies + grace)) &&
		       pa->num_idle_pages > pa->max_idle_pages && !list_empty(&pa->idle)) {
			meta = list_last_entry(&pa->idle, struct pisa_meta, list);
			list_del_init(&meta->list);
			WRITE_ONCE(meta->on_list, PISA_LIST_NONE);
			llist_add(&meta->llnode, &pisa_free_list);
			pa->num_idle_pages--;
		}
		spin_unlock_irqrestore(&pa->lock, flags);
	}
	read_unlock(&pisa_allocs_lock);

	node = llist_del_all(&pisa_free_list);
	llist_for_each_entry_safe(meta, tmp, node, llnode)
		pisa_release_page(meta);

	if (next_delay != MAX_JIFFY_OFFSET)
		queue_delayed_work(pisa_wq ?: system_wq, &pisa_reclaim_work, next_delay);
}

void pisa_schedule_reclaim(void)
{
	struct workqueue_struct *wq = pisa_wq ?: system_wq;
	unsigned int idle_ms = READ_ONCE(pisa_idle_ms);

	if (!llist_empty(&pisa_free_list) || !idle_ms)
		mod_delayed_work(wq, &pisa_reclaim_work, 0);
	else
		queue_delayed_work(wq, &pisa_reclaim_work, msecs_to_jiffies(idle_ms));
}

/* Mark @meta quarantined after an IOMMU unmap failure; return true if queued for release. */
bool pisa_quarantine_page(struct pisa_meta *meta)
{
	bool released = false;
	struct pisa_alloc *pa;
	unsigned long flags;

	set_bit(_PISA_QUARANTINED, &meta->flags);
	pa = READ_ONCE(meta->pa);
	if (!pa || READ_ONCE(meta->on_list) == PISA_LIST_NONE)
		return false;
	spin_lock_irqsave(&pa->lock, flags);
	if (meta->pa == pa && meta->on_list != PISA_LIST_NONE) {
		if (meta->on_list & PISA_LIST_IDLE)
			pa->num_idle_pages--;
		released = pisa_place_meta(meta);
	}
	spin_unlock_irqrestore(&pa->lock, flags);
	return released;
}

/*
 * pisa_free_page() in __free_pages_prepare() recycles a PISA block into
 * its allocator before the rest of that function runs. __pisa_free_page() calls
 * this to apply the buddy allocator's checks, and to clear the order-0 state of
 * blocks that were user pages (see mm/pisa-user.c).
 *
 * Return: false if the block is in a bad state (already reported): leak it.
 */
static bool pisa_free_page_prepare(struct page *page, unsigned int order)
{
	struct folio *folio = page_folio(page);

	if (!order) {
		if (unlikely(folio_test_mlocked(folio))) {
			__folio_clear_mlocked(folio);
			zone_stat_mod_folio(folio, NR_MLOCK, -1);
			count_vm_events(UNEVICTABLE_PGCLEARED, 1);
		}
		if (folio_test_anon(folio))
			folio->mapping = NULL;
	}
	if (WARN_ON_ONCE(atomic_read(&page->_mapcount) != -1 ||
			 page->mapping || page_ref_count(page) ||
			 (page->flags.f & PAGE_FLAGS_CHECK_AT_FREE)))
		return false;
	/* Compound blocks: the checks free_tail_page_prepare() does on the first tail page. */
	if (order && WARN_ON_ONCE(folio_large_mapcount(folio) ||
				  atomic_read(&folio->_entire_mapcount) != -1 ||
				  atomic_read(&folio->_pincount)))
		return false;
	page_table_check_free(page, order);
	for (unsigned int i = 0; i < (1U << order); i++)
		page_kasan_tag_reset(page + i);
	kasan_unpoison_range(page_address(page), PAGE_SIZE << order);
	if (!order) {
		page_cpupid_reset_last(page);
		page->flags.f &= ~PAGE_FLAGS_CHECK_AT_PREP;
		page->private = 0;
	}
	return true;
}

/* Check for hwpoisoned block; if poisoned, warn once and leak it to keep @pa intact. */
static bool is_pisa_block_poisoned(struct pisa_alloc *pa, struct page *block)
{
	for (unsigned int i = 0; i < (1U << pa->order); i++) {
		if (unlikely(PageHWPoison(block + i))) {
			pr_err_once("pisa: poisoned block at pfn %lu, leaking it to keep allocator %p intact\n",
				    page_to_pfn(block), pa);
			return true;
		}
	}
	return false;
}

/**
 * pisa_alloc_create - Create a PISA page allocator
 * @nid: Home NUMA node for this allocator
 * @order: Block order to dispense (<= PISA_ORDER)
 * @dir: Supported DMA direction (DMA_BIDIRECTIONAL, DMA_TO_DEVICE, or
 *	DMA_FROM_DEVICE); other mappings fall back to per-buffer IOMMU mappings
 *
 * Return: Pointer to the created allocator, or NULL on failure.
 */
struct pisa_alloc *pisa_alloc_create(int nid, unsigned int order, enum dma_data_direction dir)
{
	struct pisa_alloc *pa;

	if ((unsigned int)nid >= MAX_NUMNODES || !node_state(nid, N_MEMORY) ||
	    order > PISA_ORDER || !valid_dma_direction(dir))
		return NULL;

	pa = kzalloc(sizeof(*pa), GFP_KERNEL);
	if (!pa)
		return NULL;

	spin_lock_init(&pa->lock);
	pa->order = order;
	pa->nid = nid;
	pisa_alloc_set_name(pa, "%ps", (void *)_RET_IP_);
	INIT_LIST_HEAD(&pa->partial);
	INIT_LIST_HEAD(&pa->partial_dirty);
	INIT_LIST_HEAD(&pa->idle);
	INIT_LIST_HEAD(&pa->full);
	pa->idle_jiffies = jiffies;

	guard(write_lock)(&pisa_allocs_lock);
	/* Under the lock, so pisa_max_idle_set() either sees @pa or was seen here. */
	pa->max_idle_pages = READ_ONCE(pisa_max_idle);
	list_add_tail(&pa->node, &pisa_allocs);

	return pa;
}

/**
 * pisa_alloc_set_name - Name a PISA allocator for debugfs
 * @pa: Allocator to name (may be NULL)
 * @fmt: printf-style format, truncated to fit @pa->name
 */
void pisa_alloc_set_name(struct pisa_alloc *pa, const char *fmt, ...)
{
	va_list args;

	if (!pa)
		return;
	va_start(args, fmt);
	vsnprintf(pa->name, sizeof(pa->name), fmt, args);
	va_end(args);
}

/* Return freed @block (at refcount 0) to @pa's bitmaps under @pa->lock. */
static bool pisa_return_block_locked(struct pisa_alloc *pa, struct page *block)
{
	unsigned long pfn = page_to_pfn(block);
	struct pisa_meta *meta = pisa_meta_of_pfn(pfn);
	unsigned int idx = (pfn & (PISA_BLOCKS(0) - 1)) >> pa->order;

	lockdep_assert_held(&pa->lock);

	if (WARN_ON_ONCE(test_bit(idx, meta->clean_bitmap) || test_bit(idx, meta->dirty_bitmap)))
		return false;

	/* __pisa_free_page() zeroed it if init_on_free is set. */
	if (want_init_on_free()) {
		__set_bit(idx, meta->clean_bitmap);
		meta->nr_clean++;
	} else {
		__set_bit(idx, meta->dirty_bitmap);
		meta->nr_dirty++;
	}
	return pisa_place_meta(meta);
}

/**
 * __pisa_free_page - Recycle a freed block back into its PISA allocator
 * @page: Block being freed (called from __free_pages_prepare() under RCU)
 * @order: Order the caller is freeing @page with
 *
 * Return: true if the page belonged to a PISA allocator and was recycled.
 */
bool __pisa_free_page(struct page *page, unsigned int order)
{
	bool should_release;
	unsigned long pfn = page_to_pfn(page), flags;
	struct pisa_meta *meta = pisa_meta_of_pfn(pfn);
	struct pisa_alloc *pa = meta->pa;
	unsigned int idx = (pfn & (PISA_BLOCKS(0) - 1)) >> pa->order;

	/* Reject double frees, mismatched orders, or unaligned blocks. */
	if (WARN_ON_ONCE(!IS_ALIGNED(pfn, 1UL << pa->order) ||
			 order != pa->order || compound_order(page) != pa->order ||
			 test_bit(idx, meta->clean_bitmap) || test_bit(idx, meta->dirty_bitmap)))
		return true;

	/* Never reuse or return a hwpoisoned block to the buddy allocator. */
	if (is_pisa_block_poisoned(pa, page))
		return true;

	/* Checks skipped by the early return in __free_pages_prepare(). */
	if (unlikely(!pisa_free_page_prepare(page, pa->order)))
		return true;

	/* KASAN/KMSAN/pgalloc_tag_sub run when pisa_release_page_rcu() frees to buddy. */
	if (want_init_on_free())
		memset(page_address(page), 0, PAGE_SIZE << pa->order);

	spin_lock_irqsave(&pa->lock, flags);
	should_release = pisa_return_block_locked(pa, page);
	spin_unlock_irqrestore(&pa->lock, flags);

	if (should_release)
		pisa_schedule_reclaim();

	return true;
}

static int __init pisa_init(void)
{
	pisa_node_init();

	/* Dedicated WQ_MEM_RECLAIM workqueue so reclaim never blocks behind system_wq. */
	pisa_wq = alloc_workqueue("pisa", WQ_MEM_RECLAIM, 0);
	if (!pisa_wq)
		pr_warn("pisa: no reclaim workqueue, falling back to system_wq\n");

	return 0;
}
subsys_initcall(pisa_init);
