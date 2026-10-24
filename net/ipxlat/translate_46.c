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

#include <net/ip6_checksum.h>
#include <net/tcp.h>
#include <net/udp.h>

#include <net/ipxlat.h>

#include "address.h"
#include "icmp.h"
#include "packet.h"
#include "transport.h"
#include "translate_46.h"

u8 ipxlat_46_map_proto_to_nexthdr(u8 protocol)
{
	return (protocol == IPPROTO_ICMP) ? NEXTHDR_ICMP : protocol;
}

static __be16 ipxlat_46_build_frag_off(u16 frag_offset, bool mf)
{
	return cpu_to_be16((frag_offset & IP6_OFFSET) | (mf ? IP6_MF : 0));
}

void ipxlat_46_build_frag_hdr(struct frag_hdr *fh6, const struct iphdr *hdr4,
			      u8 l4_proto)
{
	const u16 frag_off4 = ipxlat_get_frag4_offset(hdr4);
	const bool mf = !!(be16_to_cpu(hdr4->frag_off) & IP_MF);

	fh6->nexthdr = ipxlat_46_map_proto_to_nexthdr(l4_proto);
	fh6->reserved = 0;
	fh6->frag_off = ipxlat_46_build_frag_off(frag_off4, mf);
	fh6->identification = cpu_to_be32(be16_to_cpu(hdr4->id));
}

void ipxlat_46_build_l3_hdr(struct ipv6hdr *iph6, const struct iphdr *iph4,
			    unsigned int l3_payload_len, u8 nexthdr,
			    u8 hop_limit)
{
	iph6->version = 6;
	iph6->priority = iph4->tos >> 4;
	iph6->flow_lbl[0] = (iph4->tos & 0x0F) << 4;
	iph6->flow_lbl[1] = 0;
	iph6->flow_lbl[2] = 0;
	ipv6_set_payload_len(iph6, l3_payload_len);
	iph6->nexthdr = nexthdr;
	iph6->hop_limit = hop_limit;
}

int ipxlat_46_prepare_udp_csum(struct sk_buff *skb)
{
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	struct udphdr *udp = udp_hdr(skb);
	struct iphdr *iph4 = ip_hdr(skb);
	unsigned int udp_len;
	__sum16 csum;

	if (!ipxlat_is_first_frag4(iph4) || skb->ip_summed == CHECKSUM_PARTIAL)
		return 0;
	if (likely(udp->check))
		return 0;

	udp_len = ntohs(udp->len);
	if (unlikely(skb_ensure_writable(skb, cb->l4_off + sizeof(*udp))))
		return -ENOMEM;

	/* skb_ensure_writable might move pointers so re-acquire the headers */
	iph4 = ip_hdr(skb);
	udp = udp_hdr(skb);
	udp->check = 0;
	csum = csum_tcpudp_magic(iph4->saddr, iph4->daddr, udp_len, IPPROTO_UDP,
				 skb_checksum(skb, cb->l4_off, udp_len, 0));
	udp->check = csum ? csum : CSUM_MANGLED_0;
	return 0;
}

static int ipxlat_46_translate_tcp_csum(struct sk_buff *skb,
					const struct iphdr *in4)
{
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct ipv6hdr *out6 = ipv6_hdr(skb);
	struct tcphdr *tcp = tcp_hdr(skb);

	/* CHECKSUM_PARTIAL contains a pseudo-header seed rather than a final
	 * checksum. Replace it with the translated IPv6 pseudo-header and
	 * leave completion to the later output path.
	 */
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		tcp->check = ~tcp_v6_check(ipxlat_skb_l4_seg_len(skb, cb),
					   &out6->saddr, &out6->daddr, 0);
		return ipxlat_set_partial_csum(skb,
					       offsetof(struct tcphdr, check));
	}

	tcp->check = ipxlat_46_update_l4_csum(tcp->check, in4, out6);
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

