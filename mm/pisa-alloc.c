// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * PISA streaming page allocator, async page reclaim, shrinker, and debugfs.
 * See Documentation/core-api/pisa.rst for the architecture overview.
 */

#include <kunit/visibility.h>
#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/cache.h>
#include <linux/cc_platform.h>
#include <linux/cpuhotplug.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/dma-direct.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/pisa.h>
#include <linux/export.h>
#include <linux/gfp.h>
#include <linux/iommu.h>
#include <linux/iommu-dma.h>
#include <linux/kasan.h>
#include <linux/list.h>
#include <linux/llist.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/page_owner.h>
#include <linux/percpu.h>
#include <linux/pgalloc_tag.h>
#include <linux/page_table_check.h>
#include <linux/pci.h>
#include <linux/rcupdate.h>
#include <linux/sched/clock.h>
#include <linux/sched/mm.h>
#include <linux/seq_file.h>
#include <linux/shrinker.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmstat.h>
#include <linux/workqueue.h>
#include <net/sock.h>

#include "internal.h"
#include "page_alloc.h"
#include "pisa-priv.h"

/* Idle PISA pages over the allocator watermark queued locklessly for release. */
LLIST_HEAD(pisa_free_list);

/* Dedicated WQ_MEM_RECLAIM workqueue, can run without allocations. */
static struct workqueue_struct *pisa_wq __ro_after_init;

/* Global count and ceiling on PISA pages across all allocators and reservoirs (0 = 1/8 RAM). */
atomic_long_t pisa_nr_pages __cacheline_aligned_in_smp;
unsigned long pisa_max_pages __read_mostly;

static int pisa_max_pages_set(const char *val, const struct kernel_param *kp)
{
	unsigned long v;
	int ret = kstrtoul(val, 0, &v);

	if (ret)
		return ret;
	/* Once sized at boot, 0 selects the default and the slot count caps the value. */
	if (pisa_nr_slots)
		v = min_t(unsigned long, v ?: pisa_default_max_pages(), pisa_nr_slots);
	WRITE_ONCE(pisa_max_pages, v);
	return 0;
}

static const struct kernel_param_ops pisa_max_pages_ops = {
	.set = pisa_max_pages_set,
	.get = param_get_ulong,
};
module_param_cb(max_pages, &pisa_max_pages_ops, &pisa_max_pages, 0644);

/* Max completely idle PISA pages kept per allocator before async release (at least 1). */
static unsigned int pisa_max_idle __read_mostly = 1;

/* Grace period in ms before releasing idle PISA pages above @pisa_max_idle (0 = immediate). */
unsigned int pisa_idle_ms __read_mostly = 200;
module_param_named(idle_ms, pisa_idle_ms, uint, 0644);

/* Max pages zeroed in each scrubber run (0 = disabled, capped at PISA_SCRUB_MAX_LIMIT). */
unsigned int pisa_scrub_max __read_mostly;
#define PISA_SCRUB_MAX_LIMIT	65536U

/* Reclaim statistics, see pisa_allocs_show(). */
struct pisa_reclaim_stats pisa_reclaim_stats;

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

static int pisa_scrub_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_uint(val, kp);

	if (ret)
		return ret;
	WRITE_ONCE(pisa_scrub_max, min(pisa_scrub_max, PISA_SCRUB_MAX_LIMIT));
	/* Serve demand accumulated while the scrubber was off (once initialized). */
	if (pisa_enabled() && pisa_scrub_max)
		pisa_schedule_scrub_all();
	return 0;
}

static const struct kernel_param_ops pisa_scrub_ops = {
	.set = pisa_scrub_set,
	.get = param_get_uint,
};
module_param_cb(scrub_max, &pisa_scrub_ops, &pisa_scrub_max, 0644);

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
	unsigned int n = 0;

	pisa_stat_inc(pisa_reclaim_stats.reclaim_run);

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
	llist_for_each_entry_safe(meta, tmp, node, llnode) {
		__pisa_release_page(meta);
		n++;
	}
	pisa_stat_add(pisa_reclaim_stats.reclaim_pages, n);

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

	if (!test_and_set_bit(_PISA_QUARANTINED, &meta->flags))
		pisa_stat_atomic_inc(pisa_reclaim_stats.quarantined);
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

/*
 * Background page scrubber: pre-zeroes dirty blocks in @pa->nid's work item
 * to match inline-zeroed demand (@pa->scrub_demand) when scrub_max > 0.
 */
static struct pisa_meta *pisa_pick_dirty_meta(struct pisa_alloc *pa)
{
	struct pisa_meta *meta;

	meta = list_first_entry_or_null(&pa->partial_dirty, struct pisa_meta, list);
	if (meta)
		return meta;

	list_for_each_entry(meta, &pa->partial, list) {
		if (meta->nr_dirty)
			return meta;
	}

	/* Idle pages are left alone: scrubbing one would restart its idle clock. */
	return NULL;
}

/* Dirty blocks per allocator, inline-zeroed since the last run, that queue a run. */
#define PISA_SCRUB_TRIGGER	32U
/* Cap on @pa->scrub_demand, so a long-off scrubber does not owe too much. */
#define PISA_SCRUB_DEMAND_MAX	4096U
/* Bytes zeroed per batch: a few microseconds of memset(). */
#define PISA_SCRUB_BYTES	SZ_128K
#define PISA_SCRUB_BATCH	(PISA_SCRUB_BYTES >> PAGE_SHIFT)
static_assert(PISA_SCRUB_BATCH * sizeof(u16) <= 128);

/*
 * Scrub one batch of dirty blocks in @pa outside @pa->lock.
 * Returns the number of PAGE_SIZE pages taken off the dirty bitmap.
 */
static unsigned long pisa_alloc_scrub_blocks(struct pisa_alloc *pa)
{
	unsigned int bpp, order, idx, count = 0, want;
	unsigned long flags, used = 0;
	u16 idxs[PISA_SCRUB_BATCH];
	struct page *page, *block;
	struct pisa_meta *meta;
	bool should_release;

	spin_lock_irqsave(&pa->lock, flags);
	if (!pa->scrub_demand) {
		spin_unlock_irqrestore(&pa->lock, flags);
		return 0;
	}

	meta = pisa_pick_dirty_meta(pa);
	if (!meta) {
		pa->scrub_demand = 0;
		spin_unlock_irqrestore(&pa->lock, flags);
		return 0;
	}

	order = pa->order;
	bpp = PISA_BLOCKS(order);
	page = pisa_meta_to_page(meta);
	want = min(max(PISA_SCRUB_BATCH >> order, 1U), pa->scrub_demand);

	for_each_set_bit(idx, meta->dirty_bitmap, bpp) {
		block = page + (idx << order);
		__clear_bit(idx, meta->dirty_bitmap);
		used++;
		if (!is_pisa_block_poisoned(pa, block))
			idxs[count++] = idx;
		if (used == meta->nr_dirty || count == want)
			break;
	}
	meta->nr_dirty -= used;
	pa->blocks_in_use += used - count;
	meta->nr_scrub = count;
	pisa_place_meta(meta);
	spin_unlock_irqrestore(&pa->lock, flags);

	if (unlikely(!count))
		return used << order;

	for (idx = 0; idx < count; idx++) {
		block = page + (idxs[idx] << order);
		memset(page_address(block), 0, PAGE_SIZE << order);
	}

	spin_lock_irqsave(&pa->lock, flags);
	for (idx = 0; idx < count; idx++)
		__set_bit(idxs[idx], meta->clean_bitmap);
	meta->nr_clean += count;
	meta->nr_scrub = 0;
	pisa_stat_add(pa->stats.block_scrub, count);
	pa->scrub_demand -= min(count, pa->scrub_demand);
	should_release = pisa_place_meta(meta);
	spin_unlock_irqrestore(&pa->lock, flags);

	if (should_release)
		pisa_schedule_reclaim();

	return used << order;
}

