// SPDX-License-Identifier: GPL-2.0
/*
 * Page pool memory provider backed by premapped 2 MiB chunks.
 *
 * Each chunk is a 2 MiB block, aligned to 2 MiB, mapped for one device with a
 * single dma_map_page_attrs() and split into pages of the pool's order. Page i
 * of a chunk is at the chunk's DMA address plus i times the size of a page.
 *
 * A page is free (held by the provider alone), issued (handed out to the
 * page_pool with page->dma_addr set), or an orphan (returned by the page_pool
 * while external references remain). The provider keeps its own reference on
 * an orphan so the device never writes to a page that was freed and reused,
 * and reclaims it once that reference is the last one.
 *
 * A chunk none of whose pages is issued is unused and is unmapped and freed
 * immediately, unless it is the only chunk with free pages.
 *
 * When net.core.netdev_dma_provider is set, page_pool attaches this provider
 * to pools that map pages smaller than 2 MiB for receive only, for a netdev,
 * unless their queue has a provider already. Each pool has its own chunks.
 * When no chunk page can be had, the pool gets single pages from page_pool's
 * own slow path, which maps, tracks and unmaps them as usual.
 */

#include <linux/bitmap.h>
#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/dma-mapping.h>
#include <linux/gfp.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/nodemask.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/topology.h>
#include <linux/xarray.h>
#include <net/net_debug.h>
#include <net/page_pool/memory_provider.h>
#include <trace/events/page_pool.h>

#include "dev.h"
#include "netdev_dma.h"
#include "page_pool_priv.h"

#define NETDEV_DMA_CHUNK_SIZE	SZ_2M
#define NETDEV_DMA_CHUNK_ORDER	(21 - PAGE_SHIFT)
#define NETDEV_DMA_CHUNK_PAGES	BIT(NETDEV_DMA_CHUNK_ORDER)

#define NETDEV_DMA_ATTRS	(DMA_ATTR_SKIP_CPU_SYNC | DMA_ATTR_WEAK_ORDERING)
/*
 * Chunks with orphans scanned per reclaim pass: each may have hundreds of
 * orphans to check, under the lock and often in NAPI.
 */
#define NETDEV_DMA_RECLAIM_MAX	8

int sysctl_netdev_dma_provider __read_mostly;

struct netdev_dma_chunk {
	struct page		*base;		/* first page of the block */
	dma_addr_t		dma;		/* valid while mapped */
	int			nid;
	unsigned int		order;		/* of its pages */
	bool			mapped;		/* false only after scrub */
	unsigned int		nr_free;	/* pages ready to hand out */
	unsigned int		nr_orphans;	/* released with other refs */
	struct list_head	list;		/* priv->partial, or to free */
	struct list_head	orphan_list;	/* priv->orphaned */
	DECLARE_BITMAP(free, NETDEV_DMA_CHUNK_PAGES);
	DECLARE_BITMAP(orphan, NETDEV_DMA_CHUNK_PAGES);
};

/*
 * Per-page_pool state stored in pool->mp_priv. A chunk is usable if it is
 * mapped and on the node pages are taken from.
 */
struct netdev_dma_priv {
	spinlock_t		lock;		/* priv and its chunks */
	struct list_head	partial;	/* usable, with free pages */
	struct list_head	orphaned;	/* chunks with orphans */
	struct xarray		chunks;		/* by pfn >> chunk order */
	int			nid;		/* node pages are taken from */
	bool			dead;		/* unmapped for good by scrub */
};

static unsigned long netdev_dma_chunk_key(const struct page *page)
{
	return page_to_pfn(page) >> NETDEV_DMA_CHUNK_ORDER;
}

/* Number of pages in @chunk */
static unsigned int netdev_dma_chunk_pages(const struct netdev_dma_chunk *chunk)
{
	return NETDEV_DMA_CHUNK_PAGES >> chunk->order;
}

