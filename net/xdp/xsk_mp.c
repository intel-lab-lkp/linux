// SPDX-License-Identifier: GPL-2.0
/* AF_XDP RX with explicit return
 *
 * Userspace hands page-sized UMEM chunks to the kernel through the FILL
 * ring, and only XDP_RX_CHUNK_RETURNED gives them back. Each chunk
 * becomes a net_iov of a page pool memory provider, and the device splits it
 * as it splits pages: a chunk may hold several RX buffers, and a packet may
 * span chunks.
 *
 * One context at a time owns the provider state of a queue: the queue's
 * NAPI, in softirq, busy polling or its thread, or a driver operation that
 * runs only while that NAPI cannot use the rings, as a queue restart or an
 * error recovery does. A driver that lets the provider in agrees, see
 * PP_FLAG_ALLOW_XSK_NETMEM. It fills and drains its rings only while
 * the queue's NAPI cannot use them, so the owner reads FILL and changes the
 * chunk states without a lock. The exception is a page pool that goes
 * away: it releases the chunks it never handed out from any context, onto
 * a lock-free list.
 *
 * The kernel maps the chunks through the UMEM mapping, so XDP programs read
 * and write the packets in place. The kernel stores none of its own data in
 * the chunks: the shared info of a packet lives in the buffer pool, see
 * %XDP_FLAGS_SINFO_EXT, and the core turns every verdict that would build an
 * skb or a frame in the buffers into a drop.
 */

#include <linux/nospec.h>
#include <net/netdev_queues.h>
#include <net/netdev_rx_queue.h>
#include <net/page_pool/helpers.h>
#include <net/page_pool/memory_provider.h>
#include <net/xdp_sock_drv.h>

#include "../core/dev.h"
#include "xsk_queue.h"
#include "xsk_mp.h"

#define XSK_MP_DMA_ATTR (DMA_ATTR_WEAK_ORDERING | DMA_ATTR_SKIP_CPU_SYNC)
/* Chunks a refill tops up to with released ones */
#define XSK_MP_RESERVE	32

/* &net_iov.mp_state */
enum {
	/* Userspace has the chunk */
	XSK_MP_USER,
	/* The kernel has it */
	XSK_MP_KERNEL,
};

struct xsk_mp {
	struct xsk_mp_area xa;
	struct device *dev;
	struct xsk_buff_pool *pool;
	/* NULL once no queue uses the provider */
	struct netdev_rx_queue *rxq;
	refcount_t refs;
	/* NULL once no queue refills from the provider. Its consumer is the
	 * owner of the queue, see the top of this file.
	 */
	struct xsk_queue *fq;
	/* One node per chunk: chunks that page pools released, from any
	 * context
	 */
	struct llist_node *nodes;
	struct llist_head released;
};

static void xsk_mp_free(struct xsk_mp *mp)
{
	kvfree(mp->nodes);
	kvfree(mp->xa.area.niovs);
	kfree(mp);
}

static void xsk_mp_put(struct xsk_mp *mp)
{
	if (refcount_dec_and_test(&mp->refs))
		xsk_mp_free(mp);
}

static int xsk_mp_init(struct page_pool *pp)
{
	struct xsk_mp *mp = pp->mp_priv;

	/* Each net_iov is one chunk, mapped for one device */
	if (pp->p.order)
		return -E2BIG;
	if (pp->p.dev != mp->dev || pp->p.offset + pp->p.max_len > PAGE_SIZE)
		return -EINVAL;
	/* A chunk that its page pool takes back from FILL keeps the page
	 * pool info, see xsk_mp_take_fill(), and would miss the callback
	 */
	if (pp->slow.init_callback)
		return -EOPNOTSUPP;
	/* The UMEM needs more chunks than the driver's rings may post at
	 * once, plus the page pool cache. Rings that hold every chunk leave
	 * none to post in place of the ones the device fills. The driver
	 * gives the pages its rings may post in pool_size.
	 */
	if (!pp->p.pool_size)
		return -EINVAL;
	if (pp->p.pool_size + PP_ALLOC_CACHE_SIZE >= mp->xa.area.num_niovs)
		return -ENOSPC;

	refcount_inc(&mp->refs);
	return 0;
}

static void xsk_mp_destroy(struct page_pool *pp)
{
	xsk_mp_put(pp->mp_priv);
}

/* Takes the chunks of FILL entries into the cache of @pp, which holds them
 * from now on: a chunk that userspace has counts against no page pool. It
 * keeps the info of the page pool it went back from, which takes it back
 * cheaply. Returns the number of chunks taken. The owner of the queue is
 * the only consumer of FILL.
 */