/*
 * Scrub dirty blocks for allocators homed on @nid up to @pisa_scrub_max pages or
 * PISA_SCRUB_RUN_NS. Returns true if stopped early with demand remaining.
 */
bool pisa_scrub_node(int nid)
{
	unsigned long budget = READ_ONCE(pisa_scrub_max), n;
	u64 deadline = local_clock() + PISA_SCRUB_RUN_NS;
	struct pisa_alloc *pa;
	bool progress;

	if (!budget)
		return false;

	do {
		progress = false;
		read_lock(&pisa_allocs_lock);
		list_for_each_entry(pa, &pisa_allocs, node) {
			if (pa->nid != nid || !READ_ONCE(pa->scrub_demand))
				continue;
			read_unlock(&pisa_allocs_lock);
			n = pisa_alloc_scrub_blocks(pa);
			if (n >= budget || local_clock() >= deadline)
				return true;
			budget -= n;
			progress |= n != 0;
			cond_resched();
			read_lock(&pisa_allocs_lock);
		}
		read_unlock(&pisa_allocs_lock);
	} while (progress);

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
	pa->prot = (dir != DMA_FROM_DEVICE ? IOMMU_READ : 0) |
		     (dir != DMA_TO_DEVICE ? IOMMU_WRITE : 0);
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
	pa->blocks_in_use--;
	pisa_stat_inc(pa->stats.block_free);
	return pisa_place_meta(meta);
}

/* Return @n freed blocks to @pa under a single acquisition of @pa->lock. */
static void pisa_free_bulk(struct pisa_alloc *pa, unsigned int n, struct page **blocks)
{
	bool released = false;
	unsigned long flags;

	spin_lock_irqsave(&pa->lock, flags);
	for (unsigned int i = 0; i < n; i++) {
		if (likely(!is_pisa_block_poisoned(pa, blocks[i])))
			released |= pisa_return_block_locked(pa, blocks[i]);
	}
	spin_unlock_irqrestore(&pa->lock, flags);

	if (released)
		pisa_schedule_reclaim();
}

/*
 * Per-CPU block cache: each CPU caches up to PISA_PCP_HIGH free blocks
 * (refcount 0, not in bitmaps), refilling and flushing in PISA_PCP_BATCH
 * batches. Drained by the shrinker and CPU hotplug.
 */
#define PISA_PCP_BATCH	32U	/* blocks moved per refill or flush */

struct pisa_pcp_stats {
	u64	alloc;
	u64	alloc_ks;
	u64	alloc_as;
	u64	miss;
	u64	free;
};

struct pisa_pcp {
	spinlock_t		lock;	/* by this CPU, or by a drain from any CPU */
	unsigned int		count;
	struct pisa_pcp_stats	stats;
	struct page		*blocks[PISA_PCP_HIGH];
};

/* Max blocks moved per per-CPU cache refill or flush (1..PISA_PCP_BATCH). */
static unsigned int pisa_pcp_batch __read_mostly = PISA_PCP_BATCH;

static int pisa_pcp_batch_set(const char *val, const struct kernel_param *kp)
{
	return param_set_uint_minmax(val, kp, 1, PISA_PCP_BATCH);
}

static const struct kernel_param_ops pisa_pcp_batch_ops = {
	.set = pisa_pcp_batch_set,
	.get = param_get_uint,
};
module_param_cb(pcp_batch, &pisa_pcp_batch_ops, &pisa_pcp_batch, 0644);

static inline unsigned int pisa_pcp_batch_order(const struct pisa_alloc *pa)
{
	return max(1U, READ_ONCE(pisa_pcp_batch) >> pa->order);
}

/* Cache @n blocks at refcount 0 on this CPU, @n <= PISA_PCP_BATCH. */
static void pisa_pcp_push(struct pisa_alloc *pa, unsigned int n, struct page **blocks,
			  bool is_free)
{
	unsigned int batch = pisa_pcp_batch_order(pa);
	unsigned int high = max(2U, PISA_PCP_HIGH >> pa->order);
	struct pisa_pcp *pcp;
	unsigned long flags;

	/* @pcp->lock protects the cache: migrating to another CPU here is harmless. */
	pcp = raw_cpu_ptr(pa->pcp);
	spin_lock_irqsave(&pcp->lock, flags);
	if (is_free)
		pisa_stat_add(pcp->stats.free, n);
	for (unsigned int i = 0; i < n; i++) {
		if (pcp->count >= high) {
			/* Keep the most recently freed, likely still in cache. */
			pisa_free_bulk(pa, batch, pcp->blocks);
			pcp->count -= batch;
			memmove(pcp->blocks, pcp->blocks + batch,
				pcp->count * sizeof(*pcp->blocks));
		}
		pcp->blocks[pcp->count++] = blocks[i];
	}
	spin_unlock_irqrestore(&pcp->lock, flags);
}

/* Take up to @nr blocks, at refcount 0, from this CPU's cache. */
static unsigned int pisa_pcp_pop(struct pisa_alloc *pa, unsigned int nr, struct page **out)
{
	struct pisa_pcp *pcp;
	unsigned int got = 0;
	unsigned long flags;

	/* @pcp->lock protects the cache: migrating to another CPU here is harmless. */
	pcp = raw_cpu_ptr(pa->pcp);
	spin_lock_irqsave(&pcp->lock, flags);
	while (got < nr && pcp->count)
		out[got++] = pcp->blocks[--pcp->count];
	spin_unlock_irqrestore(&pcp->lock, flags);

	return got;
}

/* Free blocks in the per-CPU caches of @pa, which @pa->blocks_in_use counts as in use. */
unsigned long pisa_pcp_cached(struct pisa_alloc *pa)
{
	unsigned long n = 0;
	int cpu;

	/* Pairs with smp_store_release() in pisa_enable_pcp(). */
	if (!smp_load_acquire(&pa->pcp))
		return 0;
	for_each_possible_cpu(cpu)
		n += READ_ONCE(per_cpu_ptr(pa->pcp, cpu)->count);
	return n;
}

/* Return the blocks @cpu caches for @pa. */
static void pisa_pcp_drain_cpu(struct pisa_alloc *pa, int cpu)
{
	struct pisa_pcp *pcp = per_cpu_ptr(pa->pcp, cpu);

	if (!READ_ONCE(pcp->count))
		return;
	guard(spinlock_irqsave)(&pcp->lock);
	if (pcp->count) {
		pisa_free_bulk(pa, pcp->count, pcp->blocks);
		pcp->count = 0;
	}
}

/* Drain every non-empty CPU cache of @pa. */
void pisa_pcp_drain(struct pisa_alloc *pa)
{
	int cpu;

	/* Pairs with smp_store_release() in pisa_enable_pcp(). */
	if (!smp_load_acquire(&pa->pcp))
		return;
	for_each_possible_cpu(cpu)
		pisa_pcp_drain_cpu(pa, cpu);
}