static unsigned int netdev_dma_page_idx(const struct netdev_dma_chunk *chunk,
					const struct page *page)
{
	return (page_to_pfn(page) & (NETDEV_DMA_CHUNK_PAGES - 1)) >>
	       chunk->order;
}

static struct page *netdev_dma_chunk_page(const struct netdev_dma_chunk *chunk,
					  unsigned int idx)
{
	return chunk->base + (idx << chunk->order);
}

/* The pool's node, or the local one if it has none or no memory */
static int netdev_dma_pool_nid(const struct page_pool *pool)
{
	int nid = pool->p.nid;

	if (nid == NUMA_NO_NODE || !node_state(nid, N_MEMORY))
		nid = numa_mem_id();
	return nid;
}

static bool netdev_dma_chunk_usable(const struct netdev_dma_priv *priv,
				    const struct netdev_dma_chunk *chunk)
{
	return chunk->mapped && chunk->nid == priv->nid;
}

static bool netdev_dma_chunk_unused(const struct netdev_dma_chunk *chunk)
{
	return (chunk->nr_free + chunk->nr_orphans) ==
	       netdev_dma_chunk_pages(chunk);
}

/*
 * The page allocator leaves free list pointers where page_pool keeps its
 * signature and pool, which would also read as the pfmemalloc flag.
 */
static void netdev_dma_init_page(struct page *page)
{
	netmem_ref netmem = page_to_netmem(page);

	page->pp_magic = 0;
	netmem_set_pp(netmem, NULL);
	netmem_set_dma_addr(netmem, 0);
}

/* Allocate and map a block on @nid without reclaim or compaction */
static struct netdev_dma_chunk *
netdev_dma_create_chunk(struct page_pool *pool, int nid, gfp_t gfp)
{
	gfp_t block_gfp = (gfp & (__GFP_DMA | __GFP_DMA32)) | __GFP_THISNODE |
			  __GFP_NORETRY | __GFP_NOWARN | __GFP_NOMEMALLOC;
	struct netdev_dma_chunk *chunk;
	struct page *base;
	dma_addr_t dma;
	unsigned int i;

	base = alloc_pages_node(nid, block_gfp, NETDEV_DMA_CHUNK_ORDER);
	if (!base)
		return NULL;
	chunk = kzalloc_node(sizeof(*chunk), GFP_NOWAIT | __GFP_NOWARN, nid);
	if (!chunk)
		goto free_block;
	dma = dma_map_page_attrs(pool->p.dev, base, 0, NETDEV_DMA_CHUNK_SIZE,
				 pool->p.dma_dir, NETDEV_DMA_ATTRS);
	if (dma_mapping_error(pool->p.dev, dma))
		goto free_chunk;

	chunk->base = base;
	chunk->order = pool->p.order;
	if (!chunk->order)
		split_page(base, NETDEV_DMA_CHUNK_ORDER);
	else if (split_page_compound(base, NETDEV_DMA_CHUNK_ORDER,
				     chunk->order))
		goto unmap;	/* someone holds a speculative reference */
	for (i = 0; i < netdev_dma_chunk_pages(chunk); i++) {
		struct page *page = netdev_dma_chunk_page(chunk, i);

		netdev_dma_init_page(page);
		/* split_page_compound() returns its pages frozen */
		if (chunk->order)
			page_ref_unfreeze(page, 1);
	}
	chunk->dma = dma;
	chunk->nid = nid;
	chunk->mapped = true;
	chunk->nr_free = netdev_dma_chunk_pages(chunk);
	bitmap_fill(chunk->free, netdev_dma_chunk_pages(chunk));
	INIT_LIST_HEAD(&chunk->list);
	INIT_LIST_HEAD(&chunk->orphan_list);
	return chunk;

unmap:
	dma_unmap_page_attrs(pool->p.dev, dma, NETDEV_DMA_CHUNK_SIZE,
			     pool->p.dma_dir, NETDEV_DMA_ATTRS);
free_chunk:
	kfree(chunk);
free_block:
	__free_pages(base, NETDEV_DMA_CHUNK_ORDER);
	return NULL;
}

