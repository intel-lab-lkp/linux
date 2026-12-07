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

#ifndef _NET_IPXLAT_TRANSLATE_46_H_
#define _NET_IPXLAT_TRANSLATE_46_H_

#include <net/ip.h>
#include <net/ipv6.h>
#include <net/ipxlat.h>

/**
 * ipxlat_46_map_proto_to_nexthdr - map IPv4 L4 protocol to IPv6 nexthdr
 * @protocol: IPv4 L4 protocol
 *
 * Return: IPv6 next-header value corresponding to @protocol.
 */
u8 ipxlat_46_map_proto_to_nexthdr(u8 protocol);

/**
 * ipxlat_46_build_frag_hdr - build IPv6 Fragment Header from IPv4 fragment info
 * @fh6: output IPv6 fragment header
 * @hdr4: source IPv4 header
 * @l4_proto: original IPv4 L4 protocol
 */
void ipxlat_46_build_frag_hdr(struct frag_hdr *fh6, const struct iphdr *hdr4,
			      u8 l4_proto);

/**
 * ipxlat_46_build_l3_hdr - build translated IPv6 header from IPv4 metadata
 * @iph6: output IPv6 header
 * @iph4: source IPv4 header
 * @l3_payload_len: IPv6 payload length
 * @nexthdr: resulting IPv6 nexthdr
 * @hop_limit: resulting IPv6 hop limit
 */
void ipxlat_46_build_l3_hdr(struct ipv6hdr *iph6, const struct iphdr *iph4,
			    unsigned int l3_payload_len, u8 nexthdr,
			    u8 hop_limit);

/**
 * ipxlat_46_prepare_udp_csum - checksum a validated zero-checksum UDP packet
 * @skb: original IPv4 packet
 * @pi: parser state of @skb
 *
 * This runs after translation eligibility is known. Packets which already
 * carry a checksum are unchanged.
 *
 * Return: 0 on success or %-ENOMEM when the UDP header cannot be made
 * writable.
 */
int ipxlat_46_prepare_udp_csum(struct sk_buff *skb,
			       const struct ipxlat_pktinfo *pi);

/**
 * ipxlat_46_translate - translate outer packet from IPv4 to IPv6 in place
 * @skb: packet to translate
 * @pi: parser state of @skb
 *
 * Rewrites outer L3 in place, rebases cached offsets and translates L4 on
 * first fragments only.
 *
 * Return: 0 on success, negative errno on translation failure.
 */
int ipxlat_46_translate(struct sk_buff *skb, struct ipxlat_pktinfo *pi);

#endif /* _NET_IPXLAT_TRANSLATE_46_H_ */
