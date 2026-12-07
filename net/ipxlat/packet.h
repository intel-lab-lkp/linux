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

#ifndef _NET_IPXLAT_PACKET_H_
#define _NET_IPXLAT_PACKET_H_

#include <net/ip.h>
#include <net/ipv6.h>

#include <net/ipxlat.h>

/* bytes from the transport header to the end of the packet */
static inline unsigned int ipxlat_skb_l4_len(const struct sk_buff *skb)
{
	return skb->len - skb_transport_offset(skb);
}

/* return the L4 length of one segment rather than the GSO aggregate */
static inline unsigned int
ipxlat_skb_l4_seg_len(const struct sk_buff *skb,
		      const struct ipxlat_pktinfo *pi)
{
	const struct skb_shared_info *shinfo;

	if (skb_is_gso(skb)) {
		shinfo = skb_shinfo(skb);
		/* legacy UFO's gso_size already includes the UDP header */
		if (shinfo->gso_type & SKB_GSO_UDP)
			return shinfo->gso_size;

		/* TCP and UDP-L4 GSO sizes describe payload bytes only */
		return pi->payload_off - pi->l4_off + shinfo->gso_size;
	}
	return skb->len - pi->l4_off;
}

/* the Traffic Class straddles the priority and flow label fields */
static inline u8 ipxlat_get_ipv6_tclass(const struct ipv6hdr *hdr)
{
	return (hdr->priority << 4) | (hdr->flow_lbl[0] >> 4);
}

/* fragment offsets in bytes */
static inline u16 ipxlat_get_frag6_offset(const struct frag_hdr *hdr)
{
	return be16_to_cpu(hdr->frag_off) & IP6_OFFSET;
}

static inline u16 ipxlat_get_frag4_offset(const struct iphdr *hdr)
{
	return (be16_to_cpu(hdr->frag_off) & IP_OFFSET) << 3;
}

/* an unfragmented packet counts as its own first fragment */
static inline bool ipxlat_is_first_frag6(const struct frag_hdr *hdr)
{
	return !hdr || ipxlat_get_frag6_offset(hdr) == 0;
}

static inline bool ipxlat_is_first_frag4(const struct iphdr *hdr)
{
	return !(hdr->frag_off & htons(IP_OFFSET));
}

/**
 * ipxlat_replace_l3 - replace an outer or quoted L3 header in place
 * @skb: packet containing the L3 header
 * @old_l3_end: current offset immediately after the L3 header
 * @new_l3_end: desired offset immediately after the L3 header
 * @transport_off: transport header offset after replacement
 *
 * The caller must provide valid offsets and enough headroom. Bytes following
 * @old_l3_end remain unchanged, and the network header is reset to @skb->data.
 */
static inline void ipxlat_replace_l3(struct sk_buff *skb,
				     unsigned int old_l3_end,
				     unsigned int new_l3_end,
				     unsigned int transport_off)
{
	skb_pull(skb, old_l3_end);
	skb_push(skb, new_l3_end);
	skb_reset_network_header(skb);
	skb_set_transport_header(skb, transport_off);
}

/**
 * ipxlat_pktinfo_rebase_offsets - shift cached offsets after skb relayout
 * @pi: parsed packet metadata
 * @delta: signed byte delta applied to cached offsets
 *
 * All cached absolute offsets include the old outer L3 length. Apply the same
 * delta to keep them pointing at the same logical fields after replacement.
 */
static inline void ipxlat_pktinfo_rebase_offsets(struct ipxlat_pktinfo *pi,
						 int delta)
{
	pi->l4_off += delta;
	pi->payload_off += delta;

	if (unlikely(pi->is_icmp_err)) {
		pi->inner_l3_off += delta;
		pi->inner_l4_off += delta;

		if (pi->inner_fragh_off)
			pi->inner_fragh_off += delta;
	}
}

#ifdef CONFIG_DEBUG_NET
/**
 * ipxlat_pktinfo_offsets_valid - validate offset order and bounds
 * @pi: parsed packet metadata
 *
 * Checks that L4 precedes payload, quoted L3 follows the outer payload and a
 * quoted Fragment Header lies inside the quoted L3 area before quoted L4.
 *
 * Return: true if cached offsets are internally consistent.
 */
static inline bool ipxlat_pktinfo_offsets_valid(const struct ipxlat_pktinfo *pi)
{
	if (unlikely(pi->payload_off < pi->l4_off))
		return false;

	if (pi->is_icmp_err) {
		if (unlikely(pi->inner_l3_off < pi->payload_off))
			return false;
		if (unlikely(pi->inner_l4_off < pi->inner_l3_off))
			return false;
		if (unlikely(pi->inner_fragh_off &&
			     pi->inner_fragh_off < pi->inner_l3_off))
			return false;
		if (unlikely(pi->inner_fragh_off &&
			     pi->inner_fragh_off >= pi->inner_l4_off))
			return false;
	}

	return true;
}
#else
static inline bool ipxlat_pktinfo_offsets_valid(const struct ipxlat_pktinfo *pi)
{
	return true;
}
#endif

/**
 * ipxlat_mark_icmp_drop - record an ICMP error for a dropped packet
 * @pi: parser state of the dropped packet
 * @type: ICMP or ICMPv6 type
 * @code: ICMP or ICMPv6 code
 * @info: ICMP or ICMPv6 auxiliary information
 */
static inline void ipxlat_mark_icmp_drop(struct ipxlat_pktinfo *pi, u8 type,
					 u8 code, u32 info)
{
	pi->emit_icmp_err = true;
	pi->pending_icmp_err.type = type;
	pi->pending_icmp_err.code = code;
	pi->pending_icmp_err.info = info;
}

/**
 * ipxlat_v4_validate_skb - validate and summarize an IPv4 packet
 * @skb: packet to validate
 * @pi: parser state to fill in
 *
 * Ensures required headers are present and consistent, populates
 * &struct ipxlat_pktinfo for subsequent 4->6 translation, and may mark a
 * translator-generated ICMP action on failure paths.
 *
 * Return: 0 on success, negative errno on validation failure.
 */
int ipxlat_v4_validate_skb(struct sk_buff *skb, struct ipxlat_pktinfo *pi);

/**
 * ipxlat_v6_validate_skb - validate and summarize an IPv6 packet
 * @skb: packet to validate
 * @pi: parser state to fill in
 *
 * Ensures required headers are present and consistent, populates
 * &struct ipxlat_pktinfo for subsequent 6->4 translation, and may mark a
 * translator-generated ICMP action on failure paths.
 *
 * Return: 0 on success, negative errno on validation failure.
 */
int ipxlat_v6_validate_skb(struct sk_buff *skb, struct ipxlat_pktinfo *pi);

#endif /* _NET_IPXLAT_PACKET_H_ */