static u32 xsk_mp_take_fill(struct xsk_mp *mp, struct page_pool *pp,
			    struct xsk_queue *fq)
{
	struct net_iov *niov, *niovs = mp->xa.area.niovs;
	u32 i, entries, cons, mask, nr, n = 0, held = 0;
	struct xdp_umem_ring *ring;
	netmem_ref netmem;
	bool in_kernel;
	u64 addr;

	/* One cache worth, bounding NAPI work */
	entries = fq ? xskq_cons_nb_entries(fq, PP_ALLOC_CACHE_SIZE) : 0;
	if (!entries)
		return 0;

	nr = mp->xa.area.num_niovs;
	ring = (struct xdp_umem_ring *)fq->ring;
	mask = fq->ring_mask;
	cons = fq->cached_cons;
	for (i = 0; i < entries; i++) {
		addr = ring->desc[(cons + i) & mask];
		niov = &niovs[array_index_nospec((u32)(addr >> PAGE_SHIFT),
						 nr)];
		/* A chunk on FILL twice would be in two places at once. This
		 * pairs with the release that gave it to userspace.
		 */
		in_kernel = smp_load_acquire(&niov->mp_state) != XSK_MP_USER;
		if (unlikely(addr >= (u64)nr << PAGE_SHIFT || in_kernel)) {
			fq->invalid_descs++;
			continue;
		}

		WRITE_ONCE(niov->mp_state, XSK_MP_KERNEL);
		netmem = net_iov_to_netmem(niov);
		if (netmem_get_pp(netmem) == pp)
			held++;
		else
			net_mp_niov_set_page_pool(pp, niov);
		pp->alloc.cache[n++] = netmem;
	}
	net_mp_hold_page_pool(pp, held);

	xskq_cons_release_n(fq, entries);
	__xskq_cons_release(fq);
	return n;
}

/* Tops up the cache of @pp, which holds @n chunks, with chunks that page
 * pools released. A reserve, not a source. Each chunk it adds stays in
 * circulation, so take only what FILL could not give. The owner of the
 * queue is the only consumer of the list, as llist_del_first() needs.
 */
static u32 xsk_mp_take_released(struct xsk_mp *mp, struct page_pool *pp,
				u32 n)
{
	struct llist_node *node;
	struct net_iov *niov;

	/* The page pool cache has 8 entries with 64K pages */
	while (n < min(XSK_MP_RESERVE, PP_ALLOC_CACHE_SIZE)) {
		node = llist_del_first(&mp->released);
		if (!node)
			break;
		niov = &mp->xa.area.niovs[node - mp->nodes];
		net_mp_niov_set_page_pool(pp, niov);
		pp->alloc.cache[n++] = net_iov_to_netmem(niov);
	}
	return n;
}

static netmem_ref xsk_mp_alloc_netmems(struct page_pool *pp, gfp_t gfp)
{
	/* The NAPI owns the need_wakeup flags */
	bool napi = in_softirq() && !in_hardirq();
	struct xsk_mp *mp = pp->mp_priv;
	struct xsk_queue *fq;
	dma_addr_t dma;
	u32 i, n;

	/* An owner outside the NAPI holds the instance lock. The pool keeps
	 * its device while the provider backs a queue, unlike @rxq, which
	 * stop clears.
	 */
	lockdep_assert_once(napi || lockdep_is_held(&mp->pool->netdev->lock));

	/* See xsk_mp_stop() */
	fq = READ_ONCE(mp->fq);
	/* The page pool asks only once its cache is empty */
	n = xsk_mp_take_fill(mp, pp, fq);
	n = xsk_mp_take_released(mp, pp, n);
	/* Ask for a wakeup only while FILL runs dry, as zero copy drivers do:
	 * a wakeup schedules the NAPI, which a busy poller would rather run
	 * itself. Process context refills new queues only and leaves the
	 * flag to bind and to their NAPI, which the driver runs once after a
	 * start.
	 */
	if (napi && fq) {
		if (!n) {
			xsk_set_rx_need_wakeup(mp->pool);
			/* Userspace that put chunks on FILL before it saw the
			 * flag gave no wakeup, and the device may have no
			 * buffer left to raise one, so look at FILL once more.
			 * Pairs with a full barrier in userspace between the
			 * FILL producer and the read of the flag.
			 */
			smp_mb();
			n = xsk_mp_take_fill(mp, pp, fq);
		}
		if (n)
			xsk_clear_rx_need_wakeup(mp->pool);
	}
	if (fq && !n)
		fq->queue_empty_descs++;
	if (!n)
		return 0;

	/* Coherent devices need no sync: test that once per refill */
	if (dma_dev_need_sync(pp->p.dev)) {
		for (i = 0; i < n; i++) {
			dma = page_pool_get_dma_addr_netmem(pp->alloc.cache[i]);
			dma_sync_single_range_for_device(pp->p.dev, dma,
							 pp->p.offset,
							 pp->p.max_len,
							 pp->p.dma_dir);
		}
	}

	pp->alloc.count = n - 1;
	return pp->alloc.cache[n - 1];
}

