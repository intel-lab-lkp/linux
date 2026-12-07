// SPDX-License-Identifier: GPL-2.0
/*  IPXLAT - Stateless IP/ICMP Translation (SIIT) engine
 *
 *  Copyright (C) 2024- Alberto Leiva Popper <ydahhrk@gmail.com>
 *  Copyright (C) 2026- Mandelbit SRL
 *  Copyright (C) 2026- Daniel Gröber <dxld@darkboxed.org>
 *
 *  Author:	Alberto Leiva Popper <ydahhrk@gmail.com>
 *		Antonio Quartulli <antonio@mandelbit.com>
 *		Daniel Gröber <dxld@darkboxed.org>
 *		Ralf Lici <ralf@mandelbit.com>
 */

#include <linux/icmp.h>
#include <linux/icmpv6.h>
#include <linux/module.h>
#include <net/flow_dissector.h>
#include <net/icmp.h>
#include <net/ip.h>
#include <net/ip6_route.h>
#include <net/ipv6.h>
#include <net/route.h>
#include <net/sock.h>

#include <net/ipxlat.h>
#include "address.h"
#include "packet.h"
#include "icmp.h"
#include "translate_46.h"
#include "translate_64.h"

#define IPXLAT_GSO_TYPES \
	(SKB_GSO_TCPV4 | SKB_GSO_TCPV6 | SKB_GSO_DODGY | SKB_GSO_TCP_ECN | \
	 SKB_GSO_TCP_ACCECN | SKB_GSO_TCP_FIXEDID | SKB_GSO_UDP | \
	 SKB_GSO_UDP_L4)

int ipxlat_prepare(const struct ipxlat_config *cfg, struct sk_buff *skb,
		   struct ipxlat_pktinfo *pi)
{
	int ret, err;

	DEBUG_NET_WARN_ON_ONCE(skb_shared(skb));
	memset(pi, 0, sizeof(*pi));

	switch (ntohs(skb->protocol)) {
	case ETH_P_IP:
		ret = ipxlat_v4_validate_skb(skb, pi);
		if (unlikely(ret == -EOPNOTSUPP))
			return ret;

		/* Only packets whose addresses are mapped belong to the
		 * translation domain. The others might be native traffic and
		 * are handed back unchanged, even those ipxlat could not
		 * translate, so a validation error only drops packets of the
		 * domain.
		 */
		err = ipxlat_46_convert_endpoints(cfg, ip_hdr(skb),
						  pi->is_icmp_err, &pi->saddr6,
						  &pi->daddr6);
		/* endpoints can't be converted: hand it back to the caller */
		if (unlikely(err == -ENOENT))
			return err;
		/* ours but couldn't be validated: drop */
		if (unlikely(ret))
			return ret;
		/* ours but forbidden by RFC 6052, or the translated address is
		 * one no node may use: drop
		 */
		if (unlikely(err)) {
			ipxlat_mark_icmp_drop(pi, ICMP_DEST_UNREACH,
					      ICMP_PKT_FILTERED, 0);
			return err;
		}

		if (unlikely(pi->l4_proto == IPPROTO_ICMP)) {
			ret = ipxlat_46_icmp_preflight(cfg, skb, pi);
			if (ret)
				return ret;
		}
		break;
	case ETH_P_IPV6:
		ret = ipxlat_v6_validate_skb(skb, pi);
		if (unlikely(ret == -EOPNOTSUPP))
			return ret;

		/* as above; native traffic includes Neighbor Discovery */
		err = ipxlat_64_convert_endpoints(cfg, ipv6_hdr(skb),
						  pi->is_icmp_err, &pi->saddr4,
						  &pi->daddr4);
		if (unlikely(err == -ENOENT))
			return err;
		if (unlikely(ret))
			return ret;
		if (unlikely(err)) {
			ipxlat_mark_icmp_drop(pi, ICMPV6_DEST_UNREACH,
					      ICMPV6_ADM_PROHIBITED, 0);
			return err;
		}

		if (unlikely(pi->l4_proto == NEXTHDR_ICMP)) {
			ret = ipxlat_64_icmp_preflight(cfg, skb, pi);
			if (ret)
				return ret;
		}
		break;
	default:
		return -EOPNOTSUPP;
	}

	skb_set_transport_header(skb, pi->l4_off);

	/* only plain TCP and UDP aggregates have a cross-family GSO mapping;
	 * tunnel and fraglist ones keep headers translation cannot reach, so
	 * they are translated one segment at a time
	 */
	if (unlikely(skb_is_gso(skb) &&
		     (skb_shinfo(skb)->gso_type & ~IPXLAT_GSO_TYPES)))
		return IPXLAT_SEGMENT;
	return 0;
}
EXPORT_SYMBOL_GPL(ipxlat_prepare);

