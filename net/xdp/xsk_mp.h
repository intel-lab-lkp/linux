/* SPDX-License-Identifier: GPL-2.0 */
/* AF_XDP RX with explicit return, see xsk_mp.c */

#ifndef XSK_MP_H_
#define XSK_MP_H_

struct net_device;
struct xsk_buff_pool;

int xsk_mp_bind(struct xsk_buff_pool *pool, struct net_device *dev,
		u16 queue_id, u16 flags);
void xsk_mp_unbind(struct xsk_buff_pool *pool);

#endif /* XSK_MP_H_ */
