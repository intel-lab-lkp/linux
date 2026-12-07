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

#include <linux/icmpv6.h>
#include <net/ip.h>
#include <net/tcp.h>
#include <net/udp.h>

#include "translate_64.h"
#include "icmp.h"
#include "packet.h"
#include "transport.h"

u8 ipxlat_64_map_nexthdr_to_proto(u8 nexthdr)
{
	return (nexthdr == NEXTHDR_ICMP) ? IPPROTO_ICMP : nexthdr;
}

void ipxlat_64_build_l3_hdr(struct net *net, struct iphdr *iph4,
			    const struct ipv6hdr *iph6, unsigned int tot_len,
			    __be16 frag_off, u8 protocol, __be32 saddr,
			    __be32 daddr, u8 ttl, const struct frag_hdr *frag6,
			    int id_segs)
{
	iph4->version = 4;
	iph4->ihl = 5;
	iph4->tos = ipxlat_get_ipv6_tclass(iph6);
	iph_set_totlen(iph4, tot_len);
	iph4->frag_off = frag_off;
	iph4->ttl = ttl;
	iph4->protocol = protocol;
	iph4->saddr = saddr;
	iph4->daddr = daddr;
	/* fragments keep their datagram's ID; DF packets are atomic and keep
	 * a zero ID, as ip_select_ident_segs gives socketless ones
	 */
	iph4->id = 0;
	if (frag6)
		iph4->id = ipxlat_64_map_frag_id(frag6);
	else if (!(frag_off & htons(IP_DF)))
		__ip_select_ident(net, iph4, id_segs);
	iph4->check = 0;
	iph4->check = ip_fast_csum(iph4, iph4->ihl);
}

static int ipxlat_64_translate_tcp_csum(struct sk_buff *skb,
					const struct ipv6hdr *in6)
{
	const struct iphdr *out4 = ip_hdr(skb);
	struct tcphdr *tcp = tcp_hdr(skb);

	/* update only the address terms of the pseudo-header seed */
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		tcp->check = ipxlat_64_update_l4_seed(tcp->check, in6, out4);
		return ipxlat_set_partial_csum(skb,
					       offsetof(struct tcphdr, check));
	}

	tcp->check = ipxlat_64_update_l4_csum(tcp->check, in6, out4);
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

static int ipxlat_64_translate_udp_csum(struct sk_buff *skb,
					const struct ipv6hdr *in6)
{
	const struct iphdr *out4 = ip_hdr(skb);
	struct udphdr *udp = udp_hdr(skb);

	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		udp->check = ipxlat_64_update_l4_seed(udp->check, in6, out4);
		return ipxlat_set_partial_csum(skb,
					       offsetof(struct udphdr, check));
	}
	/* A zero checksum is invalid on ordinary IPv6 UDP, but specialized
	 * receive paths can allow it. It is a valid checksum choice in IPv4.
	 */
	if (!udp->check) {
		skb->ip_summed = CHECKSUM_NONE;
		return 0;
	}

	udp->check = ipxlat_64_update_l4_csum(udp->check, in6, out4);
	if (unlikely(!udp->check))
		udp->check = CSUM_MANGLED_0;
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

static __be16 ipxlat_64_build_frag_off(const struct sk_buff *skb,
				       const struct ipxlat_pktinfo *pi,
				       const struct frag_hdr *frag6)
{
	unsigned int ipv4_seg_len, l4_seg_len;
	bool df, is_gso, mf;
	u16 frag_offset;

	/* an IPv6 Fragment Header maps to IPv4 fragmentation with DF clear */
	if (frag6) {
		mf = !!(be16_to_cpu(frag6->frag_off) & IP6_MF);
		frag_offset = ipxlat_get_frag6_offset(frag6);
		return ipxlat_64_encode_frag_off(false, mf, frag_offset);
	}

	/* conntrack reassembled a datagram its sender had fragmented, so it
	 * may be fragmented again, as one carrying a Fragment Header would be
	 */
	if (IP6CB(skb)->flags & IP6SKB_FRAGMENTED)
		return ipxlat_64_encode_frag_off(false, false, 0);

	/* legacy UFO represents one UDP datagram that will be materialized as
	 * fragments, so its IPv4 header must leave DF clear
	 */
	is_gso = skb_is_gso(skb);
	if (is_gso && (skb_shinfo(skb)->gso_type & SKB_GSO_UDP))
		return ipxlat_64_encode_frag_off(false, false, 0);

	/* IPv6 cannot use ordinary PMTU discovery below 1280 bytes. The
	 * corresponding IPv4 size is 1260 bytes because its base header is 20
	 * bytes smaller. Clear DF at or below that floor so low-MTU IPv4 links
	 * can fragment the packet; above it, set DF so the IPv6 sender can
	 * learn a smaller usable PMTU.
	 */
	if (is_gso) {
		/* TCP and UDP-L4 GSO contain independent datagrams. Decide DF
		 * from the IPv4 packet each eventual segment will become, not
		 * from the size of the coalesced skb.
		 */
		l4_seg_len = ipxlat_skb_l4_seg_len(skb, pi);
		ipv4_seg_len = sizeof(struct iphdr) + l4_seg_len;
		df = ipxlat_64_should_set_df(ipv4_seg_len);
		return ipxlat_64_encode_frag_off(df, false, 0);
	}

	df = ipxlat_64_should_set_df(skb->len);
	return ipxlat_64_encode_frag_off(df, false, 0);
}