int ipxlat_translate(struct net *net, struct sk_buff *skb,
		     struct ipxlat_pktinfo *pi)
{
	bool frag_source;
	int ret;

	/* preparation leaves such aggregates to the caller to segment */
	DEBUG_NET_WARN_ON_ONCE(skb_is_gso(skb) &&
			       (skb_shinfo(skb)->gso_type & ~IPXLAT_GSO_TYPES));

	switch (ntohs(skb->protocol)) {
	case ETH_P_IP:
		frag_source = !(ip_hdr(skb)->frag_off & htons(IP_DF));

		if (pi->l4_proto == IPPROTO_UDP) {
			/* calculate the csum of a csumless UDP packet */
			ret = ipxlat_46_prepare_udp_csum(skb, pi);
			if (unlikely(ret))
				return ret;
		}

		ret = ipxlat_46_translate(skb, pi);
		if (unlikely(ret))
			return ret;

		/* Record IPv6 fragmentation ownership in the control block.
		 * DF-clear IPv4 packets may be fragmented by the target route,
		 * while IP6SKB_FRAG_SOURCE lets reassembly and ip6_fragment
		 * preserve an existing translated Fragment Header.
		 */
		memset(IP6CB(skb), 0, sizeof(*IP6CB(skb)));
		skb->ignore_df = frag_source;
		if (frag_source)
			IP6CB(skb)->flags |= IP6SKB_FRAG_SOURCE;
		return 0;
	case ETH_P_IPV6:
		return ipxlat_64_translate(net, skb, pi);
	default:
		DEBUG_NET_WARN_ON_ONCE(1);
		return -EINVAL;
	}
}
EXPORT_SYMBOL_GPL(ipxlat_translate);

void ipxlat_emit_icmp_error(struct net_device *dev, struct sk_buff *skb,
			    const struct ipxlat_pktinfo *pi)
{
	if (!dev || !pi->emit_icmp_err)
		return;

	/* A harness may run after NAT, so the offending packet can carry a
	 * translated source with no route back. The ndo variants address the
	 * error to the pre-NAT source; conntrack then treats the error as
	 * related and also restores the quoted packet.
	 */

	switch (ntohs(skb->protocol)) {
	case ETH_P_IP:
		/* __icmp_send requires an input route on the offending packet.
		 * Rebuild it if the original route was dropped.
		 */
		if (!skb_dst(skb)) {
			const struct iphdr *iph = ip_hdr(skb);

			if (ip_route_input_noref(skb, iph->daddr, iph->saddr,
						 ip4h_dscp(iph), dev))
				return;
		}
		icmp_ndo_send(skb, pi->pending_icmp_err.type,
			      pi->pending_icmp_err.code,
			      htonl(pi->pending_icmp_err.info));
		break;
	case ETH_P_IPV6:
		/* icmp6_send takes the offending packet's ingress interface
		 * from skb->dev: its namespace, the check whether the packet
		 * was addressed to us, link-local scope, l3mdev and the
		 * per-device counters. After routing skb->dev is the egress
		 * device, and the caller drops the packet right after.
		 */
		skb->dev = dev;
		icmpv6_ndo_send(skb, pi->pending_icmp_err.type,
				pi->pending_icmp_err.code,
				pi->pending_icmp_err.info);
		break;
	default:
		DEBUG_NET_WARN_ON_ONCE(1);
		break;
	}
}
EXPORT_SYMBOL_GPL(ipxlat_emit_icmp_error);

/* Continuations shared by the attachment harnesses: once a packet has been
 * translated, it either originates in the target family (fresh route lookup
 * and LOCAL_OUT) or is received by it (PRE_ROUTING and input routing).
 */

/* Populate routing and XFRM selectors from the target-family packet.
 * Fragmented packets deliberately use only addresses and protocol so every
 * fragment follows the same policy.
 */
static void ipxlat_flowi4_selectors(const struct sk_buff *skb,
				    struct flowi4 *fl4)
{
	struct flow_dissector_key_icmp icmp = {};
	struct flow_keys keys;

	/* classify the translated packet, not an encapsulated inner flow */
	if (!skb_flow_dissect_flow_keys(skb, &keys,
					FLOW_DISSECTOR_F_STOP_AT_ENCAP))
		return;

