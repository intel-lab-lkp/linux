// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>

#include "br_private.h"

static bool nf_br_fdb_valid_dst(struct net *net, int ifindex,
				const unsigned char *addr, __u16 vid)
{
	const struct net_bridge_port *dst;
	struct net_device *dev, *upper;
	struct net_bridge_fdb_entry *f;
	struct net_bridge *br;

	rcu_read_lock();
	dev = dev_get_by_index_rcu(net, ifindex);
	if (!dev || !netif_is_bridge_port(dev))
		goto out;

	upper = netdev_master_upper_dev_get_rcu(dev);
	if (!upper)
		goto out;

	br = netdev_priv(upper);

	f = br_fdb_find_rcu(br, addr, vid);
	if (!f)
		goto out;

	dst = READ_ONCE(f->dst);
	if (dst && dst->dev->ifindex == ifindex) {
		rcu_read_unlock();
		return true;
	}
out:
	rcu_read_unlock();

	return false;
}

static struct nf_br_utils nf_br_utils = {
	.fdb_valid_dst	= nf_br_fdb_valid_dst,
};

void __init br_nf_utils_init(void)
{
	RCU_INIT_POINTER(nf_br_utils_hook, &nf_br_utils);
}

void br_nf_utils_fini(void)
{
	rcu_assign_pointer(nf_br_utils_hook, NULL);
}