/* Return cached block count across @pa's per-CPU caches, and sum counters into @st. */
static unsigned long pisa_pcp_stats(struct pisa_alloc *pa, struct pisa_pcp_stats *st)
{
	struct pisa_pcp_stats tmp;
	unsigned long n = 0;
	int cpu;

	if (!st)
		st = &tmp;
	memset(st, 0, sizeof(*st));
	if (!pa->pcp)
		return 0;

	for_each_possible_cpu(cpu) {
		const struct pisa_pcp *pcp = per_cpu_ptr(pa->pcp, cpu);

		/* A racy sum is good enough for reclaim and statistics. */
		n += READ_ONCE(pcp->count);
		st->alloc += READ_ONCE(pcp->stats.alloc);
		st->alloc_ks += READ_ONCE(pcp->stats.alloc_ks);
		st->alloc_as += READ_ONCE(pcp->stats.alloc_as);
		st->miss += READ_ONCE(pcp->stats.miss);
		st->free += READ_ONCE(pcp->stats.free);
	}
	return n;
}

/**
 * pisa_enable_pcp - Put per-CPU block caches in front of an allocator
 * @pa: Allocator to cache
 *
 * Return: 0, or -ENOMEM; @pa works without the cache.
 */
int pisa_enable_pcp(struct pisa_alloc *pa)
{
	struct pisa_pcp __percpu *pcp;
	int cpu;

	if (!pa || pa->pcp)
		return 0;
	pcp = alloc_percpu(struct pisa_pcp);
	if (!pcp)
		return -ENOMEM;
	for_each_possible_cpu(cpu)
		spin_lock_init(&per_cpu_ptr(pcp, cpu)->lock);
	/* Publish initialized locks; readers depend on the pointer. */
	if (cmpxchg_release(&pa->pcp, NULL, pcp))
		free_percpu(pcp);
	return 0;
}

static DEFINE_MUTEX(pisa_init_mutex);

/* Return *@pap, creating and publishing it under @pisa_init_mutex if NULL. */
__printf(6, 7)
struct pisa_alloc *pisa_alloc_ensure(struct pisa_alloc **pap, int nid,
				     unsigned int order, enum dma_data_direction dir,
				     bool pcp, const char *fmt, ...)
{
	/* Pairs with smp_store_release() below. */
	struct pisa_alloc *pa = smp_load_acquire(pap);

	if (likely(pa))
		return pa;

	guard(mutex)(&pisa_init_mutex);
	pa = *pap;
	if (!pa) {
		va_list args;

		pa = pisa_alloc_create(nid, order, dir);
		if (!pa)
			return NULL;
		va_start(args, fmt);
		vsnprintf(pa->name, sizeof(pa->name), fmt, args);
		va_end(args);
		if (pcp)
			pisa_enable_pcp(pa);
		/* Pairs with smp_load_acquire() in lockless readers. */
		smp_store_release(pap, pa);
	}
	return pa;
}

/**
 * __pisa_alloc_pages_bulk - Allocate pages from a per-node __GFP_PISA* allocator
 * @gfp: GFP flags (must have __GFP_PISA or __GFP_PISA_RW set)
 * @order: Page order
 * @preferred_nid: Preferred NUMA node (or NUMA_NO_NODE)
 * @nr_pages: Total entries in @page_array
 * @page_array: Output array of page pointers (populated entries are skipped)
 * @frozen: Leave allocated pages frozen at refcount 0 if true
 *
 * Return: Number of populated entries at the start of @page_array.
 */
unsigned long __pisa_alloc_pages_bulk(gfp_t gfp, unsigned int order,
				      int preferred_nid, int nr_pages,
				      struct page **page_array, bool frozen)
{
	struct pisa_alloc *pa = NULL;

	if (unlikely(nr_pages <= 0))
		return 0;
	if (!order || (gfp & __GFP_COMP))
		pa = pisa_node_pa(preferred_nid, order, !(gfp & __GFP_WRITE));
	return pisa_alloc_bulk(pa, gfp & ~__GFP_PISA_RW, nr_pages, page_array, frozen);
}

static struct pisa_alloc *pisa_slab_pa_ensure(int nid, unsigned int order)
{
	return pisa_alloc_ensure(&pisa_nodes[nid].slab_pa[order], nid, order,
				 DMA_TO_DEVICE, false, "pisa_slab_o%u_n%d", order, nid);
}

/**
 * pisa_slab_cache_init - Create the allocators behind a SLAB_CACHE_PISA_RO cache
 * @order: Slab page order of the cache
 *
 * Called at cache creation, so that the first allocations, which may be atomic
 * or node-bound, find the allocator of every memory node.
 *
 * Return: 0, -EINVAL for an unsupported @order, or -ENOMEM.
 */
int pisa_slab_cache_init(unsigned int order)
{
	int nid;

	if (order > PISA_MAX_ALLOC_ORDER)
		return -EINVAL;
	for_each_node_state(nid, N_MEMORY) {
		if (!pisa_slab_pa_ensure(nid, order))
			return -ENOMEM;
	}
	return 0;
}

/* Allocate a zeroed read-only PISA folio for SLAB_CACHE_PISA_RO. */
struct folio *__pisa_alloc_folio(gfp_t gfp, unsigned int order, int nid)
{
	int target_nid = pisa_sanitize_nid(nid);
	struct page *page = NULL;
	struct pisa_alloc *pa;

	if (order > PISA_MAX_ALLOC_ORDER)
		return NULL;
	/* Pairs with smp_store_release() in pisa_alloc_ensure(). */
	pa = smp_load_acquire(&pisa_nodes[target_nid].slab_pa[order]);
	if (unlikely(!pa)) {
		gfp_t ctx = current_gfp_context(gfp);

		/* Only for a node that got memory after pisa_slab_cache_init(). */
		if (!gfpflags_allow_blocking(ctx) ||
		    (ctx & (__GFP_FS | __GFP_IO)) != (__GFP_FS | __GFP_IO))
			return NULL;
		pa = pisa_slab_pa_ensure(target_nid, order);
	}
	pisa_alloc_bulk(pa, gfp & ~__GFP_THISNODE, 1, &page, true);
	if (page && (gfp & __GFP_THISNODE) && nid != NUMA_NO_NODE &&
	    page_to_nid(page) != nid) {
		/* @page is frozen (refcount 0): __free_pages() would underflow it. */
		free_frozen_pages(page, order);
		return NULL;
	}
	return page ? page_folio(page) : NULL;
}

/**
 * __pisa_has_free_blocks_rx - Check if per-node RX allocator of @order on @nid has free blocks
 * @order: Block order
 * @nid: Target NUMA node (or NUMA_NO_NODE)
 *
 * Return: true if the per-node RX allocator has a free block available, or
 * the node's reservoir has a PISA page to give it.
 */
bool __pisa_has_free_blocks_rx(unsigned int order, int nid)
{
	struct pisa_alloc *pa = pisa_node_pa(nid, order, false);

	return pa &&
	       /* Pairs with cmpxchg_release() in pisa_enable_pcp(). */
	       ((smp_load_acquire(&pa->pcp) && raw_cpu_read(pa->pcp->count)) ||
		!list_empty_careful(&pa->partial) ||
		!list_empty_careful(&pa->partial_dirty) ||
		!list_empty_careful(&pa->idle) ||
		READ_ONCE(pisa_nodes[pa->nid].nr_pages));
}
EXPORT_SYMBOL(__pisa_has_free_blocks_rx);

/*
 * Split a non-compound page of @old_order into 1 << (@old_order - @new_order)
 * pages of @new_order (compound if @new_order > 0), all frozen at refcount 0.
 * Fails with -EBUSY if a speculative PFN walker holds a reference to @page.
 */