	fl4->flowi4_proto = keys.basic.ip_proto;
	if (keys.control.flags & FLOW_DIS_IS_FRAGMENT)
		return;

	fl4->fl4_sport = keys.ports.src;
	fl4->fl4_dport = keys.ports.dst;
	if (keys.basic.ip_proto == IPPROTO_GRE) {
		fl4->fl4_gre_key = keys.keyid.keyid;
	} else if (keys.basic.ip_proto == IPPROTO_ICMP) {
		/* the default flow-keys dissector does not collect ICMP data */
		skb_flow_get_icmp_tci(skb, &icmp, skb->data,
				      skb_transport_offset(skb),
				      skb_headlen(skb));
		fl4->fl4_icmp_type = icmp.type;
		fl4->fl4_icmp_code = icmp.code;
	}
}

static void ipxlat_flowi6_selectors(const struct sk_buff *skb,
				    struct flowi6 *fl6)
{
	struct flow_dissector_key_icmp icmp = {};
	struct flow_keys keys;

	/* classify the translated packet, not an encapsulated inner flow */
	if (!skb_flow_dissect_flow_keys(skb, &keys,
					FLOW_DISSECTOR_F_STOP_AT_ENCAP))
		return;

	fl6->flowi6_proto = keys.basic.ip_proto;
	if (keys.control.flags & FLOW_DIS_IS_FRAGMENT)
		return;

	fl6->fl6_sport = keys.ports.src;
	fl6->fl6_dport = keys.ports.dst;
	if (keys.basic.ip_proto == IPPROTO_GRE) {
		fl6->fl6_gre_key = keys.keyid.keyid;
	} else if (keys.basic.ip_proto == IPPROTO_ICMPV6) {
		/* the default flow-keys dissector does not collect ICMP data */
		skb_flow_get_icmp_tci(skb, &icmp, skb->data,
				      skb_transport_offset(skb),
				      skb_headlen(skb));
		fl6->fl6_icmp_type = icmp.type;
		fl6->fl6_icmp_code = icmp.code;
	}
}

static struct dst_entry *ipxlat_route_output4(struct net *net,
					      struct sk_buff *skb, kuid_t uid,
					      int l3mdev)
{
	struct iphdr *iph = ip_hdr(skb);
	bool select_icmp_source;
	struct flowi4 fallback;
	struct flowi4 fl4 = {
		.daddr = iph->daddr,
		.flowi4_dscp = inet_dsfield_to_dscp(iph->tos),
		.flowi4_proto = iph->protocol,
		.flowi4_mark = skb->mark,
		.flowi4_uid = uid,
		.flowi4_l3mdev = l3mdev,
		/* the source comes from the mapping, like that of a forwarded
		 * packet, and need not be a local address
		 */
		.flowi4_flags = FLOWI_FLAG_ANYSRC,
	};
	struct rtable *rt;

	/* The engine uses a dummy IPv4 address when translating ICMPv6 errors
	 * with non-convertible source addresses. The route lookup replaces it
	 * with a local IPv4 source when possible and keeps the dummy address
	 * otherwise.
	 */
	select_icmp_source = iph->saddr == htonl(INADDR_DUMMY) &&
			     iph->protocol == IPPROTO_ICMP &&
			     icmp_is_err(icmp_hdr(skb)->type);
	fl4.saddr = select_icmp_source ? 0 : iph->saddr;
	ipxlat_flowi4_selectors(skb, &fl4);
	fallback = fl4;

	/* the translated packet has no socket, so only global XFRM applies */
	rt = ip_route_output_flow(net, &fl4, NULL);
	if (unlikely(select_icmp_source && (IS_ERR(rt) || !fl4.saddr))) {
		if (!IS_ERR(rt))
			ip_rt_put(rt);

		/* If routing cannot select a local IPv4 source address, send
		 * the error from the reserved dummy address
		 */
		fl4 = fallback;
		fl4.saddr = htonl(INADDR_DUMMY);
		rt = ip_route_output_flow(net, &fl4, NULL);
	}

	if (IS_ERR(rt))
		return ERR_CAST(rt);

	/* Like a forwarded packet, a translated one is neither delivered
	 * locally nor broadcast. Output routing would hand it to lo, past
	 * input filtering that trusts lo, or send it to a whole link.
	 */
	if (unlikely(rt->rt_type != RTN_UNICAST ||
		     (rt->rt_flags & RTCF_LOCAL) ||
		     (dst_dev_rcu(&rt->dst)->flags & IFF_LOOPBACK))) {
		ip_rt_put(rt);
		return ERR_PTR(-EHOSTUNREACH);
	}

	if (unlikely(select_icmp_source)) {
		iph->saddr = fl4.saddr;
		ip_send_check(iph);
	}
	return &rt->dst;
}

