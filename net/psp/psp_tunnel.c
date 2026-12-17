// SPDX-License-Identifier: GPL-2.0
/*
 * PSP tunnel device: the tunnel device of PSP tunnel mode.
 *
 * One collect_md device per netns ("ip link add psp0 type psp"), like vxlan
 * or geneve in external mode: each packet carries its own tunnel parameters.
 *
 * Tx is offload only: a tc rule gives the packet a Tx association and the
 * outer addresses (psp encap, which requires skip_sw) and redirects it to
 * the device, and the driver offloads the two as one encapsulation, with
 * the route and neighbour of the outer destination. The device itself
 * does not encapsulate, and will only drop packets on it's own transmit.
 *
 * Rx: the PSP device decrypts the packet, and psp_dev_rcv() removes its outer
 * PSP encap. The inner packet is received with Rx tunnel metadata (including
 * the outer addresses) and PSP Rx state (SKB_EXT_PSP), for tc rules on its
 * ingress to match (flower psp_spi / psp_ver / psp_dev) and decap (psp decap).
 * Drivers offload these rules through the device's indirect block.
 *
 * A decrypted packet which no offloaded rule takes reaches the tunnel device
 * in software. The device passes nothing to the stack: after packet capture
 * and its tc rules, it drops what they didn't redirect.
 */

#include <linux/if_arp.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <net/dst_metadata.h>
#include <net/inet_ecn.h>
#include <net/ip.h>
#include <net/ip_tunnels.h>
#include <net/ipv6.h>
#include <net/netns/generic.h>
#include <net/psp/functions.h>
#include <net/rtnetlink.h>
#include <net/xfrm.h>

/* What the PSP device adds besides the outer IP header */
#define PSP_TUN_PSP_LEN		(PSP_ENCAP_HLEN + PSP_TRL_SIZE)
#define PSP_TUN_V6_OVERHEAD	(sizeof(struct ipv6hdr) + PSP_TUN_PSP_LEN)

static unsigned int psp_tun_net_id __read_mostly;

struct psp_tun_net {
	struct net_device __rcu *dev;
};

/* Tx is offload only: nothing to encapsulate in software */
static netdev_tx_t psp_tun_xmit(struct sk_buff *skb, struct net_device *dev)
{
	dev_core_stats_tx_dropped_inc(dev);
	kfree_skb_reason(skb, SKB_DROP_REASON_PSP_OUTPUT);
	return NETDEV_TX_OK;
}

/* Rx of a packet which psp_dev_rcv() left IP in IP. skb->data is at the
 * inner IP header, ip_hdr() / ipv6_hdr() is still the outer one.
 */
static int psp_tun_rcv(struct sk_buff *skb, __be16 inner_proto, bool outer_v6)
{
	IP_TUNNEL_DECLARE_FLAGS(flags) = { };
	struct metadata_dst *tun_dst;
	struct psp_tun_net *ptn;
	struct net_device *dev;
	u8 outer_tos, inner_tos;
	unsigned int len;

	/* Only packets which their PSP device decrypted, in a netns with a PSP
	 * tunnel device which is up: others are for the other IP in IP
	 * handlers
	 */
	if (!skb_is_decrypted(skb) || !skb_ext_find(skb, SKB_EXT_PSP))
		return -EINVAL;
	ptn = net_generic(dev_net(skb->dev), psp_tun_net_id);
	dev = rcu_dereference(ptn->dev);
	if (!dev || !(dev->flags & IFF_UP))
		return -EINVAL;

	/* The IP in IP protocols leave the inbound policy check to their
	 * handlers
	 */
	if (outer_v6 ? !xfrm6_policy_check(NULL, XFRM_POLICY_IN, skb) :
		       !xfrm4_policy_check(NULL, XFRM_POLICY_IN, skb)) {
		kfree_skb_reason(skb, SKB_DROP_REASON_XFRM_POLICY);
		return 0;
	}

	if (outer_v6) {
		outer_tos = ipv6_get_dsfield(ipv6_hdr(skb));
		tun_dst = ipv6_tun_rx_dst(skb, flags, 0, 0);
	} else {
		outer_tos = ip_hdr(skb)->tos;
		tun_dst = ip_tun_rx_dst(skb, flags, 0, 0);
	}
	if (!tun_dst)
		goto drop_dev;

	/* keeps the PSP Rx state and skb->decrypted */
	if (iptunnel_pull_header(skb, 0, inner_proto, false))
		goto drop_dst;
	skb_reset_mac_header(skb);
	skb_reset_network_header(skb);

	/* An outer CE mark goes to the inner header (RFC 6040), and a not-ECT
	 * inner packet with an outer CE mark is dropped
	 */
	if (inner_proto == htons(ETH_P_IP))
		inner_tos = ip_hdr(skb)->tos;
	else
		inner_tos = ipv6_get_dsfield(ipv6_hdr(skb));
	if (INET_ECN_decapsulate(skb, outer_tos, inner_tos) > 1)
		goto drop_dst;

	skb_dst_set(skb, &tun_dst->dst);
	skb->dev = dev;

	len = skb->len;
	if (netif_rx(skb) == NET_RX_SUCCESS)
		dev_sw_netstats_rx_add(dev, len);
	return 0;

drop_dst:
	dst_release(&tun_dst->dst);
drop_dev:
	dev_core_stats_rx_dropped_inc(dev);
	kfree_skb_reason(skb, SKB_DROP_REASON_PSP_INPUT);
	return 0;
}