/* Under the lock only, so that netdev_dma_scrub() cannot miss an unmap */
static void netdev_dma_unmap_chunk(struct page_pool *pool,
				   struct netdev_dma_chunk *chunk)
{
	struct netdev_dma_priv *priv = pool->mp_priv;

	lockdep_assert_held(&priv->lock);
	if (!chunk->mapped)
		return;
	chunk->mapped = false;
	dma_unmap_page_attrs(pool->p.dev, chunk->dma, NETDEV_DMA_CHUNK_SIZE,
			     pool->p.dma_dir, NETDEV_DMA_ATTRS);
}

/*
 * Take @chunk out of @pool, unmapped, onto @dead, to be freed once the lock is
 * dropped. It leaves the xarray before its pages can be freed and reused.
 */
static void netdev_dma_retire_chunk(struct page_pool *pool,
				    struct netdev_dma_chunk *chunk,
				    struct list_head *dead)
{
	struct netdev_dma_priv *priv = pool->mp_priv;

	lockdep_assert_held(&priv->lock);
	list_move(&chunk->list, dead);
	list_del_init(&chunk->orphan_list);
	netdev_dma_unmap_chunk(pool, chunk);
	xa_erase(&priv->chunks, netdev_dma_chunk_key(chunk->base));
}

/*
 * Drop the provider's reference to each page of unmapped chunks, and free them.
 * Order-0 pages without other references go back to the page allocator in
 * runs; compound pages, which __free_contig_range() does not take, one by one.
 */
static void netdev_dma_free_chunk(struct list_head *dead)
{
	struct netdev_dma_chunk *chunk, *tmp;
	unsigned int i;

	list_for_each_entry_safe(chunk, tmp, dead, list) {
		if (!chunk->order)
			__free_contig_range(page_to_pfn(chunk->base),
					    NETDEV_DMA_CHUNK_PAGES);
		else
			for (i = 0; i < netdev_dma_chunk_pages(chunk); i++)
				put_page(netdev_dma_chunk_page(chunk, i));
		kfree(chunk);
	}
	INIT_LIST_HEAD(dead);
}

static void netdev_dma_put_free_page(struct netdev_dma_priv *priv,
				     struct netdev_dma_chunk *chunk,
				     unsigned int idx)
{
	lockdep_assert_held(&priv->lock);
	__set_bit(idx, chunk->free);
	chunk->nr_free++;
	if (!netdev_dma_chunk_usable(priv, chunk))
		return;
	if (list_empty(&chunk->list))
		list_add(&chunk->list, &priv->partial);
}

/*
 * Reclaim orphans that only the provider still references. Scan a few chunks
 * with orphans and stop at the first one that gives a page back.
 */
static noinline void netdev_dma_reclaim_orphans(struct netdev_dma_priv *priv)
{
	struct netdev_dma_chunk *chunk, *first = NULL;
	bool reclaimed = false;
	unsigned int i, idx;
	struct page *page;

	lockdep_assert_held(&priv->lock);
	/*
	 * Go around the list: a chunk that was looked at moves to the tail, so
	 * the next pass starts after it, and this pass ends when it is back at
	 * its first chunk.
	 */
	for (i = 0; i < NETDEV_DMA_RECLAIM_MAX && !reclaimed; i++) {
		chunk = list_first_entry_or_null(&priv->orphaned,
						 struct netdev_dma_chunk,
						 orphan_list);
		if (!chunk || chunk == first)
			break;
		if (!first)
			first = chunk;
		list_move_tail(&chunk->orphan_list, &priv->orphaned);
		if (!netdev_dma_chunk_usable(priv, chunk))
			continue;
		for_each_set_bit(idx, chunk->orphan,
				 netdev_dma_chunk_pages(chunk)) {
			page = netdev_dma_chunk_page(chunk, idx);
			if (page_ref_count(page) != 1)
				continue;
			__clear_bit(idx, chunk->orphan);
			chunk->nr_orphans--;
			netdev_dma_put_free_page(priv, chunk, idx);
			reclaimed = true;
		}
		if (!chunk->nr_orphans)
			list_del_init(&chunk->orphan_list);
	}
}

