/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA hooks for the networking stack. */
#ifndef _NET_PISA_H
#define _NET_PISA_H

#include <linux/pisa.h>
#include <linux/tcp.h>
#include <net/sock.h>

/*
 * struct net_device caches the PISA enable flags for tx_bufs and tx_heads used
 * by the leaf device, refreshed every 256 jiffies. The helpers below decide
 * whether to use PISA memory for a given dst, sk, skb.
 */
#ifdef CONFIG_PISA

enum pisa_tx_flags {
	PISA_TX_FLAG_BUFS	= BIT(0),
	PISA_TX_XFRM_OK		= BIT(2),
	PISA_TX_TSTAMP_MASK	= ~0xffU,
};

/*
 * Static keys guarding networking hooks:
 * - @net_pisa_tx_bufs_key: enabled while any device has pisa_tx_bufs set.
 */
DECLARE_STATIC_KEY_FALSE(net_pisa_tx_bufs_key);

u32 pisa_tx_flags_refresh(struct net_device *dev, u32 now);

/*
 * May TX data routed through @dst use PISA pages? Those pages stay readable by
 * every device that mapped them for as long as they are active, so only data
 * that leaves the host in clear qualifies: IPsec payload before encryption has
 * dst_xfrm(dst) != NULL and is rejected unless PISA_TX_XFRM_OK is set.
 */
static inline gfp_t __pisa_tx_gfp(const struct dst_entry *dst,
				  enum pisa_tx_flags flag)
{
	const struct net_device *dev;
	u32 stamp, now;

	guard(rcu)();
	if (!dst || (dst_xfrm(dst) && !(flag & PISA_TX_XFRM_OK)))
		return 0;
	dev = dst_dev_rcu(dst);
	if (!dev)
		return 0;
	stamp = READ_ONCE(dev->pisa_tx_flags_tstamp);
	now = (u32)jiffies & PISA_TX_TSTAMP_MASK;
	if (unlikely((stamp & PISA_TX_TSTAMP_MASK) != now))
		stamp = pisa_tx_flags_refresh((struct net_device *)dev, now);
	return (stamp & flag) ? __GFP_PISA : 0;
}

/*
 * ============================================================================
 * Networking hooks (every hook starts inline with a static-key check)
 * ============================================================================
 */

/* Hook for route-based TX payload fragment selection (@net_pisa_tx_bufs_key). */
static inline bool use_pisa_tx_bufs(const struct dst_entry *dst)
{
	return static_branch_unlikely(&net_pisa_tx_bufs_key) &&
	       __pisa_tx_gfp(dst, PISA_TX_FLAG_BUFS);
}

/* Hook for ESP output skb_page_frag_refill() (@net_pisa_tx_bufs_key). */
static inline gfp_t pisa_tx_bufs_gfp(const struct sk_buff *skb)
{
	return static_branch_unlikely(&net_pisa_tx_bufs_key) ?
	       __pisa_tx_gfp(skb_dst(skb), PISA_TX_FLAG_BUFS | PISA_TX_XFRM_OK) : 0;
}

/* Hook for skb_page_frag_refill() and __ip*_append_data() (@net_pisa_tx_bufs_key). */
static inline bool is_pisa_pfrag(const struct page_frag *pfrag)
{
	return static_branch_unlikely(&net_pisa_tx_bufs_key) &&
	       pfrag == &current->task_frag_pisa;
}

/* Hook for task/socket TX page_frag selection (@net_pisa_tx_bufs_key). */
static inline struct page_frag *task_page_frag(const struct dst_entry *dst)
{
	return use_pisa_tx_bufs(dst) ? &current->task_frag_pisa : &current->task_frag;
}

static inline struct page_frag *sk_page_frag_dst(struct sock *sk,
						 const struct dst_entry *dst)
{
	return static_branch_unlikely(&net_pisa_tx_bufs_key) &&
	       sk->sk_use_task_frag ? task_page_frag(dst) : sk_page_frag(sk);
}

#else /* !CONFIG_PISA */

static inline bool use_pisa_tx_bufs(const struct dst_entry *dst) { return false; }
static inline gfp_t pisa_tx_bufs_gfp(const struct sk_buff *skb) { return 0; }
static inline bool is_pisa_pfrag(const struct page_frag *pfrag) { return false; }

static inline struct page_frag *task_page_frag(const struct dst_entry *dst)
{
	return &current->task_frag;
}

static inline struct page_frag *sk_page_frag_dst(struct sock *sk,
						 const struct dst_entry *dst)
{
	return sk_page_frag(sk);
}

#endif /* CONFIG_PISA */
#endif /* _NET_PISA_H */