static int split_page_compound(struct page *page, unsigned int old_order, unsigned int new_order)
{
	if (WARN_ON_ONCE(PageCompound(page) || !page_count(page) ||
			 new_order > old_order ||
			 folio_memcg_charged(page_folio(page))))
		return -EINVAL;

	/* Freeze @page[0] (1 -> 0) so all resulting pieces start at refcount 0. */
	if (!page_ref_freeze(page, 1))
		return -EBUSY;

	if (new_order < old_order) {
		split_page_owner(page, old_order, new_order);
		pgalloc_tag_split(page_folio(page), old_order, new_order);
	}

	/* Subpages of non-compound pages are already initialized as order 0. */
	if (new_order == 0)
		return 0;

	for (unsigned int i = 0; i < (1U << old_order); i += (1U << new_order))
		prep_compound_page(page + i, new_order);

	return 0;
}

/* Obtain and split a new PISA page on @nid into blocks of @order. */
static struct pisa_meta *pisa_alloc_split_page(unsigned int order, gfp_t gfp, int nid)
{
	bool can_block = gfpflags_allow_blocking(gfp), clean;
	unsigned int bpp = PISA_BLOCKS(order);
	struct pisa_meta *meta;
	struct page *page;
	int err;

	/* __GFP_DMA/__GFP_DMA32 were already declined by pisa_alloc_bulk(). */
	meta = pisa_reservoir_pop(nid, gfp & ~__GFP_ZERO, pisa_want_decrypt(), &clean);
	if (IS_ERR(meta))
		return meta;

	page = pisa_meta_to_page(meta);

	/* Fails with -EBUSY if a concurrent PFN walker holds a speculative ref. */
	err = split_page_compound(page, PISA_ORDER, order);
	if (err) {
		pisa_release_page(meta);
		if (err == -EBUSY)
			pisa_alloc_backoff(&pisa_nodes[nid], can_block);
		return ERR_PTR(err);
	}

	if (clean) {
		bitmap_set(meta->clean_bitmap, 0, bpp);
		meta->nr_clean = bpp;
	} else {
		bitmap_set(meta->dirty_bitmap, 0, bpp);
		meta->nr_dirty = bpp;
	}

	return meta;
}

/* Reset fields normally cleared by prep_new_page()/post_alloc_hook(). */
static void pisa_block_prep(struct page *block)
{
	set_page_private(block, 0);
	clear_page_pfmemalloc(block);
}

/*
 * Collect up to @want blocks from @meta's dirty or clean bitmap. With
 * @unfreeze they get refcount 1; otherwise they stay at refcount 0.
 */
static unsigned int pisa_scan_bitmap(struct pisa_meta *meta, bool dirty,
				     unsigned int want, struct page **out, bool unfreeze)
{
	unsigned long *bitmap = dirty ? meta->dirty_bitmap : meta->clean_bitmap;
	u16 *countp = dirty ? &meta->nr_dirty : &meta->nr_clean;
	unsigned int idx, got = 0, used = 0;
	struct pisa_alloc *pa = meta->pa;
	struct page *page, *block;

	if (!*countp || !want)
		return 0;

	page = pisa_meta_to_page(meta);
	for_each_set_bit(idx, bitmap, PISA_BLOCKS(pa->order)) {
		block = page + (idx << pa->order);
		__clear_bit(idx, bitmap);
		used++;
		if (!is_pisa_block_poisoned(pa, block)) {
			pisa_block_prep(block);
			if (unfreeze)
				page_ref_unfreeze(block, 1);
			out[got++] = block;
		}

		if (used == *countp || got == want)
			break;
	}
	*countp -= used;
	pa->blocks_in_use += used;
	pisa_stat_add(pa->stats.block_alloc, used);
	return got;
}

/* @zero: prefer PISA pages with blocks in @meta->clean_bitmap. */
static struct pisa_meta *pisa_pick_meta(struct pisa_alloc *pa, bool zero)
{
	struct pisa_meta *m_dirty, *m_clean, *meta;

	if (zero) {
		/* Clean blocks first: the head of @partial, then of @idle. */
		if (!list_empty(&pa->partial))
			return list_first_entry(&pa->partial, struct pisa_meta, list);
		meta = list_first_entry_or_null(&pa->idle, struct pisa_meta, list);
		if (meta && meta->nr_clean) {
			pa->num_idle_pages--;
			WRITE_ONCE(meta->alloc_jiffies, jiffies);
			WRITE_ONCE(pa->idle_jiffies, jiffies);
			return meta;
		}
	}

	m_dirty = list_first_entry_or_null(&pa->partial_dirty, struct pisa_meta, list);
	m_clean = list_first_entry_or_null(&pa->partial, struct pisa_meta, list);
	if (m_dirty && m_clean) {
		bool dirty_dense = !(m_dirty->on_list & PISA_LIST_SPARSE);
		bool clean_dense = !(m_clean->on_list & PISA_LIST_SPARSE);

		if (dirty_dense != clean_dense)
			return dirty_dense ? m_dirty : m_clean;
		return pisa_meta_avail(m_dirty) <= pisa_meta_avail(m_clean) ?
		       m_dirty : m_clean;
	}
	if (m_dirty)
		return m_dirty;
	if (m_clean)
		return m_clean;
	if (!list_empty(&pa->idle)) {
		meta = list_last_entry(&pa->idle, struct pisa_meta, list);
		pa->num_idle_pages--;
		WRITE_ONCE(meta->alloc_jiffies, jiffies);
		WRITE_ONCE(pa->idle_jiffies, jiffies);
		return meta;
	}
	return NULL;
}

/* Extract up to @want blocks from @meta under @pa->lock. */
static unsigned int take_blocks(struct pisa_meta *meta, unsigned int want,
				struct page **out, bool can_block, bool zero,
				bool frozen)
{
	unsigned int avail_before = pisa_meta_avail(meta), got = 0, used;
	struct pisa_alloc *pa = meta->pa;

	lockdep_assert_held(&pa->lock);

	if (zero) {
		unsigned int dirty;

		/* First choice are clean blocks, followed by dirty */
		got += pisa_scan_bitmap(meta, false, want, out, !frozen);
		dirty = pisa_scan_bitmap(meta, true, want - got, out + got, false);
		for (unsigned int i = got; i < got + dirty; i++)
			set_page_private(out[i], 1);
		if (can_block) {
			pisa_stat_add(pa->stats.alloc_kc, got);
			pisa_stat_add(pa->stats.alloc_ks, dirty);
		} else {
			pisa_stat_add(pa->stats.alloc_ac, got);
			pisa_stat_add(pa->stats.alloc_as, dirty);
		}
		got += dirty;
		pa->scrub_demand = min(pa->scrub_demand + dirty, PISA_SCRUB_DEMAND_MAX);
	} else {
		/* First choice are dirty blocks, followed by clean */
		got += pisa_scan_bitmap(meta, true, want, out, !frozen);
		got += pisa_scan_bitmap(meta, false, want - got, out + got, !frozen);
		if (can_block)
			pisa_stat_add(pa->stats.alloc_kd, got);
		else
			pisa_stat_add(pa->stats.alloc_ad, got);
	}

	used = avail_before - pisa_meta_avail(meta);
	/* If counts disagreed with bitmaps, zero them so @meta moves to @pa->full. */
	if (WARN_ON_ONCE(!used)) {
		meta->nr_clean = 0;
		meta->nr_dirty = 0;
	}
	if (READ_ONCE(meta->drain))
		WRITE_ONCE(meta->drain, false);
	pisa_place_meta(meta);
	if (page_to_nid(pisa_meta_to_page(meta)) != pa->nid)
		pisa_stat_add(pa->stats.numa_mismatch, used);

	return got;
}