/*
 * Take up to @nr free pages, using up the first chunk on @partial first. When
 * there is no free page, orphans are reclaimed first.
 */
static unsigned int netdev_dma_pop_free_pages(struct netdev_dma_priv *priv,
					      struct page **pages,
					      unsigned int nr)
{
	struct netdev_dma_chunk *chunk;
	unsigned int n = 0, idx;
	struct page *page;
	dma_addr_t dma;

	lockdep_assert_held(&priv->lock);
	if (unlikely(list_empty(&priv->partial)))
		netdev_dma_reclaim_orphans(priv);
	while (n < nr && !list_empty(&priv->partial)) {
		chunk = list_first_entry(&priv->partial,
					 struct netdev_dma_chunk, list);
		do {
			idx = find_first_bit(chunk->free,
					     netdev_dma_chunk_pages(chunk));
			__clear_bit(idx, chunk->free);
			page = netdev_dma_chunk_page(chunk, idx);
			dma = chunk->dma +
			      ((dma_addr_t)idx << (PAGE_SHIFT + chunk->order));
			page_pool_set_dma_addr_netmem(page_to_netmem(page),
						      dma);
			pages[n++] = page;
		} while (--chunk->nr_free && n < nr);
		if (!chunk->nr_free)
			list_del_init(&chunk->list);
	}
	return n;
}

/*
 * The node changes when a page pool follows its NAPI to another node
 * (page_pool_nid_changed()); page_pool then stops recycling pages of the old
 * node. Take the chunks there off @partial, which so holds only usable chunks,
 * and free them as they become unused. Only the alloc side calls this, so it
 * alone writes priv->nid.
 */
static noinline void netdev_dma_change_node(struct page_pool *pool, int nid)
{
	struct netdev_dma_priv *priv = pool->mp_priv;
	struct netdev_dma_chunk *chunk, *tmp;
	LIST_HEAD(dead);

	spin_lock_bh(&priv->lock);
	priv->nid = nid;
	list_for_each_entry_safe(chunk, tmp, &priv->partial, list) {
		if (netdev_dma_chunk_unused(chunk))
			netdev_dma_retire_chunk(pool, chunk, &dead);
		else
			list_del_init(&chunk->list);
	}
	spin_unlock_bh(&priv->lock);
	netdev_dma_free_chunk(&dead);
}

/*
 * No free page is left: create a chunk on @nid and take up to @nr pages from
 * it. Only __GFP_DMA and __GFP_DMA32 of @gfp are used for the chunk.
 */
static noinline unsigned int netdev_dma_add_chunk(struct page_pool *pool,
						  int nid, gfp_t gfp,
						  struct page **pages,
						  unsigned int nr)
{
	struct netdev_dma_priv *priv = pool->mp_priv;
	struct netdev_dma_chunk *chunk;
	unsigned int n = 0;
	LIST_HEAD(dead);

	chunk = netdev_dma_create_chunk(pool, nid, gfp);
	if (!chunk)
		return 0;

	spin_lock_bh(&priv->lock);
	if (priv->dead ||
	    xa_insert(&priv->chunks, netdev_dma_chunk_key(chunk->base), chunk,
		      GFP_NOWAIT | __GFP_NOWARN)) {
		netdev_dma_unmap_chunk(pool, chunk);
		list_add(&chunk->list, &dead);
	} else {
		list_add(&chunk->list, &priv->partial);
		n = netdev_dma_pop_free_pages(priv, pages, nr);
	}
	spin_unlock_bh(&priv->lock);
	netdev_dma_free_chunk(&dead);
	return n;
}

/*
 * Get up to @nr free pages, with page->dma_addr set. A chunk is created on
 * @nid only when there is no free page.
 */
