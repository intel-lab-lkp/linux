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

#ifndef _NET_IPXLAT_TRANSLATE_64_H_
#define _NET_IPXLAT_TRANSLATE_64_H_

#include <net/ip.h>
#include <net/ipv6.h>
#include <net/ipxlat.h>

/**
 * ipxlat_64_should_set_df - choose DF for IPv6 packets without a Fragment
 *                           Header
 * @pkt_len4: size of the resulting IPv4 packet
 *
 * Return: true when the IPv4 packet is above the IPv6-derived PMTU floor.
 */
static inline bool ipxlat_64_should_set_df(unsigned int pkt_len4)
{
	return pkt_len4 > IPV6_MIN_MTU - sizeof(struct ipv6hdr) +
			  sizeof(struct iphdr);
}

/**
 * ipxlat_64_map_frag_id - derive an IPv4 ID from an IPv6 Fragment Header
 * @frag6: source IPv6 Fragment Header
 *
 * Return: the low 16 bits of the IPv6 identification in network byte order.
 */
static inline __be16 ipxlat_64_map_frag_id(const struct frag_hdr *frag6)
{
	return cpu_to_be16(be32_to_cpu(frag6->identification));
}

/**
 * ipxlat_64_encode_frag_off - encode IPv4 flags and fragment offset
 * @df: whether to set DF
 * @mf: whether to set MF
 * @frag_offset: fragment offset in bytes, which IPv4 encodes in 8-byte units
 *
 * Return: the IPv4 frag_off field in network byte order.
 */
static inline __be16 ipxlat_64_encode_frag_off(bool df, bool mf,
					       u16 frag_offset)
{
	return cpu_to_be16((df ? IP_DF : 0) | (mf ? IP_MF : 0) |
			   (frag_offset >> 3));
}

/**
 * ipxlat_64_build_l3_hdr - build translated IPv4 header from IPv6 metadata
 * @net: namespace owning the IPv4 identification state
 * @iph4: output IPv4 header
 * @iph6: source IPv6 header
 * @tot_len: resulting IPv4 total length
 * @frag_off: resulting IPv4 fragment offset/flags
 * @protocol: resulting IPv4 L4 protocol
 * @saddr: resulting IPv4 source address
 * @daddr: resulting IPv4 destination address
 * @ttl: resulting IPv4 TTL
 * @frag6: source Fragment Header, or NULL to allocate a fresh IPv4 ID
 * @id_segs: number of IPv4 packets the header stands for, so that a GSO
 *	aggregate reserves an ID for each of its segments
 */
void ipxlat_64_build_l3_hdr(struct net *net, struct iphdr *iph4,
			    const struct ipv6hdr *iph6, unsigned int tot_len,
			    __be16 frag_off, u8 protocol, __be32 saddr,
			    __be32 daddr, u8 ttl, const struct frag_hdr *frag6,
			    int id_segs);

/**
 * ipxlat_64_translate - translate outer packet from IPv6 to IPv4 in place
 * @net: namespace owning the IPv4 identification state
 * @skb: packet to translate
 * @pi: parser state of @skb
 *
 * Rewrites outer L3 in place, rebases cached offsets and translates L4 on
 * first fragments only.
 *
 * Return: 0 on success, negative errno on translation failure.
 */
int ipxlat_64_translate(struct net *net, struct sk_buff *skb,
			struct ipxlat_pktinfo *pi);

/**
 * ipxlat_64_map_nexthdr_to_proto - map IPv6 nexthdr to IPv4 L4 protocol
 * @nexthdr: IPv6 next-header value
 *
 * Return: IPv4 protocol value corresponding to @nexthdr.
 */
u8 ipxlat_64_map_nexthdr_to_proto(u8 nexthdr);

#endif /* _NET_IPXLAT_TRANSLATE_64_H_ */
