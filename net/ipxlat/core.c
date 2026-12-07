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

MODULE_DESCRIPTION("IPv6<>IPv4 stateless translation engine (SIIT)");
MODULE_LICENSE("GPL");
