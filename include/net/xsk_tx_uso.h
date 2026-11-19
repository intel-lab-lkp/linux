/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NET_XSK_TX_USO_H
#define _NET_XSK_TX_USO_H

#include <linux/errno.h>
#include <linux/types.h>
#include <net/xsk_buff_pool.h>

#define XSK_TX_USO_MAX_HEADER 256

/* Header offsets are relative to the start of the supplied Ethernet frame. */
struct xsk_tx_uso_info {
	struct xsk_tx_metadata metadata;
	u32 len;
	u16 header_len;
	u16 gso_segs;
	__be16 protocol;
	u8 l4_protocol;
};

#ifdef CONFIG_XDP_SOCKETS
int xsk_tx_uso_validate(const void *header, struct xsk_tx_uso_info *uso,
			u32 mtu);
int xsk_tx_uso_parse(struct xsk_buff_pool *pool, const struct xdp_desc *descs,
		     u32 nr, struct xsk_tx_uso_info *info, void *header);
void xsk_tx_uso_prepare_headers(const struct xsk_tx_uso_info *info,
				void *header);

#else

static inline int
xsk_tx_uso_validate(const void *header, struct xsk_tx_uso_info *uso, u32 mtu)
{
	return -EOPNOTSUPP;
}

static inline int
xsk_tx_uso_parse(struct xsk_buff_pool *pool, const struct xdp_desc *descs,
		 u32 nr, struct xsk_tx_uso_info *info, void *header)
{
	return 0;
}

static inline void
xsk_tx_uso_prepare_headers(const struct xsk_tx_uso_info *info, void *header)
{
}
#endif

#endif
