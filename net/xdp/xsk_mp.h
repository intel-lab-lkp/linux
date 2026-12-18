/* SPDX-License-Identifier: GPL-2.0 */
/* AF_XDP RX with explicit return, see xsk_mp.c */

#ifndef XSK_MP_H_
#define XSK_MP_H_

struct net_device;
struct xdp_sock;
struct xsk_buff_pool;
struct xsk_mp;

int xsk_mp_bind(struct xsk_buff_pool *pool, struct net_device *dev,
		u16 queue_id, u16 flags);
void xsk_mp_unbind(struct xsk_buff_pool *pool);
int xsk_mp_wakeup(struct xsk_mp *mp);
void xsk_mp_flush(struct xsk_mp *mp, struct xdp_sock *xs);
void xsk_mp_add_sock(struct xsk_mp *mp, struct xdp_sock *xs);
void xsk_mp_del_sock(struct xsk_mp *mp, struct xdp_sock *xs);
bool xsk_mp_rx_taken(struct xsk_mp *mp);

#endif /* XSK_MP_H_ */
