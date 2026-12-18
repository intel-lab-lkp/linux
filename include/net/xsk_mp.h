/* SPDX-License-Identifier: GPL-2.0 */
/* AF_XDP memory provider, see net/xdp/xsk_mp.c */

#ifndef _NET_XSK_MP_H
#define _NET_XSK_MP_H

#include <net/netmem.h>

/* The provider owns its %NET_IOV_XSK net_iovs through @area. XDP reads
 * net_iov i at @vaddr + (i << @shift) in the UMEM mapping of the socket,
 * @vsize bytes in all.
 */
struct xsk_mp_area {
	struct net_iov_area area;
	void *vaddr;
	size_t vsize;
	unsigned int shift;
	struct skb_shared_info *sinfo;
};

struct page_pool;

#ifdef CONFIG_XDP_SOCKETS
struct xsk_mp_area *xsk_mp_pp_area(const struct page_pool *pp);
#else
static inline struct xsk_mp_area *xsk_mp_pp_area(const struct page_pool *pp)
{
	return NULL;
}
#endif

#endif /* _NET_XSK_MP_H */