/* Count a failed pisa_alloc_split_page(); @none if the caller got no block at all. */
static void pisa_alloc_count_failure(struct pisa_alloc *pa, long err, bool none)
{
	if (err == -EAGAIN) {
		pisa_stat_atomic_inc(pa->stats.fail_backoff);
	} else if (err == -ENOSPC) {
		pisa_stat_atomic_inc(pa->stats.fail_budget);
	} else if (err == -ENOMEM) {
		pisa_stat_atomic_inc(pa->stats.fail_nomem);
		pr_warn_once("pisa: order-%u allocation failed for allocator %p; further failures are counted in debugfs only\n",
			     PISA_ORDER, pa);
	} else if (err == -EBUSY) {
		pisa_stat_atomic_inc(pa->stats.fail_split);
	}
	if (none)
		pisa_stat_atomic_inc(pa->stats.block_alloc_fail);
}

/* Allocate @nr_pages blocks from @pa. */
static unsigned long __pisa_alloc_bulk(struct pisa_alloc *pa, gfp_t gfp, unsigned long nr_pages,
				       struct page **pages, bool zero, bool frozen)
{
	bool can_block = gfpflags_allow_blocking(gfp);
	bool should_scrub = false;
	unsigned long n, flags;
	struct pisa_meta *meta;
	unsigned int want;

	/* Held across bitmap scans; dropped around slow-path pisa_alloc_split_page(). */
	spin_lock_irqsave(&pa->lock, flags);
	for (n = 0; n < nr_pages;
	     n += take_blocks(meta, want, &pages[n], can_block, zero, frozen)) {
		want = min_t(unsigned long, nr_pages - n, PISA_BLOCKS(pa->order));
		meta = pisa_pick_meta(pa, zero);
		if (meta)
			continue;

		/* Fallback to a new allocation */
		should_scrub |= pa->scrub_demand >= PISA_SCRUB_TRIGGER;
		spin_unlock_irqrestore(&pa->lock, flags);
		/* With @zero, fresh dirty blocks are zeroed below. */
		meta = pisa_alloc_split_page(pa->order, gfp, pa->nid);
		if (IS_ERR(meta)) {
			pisa_alloc_count_failure(pa, PTR_ERR(meta), !n);
			goto out;
		}
		spin_lock_irqsave(&pa->lock, flags);
		meta->pa = pa;
		meta->prot = pa->prot;
		WRITE_ONCE(meta->alloc_jiffies, jiffies);
		/* Set PISA_ACTIVE after @meta is fully set up. */
		pisa_meta_set_flags(meta, PISA_ACTIVE);
		pisa_stat_inc(pa->stats.page_alloc);
	}
	/* Queue the scrubber when the inline zeroing crosses the trigger. */
	should_scrub |= pa->scrub_demand >= PISA_SCRUB_TRIGGER;
	spin_unlock_irqrestore(&pa->lock, flags);

out:
	for (unsigned long i = 0; zero && i < n; i++) {
		/* Dirty blocks for a zeroing caller were marked with page_private = 1. */
		if (!page_private(pages[i]))
			continue;
		set_page_private(pages[i], 0);
		memset(page_address(pages[i]), 0, PAGE_SIZE << pa->order);
		if (frozen) /* Order zeroing before caller publishes the page. */
			smp_wmb();
		else
			page_ref_unfreeze(pages[i], 1);
	}
	if (should_scrub)
		pisa_schedule_scrub(pa->nid);
	return n;
}

/* Allocate @nr_pages blocks through this CPU's cache, refilling in batches on miss. */
static unsigned long pisa_pcp_alloc(struct pisa_alloc *pa, gfp_t gfp, unsigned long nr_pages,
				    struct page **page_array, bool frozen)
{
	unsigned int pcp_batch = pisa_pcp_batch_order(pa);
	bool zero = want_init_on_alloc(gfp);
	unsigned long got, local, j = 0;

	got = pisa_pcp_pop(pa, nr_pages, page_array);
	local = got;
	if (got < nr_pages) {
		if (nr_pages - got >= pcp_batch) {
			got += __pisa_alloc_bulk(pa, gfp, nr_pages - got,
						 page_array + got, false, true);
		} else {
			struct page *batch[PISA_PCP_BATCH];
			unsigned long n, i;

			n = __pisa_alloc_bulk(pa, gfp, pcp_batch, batch, false, true);
			for (i = 0; i < n && got < nr_pages; i++)
				page_array[got++] = batch[i];
			if (i < n) {
				if (pa->nid == numa_mem_id())
					pisa_pcp_push(pa, n - i, batch + i, false);
				else
					pisa_free_bulk(pa, n - i, batch + i);
			}
		}
	}

	for (unsigned long i = 0; i < got; i++) {
		struct page *block = page_array[i];

		page_array[i] = NULL;
		/* Poisoned while cached: leak it, as pisa_scan_bitmap() does. */
		if (is_pisa_block_poisoned(pa, block)) {
			if (i < local)
				local--;
			continue;
		}
		pisa_block_prep(block);
		if (zero) {
			memset(page_address(block), 0, PAGE_SIZE << pa->order);
			if (frozen) /* Order zeroing before caller publishes the page. */
				smp_wmb();
		}
		if (!frozen)
			page_ref_unfreeze(block, 1);
		page_array[j++] = block;
	}
	/* Replace blocks dropped as poisoned, so that callers do not see a short allocation. */
	if (unlikely(j < got))
		j += __pisa_alloc_bulk(pa, gfp, nr_pages - j, page_array + j, zero, frozen);
	this_cpu_add(pa->pcp->stats.alloc, j);
	if (zero) {
		if (gfpflags_allow_blocking(gfp))
			this_cpu_add(pa->pcp->stats.alloc_ks, j);
		else
			this_cpu_add(pa->pcp->stats.alloc_as, j);
	}
	if (j > local)
		this_cpu_inc(pa->pcp->stats.miss);
	return j;
}

/**
 * pisa_alloc_bulk - Allocate up to @nr_pages blocks from @pa
 * @pa: Allocator to allocate from
 * @gfp: GFP flags (requests with __GFP_THISNODE, __GFP_DMA, __GFP_DMA32, or
 *	__GFP_ACCOUNT are declined)
 * @nr_pages: Number of entries in @page_array (populated entries are skipped)
 * @page_array: Output array of page pointers
 * @frozen: Leave allocated pages frozen at refcount 0 if true
 *
 * Return: Number of populated entries at the start of @page_array.
 */
