/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BCM_NS_FA_H
#define _BCM_NS_FA_H

#include <linux/netdevice.h>

struct bcm_ns_fa;

#if IS_REACHABLE(CONFIG_BCM_NS_FA)
struct bcm_ns_fa *bcm_ns_fa_init(struct net_device *dev);
void bcm_ns_fa_rx(struct bcm_ns_fa *fa, struct sk_buff *skb);
int bcm_ns_fa_setup_tc(struct bcm_ns_fa *fa, enum tc_setup_type type, void *data);
void bcm_ns_fa_flush(struct bcm_ns_fa *fa);
void bcm_ns_fa_set_offload(struct bcm_ns_fa *fa, bool enable);
#else
static inline struct bcm_ns_fa *bcm_ns_fa_init(struct net_device *dev)
{
	return NULL;
}

static inline void bcm_ns_fa_rx(struct bcm_ns_fa *fa, struct sk_buff *skb) {}
static inline void bcm_ns_fa_flush(struct bcm_ns_fa *fa) {}
static inline void bcm_ns_fa_set_offload(struct bcm_ns_fa *fa, bool enable) {}
static inline int bcm_ns_fa_setup_tc(struct bcm_ns_fa *fa,
				     enum tc_setup_type type, void *data)
{
	return -EOPNOTSUPP;
}
#endif
#endif