static bool xsk_mp_release_netmem(struct page_pool *pp, netmem_ref netmem)
{
	struct net_iov *niov = netmem_to_net_iov(netmem);
	struct xsk_mp *mp = pp->mp_priv;

	net_mp_niov_clear_page_pool(niov);
	llist_add(&mp->nodes[net_iov_idx(niov)], &mp->released);
	return false;
}

static int xsk_mp_nl_fill(void *mp_priv, struct sk_buff *rsp,
			  struct netdev_rx_queue *rxq)
{
	/* Queue dumps show NETDEV_A_QUEUE_XSK through the queue's pool */
	if (rxq)
		return 0;
	return nla_put_empty_nest(rsp, NETDEV_A_PAGE_POOL_XSK);
}

/* No queue DMAs to the UMEM any longer: the queue restarted without the
 * provider, or the device went away, so nothing refills from it
 */
static void xsk_mp_stop(struct xsk_mp *mp)
{
	struct xsk_queue *fq = mp->fq;

	WRITE_ONCE(mp->rxq, NULL);
	WRITE_ONCE(mp->fq, NULL);
	/* Wait for wakeups that found the provider or the queue */
	synchronize_net();
	if (fq)
		xp_dma_unmap(mp->pool, XSK_MP_DMA_ATTR);
}

/* Device unregister, after the queue stopped */
static void xsk_mp_uninstall(void *mp_priv, struct netdev_rx_queue *rxq)
{
	memset(&rxq->mp_params, 0, sizeof(rxq->mp_params));
	xsk_mp_stop(mp_priv);
}

static const struct memory_provider_ops xsk_mp_ops = {
	.alloc_netmems	= xsk_mp_alloc_netmems,
	.release_netmem	= xsk_mp_release_netmem,
	.init		= xsk_mp_init,
	.destroy	= xsk_mp_destroy,
	.nl_fill	= xsk_mp_nl_fill,
	.uninstall	= xsk_mp_uninstall,
};

/* The core marks the buffers of such a page pool, see xdp_mark_xsk_umem() */
struct xsk_mp_area *xsk_mp_pp_area(const struct page_pool *pp)
{
	struct xsk_mp *mp;

	if (pp->mp_ops != &xsk_mp_ops)
		return NULL;
	mp = pp->mp_priv;
	return &mp->xa;
}

static struct xsk_mp *xsk_mp_create(struct xsk_buff_pool *pool,
				    struct device *dev)
{
	u32 i, nr = pool->umem->chunks;
	struct net_iov *niov;
	struct xsk_mp *mp;
	dma_addr_t dma;

	mp = kzalloc_obj(*mp, GFP_KERNEL_ACCOUNT);
	if (!mp)
		return ERR_PTR(-ENOMEM);

	mp->xa.area.niovs = kvcalloc(nr, sizeof(*niov), GFP_KERNEL_ACCOUNT);
	mp->nodes = kvcalloc(nr, sizeof(*mp->nodes), GFP_KERNEL_ACCOUNT);
	if (!mp->xa.area.niovs || !mp->nodes) {
		xsk_mp_free(mp);
		return ERR_PTR(-ENOMEM);
	}

	mp->xa.area.num_niovs = nr;
	/* Chunks are pages, see XDP_UMEM_EXPLICIT_RETURN */
	mp->xa.vaddr = pool->addrs;
	mp->xa.vsize = (size_t)nr << PAGE_SHIFT;
	mp->xa.shift = PAGE_SHIFT;
	/* XDP runs on the queue only while the pool is bound, see
	 * xsk_mp_unbind()
	 */
	mp->xa.sinfo = &pool->sinfo;
	mp->dev = dev;
	mp->pool = pool;
	mp->fq = pool->fq;
	init_llist_head(&mp->released);
	refcount_set(&mp->refs, 1);

	/* Chunks are pages, see XDP_UMEM_EXPLICIT_RETURN */
	for (i = 0; i < nr; i++) {
		niov = &mp->xa.area.niovs[i];
		dma = pool->dma_pages[i] & ~XSK_NEXT_PG_CONTIG_MASK;
		net_iov_init(niov, &mp->xa.area, NET_IOV_XSK);
		if (net_mp_niov_set_dma_addr(niov, dma)) {
			xsk_mp_free(mp);
			return ERR_PTR(-ERANGE);
		}
	}