unsigned long pisa_alloc_bulk(struct pisa_alloc *pa, gfp_t gfp,
			      unsigned long nr_pages, struct page **page_array, bool frozen)
{
	unsigned long i = 0, n, got;

	/* Skip any already populated prefix, as alloc_pages_bulk_node() does. */
	while (i < nr_pages && page_array[i])
		i++;
	if (unlikely(!pa || i == nr_pages))
		return i;

	if (unlikely(gfp & (__GFP_DMA | __GFP_DMA32 | __GFP_THISNODE | __GFP_ACCOUNT))) {
		pisa_stat_atomic_inc(pa->stats.fail_gfp);
		return i;
	}
	gfp = current_gfp_context(gfp);

	while (i < nr_pages) {
		if (page_array[i]) {
			i++;
			continue;
		}

		/* Fill the run of @n NULL entries at @i. */
		for (n = 1; i + n < nr_pages && !page_array[i + n]; n++)
			;
		/*
		 * With the scrubber on, zeroed allocations skip the per-CPU
		 * cache: __pisa_alloc_bulk() prefers clean blocks and records
		 * the demand that drives the scrubber.
		 * smp_load_acquire() pairs with smp_store_release() in pisa_enable_pcp().
		 */
		if (smp_load_acquire(&pa->pcp) && pa->nid == numa_mem_id() &&
		    !(want_init_on_alloc(gfp) && READ_ONCE(pisa_scrub_max)))
			got = pisa_pcp_alloc(pa, gfp, n, page_array + i, frozen);
		else
			got = __pisa_alloc_bulk(pa, gfp, n, page_array + i,
						want_init_on_alloc(gfp), frozen);
		i += got;
		if (got < n)
			break;
	}
	return i;
}

/* Find and reserve @nblocks aligned contiguous blocks in @meta under @pa->lock. */
static struct page *pisa_take_contig(struct pisa_meta *meta, unsigned int nblocks,
				     unsigned long align_mask, bool *clean)
{
	DECLARE_BITMAP(busy, _PISA_MAX_BLOCKS);
	struct pisa_alloc *pa = meta->pa;
	unsigned int bpp = PISA_BLOCKS(0), dirty = 0;
	bool poisoned = false;
	unsigned long off;
	struct page *page;

	if (pisa_meta_avail(meta) < nblocks)
		return NULL;

	bitmap_or(busy, meta->clean_bitmap, meta->dirty_bitmap, bpp);
	bitmap_complement(busy, busy, bpp);

	off = 0;
	for (;;) {
		unsigned int i;

		off = bitmap_find_next_zero_area(busy, bpp, off, nblocks, align_mask);
		if (off >= bpp) {
			if (poisoned) {
				if (meta->on_list & PISA_LIST_IDLE) {
					pa->num_idle_pages--;
					WRITE_ONCE(meta->alloc_jiffies, jiffies);
				}
				pisa_place_meta(meta);
			}
			return NULL;
		}

		page = pisa_meta_to_page(meta) + off;
		for (i = 0; i < nblocks; i++) {
			if (!is_pisa_block_poisoned(pa, page + i))
				continue;
			if (__test_and_clear_bit(off + i, meta->clean_bitmap)) {
				meta->nr_clean--;
				pa->blocks_in_use++;
			} else if (__test_and_clear_bit(off + i, meta->dirty_bitmap)) {
				meta->nr_dirty--;
				pa->blocks_in_use++;
			}
			__set_bit(off + i, busy);
			poisoned = true;
			off += i + 1;
			break;
		}
		if (i == nblocks)
			break;
	}

	if (meta->on_list & PISA_LIST_IDLE) {
		pa->num_idle_pages--;
		WRITE_ONCE(meta->alloc_jiffies, jiffies);
	}

	for (unsigned int i = 0; i < nblocks; i++) {
		if (__test_and_clear_bit(off + i, meta->clean_bitmap)) {
			meta->nr_clean--;
		} else {
			__clear_bit(off + i, meta->dirty_bitmap);
			meta->nr_dirty--;
			dirty++;
		}
		pisa_block_prep(page + i);
		page_ref_unfreeze(page + i, 1);
	}
	pa->blocks_in_use += nblocks;
	pisa_stat_add(pa->stats.block_alloc, nblocks);
	pisa_stat_add(pa->stats.alloc_kc, nblocks - dirty);
	pisa_stat_add(pa->stats.alloc_ks, dirty);
	if (page_to_nid(pisa_meta_to_page(meta)) != pa->nid)
		pisa_stat_add(pa->stats.numa_mismatch, nblocks);
	pa->scrub_demand = min(pa->scrub_demand + dirty, PISA_SCRUB_DEMAND_MAX);
	*clean = !dirty;
	pisa_place_meta(meta);
	return page;
}

/* The device checks of pisa_domain_init() and __pisa_map_phys(), before allocating. */
static bool pisa_coherent_dev_fits(struct device *dev, const struct pisa_iova *pi)
{
	u64 limit = min_not_zero(dma_get_mask(dev), dev->bus_dma_limit);
	/* Pairs with smp_store_release() in pisa_domain_init(). */
	dma_addr_t base = smp_load_acquire(&pi->base);

	limit = min_not_zero(limit, dev->coherent_dma_mask);
	if (limit <= DMA_BIT_MASK(32))
		return false;
	return base ? base + pisa_iova_size() - 1 <= limit :
		      pisa_iova_size() <= limit - PISA_SIZE;
}

/*
 * Specialized memory provider for iommu_dma_alloc() and dma_direct_alloc():
 * allocate a zeroed, naturally aligned contiguous range of order-0 pages for
 * @size bytes (<= PISA_SIZE) from @dev's per-node coherent allocator, map it
 * into *@dma_handle, and return its kernel virtual address, or NULL.
 */
