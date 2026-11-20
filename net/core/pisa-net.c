// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * PISA networking helpers: leaf device TX flag cache, small skb head slab
 * cache, and MSG_ZEROCOPY user page upgrade.
 * See Documentation/core-api/pisa.rst for the architecture overview.
 */

#include <linux/device.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/pisa.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/uio.h>
#include <net/hotdata.h>
#include <net/pisa.h>

/* Enabled while at least one device has pisa_tx_bufs set. */
DEFINE_STATIC_KEY_FALSE(net_pisa_tx_bufs_key);
EXPORT_SYMBOL(net_pisa_tx_bufs_key);

int net_pisa_tx_bufs_set(struct device *dev, bool val)
{
	static DEFINE_MUTEX(lock);

	guard(mutex)(&lock);
	if (dev->pisa_tx_bufs != val) {
		WRITE_ONCE(dev->pisa_tx_bufs, val);
		if (val)
			static_branch_inc(&net_pisa_tx_bufs_key);
		else
			static_branch_dec(&net_pisa_tx_bufs_key);
	}
	return 0;
}

/*
 * Enabled while at least one device has pisa_tx_skb_heads set; small TX skb
 * heads (__GFP_PISA) are allocated from skbuff_small_head_pisa.
 */
DEFINE_STATIC_KEY_FALSE(net_pisa_tx_skb_heads_key);
EXPORT_SYMBOL(net_pisa_tx_skb_heads_key);

static struct kmem_cache *pisa_skb_small_head_cache __read_mostly;

/* Lazily initialize skbuff_small_head_pisa on first enable. */
static int pisa_skb_head_init(void)
{
	unsigned int size = kmem_cache_size(net_hotdata.skb_small_head_cache);
	struct kmem_cache_args args = {
		/* As skbuff_small_head, see skb_init(). */
		.useroffset	= 0,
		.usersize	= SKB_WITH_OVERHEAD(size),
		.sheaf_capacity	= 32,
	};
	static DEFINE_MUTEX(mutex);
	struct kmem_cache *s;

	guard(mutex)(&mutex);
	if (pisa_skb_small_head_cache)
		return 0;

	/* No slab is allocated before the cache is published below. */
	s = kmem_cache_create("skbuff_small_head_pisa", size, &args,
			      SLAB_HWCACHE_ALIGN | SLAB_NO_MERGE | SLAB_CACHE_PISA_RO);
	if (!s)
		return -ENOMEM;
	WRITE_ONCE(pisa_skb_small_head_cache, s);
	return 0;
}

int net_pisa_tx_skb_heads_set(struct device *dev, bool val)
{
	static DEFINE_MUTEX(lock);

	if (val) {
		int ret = pisa_skb_head_init();

		if (ret)
			return ret;
	}

	guard(mutex)(&lock);
	if (dev->pisa_tx_skb_heads != val) {
		WRITE_ONCE(dev->pisa_tx_skb_heads, val);
		if (val)
			static_branch_inc(&net_pisa_tx_skb_heads_key);
		else
			static_branch_dec(&net_pisa_tx_skb_heads_key);
	}
	return 0;
}

void *__pisa_skb_head_alloc_node(gfp_t flags, int node)
{
	return kmem_cache_alloc_node(pisa_skb_small_head_cache,
				     flags | __GFP_NOMEMALLOC | __GFP_NOWARN, node);
}

/*
 * The sysfs attributes pisa_tx_bufs, pisa_tx_skb_heads and pisa_tx_zerocopy
 * live on the device that does DMA: the closest ancestor of a leaf net_device
 * that has a dma_mask (dev->dev.parent, or further up behind bus glue such as
 * virtio).
 * A socket route (dst->dev) may instead point to an upper virtual net_device
 * (bond, VLAN, ipvlan, etc.), whose leaves are its lower devices.
 * Walking lower devices via netdev_walk_all_lower_dev_rcu() on every TX
 * allocation would be too expensive, so dev->pisa_tx_flags_tstamp caches the walk
 * result on the net_device and refreshes it at most once every 256 jiffies:
 *   bit 0 (PISA_TX_FLAG_BUFS):       pisa_tx_bufs enabled on lower device(s)
 *   bit 1 (PISA_TX_FLAG_HEADS):      pisa_tx_skb_heads enabled on lower device(s)
 *   bit 3 (PISA_TX_FLAG_ZC):         pisa_tx_zerocopy enabled on lower device(s)
 *   bits 31..8 (PISA_TX_TSTAMP_MASK):  upper 24 bits of (u32)jiffies
 */
static u32 pisa_tx_flags(const struct net_device *dev)
{
	const struct device *parent = dev->dev.parent;
	u32 flags = 0;

	while (parent && !parent->dma_mask)
		parent = parent->parent;
	if (parent) {
		if (READ_ONCE(parent->pisa_tx_bufs))
			flags |= PISA_TX_FLAG_BUFS;
		if (READ_ONCE(parent->pisa_tx_skb_heads))
			flags |= PISA_TX_FLAG_HEADS;
		if (READ_ONCE(parent->pisa_tx_zerocopy))
			flags |= PISA_TX_FLAG_ZC;
	}
	return flags;
}