static unsigned int netdev_dma_get_pages(struct page_pool *pool, int nid,
					 gfp_t gfp, struct page **pages,
					 unsigned int nr)
{
	struct netdev_dma_priv *priv = pool->mp_priv;
	unsigned int n;

	if (unlikely(priv->nid != nid))
		netdev_dma_change_node(pool, nid);

	spin_lock_bh(&priv->lock);
	n = netdev_dma_pop_free_pages(priv, pages, nr);
	spin_unlock_bh(&priv->lock);
	if (likely(n))
		return n;

	return netdev_dma_add_chunk(pool, nid, gfp, pages, nr);
}

static netmem_ref netdev_dma_alloc_netmems(struct page_pool *pool, gfp_t gfp)
{
	/* The alloc cache is empty: fill it in place, as the slow path does */
	struct page **pages = (struct page **)pool->alloc.cache;
	unsigned int n, i;

	n = netdev_dma_get_pages(pool, netdev_dma_pool_nid(pool), gfp, pages,
				 PP_ALLOC_CACHE_REFILL);
	if (!n)
		return __page_pool_alloc_netmems_slow(pool, gfp);

	for (i = 0; i < n; i++) {
		netmem_ref netmem = page_to_netmem(pages[i]);

		page_pool_set_pp_info(pool, netmem);
		if (pool->dma_sync && dma_dev_need_sync(pool->p.dev))
			dma_sync_single_range_for_device(pool->p.dev,
							 page_pool_get_dma_addr_netmem(netmem),
							 pool->p.offset,
							 pool->p.max_len,
							 pool->p.dma_dir);
		pool->pages_state_hold_cnt++;
		trace_page_pool_state_hold(pool, netmem,
					   pool->pages_state_hold_cnt);
	}
	pool->alloc.count = n;
	return pool->alloc.cache[--pool->alloc.count];
}

/*
 * Take a chunk page back and clear its page_pool fields. Returns true for a
 * page from page_pool's slow path, which page_pool then unmaps and frees.
 */
static bool netdev_dma_release_netmem(struct page_pool *pool, netmem_ref netmem)
{
	struct netdev_dma_priv *priv = pool->mp_priv;
	struct page *page = netmem_to_page(netmem);
	struct netdev_dma_chunk *chunk;
	unsigned int idx;
	LIST_HEAD(dead);

	/*
	 * An issued page keeps its chunk alive, and any other page is not
	 * found, as a chunk leaves the xarray before its pages are freed.
	 */
	chunk = xa_load(&priv->chunks, netdev_dma_chunk_key(page));
	if (!chunk)
		return true;
	idx = netdev_dma_page_idx(chunk, page);

	/* Before the page is free: an alloc may hand it out right away */
	page_pool_clear_pp_info(netmem);
	page_pool_set_dma_addr_netmem(netmem, 0);

	spin_lock_bh(&priv->lock);
	/* Released twice? */
	DEBUG_NET_WARN_ON_ONCE(test_bit(idx, chunk->free) ||
			       test_bit(idx, chunk->orphan));
	if (page_ref_count(page) == 1) {
		netdev_dma_put_free_page(priv, chunk, idx);
	} else {
		__set_bit(idx, chunk->orphan);
		if (!chunk->nr_orphans++)
			list_add_tail(&chunk->orphan_list, &priv->orphaned);
	}
	/*
	 * Keep an unused chunk if it is the only one with free pages. Else,
	 * when a ring drains between bursts, the chunk would be unmapped and
	 * freed, and the next alloc would allocate and map a new one.
	 */
	if (netdev_dma_chunk_unused(chunk) &&
	    (priv->dead || !netdev_dma_chunk_usable(priv, chunk) ||
	     chunk->nr_orphans || !list_is_singular(&priv->partial)))
		netdev_dma_retire_chunk(pool, chunk, &dead);
	spin_unlock_bh(&priv->lock);
	netdev_dma_free_chunk(&dead);
	return false;
}