static int ipxlat_46_translate_udp_csum(struct sk_buff *skb,
					const struct iphdr *in4)
{
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct ipv6hdr *out6 = ipv6_hdr(skb);
	struct udphdr *udp = udp_hdr(skb);

	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		udp->check = ~udp_v6_check(ipxlat_skb_l4_seg_len(skb, cb),
					   &out6->saddr, &out6->daddr, 0);
		return ipxlat_set_partial_csum(skb,
					       offsetof(struct udphdr, check));
	}

	udp->check = ipxlat_46_update_l4_csum(udp->check, in4, out6);
	if (unlikely(!udp->check))
		udp->check = CSUM_MANGLED_0;
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

int ipxlat_46_translate(const struct ipxlat_config *cfg, struct sk_buff *skb)
{
	unsigned int l3_payload_len, min_l4_len, old_l3_len, new_l3_len;
	struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct iphdr outer4 = *ip_hdr(skb);
	bool has_frag, first_frag;
	u8 l4_proto4, l4_proto6;
	struct frag_hdr *fh6;
	struct ipv6hdr *iph6;
	int l3_delta, err;

	/* snapshot the original IPv4 header fields before skb layout changes */
	l4_proto4 = cb->l4_proto;
	l4_proto6 = ipxlat_46_map_proto_to_nexthdr(l4_proto4);
	has_frag = ip_is_fragment(&outer4);
	first_frag = ipxlat_is_first_frag4(&outer4);

	old_l3_len = cb->l3_hdr_len;
	new_l3_len = sizeof(struct ipv6hdr) +
		     (has_frag ? sizeof(struct frag_hdr) : 0);
	l3_delta = (int)new_l3_len - (int)old_l3_len;

	/* reserve headroom and make the transport header writable */
	if (unlikely(skb_cow_head(skb, max_t(int, 0, l3_delta))))
		return -ENOMEM;
	if (first_frag) {
		min_l4_len = ipxlat_l4_min_len(l4_proto4);
		if (unlikely(skb_ensure_writable(skb, cb->l4_off + min_l4_len)))
			return -ENOMEM;
	}

	/* replace outer L3 area: drop IPv4 hdr, reserve IPv6(+Frag) hdr */
	ipxlat_replace_l3(skb, old_l3_len, new_l3_len, new_l3_len);
	skb->protocol = htons(ETH_P_IPV6);

	/* parsed offsets include the old L3 length, which the delta replaces */
	ipxlat_cb_rebase_offsets(cb, l3_delta);
	DEBUG_NET_WARN_ON_ONCE(!ipxlat_cb_offsets_valid(cb));

	cb->l3_hdr_len = new_l3_len;
	cb->fragh_off = has_frag ? sizeof(struct ipv6hdr) : 0;
	cb->l4_proto = l4_proto6;

	/* build outer IPv6 base hdr from translated IPv4 fields */
	iph6 = ipv6_hdr(skb);
	l3_payload_len = skb->len - skb_network_offset(skb) - sizeof(*iph6);
	ipxlat_46_build_l3_hdr(iph6, &outer4, l3_payload_len, l4_proto6,
			       outer4.ttl);
	ipxlat_46_convert_endpoints(cfg, &outer4, &iph6->saddr, &iph6->daddr);

	/* add IPv6 fragment hdr when the IPv4 packet carried fragmentation */
	if (unlikely(has_frag)) {
		iph6->nexthdr = NEXTHDR_FRAGMENT;

		fh6 = (struct frag_hdr *)(iph6 + 1);
		ipxlat_46_build_frag_hdr(fh6, &outer4, l4_proto4);
	}

	/* non-first fragments have no transport header to translate */
	if (unlikely(!first_frag))
		goto out;

	/* translate transport hdr and pseudohdr dependent checksums */
	switch (l4_proto4) {
	case IPPROTO_TCP:
		err = ipxlat_46_translate_tcp_csum(skb, &outer4);
		break;
	case IPPROTO_UDP:
		err = ipxlat_46_translate_udp_csum(skb, &outer4);
		break;
	case IPPROTO_ICMP:
		err = ipxlat_46_icmp(cfg, skb);
		break;
	default:
		err = 0;
		break;
	}
	if (unlikely(err))
		return err;

out:
	/* normalize checksum/offload metadata for the translated frame */
	return ipxlat_finalize_offload(skb, l4_proto4, has_frag, SKB_GSO_TCPV4,
				       SKB_GSO_TCPV6);
}