/* MACsec encrypts in software above its lower device: its cleartext must stay out of PISA. */
static bool pisa_tx_dev_excluded(const struct net_device *dev)
{
	return netif_is_macsec(dev);
}

/* A leaf has no lower devices; what its parent device is does not matter. */
static bool pisa_tx_dev_is_leaf(const struct net_device *dev)
{
	return list_empty(&dev->adj_list.lower);
}

/* Every leaf must have opted in; a leaf without a DMA device (veth, tun, ...) has not. */
static int pisa_tx_flags_walk(struct net_device *dev, struct netdev_nested_priv *priv)
{
	uintptr_t flags = (uintptr_t)priv->data;

	if (pisa_tx_dev_excluded(dev))
		flags = BIT(2);
	else if (pisa_tx_dev_is_leaf(dev))
		flags = (flags & pisa_tx_flags(dev)) | BIT(2);
	priv->data = (void *)flags;
	return 0;
}

/* Slow path of __pisa_tx_gfp(): refresh dev->pisa_tx_flags_tstamp. */
u32 pisa_tx_flags_refresh(struct net_device *dev, u32 now)
{
	if (pisa_tx_dev_excluded(dev)) {
		/* No flags. */
	} else if (pisa_tx_dev_is_leaf(dev)) {
		now |= pisa_tx_flags(dev);
	} else {
		struct netdev_nested_priv priv = {
			.data = (void *)(uintptr_t)(PISA_TX_FLAG_BUFS | PISA_TX_FLAG_HEADS |
						    PISA_TX_FLAG_ZC),
		};

		rcu_read_lock();
		netdev_walk_all_lower_dev_rcu(dev, pisa_tx_flags_walk, &priv);
		rcu_read_unlock();
		if ((uintptr_t)priv.data & BIT(2))
			now |= (uintptr_t)priv.data & ~BIT(2);
	}
	WRITE_ONCE(dev->pisa_tx_flags_tstamp, now);
	return now;
}
EXPORT_SYMBOL(pisa_tx_flags_refresh);

/*
 * Upgrade user @pages to PISA memory and, for TCP over a pisa_tx_bufs device,
 * trim non-PISA trailing pages from the batch.
 *
 * MSG_ZEROCOPY sends of @sk may migrate user pages into PISA memory when the
 * egress device has pisa_tx_zerocopy set. *@tx_bufs tells whether it also has
 * pisa_tx_bufs set, i.e. whether a copy would land in PISA memory.
 */
static bool pisa_zc_enabled(const struct sock *sk, bool *tx_bufs)
{
	const struct dst_entry *dst;

	if (!sk || !sk->sk_use_task_frag)
		return false;
	guard(rcu)();
	dst = rcu_dereference(sk->sk_dst_cache);
	if (!__pisa_tx_gfp(dst, PISA_TX_FLAG_ZC))
		return false;
	*tx_bufs = use_pisa_tx_bufs(dst);
	return true;
}

bool __pisa_zc_iter_stop(struct sk_buff *skb, struct iov_iter *from,
			 size_t *length, const struct sock *sk,
			 struct page **pages, int max_pages,
			 unsigned int orig_len, size_t *start, ssize_t *copied)
{
	unsigned int i, nr;
	bool tx_bufs;
	ssize_t keep;

	if (!user_backed_iter(from) || !pisa_zc_enabled(sk, &tx_bufs))
		return false;

	/* Move user pages into PISA memory, then look them up again. */
	if (pisa_upgrade_user_pages(from, pages, *copied, *start,
				    DMA_TO_DEVICE, false)) {
		*copied = iov_iter_get_pages2(from, pages, *length, max_pages, start);
		if (*copied <= 0) {
			if (*copied < 0)
				*copied = -EFAULT;
			return true;
		}
	}

	/*
	 * Only TCP plain MSG_ZEROCOPY ubufs can fall back to copy, and the copy
	 * only helps if it goes into PISA memory.
	 */
	if (!tx_bufs || skb->sk ||
	    (skb_zcopy(skb) && skb_zcopy(skb)->ops != &msg_zerocopy_ubuf_ops))
		return false;

	/*
	 * Trim @from to the leading pages that are in PISA memory devices can
	 * read (an RX-only page would not be mapped for TX): drop the
	 * references to the others, give their bytes back to @from, and cap
	 * *@length so that the caller ends after attaching what is left.
	 */
	nr = DIV_ROUND_UP(*start + *copied, PAGE_SIZE);
	for (i = 0; i < nr && pisa_page_tx_ok(pages[i]); i++)
		;
	if (i == nr)
		return false;

	keep = i ? i * PAGE_SIZE - *start : 0;
	while (nr > i)
		put_page(pages[--nr]);
	iov_iter_revert(from, *copied - keep);
	*length = keep;
	if (keep) {
		*copied = keep;
		return false;
	}

	if (skb->len == orig_len)
		pisa_stats_inc_user_copy();
	/* -EXDEV tells tcp_sendmsg_locked() to copy this chunk instead of zerocopy. */
	*copied = (skb->len != orig_len) ? 0 : -EXDEV;
	return true;
}