/* Allocate and set up the pool's own state. May sleep. */
static int netdev_dma_init(struct page_pool *pool)
{
	int nid = netdev_dma_pool_nid(pool);
	struct netdev_dma_priv *priv;

	priv = kzalloc_node(sizeof(*priv), GFP_KERNEL, nid);
	if (!priv)
		return -ENOMEM;

	spin_lock_init(&priv->lock);
	INIT_LIST_HEAD(&priv->partial);
	INIT_LIST_HEAD(&priv->orphaned);
	xa_init(&priv->chunks);
	priv->nid = nid;

	pool->mp_priv = priv;
	pool->readable = true;
	return 0;
}

/*
 * The pool is being destroyed: unmap every chunk for good, before the device
 * goes. Chunks with pages still issued are freed when their last page comes
 * back.
 */
static void netdev_dma_scrub(struct page_pool *pool)
{
	struct netdev_dma_priv *priv = pool->mp_priv;
	struct netdev_dma_chunk *chunk;
	unsigned long key = 0;
	LIST_HEAD(dead);

	spin_lock_bh(&priv->lock);
	priv->dead = true;
	/* Look each chunk up under the lock: a release may free it meanwhile */
	while ((chunk = xa_find(&priv->chunks, &key, ULONG_MAX, XA_PRESENT))) {
		if (netdev_dma_chunk_unused(chunk)) {
			netdev_dma_retire_chunk(pool, chunk, &dead);
		} else {
			netdev_dma_unmap_chunk(pool, chunk);
			list_del_init(&chunk->list);
		}
		spin_unlock_bh(&priv->lock);
		netdev_dma_free_chunk(&dead);
		key++;
		spin_lock_bh(&priv->lock);
	}
	spin_unlock_bh(&priv->lock);
}

/* None of the pool's pages is issued any more */
static void netdev_dma_destroy(struct page_pool *pool)
{
	struct netdev_dma_priv *priv = pool->mp_priv;

	WARN_ON_ONCE(!xa_empty(&priv->chunks));
	xa_destroy(&priv->chunks);
	kfree(priv);
	pool->mp_priv = NULL;
}

static int netdev_dma_nl_fill(void *mp_priv, struct sk_buff *rsp,
			      struct netdev_rx_queue *rxq)
{
	return 0;
}

static const struct memory_provider_ops netdev_dma_ops = {
	.alloc_netmems	= netdev_dma_alloc_netmems,
	.release_netmem	= netdev_dma_release_netmem,
	.init		= netdev_dma_init,
	.destroy	= netdev_dma_destroy,
	.scrub		= netdev_dma_scrub,
	.nl_fill	= netdev_dma_nl_fill,
};

static bool netdev_dma_pool_eligible(const struct page_pool *pool)
{
	struct device *dev = pool->p.dev;

	BUILD_BUG_ON(PAGE_SHIFT > 21);

	/* page->dma_addr may be too small for a chunk page's DMA address */
	if (NETMEM_32BIT_ARCH_WITH_64BIT_DMA)
		return false;
	/* Not for control queues, XDP_TX pools or pages as large as a chunk */
	if (!pool->dma_map || pool->p.order >= NETDEV_DMA_CHUNK_ORDER ||
	    pool->p.dma_dir != DMA_FROM_DEVICE || !pool->slow.netdev ||
	    get_order(NETDEV_DMA_CHUNK_SIZE) > MAX_PAGE_ORDER)
		return false;
	/* Larger mappings would bounce, e.g. if not all RAM is reachable */
	return dma_max_mapping_size(dev) >= NETDEV_DMA_CHUNK_SIZE;
}

/*
 * Called by page_pool_init() for a pool without a provider. Leaves the pool
 * alone if net.core.netdev_dma_provider is off or the pool is not eligible.
 */
void netdev_dma_attach(struct page_pool *pool)
{
	if (READ_ONCE(sysctl_netdev_dma_provider) &&
	    netdev_dma_pool_eligible(pool))
		pool->mp_ops = &netdev_dma_ops;
}
