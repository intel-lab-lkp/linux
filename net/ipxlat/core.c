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
#include <net/icmp.h>
#include <net/ip.h>
#include <net/route.h>
#include <net/ipv6.h>

#include <net/ipxlat.h>
#include "address.h"
#include "packet.h"
#include "icmp.h"
#include "translate_46.h"
#include "translate_64.h"

int ipxlat_prepare(const struct ipxlat_config *cfg, struct sk_buff *skb)
{
	struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	int ret;

	DEBUG_NET_WARN_ON_ONCE(skb_shared(skb));
	memset(skb->cb, 0, sizeof(struct ipxlat_cb));

	switch (ntohs(skb->protocol)) {
	case ETH_P_IPV6:
		ret = ipxlat_v6_validate_skb(skb);
		if (unlikely(ret))
			return ret;

		/* packets with non-translatable IPv6 addresses can be handed
		 * back to the stack unchanged since they might be intended for
		 * native traffic such as ND
		 */
		ret = ipxlat_64_convert_endpoints(cfg, ipv6_hdr(skb),
						  cb->is_icmp_err, &cb->saddr4,
						  &cb->daddr4);
		if (unlikely(ret))
			return -EOPNOTSUPP;

		if (unlikely(cb->l4_proto == NEXTHDR_ICMP)) {
			ret = ipxlat_64_icmp_preflight(cfg, skb);
			if (ret)
				return ret;
		}
		break;
	case ETH_P_IP:
		ret = ipxlat_v4_validate_skb(skb);
		if (unlikely(ret))
			return ret;

		if (unlikely(cb->l4_proto == IPPROTO_ICMP)) {
			ret = ipxlat_46_icmp_preflight(skb);
			if (ret)
				return ret;
		}
		break;
	default:
		return -EOPNOTSUPP;
	}

	skb_set_transport_header(skb, cb->l4_off);
	return 0;
}
EXPORT_SYMBOL_GPL(ipxlat_prepare);

int ipxlat_translate(const struct ipxlat_config *cfg, struct net *net,
		     struct sk_buff *skb)
{
	bool frag_source;
	int ret;

	switch (ntohs(skb->protocol)) {
	case ETH_P_IPV6:
		return ipxlat_64_translate(cfg, net, skb);
	case ETH_P_IP:
		frag_source = !(ip_hdr(skb)->frag_off & htons(IP_DF));

		if (ipxlat_skb_cb(skb)->l4_proto == IPPROTO_UDP) {
			/* calculate the csum of a csumless UDP packet */
			ret = ipxlat_46_prepare_udp_csum(skb);
			if (unlikely(ret))
				return ret;
		}

		ret = ipxlat_46_translate(cfg, skb);
		if (unlikely(ret))
			return ret;

		/* Replace parser state with IPv6 fragmentation metadata.
		 * DF-clear IPv4 packets may be fragmented by the target route,
		 * while IP6SKB_FRAG_SOURCE lets reassembly and ip6_fragment
		 * preserve an existing translated Fragment Header.
		 */
		memset(IP6CB(skb), 0, sizeof(*IP6CB(skb)));
		skb->ignore_df = frag_source;
		if (frag_source)
			IP6CB(skb)->flags |= IP6SKB_FRAG_SOURCE;
		return 0;
	default:
		DEBUG_NET_WARN_ON_ONCE(1);
		return -EINVAL;
	}
}
EXPORT_SYMBOL_GPL(ipxlat_translate);

void ipxlat_emit_icmp_error(struct net_device *dev, struct sk_buff *skb)
{
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct iphdr *iph = ip_hdr(skb);
	struct inet6_skb_parm param6 = {};
	struct inet_skb_parm param4 = {};

	if (!cb->emit_icmp_err)
		return;

	switch (ntohs(skb->protocol)) {
	case ETH_P_IP:
		/* __icmp_send requires an input route on the offending packet.
		 * Rebuild it if the original route was dropped.
		 */
		if (!skb_dst(skb)) {
			if (ip_route_input_noref(skb, iph->daddr, iph->saddr,
						 ip4h_dscp(iph), dev))
				return;
		}
		__icmp_send(skb, cb->pending_icmp_err.type,
			    cb->pending_icmp_err.code,
			    htonl(cb->pending_icmp_err.info), &param4);
		break;
	case ETH_P_IPV6:
		icmp6_send(skb, cb->pending_icmp_err.type,
			   cb->pending_icmp_err.code,
			   cb->pending_icmp_err.info, NULL, &param6);
		break;
	default:
		DEBUG_NET_WARN_ON_ONCE(1);
		break;
	}
}
EXPORT_SYMBOL_GPL(ipxlat_emit_icmp_error);

MODULE_DESCRIPTION("IPv6<>IPv4 stateless translation engine (SIIT)");
MODULE_LICENSE("GPL");