VISIBLE_IF_KUNIT void *
__pisa_alloc_map_coherent(struct device *dev, struct iommu_domain *domain,
			  size_t size, dma_addr_t *dma_handle, gfp_t gfp,
			  unsigned long attrs)
{
	bool should_scrub = false, should_release = false, clean = false;
	struct list_head *lists[3];
	unsigned long align_mask, flags;
	struct pisa_meta *meta, *tmp;
	unsigned int nblocks;
	struct pisa_alloc *pa;
	struct page *page = NULL;

	size = PAGE_ALIGN(size);
	if (!dev_is_dma_coherent(dev) || !size || size > PISA_SIZE)
		return NULL;
	/* As in pisa_domain_init(): no shared PISA pages for untrusted devices. */
	if (dev_is_pci(dev) && to_pci_dev(dev)->untrusted)
		return NULL;
	if (min_not_zero(dev->coherent_dma_mask, dev->bus_dma_limit) <= DMA_BIT_MASK(32))
		return NULL;
	if ((current_gfp_context(gfp) & ~(__GFP_ZERO | __GFP_NOWARN)) != GFP_KERNEL ||
	    (attrs & ~(DMA_ATTR_NO_WARN | __DMA_ATTR_ALLOC_CC_SHARED)))
		return NULL;

	if (domain) {
		struct pisa_iova *pi = pisa_dma_iova(domain);

		if (!pi || pisa_iova_declined(pi) || !pisa_domain_pgsize_ok(domain) ||
		    !pisa_coherent_dev_fits(dev, pi))
			return NULL;
	} else if (is_swiotlb_for_alloc(dev) ||
		   (force_dma_unencrypted(dev) && !pisa_want_decrypt()) ||
		   !dma_coherent_ok(dev, PFN_PHYS(max_pfn) - 1, 1)) {
		return NULL;
	}

	pa = pisa_node_pa(dev_to_node(dev), 0, false);
	if (!pa)
		return NULL;
	pisa_pcp_drain(pa);

	nblocks = size >> PAGE_SHIFT;
	align_mask = (1UL << get_order(size)) - 1;
	lists[0] = &pa->partial;
	lists[1] = &pa->partial_dirty;
	lists[2] = &pa->idle;

	spin_lock_irqsave(&pa->lock, flags);
	for (unsigned int i = 0; i < ARRAY_SIZE(lists) && !page; i++) {
		list_for_each_entry_safe(meta, tmp, lists[i], list) {
			page = pisa_take_contig(meta, nblocks, align_mask, &clean);
			if (page)
				break;
		}
	}
	if (!page) {
		should_scrub |= pa->scrub_demand >= PISA_SCRUB_TRIGGER;
		spin_unlock_irqrestore(&pa->lock, flags);
		meta = pisa_alloc_split_page(0, gfp, pa->nid);
		if (IS_ERR(meta)) {
			pisa_alloc_count_failure(pa, PTR_ERR(meta), true);
			if (should_scrub)
				pisa_schedule_scrub(pa->nid);
			return NULL;
		}
		spin_lock_irqsave(&pa->lock, flags);
		meta->pa = pa;
		meta->prot = pa->prot;
		WRITE_ONCE(meta->alloc_jiffies, jiffies);
		pisa_meta_set_flags(meta, PISA_ACTIVE);
		pisa_stat_inc(pa->stats.page_alloc);
		page = pisa_take_contig(meta, nblocks, align_mask, &clean);
		if (unlikely(!page))
			should_release = pisa_place_meta(meta);
	}
	should_scrub |= pa->scrub_demand >= PISA_SCRUB_TRIGGER;
	spin_unlock_irqrestore(&pa->lock, flags);

	if (should_release)
		pisa_schedule_reclaim();
	if (should_scrub)
		pisa_schedule_scrub(pa->nid);
	if (!page)
		return NULL;
	if (!domain && unlikely(!dma_coherent_ok(dev, page_to_phys(page), size))) {
		/* E.g. a hole in dev->dma_range_map, or RAM hotplugged above max_pfn. */
		pisa_free_coherent(page_address(page), size);
		return NULL;
	}
	if (domain) {
		if (!pisa_map_phys(dma_handle, dev, domain, page_to_phys(page),
				   size, IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE)) {
			pisa_free_coherent(page_address(page), size);
			return NULL;
		}
	} else if (force_dma_unencrypted(dev)) {
		*dma_handle = phys_to_dma_unencrypted(dev, page_to_phys(page));
	} else {
		*dma_handle = phys_to_dma(dev, page_to_phys(page));
	}
	/* Pairs with cmpxchg_release() in pisa_enable_pcp(). */
	if (smp_load_acquire(&pa->pcp)) {
		this_cpu_add(pa->pcp->stats.alloc, nblocks);
		this_cpu_inc(pa->pcp->stats.miss);
	}
	if (!clean)
		memset(page_address(page), 0, size);
	return page_address(page);
}

void *__pisa_alloc_map_coherent_dev(struct device *dev, size_t size,
				    dma_addr_t *dma_handle, gfp_t gfp,
				    unsigned long attrs)
{
	struct iommu_domain *domain;

	if (pisa_dev_dma_domain(dev, &domain))
		return NULL;
	return __pisa_alloc_map_coherent(dev, domain, size, dma_handle, gfp, attrs);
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

	/* Pairs with cmpxchg_release() in pisa_enable_pcp(). */
	if (smp_load_acquire(&pa->pcp) && pa->nid == numa_mem_id() &&
	    page_to_nid(page) == numa_mem_id()) {
		if (pisa_page_can_recycle(page)) {
			pisa_pcp_push(pa, 1, &page, true);
			return true;
		}
		this_cpu_inc(pa->pcp->stats.free);
		/* A compaction target drains the caches once, when it is done. */
		if (!(READ_ONCE(meta->on_list) & PISA_LIST_HOLD))
			pisa_pcp_drain_cpu(pa, raw_smp_processor_id());
	}

	spin_lock_irqsave(&pa->lock, flags);
	should_release = pisa_return_block_locked(pa, page);
	spin_unlock_irqrestore(&pa->lock, flags);

	if (should_release)
		pisa_schedule_reclaim();

	return true;
}

/* Shrinker: releases reservoir pages first, then idle allocator pages. */
static unsigned long pisa_shrink_count(struct shrinker *shrink, struct shrink_control *sc)
{
	unsigned long nr = pisa_reservoir_count() << PISA_ORDER;
	struct pisa_alloc *pa;

	guard(read_lock)(&pisa_allocs_lock);
	list_for_each_entry(pa, &pisa_allocs, node) {
		nr += (unsigned long)READ_ONCE(pa->num_idle_pages) << PISA_ORDER;
		nr += pisa_pcp_stats(pa, NULL) << pa->order;
	}

	return nr;
}

/* Detach PISA pages from @list onto @release_list up to @nr_to_scan base pages. */
unsigned long pisa_shrink_list(spinlock_t *lock, struct list_head *list,
			       unsigned int *nr, struct list_head *release_list,
			       unsigned long nr_to_scan)
{
	unsigned long freed = 0;

	guard(spinlock_irqsave)(lock);
	while (freed < nr_to_scan && !list_empty(list)) {
		/* Dirty idle pages are at the tail: keep the pre-zeroed ones at the head. */
		struct pisa_meta *meta = list_last_entry(list, struct pisa_meta, list);

		WRITE_ONCE(meta->on_list, PISA_LIST_NONE);
		list_move(&meta->list, release_list);
		WRITE_ONCE(*nr, *nr - 1);
		freed += 1UL << PISA_ORDER;
	}

	return freed;
}

VISIBLE_IF_KUNIT unsigned long pisa_shrink_scan(struct shrinker *shrink, struct shrink_control *sc)
{
	struct pisa_meta *meta, *tmp;
	unsigned long freed, res_freed;
	struct pisa_alloc *pa;
	LIST_HEAD(release_list);

	freed = pisa_reservoir_shrink(&release_list, sc->nr_to_scan);
	res_freed = freed;
	pisa_stat_atomic_inc(pisa_reclaim_stats.shrink_scan);
	pisa_stat_atomic_add(pisa_reclaim_stats.pte_pages_res, res_freed);

	if (freed < sc->nr_to_scan) {
		read_lock(&pisa_allocs_lock);
		list_for_each_entry(pa, &pisa_allocs, node) {
			/* Cached blocks keep PISA pages from going idle. */
			pisa_pcp_drain(pa);
			freed += pisa_shrink_list(&pa->lock, &pa->idle,
						  &pa->num_idle_pages, &release_list,
						  sc->nr_to_scan - freed);

			if (freed >= sc->nr_to_scan)
				break;
		}
		read_unlock(&pisa_allocs_lock);
		pisa_stat_atomic_add(pisa_reclaim_stats.pte_pages_idle, freed - res_freed);
	}

	/* Retiring must not run under @pa->lock. */
	list_for_each_entry_safe(meta, tmp, &release_list, list) {
		list_del_init(&meta->list);
		pisa_release_page(meta);
	}

	/* Charge do_shrink_slab() for the full PISA pages reclaimed. */
	sc->nr_scanned = freed;

	return freed ?: SHRINK_STOP;
}

/* See pisa_seq_kv(). */
void __pisa_seq_kv(struct seq_file *s, const char *title, const struct pisa_kv *st, unsigned int n)
{
	seq_printf(s, "  %-12s", title);
	for (; n; n--, st++)
		seq_printf(s, " %-10s%11lld", st->name, st->val);
	seq_putc(s, '\n');
}