int ipxlat_64_translate(struct net *net, struct sk_buff *skb,
			struct ipxlat_pktinfo *pi)
{
	unsigned int min_l4_len, old_l3_len, new_l3_len, tot_len4;
	const struct ipv6hdr outer6 = *ipv6_hdr(skb);
	struct frag_hdr *frag6 = NULL;
	struct frag_hdr frag_copy;
	u8 l4_proto4, l4_proto6;
	struct iphdr *iph4;
	int l3_delta, err;
	__be16 frag_off;
	bool first_frag;

	/* snapshot original outer IPv6 fields before L3 rewrite */
	l4_proto6 = pi->l4_proto;
	l4_proto4 = ipxlat_64_map_nexthdr_to_proto(l4_proto6);
	if (unlikely(pi->fragh_off)) {
		frag_copy = *(struct frag_hdr *)(skb->data + pi->fragh_off);
		frag6 = &frag_copy;
	}
	first_frag = ipxlat_is_first_frag6(frag6);

	old_l3_len = pi->l3_hdr_len;
	new_l3_len = sizeof(struct iphdr);
	l3_delta = (int)new_l3_len - (int)old_l3_len;

	/* reserve headroom and make the transport header writable */
	if (unlikely(skb_cow_head(skb, max_t(int, 0, l3_delta))))
		return -ENOMEM;
	if (first_frag) {
		min_l4_len = ipxlat_l4_min_len(l4_proto4);
		if (unlikely(skb_ensure_writable(skb, pi->l4_off + min_l4_len)))
			return -ENOMEM;
	}

	/* replace outer IPv6 header with IPv4 in-place */
	ipxlat_replace_l3(skb, old_l3_len, new_l3_len, new_l3_len);
	skb->protocol = htons(ETH_P_IP);

	/* parsed offsets include the old L3 length, which the delta replaces */
	ipxlat_pktinfo_rebase_offsets(pi, l3_delta);
	DEBUG_NET_WARN_ON_ONCE(!ipxlat_pktinfo_offsets_valid(pi));

	pi->l3_hdr_len = sizeof(struct iphdr);
	pi->fragh_off = 0;
	pi->l4_proto = l4_proto4;

	/* build outer IPv4 base hdr from translated IPv6 fields */
	iph4 = ip_hdr(skb);
	frag_off = ipxlat_64_build_frag_off(skb, pi, frag6);
	tot_len4 = skb->len - skb_network_offset(skb);
	ipxlat_64_build_l3_hdr(net, iph4, &outer6, tot_len4, frag_off,
			       l4_proto4, pi->saddr4, pi->daddr4,
			       outer6.hop_limit, frag6,
			       max_t(u16, 1, skb_shinfo(skb)->gso_segs));

	/* non-first fragments have no transport header to translate */
	if (unlikely(!first_frag))
		goto out;

	/* translate transport hdr and pseudohdr dependent checksums */
	switch (l4_proto4) {
	case IPPROTO_TCP:
		err = ipxlat_64_translate_tcp_csum(skb, &outer6);
		break;
	case IPPROTO_UDP:
		err = ipxlat_64_translate_udp_csum(skb, &outer6);
		break;
	case IPPROTO_ICMP:
		err = ipxlat_64_icmp(net, skb, pi, &outer6);
		break;
	default:
		err = 0;
		break;
	}
	if (unlikely(err))
		return err;

out:
	/* normalize checksum/offload metadata for the translated frame */
	return ipxlat_finalize_offload(skb, l4_proto4,
				       ip_is_fragment(ip_hdr(skb)),
				       SKB_GSO_TCPV6, SKB_GSO_TCPV4);
}