static int psp_tun_rcv_4in4(struct sk_buff *skb)
{
	return psp_tun_rcv(skb, htons(ETH_P_IP), false);
}

static int psp_tun_rcv_6in4(struct sk_buff *skb)
{
	return psp_tun_rcv(skb, htons(ETH_P_IPV6), false);
}

static int psp_tun_err4(struct sk_buff *skb, u32 info)
{
	return -ENOENT;
}

/* Before the other IP in IP handlers (ip_vti's is 0): a packet which a PSP
 * device decrypted is for the PSP tunnel device of its netns, if it has one
 * which is up
 */
#define PSP_TUN_PRIO	-1

static struct xfrm_tunnel psp_tun_4in4_handler __read_mostly = {
	.handler	= psp_tun_rcv_4in4,
	.err_handler	= psp_tun_err4,
	.priority	= PSP_TUN_PRIO,
};

static struct xfrm_tunnel psp_tun_6in4_handler __read_mostly = {
	.handler	= psp_tun_rcv_6in4,
	.err_handler	= psp_tun_err4,
	.priority	= PSP_TUN_PRIO,
};

#if IS_ENABLED(CONFIG_IPV6)
static int psp_tun_rcv_6in6(struct sk_buff *skb)
{
	return psp_tun_rcv(skb, htons(ETH_P_IPV6), true);
}

static int psp_tun_rcv_4in6(struct sk_buff *skb)
{
	return psp_tun_rcv(skb, htons(ETH_P_IP), true);
}

static int psp_tun_err6(struct sk_buff *skb, struct inet6_skb_parm *opt,
			u8 type, u8 code, int offset, __be32 info)
{
	return -ENOENT;
}

static struct xfrm6_tunnel psp_tun_6in6_handler __read_mostly = {
	.handler	= psp_tun_rcv_6in6,
	.err_handler	= psp_tun_err6,
	.priority	= PSP_TUN_PRIO,
};

static struct xfrm6_tunnel psp_tun_4in6_handler __read_mostly = {
	.handler	= psp_tun_rcv_4in6,
	.err_handler	= psp_tun_err6,
	.priority	= PSP_TUN_PRIO,
};
#endif

/* After packet capture and tc ingress: what the device's tc rules didn't
 * redirect isn't for the stack, which would deliver it by its inner
 * addresses, e.g. to a UDP socket, whatever SPI it was decrypted with.
 */
static rx_handler_result_t psp_tun_handle_frame(struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;

	dev_core_stats_rx_dropped_inc(skb->dev);
	kfree_skb_reason(skb, SKB_DROP_REASON_PSP_INPUT);
	return RX_HANDLER_CONSUMED;
}

/* After dev_close() and flush_all_backlogs(): until then, a packet which
 * psp_tun_rcv() queued can still be received on the device.
 */
static void psp_tun_uninit(struct net_device *dev)
{
	netdev_rx_handler_unregister(dev);
}

static const struct net_device_ops psp_tun_netdev_ops = {
	.ndo_uninit		= psp_tun_uninit,
	.ndo_start_xmit		= psp_tun_xmit,
	.ndo_get_stats64	= dev_get_tstats64,
};

