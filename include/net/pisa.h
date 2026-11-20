/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA hooks for the networking stack. */
#ifndef _NET_PISA_H
#define _NET_PISA_H

#include <linux/pisa.h>
#include <linux/tcp.h>
#include <net/sock.h>

struct sk_buff *__sock_alloc_send_pskb(struct sock *sk, unsigned long header_len,
				       unsigned long data_len, int noblock,
				       int *errcode, int max_page_order,
				       gfp_t gfp);

/*
 * struct net_device caches the PISA enable flags for tx_bufs, tx_heads and
 * tx_zerocopy used by the leaf device, refreshed every 256 jiffies. The helpers
 * below decide whether to use PISA memory for a given dst, sk, skb.
 */
#ifdef CONFIG_PISA

enum pisa_tx_flags {
	PISA_TX_FLAG_BUFS	= BIT(0),
	PISA_TX_FLAG_HEADS	= BIT(1),
	PISA_TX_XFRM_OK		= BIT(2),
	PISA_TX_FLAG_ZC		= BIT(3),
	PISA_TX_TSTAMP_MASK	= ~0xffU,
};

/*
 * Static keys guarding networking hooks:
 * - @net_pisa_tx_bufs_key: enabled while any device has pisa_tx_bufs set.
 * - @net_pisa_tx_skb_heads_key: enabled while any device has pisa_tx_skb_heads set.
 */
DECLARE_STATIC_KEY_FALSE(net_pisa_tx_bufs_key);
DECLARE_STATIC_KEY_FALSE(net_pisa_tx_skb_heads_key);

u32 pisa_tx_flags_refresh(struct net_device *dev, u32 now);
void *__pisa_skb_head_alloc_node(gfp_t flags, int node);
bool __pisa_zc_iter_stop(struct sk_buff *skb, struct iov_iter *from,
			 size_t *length, const struct sock *sk,
			 struct page **pages, int max_pages,
			 unsigned int orig_len, size_t *start, ssize_t *copied);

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

/* Hook for kmalloc_reserve() small skb head allocation (@net_pisa_tx_skb_heads_key). */
static inline void *pisa_skb_head_alloc_node(gfp_t flags, int node)
{
	return static_branch_unlikely(&net_pisa_tx_skb_heads_key) ?
	       __pisa_skb_head_alloc_node(flags, node) : NULL;
}

/* Hook for route-based skb head allocation (@net_pisa_tx_skb_heads_key). */
static inline gfp_t pisa_tx_head_gfp(const struct dst_entry *dst)
{
	return static_branch_unlikely(&net_pisa_tx_skb_heads_key) ?
	       __pisa_tx_gfp(dst, PISA_TX_FLAG_HEADS) : 0;
}

/* Hook for socket-based TCP skb head allocation (@net_pisa_tx_skb_heads_key). */
static inline gfp_t pisa_tx_head_sk_gfp(const struct sock *sk)
{
	if (!static_branch_unlikely(&net_pisa_tx_skb_heads_key) || !sk)
		return 0;
	guard(rcu)();
	return __pisa_tx_gfp(rcu_dereference(sk->sk_dst_cache), PISA_TX_FLAG_HEADS);
}

/* Hook for skb_copy*() / pskb_expand_head() (@net_pisa_tx_skb_heads_key). */
static inline gfp_t skb_head_pisa_gfp(const struct sk_buff *skb)
{
	if (static_branch_unlikely(&net_pisa_tx_skb_heads_key) &&
	    !skb->head_frag && pisa_virt_to_page(skb->head))
		return __GFP_PISA;
	return 0;
}

/* Hook for UDP/raw sock_alloc_send_skb() with @dst (@net_pisa_tx_skb_heads_key). */
static inline struct sk_buff *sock_alloc_send_skb_dst(struct sock *sk,
						      unsigned long size,
						      int noblock, int *errcode,
						      const struct dst_entry *dst)
{
	return __sock_alloc_send_pskb(sk, size, 0, noblock, errcode, 0,
				      pisa_tx_head_gfp(dst));
}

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

/* Hook for __zerocopy_fill_skb_from_iter() MSG_ZEROCOPY upgrade (@pisa_user_key). */
static inline bool pisa_zc_iter_stop(struct sk_buff *skb, struct iov_iter *from,
				     size_t *length, const struct sock *sk,
				     struct page **pages, int max_pages,
				     unsigned int orig_len, size_t *start,
				     ssize_t *copied)
{
	return pisa_user_enabled() &&
	       __pisa_zc_iter_stop(skb, from, length, sk, pages, max_pages,
				   orig_len, start, copied);
}

#else /* !CONFIG_PISA */

static inline void *pisa_skb_head_alloc_node(gfp_t flags, int node) { return NULL; }
static inline gfp_t pisa_tx_head_gfp(const struct dst_entry *dst) { return 0; }
static inline gfp_t pisa_tx_head_sk_gfp(const struct sock *sk) { return 0; }
static inline gfp_t skb_head_pisa_gfp(const struct sk_buff *skb) { return 0; }

static inline struct sk_buff *sock_alloc_send_skb_dst(struct sock *sk,
						      unsigned long size,
						      int noblock, int *errcode,
						      const struct dst_entry *dst)
{
	return __sock_alloc_send_pskb(sk, size, 0, noblock, errcode, 0, 0);
}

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

static inline bool pisa_zc_iter_stop(struct sk_buff *skb, struct iov_iter *from,
				     size_t *length, const struct sock *sk,
				     struct page **pages, int max_pages,
				     unsigned int orig_len, size_t *start,
				     ssize_t *copied)
{
	return false;
}

#endif /* CONFIG_PISA */
#endif /* _NET_PISA_H */