/* Output global and active per-allocator statistics in /sys/kernel/debug/pisa/allocs. */
static int pisa_allocs_show(struct seq_file *s, void *unused)
{
	struct pisa_reclaim_stats *rs = &pisa_reclaim_stats;
	char no_pages[16], *pages = no_pages + 3;
	struct pisa_alloc *pa;

	snprintf(no_pages, sizeof(no_pages), "no_pages_%luM", PISA_SIZE >> 20);

	seq_puts(s, "global (allocators with no activity are omitted)\n");
	pisa_seq_kv(s, pages, { "in_use", atomic_long_read(&pisa_nr_pages) },
		    { "max", pisa_max_pages },
		    { "slots", pisa_nr_slots });
	pisa_domains_show(s);
	pisa_seq_kv(s, "reservoir", { pages, pisa_reservoir_count() },
		    { "max_node", pisa_reservoir_max });
	pisa_seq_kv(s, "shrinker",
		    { "scan", pisa_stat_atomic_read(rs->shrink_scan) },
		    { "from_res", pisa_stat_atomic_read(rs->pte_pages_res) },
		    { "from_idle", pisa_stat_atomic_read(rs->pte_pages_idle) });
	pisa_seq_kv(s, "reclaim",
		    { "runs", pisa_stat_read(rs->reclaim_run) },
		    { pages, pisa_stat_read(rs->reclaim_pages) },
		    { "quarantined", pisa_stat_atomic_read(rs->quarantined) });
	pisa_reservoir_show(s);
	pisa_user_show(s);

	guard(read_lock)(&pisa_allocs_lock);
	list_for_each_entry(pa, &pisa_allocs, node) {
		u64 pages_in_use, blocks_in_use, used_pct = 0, cached;
		struct pisa_alloc_stats st = data_race(pa->stats); /* debugfs snapshot */
		struct pisa_pcp_stats pcp;

		cached = pisa_pcp_stats(pa, &pcp);
		/* Omit allocators that have never allocated or failed an allocation. */
		if (!st.page_alloc && !st.block_alloc &&
		    !pisa_stat_atomic_read(st.block_alloc_fail) &&
		    !pisa_stat_atomic_read(st.fail_gfp))
			continue;

		u64 page_free = atomic64_read(&st.page_free);

		pages_in_use = st.page_alloc > page_free ?
			       st.page_alloc - page_free : 0;
		blocks_in_use = st.block_alloc > st.block_free + cached ?
				st.block_alloc - st.block_free - cached : 0;
		if (pages_in_use)
			used_pct = div64_u64((blocks_in_use << pa->order) * 100,
					     pages_in_use << PISA_ORDER);

		seq_printf(s, "alloc %s order %u nid %d%s\n", pa->name, pa->order,
			   pa->nid, pa->prot == IOMMU_READ ? " tx-only" :
			   pa->prot == IOMMU_WRITE ? " rx-only" : "");
		pisa_seq_kv(s, pages, { "got", st.page_alloc },
			    { "put", page_free }, { "in_use", pages_in_use },
			    { "idle", READ_ONCE(pa->num_idle_pages) },
			    { "idle_max", READ_ONCE(pa->max_idle_pages) });
		pisa_seq_kv(s, no_pages,
			    { "backoff", pisa_stat_atomic_read(st.fail_backoff) },
			    { "budget", pisa_stat_atomic_read(st.fail_budget) },
			    { "nomem", pisa_stat_atomic_read(st.fail_nomem) },
			    { "split", pisa_stat_atomic_read(st.fail_split) });
		pisa_seq_kv(s, "blocks", { "alloc", st.block_alloc },
			    { "free", st.block_free }, { "in_use", blocks_in_use },
			    { "used_pct", used_pct }, { "scrub", st.block_scrub });
		pisa_seq_kv(s, "blocks",
			    { "failed", pisa_stat_atomic_read(st.block_alloc_fail) },
			    { "gfp", pisa_stat_atomic_read(st.fail_gfp) },
			    { "numa_miss", st.numa_mismatch });
		pisa_seq_kv(s, "allocations",
			    { "KD", st.alloc_kd }, { "KC", st.alloc_kc }, { "KS", st.alloc_ks },
			    { "AD", st.alloc_ad }, { "AC", st.alloc_ac }, { "AS", st.alloc_as });
		if (pa->pcp) {
			int cpu;

			pisa_seq_kv(s, "pcpu", { "alloc", pcp.alloc },
				    { "miss", pcp.miss },
				    { "free", pcp.free }, { "cached", cached },
				    { "KS", pcp.alloc_ks }, { "AS", pcp.alloc_as });
			for_each_possible_cpu(cpu) {
				const struct pisa_pcp *pcp = per_cpu_ptr(pa->pcp, cpu);
				struct pisa_pcp_stats stats = data_race(pcp->stats); /* debugfs snapshot */
				unsigned int c = READ_ONCE(pcp->count);
				char title[16];

				if (!stats.alloc && !stats.free && !c)
					continue;
				snprintf(title, sizeof(title), "pcpu_%u", cpu);
				pisa_seq_kv(s, title, { "alloc", stats.alloc },
					    { "miss", stats.miss },
					    { "free", stats.free }, { "cached", c });
			}
		}
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(pisa_allocs);

/* Return the blocks a dead CPU cached, which nothing else would. */
static int pisa_cpu_dead(unsigned int cpu)
{
	struct pisa_alloc *pa;

	guard(read_lock)(&pisa_allocs_lock);
	list_for_each_entry(pa, &pisa_allocs, node)
		/* Pairs with smp_store_release() in pisa_enable_pcp(). */
		if (smp_load_acquire(&pa->pcp))
			pisa_pcp_drain_cpu(pa, cpu);
	return 0;
}

static int __init pisa_init(void)
{
	struct shrinker *shrink;
	int nid;

	pisa_node_init();

	pisa_slots_configure();

	/* Preallocate the supported per-node allocators. */
	for_each_node_state(nid, N_MEMORY) {
		pisa_alloc_ensure(&pisa_nodes[nid].pa[0][0], nid, 0,
				  DMA_BIDIRECTIONAL, true, "pisa_o0_n%d", nid);
		pisa_alloc_ensure(&pisa_nodes[nid].pa[1][SKB_FRAG_PAGE_ORDER],
				  nid, SKB_FRAG_PAGE_ORDER, DMA_TO_DEVICE, true,
				  "pisa_ro_o%u_n%d", SKB_FRAG_PAGE_ORDER, nid);
	}

	pisa_user_boot_enable();

	/* Dedicated WQ_MEM_RECLAIM workqueue so reclaim never blocks behind system_wq. */
	pisa_wq = alloc_workqueue("pisa", WQ_MEM_RECLAIM, 0);
	if (!pisa_wq)
		pr_warn("pisa: no reclaim workqueue, falling back to system_wq\n");

	if (cpuhp_setup_state_nocalls(CPUHP_BP_PREPARE_DYN, "iommu/pisa:dead", NULL,
				      pisa_cpu_dead) < 0)
		pr_warn("pisa: no CPU hotplug callback, offline CPUs keep cached blocks\n");

	/* Built-in and never unloaded; debugfs stubs are no-ops when disabled. */
	debugfs_create_file("allocs", 0444, debugfs_create_dir("pisa", NULL),
			    NULL, &pisa_allocs_fops);

	shrink = shrinker_alloc(0, "pisa");
	if (!shrink) {
		pr_warn("pisa: shrinker registration failed\n");
		return 0;
	}

	shrink->count_objects = pisa_shrink_count;
	shrink->scan_objects = pisa_shrink_scan;
	shrink->seeks = DEFAULT_SEEKS;
	shrinker_register(shrink);

	return 0;
}
subsys_initcall(pisa_init);