static void psp_tun_setup(struct net_device *dev)
{
	dev->netdev_ops = &psp_tun_netdev_ops;
	dev->type = ARPHRD_NONE;
	dev->flags = IFF_POINTOPOINT | IFF_NOARP | IFF_MULTICAST;
	dev->hard_header_len = 0;
	dev->addr_len = 0;
	dev->mtu = ETH_DATA_LEN - PSP_TUN_V6_OVERHEAD;
	dev->min_mtu = IPV4_MIN_MTU;
	dev->max_mtu = IP_MAX_MTU - PSP_TUN_V6_OVERHEAD;
	/* Nothing to configure, and IPv6 would only send it router
	 * solicitations and MLD reports to drop
	 */
	dev->priv_flags |= IFF_NO_QUEUE | IFF_NO_ADDRCONF;
	dev->lltx = true;
	dev->netns_immutable = true;
	dev->needs_free_netdev = true;
	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
}

static int psp_tun_newlink(struct net_device *dev,
			   struct rtnl_newlink_params *params,
			   struct netlink_ext_ack *extack)
{
	struct psp_tun_net *ptn = net_generic(dev_net(dev), psp_tun_net_id);
	int err;

	if (rtnl_dereference(ptn->dev)) {
		NL_SET_ERR_MSG(extack,
			       "There is already a PSP tunnel device in this netns");
		return -EEXIST;
	}

	err = register_netdevice(dev);
	if (err)
		return err;
	err = netdev_rx_handler_register(dev, psp_tun_handle_frame, NULL);
	if (err) {
		unregister_netdevice(dev);
		return err;
	}
	rcu_assign_pointer(ptn->dev, dev);

	return 0;
}

static void psp_tun_dellink(struct net_device *dev, struct list_head *head)
{
	struct psp_tun_net *ptn = net_generic(dev_net(dev), psp_tun_net_id);

	RCU_INIT_POINTER(ptn->dev, NULL);
	unregister_netdevice_queue(dev, head);
}

static struct rtnl_link_ops psp_tun_link_ops __read_mostly = {
	.kind		= "psp",
	.setup		= psp_tun_setup,
	.newlink	= psp_tun_newlink,
	.dellink	= psp_tun_dellink,
};

static struct pernet_operations psp_tun_net_ops = {
	.id	= &psp_tun_net_id,
	.size	= sizeof(struct psp_tun_net),
};

static int psp_tun_register_handlers(void)
{
	int err;

	err = xfrm4_tunnel_register(&psp_tun_4in4_handler, AF_INET);
	if (err)
		return err;
	err = xfrm4_tunnel_register(&psp_tun_6in4_handler, AF_INET6);
	if (err)
		goto err_4in4;
#if IS_ENABLED(CONFIG_IPV6)
	err = xfrm6_tunnel_register(&psp_tun_6in6_handler, AF_INET6);
	if (err)
		goto err_6in4;
	err = xfrm6_tunnel_register(&psp_tun_4in6_handler, AF_INET);
	if (err)
		goto err_6in6;
#endif
	return 0;

#if IS_ENABLED(CONFIG_IPV6)
err_6in6:
	xfrm6_tunnel_deregister(&psp_tun_6in6_handler, AF_INET6);
err_6in4:
	xfrm4_tunnel_deregister(&psp_tun_6in4_handler, AF_INET6);
#endif
err_4in4:
	xfrm4_tunnel_deregister(&psp_tun_4in4_handler, AF_INET);
	return err;
}

static void psp_tun_deregister_handlers(void)
{
#if IS_ENABLED(CONFIG_IPV6)
	xfrm6_tunnel_deregister(&psp_tun_4in6_handler, AF_INET);
	xfrm6_tunnel_deregister(&psp_tun_6in6_handler, AF_INET6);
#endif
	xfrm4_tunnel_deregister(&psp_tun_6in4_handler, AF_INET6);
	xfrm4_tunnel_deregister(&psp_tun_4in4_handler, AF_INET);
}

static int __init psp_tun_init(void)
{
	int err;

	err = register_pernet_device(&psp_tun_net_ops);
	if (err)
		return err;
	err = rtnl_link_register(&psp_tun_link_ops);
	if (err)
		goto err_pernet;
	err = psp_tun_register_handlers();
	if (err)
		goto err_link;
	return 0;

err_link:
	rtnl_link_unregister(&psp_tun_link_ops);
err_pernet:
	unregister_pernet_device(&psp_tun_net_ops);
	return err;
}

static void __exit psp_tun_exit(void)
{
	psp_tun_deregister_handlers();
	rtnl_link_unregister(&psp_tun_link_ops);
	unregister_pernet_device(&psp_tun_net_ops);
}

module_init(psp_tun_init);
module_exit(psp_tun_exit);

MODULE_ALIAS_RTNL_LINK("psp");
MODULE_DESCRIPTION("PSP tunnel device");
MODULE_LICENSE("GPL");