static struct dst_entry *ipxlat_route_output6(struct net *net,
					      struct sk_buff *skb, kuid_t uid,
					      int l3mdev)
{
	struct ipv6hdr *ip6h = ipv6_hdr(skb);
	struct flowi6 fl6 = {
		.daddr = ip6h->daddr,
		.saddr = ip6h->saddr,
		.flowi6_proto = ip6h->nexthdr,
		.flowi6_mark = skb->mark,
		.flowi6_uid = uid,
		.flowi6_l3mdev = l3mdev,
		/* translation currently leaves the Flow Label at zero, but
		 * carrying the complete flowinfo also preserves Traffic Class
		 */
		.flowlabel = ip6_flowinfo(ip6h),
	};
	struct dst_entry *dst;

	ipxlat_flowi6_selectors(skb, &fl6);
	/* the translated packet has no socket, so only global XFRM applies */
	dst = ip6_dst_lookup_flow(net, NULL, &fl6, NULL);
	if (IS_ERR(dst))
		return dst;

	/* as for IPv4, neither local delivery nor anycast */
	if (unlikely((dst_rt6_info(dst)->rt6i_flags &
		      (RTF_LOCAL | RTF_ANYCAST)) ||
		     (dst_dev_rcu(dst)->flags & IFF_LOOPBACK))) {
		dst_release(dst);
		return ERR_PTR(-EHOSTUNREACH);
	}
	return dst;
}

int ipxlat_route_output(struct net *net, struct sk_buff *skb, int l3mdev)
{
	struct dst_entry *dst;
	kuid_t uid;

	/* route socketless translated output as normal kernel-originated
	 * traffic
	 */
	uid = sock_net_uid(net, NULL);
	if (skb->protocol == htons(ETH_P_IP))
		dst = ipxlat_route_output4(net, skb, uid, l3mdev);
	else
		dst = ipxlat_route_output6(net, skb, uid, l3mdev);
	if (IS_ERR(dst))
		return PTR_ERR(dst);

	skb_dst_set(skb, dst);
	return 0;
}
EXPORT_SYMBOL_GPL(ipxlat_route_output);

int ipxlat_output(struct net *net, struct sk_buff *skb)
{
	/* an originated packet has no input device, while skb->dev still
	 * names the original family's egress device
	 */
	skb->dev = NULL;
	if (skb->protocol == htons(ETH_P_IP))
		return ip_local_out(net, NULL, skb);
	return ip6_local_out(net, NULL, skb);
}
EXPORT_SYMBOL_GPL(ipxlat_output);

void ipxlat_scrub(struct sk_buff *skb)
{
	bool frag_source = false;
	bool ignore_df = false;
	int iif = skb->skb_iif;

	if (skb->protocol == htons(ETH_P_IPV6)) {
		ignore_df = skb->ignore_df;
		frag_source = IP6CB(skb)->flags & IP6SKB_FRAG_SOURCE;
	}

	/* translation invalidates route, ct and other family-specific state */
	skb_scrub_packet(skb, false);
	skb_orphan(skb);
	skb_set_queue_mapping(skb, 0);

	/* The target-family stack reads skb->cb as IPCB/IP6CB, but it still
	 * holds the original family's control block, apart from the fragment
	 * ownership 4->6 translation recorded. Clear it and restore only the
	 * ingress identity and that IPv6 fragment provenance.
	 */
	skb->skb_iif = iif;
	if (skb->protocol == htons(ETH_P_IP)) {
		memset(IPCB(skb), 0, sizeof(*IPCB(skb)));
		IPCB(skb)->iif = iif;
	} else {
		memset(IP6CB(skb), 0, sizeof(*IP6CB(skb)));
		IP6CB(skb)->iif = iif;
		if (frag_source)
			IP6CB(skb)->flags |= IP6SKB_FRAG_SOURCE;
	}
	skb->ignore_df = ignore_df;
}
EXPORT_SYMBOL_GPL(ipxlat_scrub);

int ipxlat_receive(struct sk_buff *skb)
{
	if (skb->protocol == htons(ETH_P_IP))
		return ip_rcv_inject(skb);
	return ip6_rcv_inject(skb);
}
EXPORT_SYMBOL_GPL(ipxlat_receive);

MODULE_DESCRIPTION("IPv6<>IPv4 stateless translation engine (SIIT)");
MODULE_LICENSE("GPL");