	return mp;
}

/* Sockets sharing the pool find no provider after the grace period of
 * xsk_mp_stop(), see xsk_wakeup()
 */
static void xsk_mp_detach(struct xsk_buff_pool *pool)
{
	struct xsk_mp *mp = pool->mp;

	WRITE_ONCE(pool->mp, NULL);
	xsk_mp_stop(mp);
	xsk_mp_put(mp);
	static_branch_dec(&xsk_mp_key);
}

/**
 * xsk_mp_bind - install the UMEM of @pool as the provider of an RX queue
 * @pool: buffer pool with an XDP_UMEM_EXPLICIT_RETURN UMEM
 * @dev: device of the queue
 * @queue_id: RX queue
 * @flags: bind flags
 *
 * Context: RTNL and the instance lock of @dev.
 * Return: 0 on success. No copy mode takes over on error.
 */
int xsk_mp_bind(struct xsk_buff_pool *pool, struct net_device *dev,
		u16 queue_id, u16 flags)
{
	struct pp_memory_provider_params p = { .mp_ops = &xsk_mp_ops };
	u32 needed = NETDEV_XDP_ACT_BASIC | NETDEV_XDP_ACT_REDIRECT;
	struct device *dma_dev;
	struct xsk_mp *mp;
	int err;

	/* The provider changes what the program of the queue does to every
	 * packet, and keeps the program from going
	 */
	if (!capable(CAP_NET_ADMIN))
		return -EPERM;

	/* Without a wakeup, a queue that used up the FILL ring stays dry */
	if (!(flags & XDP_USE_NEED_WAKEUP))
		return -EINVAL;

	if (flags & XDP_USE_SG)
		needed |= NETDEV_XDP_ACT_RX_SG;
	/* The queue must receive, and the device must take the queue back
	 * and run programs on what it gives the socket
	 */
	if (!dev->queue_mgmt_ops || (dev->xdp_features & needed) != needed ||
	    queue_id >= dev->real_num_rx_queues)
		return -EOPNOTSUPP;

	/* The program of another device would see a leased queue's packets */
	if (netif_rxq_is_leased(dev, queue_id))
		return -EOPNOTSUPP;

	/* The device of the queue's page pools, which may differ per queue */
	dma_dev = netdev_queue_get_dma_dev(dev, queue_id, NETDEV_QUEUE_TYPE_RX);
	/* A device may have no queue DMA device while it is down */
	if (!dma_dev)
		return netif_running(dev) ? -EOPNOTSUPP : -ENETDOWN;

	/* Without a program, drivers would build skbs from the buffers */
	if (!dev_xdp_drv_prog_held(dev))
		return -ENOENT;

	err = xp_dma_map(pool, dma_dev, XSK_MP_DMA_ATTR, pool->umem->pgs,
			 pool->umem->npgs);
	if (err)
		return err;
	/* A shared UMEM keeps the map of its first device, as devmem refuses */
	if (pool->dev != dma_dev) {
		xp_dma_unmap(pool, XSK_MP_DMA_ATTR);
		return -EOPNOTSUPP;
	}

	mp = xsk_mp_create(pool, dma_dev);
	if (IS_ERR(mp)) {
		xp_dma_unmap(pool, XSK_MP_DMA_ATTR);
		return PTR_ERR(mp);
	}

	/* Until the first refill of the NAPI: the queue may need FILL to
	 * start. Set before the NAPI runs, which owns the flags after that.
	 */
	xsk_set_rx_need_wakeup(pool);

	/* The core keeps provider buffers to the socket once the queue runs */
	static_branch_inc(&xsk_mp_key);
	mp->rxq = __netif_get_rx_queue(dev, queue_id);
	pool->mp = mp;
	p.mp_priv = mp;
	/* The chunks back whole packets, which go only to this socket */
	p.xsk = 1;
	err = netif_mp_open_rxq(dev, queue_id, &p, NULL);
	if (err) {
		xsk_mp_detach(pool);
		return err;
	}

	return 0;
}

/* Context: RTNL and the instance lock of the device */
void xsk_mp_unbind(struct xsk_buff_pool *pool)
{
	struct pp_memory_provider_params p = {
		.mp_ops = &xsk_mp_ops,
		.mp_priv = pool->mp,
	};
	struct xsk_mp *mp = pool->mp;

	/* Unregister may have uninstalled the provider already. A queue that
	 * cannot restart without it may still use the UMEM: stop the device.
	 */
	if (READ_ONCE(mp->rxq) &&
	    netif_mp_close_rxq(pool->netdev, pool->queue_id, &p))
		netif_close(pool->netdev);
	xsk_mp_detach(pool);
}
