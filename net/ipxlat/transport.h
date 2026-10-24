/* SPDX-License-Identifier: GPL-2.0 */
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

#ifndef _NET_IPXLAT_TRANSPORT_H_
#define _NET_IPXLAT_TRANSPORT_H_

#include <linux/icmp.h>
#include <linux/ip.h>
#include <linux/ipv6.h>

/**
 * ipxlat_l4_min_len - minimum transport header size for protocol
 * @protocol: transport protocol identifier
 *
 * Return: minimum header length for @protocol, or 0 when unsupported.
 */
static inline unsigned int ipxlat_l4_min_len(u8 protocol)
{
	switch (protocol) {
	case IPPROTO_TCP:
		return sizeof(struct tcphdr);
	case IPPROTO_UDP:
		return sizeof(struct udphdr);
	case IPPROTO_ICMP:
		return sizeof(struct icmphdr);
	default:
		return 0;
	}
}

/**
 * ipxlat_set_partial_csum - program CHECKSUM_PARTIAL metadata on skb
 * @skb: packet with transport checksum field
 * @csum_offset: offset of checksum field within transport header
 *
 * Return: 0 on success, negative errno on invalid skb state.
 */
int ipxlat_set_partial_csum(struct sk_buff *skb, u16 csum_offset);

/**
 * ipxlat_46_update_l4_csum - replace IPv4 pseudo-header checksum terms
 * @csum16: folded TCP or UDP checksum
 * @in_ip4: original IPv4 header
 * @out_ip6: translated IPv6 header
 *
 * Return: checksum adjusted for the translated addresses.
 */
__sum16 ipxlat_46_update_l4_csum(__sum16 csum16, const struct iphdr *in_ip4,
				 const struct ipv6hdr *out_ip6);

/**
 * ipxlat_64_update_l4_csum - replace IPv6 pseudo-header checksum terms
 * @csum16: folded TCP or UDP checksum
 * @in_ip6: original IPv6 header
 * @out_ip4: translated IPv4 header
 *
 * Return: checksum adjusted for the translated addresses.
 */
__sum16 ipxlat_64_update_l4_csum(__sum16 csum16, const struct ipv6hdr *in_ip6,
				 const struct iphdr *out_ip4);

/**
 * ipxlat_l4_csum_ipv6 - compute full L4 checksum with IPv6 pseudo-header
 * @saddr: IPv6 source address
 * @daddr: IPv6 destination address
 * @skb: packet buffer
 * @l4_off: transport header offset
 * @l4_len: transport span (header + payload)
 * @proto: transport protocol
 *
 * Return: folded checksum value covering pseudo-header and transport payload.
 */
__sum16 ipxlat_l4_csum_ipv6(const struct in6_addr *saddr,
			    const struct in6_addr *daddr,
			    const struct sk_buff *skb, unsigned int l4_off,
			    unsigned int l4_len, u8 proto);

struct ipxlat_icmp_layout {
	unsigned int outer_len;
	unsigned int input_quote_len;
	unsigned int input_ext_len;
	unsigned int output_quote_len;
	unsigned int output_pad_len;
	unsigned int output_ext_len;
};

/**
 * ipxlat_icmp_relayout - resize quoted ICMP payload/extensions in place
 * @skb: packet buffer
 * @layout: input and output quote/extension layout
 *
 * Moves extension bytes, adds the requested padding and grows or trims the skb
 * to match @layout.
 *
 * Return: 0 on success, negative errno on resize/memory failures.
 */
int ipxlat_icmp_relayout(struct sk_buff *skb,
			 const struct ipxlat_icmp_layout *layout);

/**
 * ipxlat_finalize_offload - normalize checksum/GSO metadata after translation
 * @skb: translated packet
 * @l4_proto: IPv4-side transport protocol
 * @is_fragment: resulting packet is fragmented
 * @gso_from: input TCP GSO type bit
 * @gso_to: output TCP GSO type bit
 *
 * Remaps TCP GSO family bits, preserves UDP GSO and clears ICMP GSO metadata.
 * It also rejects LRO or incompatible GSO representations and clears stale
 * packet hashes when tuple semantics changed.
 *
 * Return: 0 on success, negative errno on incompatible offload metadata.
 */
int ipxlat_finalize_offload(struct sk_buff *skb, u8 l4_proto, bool is_fragment,
			    u32 gso_from, u32 gso_to);

#endif /* _NET_IPXLAT_TRANSPORT_H_ */
