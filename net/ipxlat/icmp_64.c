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
#include <net/route.h>

#include "address.h"
#include "icmp.h"
#include "packet.h"
#include "translate_64.h"
#include "transport.h"

#define IPXLAT_ICMP4_ERROR_MAX_LEN 576U

/* RFC 7915 Section 5.2, Figure 4 */
static const u8 ipxlat_64_icmp_param_prob_map[] = {
	0, 1, 0xff, 0xff, 2, 2, 9, 8, 12, 12,
	12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
	12, 12, 12, 12, 16, 16, 16, 16, 16, 16,
	16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
};

static int ipxlat_64_icmp_map_param_prob(u32 ptr6, u32 *ptr4)
{
	if (unlikely(ptr6 >= ARRAY_SIZE(ipxlat_64_icmp_param_prob_map) ||
		     ipxlat_64_icmp_param_prob_map[ptr6] == 0xff))
		return -EPROTONOSUPPORT;

	*ptr4 = ipxlat_64_icmp_param_prob_map[ptr6];
	return 0;
}

static void ipxlat_icmp4_set_param_ptr(struct icmphdr *ic4, u8 ptr)
{
	ic4->un.gateway = htonl((u32)ptr << 24);
}

static int ipxlat_64_icmp_map_info_type_code(const struct icmp6hdr *in,
					     struct icmphdr *out)
{
	switch (in->icmp6_type) {
	case ICMPV6_ECHO_REQUEST:
		out->type = ICMP_ECHO;
		out->code = 0;
		out->un.echo.id = in->icmp6_identifier;
		out->un.echo.sequence = in->icmp6_sequence;
		return 0;
	case ICMPV6_ECHO_REPLY:
		out->type = ICMP_ECHOREPLY;
		out->code = 0;
		out->un.echo.id = in->icmp6_identifier;
		out->un.echo.sequence = in->icmp6_sequence;
		return 0;
	default:
		return -EINVAL;
	}
}

static int ipxlat_64_icmp_map_error_type_code(const struct icmp6hdr *ic6,
					      struct icmphdr *ic4,
					      bool *ie_forbidden)
{
	const u32 header_delta = sizeof(struct ipv6hdr) - sizeof(struct iphdr);
	u32 mtu4, mtu6, ptr6, ptr4;
	int err;

	*ie_forbidden = false;

	switch (ic6->icmp6_type) {
	case ICMPV6_DEST_UNREACH:
		ic4->type = ICMP_DEST_UNREACH;
		switch (ic6->icmp6_code) {
		case ICMPV6_NOROUTE:
		case ICMPV6_NOT_NEIGHBOUR:
		case ICMPV6_ADDR_UNREACH:
			ic4->code = ICMP_HOST_UNREACH;
			break;
		case ICMPV6_ADM_PROHIBITED:
			ic4->code = ICMP_HOST_ANO;
			break;
		case ICMPV6_PORT_UNREACH:
			ic4->code = ICMP_PORT_UNREACH;
			break;
		default:
			return -EINVAL;
		}
		ic4->un.gateway = 0;
		return 0;
	case ICMPV6_TIME_EXCEED:
		ic4->type = ICMP_TIME_EXCEEDED;
		ic4->code = ic6->icmp6_code;
		ic4->un.gateway = 0;
		return 0;
	case ICMPV6_PKT_TOOBIG:
		ic4->type = ICMP_DEST_UNREACH;
		ic4->code = ICMP_FRAG_NEEDED;
		ic4->un.frag.__unused = 0;
		/* The engine has no authoritative next-hop routes for the
		 * quoted flow so we preserve the received path information and
		 * adjust it for the smaller IPv4 header. The output path
		 * handles its own route PMTU.
		 */
		mtu6 = be32_to_cpu(ic6->icmp6_mtu);
		mtu4 = mtu6 > header_delta ? mtu6 - header_delta : 0;
		ic4->un.frag.mtu = cpu_to_be16(min_t(u32, mtu4, IP_MAX_MTU));
		*ie_forbidden = true;
		return 0;
	case ICMPV6_PARAMPROB:
		ptr6 = be32_to_cpu(ic6->icmp6_dataun.un_data32[0]);
		switch (ic6->icmp6_code) {
		case ICMPV6_HDR_FIELD:
			ic4->type = ICMP_PARAMETERPROB;
			ic4->code = 0;
			err = ipxlat_64_icmp_map_param_prob(ptr6, &ptr4);
			if (unlikely(err))
				return err;
			ipxlat_icmp4_set_param_ptr(ic4, ptr4);
			break;
		case ICMPV6_UNK_NEXTHDR:
			ic4->type = ICMP_DEST_UNREACH;
			ic4->code = ICMP_PROT_UNREACH;
			ic4->un.gateway = 0;
			break;
		default:
			return -EINVAL;
		}
		*ie_forbidden = true;
		return 0;
	default:
		return -EINVAL;
	}
}

static __sum16 ipxlat_64_compute_icmp_info_csum(const struct ipv6hdr *in6,
						const struct icmp6hdr *in_icmp6,
						const struct icmphdr *out_icmp4,
						unsigned int l4_len)
{
	struct icmp6hdr icmp6_zero = *in_icmp6;
	struct icmphdr icmp4_zero = *out_icmp4;
	__wsum csum, pseudo_csum;

	icmp6_zero.icmp6_cksum = 0;
	icmp4_zero.checksum = 0;

	csum = ~csum_unfold(in_icmp6->icmp6_cksum);
	pseudo_csum = ~csum_unfold(csum_ipv6_magic(&in6->saddr, &in6->daddr,
						   l4_len, NEXTHDR_ICMP, 0));
	csum = csum_sub(csum, pseudo_csum);
	csum = csum_sub(csum, csum_partial(&icmp6_zero, sizeof(icmp6_zero), 0));
	csum = csum_add(csum, csum_partial(&icmp4_zero, sizeof(icmp4_zero), 0));
	return csum_fold(csum);
}

static int ipxlat_64_icmp_info_outer(struct sk_buff *skb,
				     const struct ipv6hdr *in6)
{
	struct icmp6hdr *ic6 = icmp6_hdr(skb);
	struct icmphdr *ic4 = icmp_hdr(skb);
	struct icmp6hdr ic6_copy = *ic6;
	unsigned int l4_len;
	int err;

	err = ipxlat_64_icmp_map_info_type_code(&ic6_copy, ic4);
	if (unlikely(err))
		return err;

	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		/* ICMPv4 has no pseudo-header so discard the IPv6 seed and let
		 * checksum completion cover the translated ICMPv4 message
		 */
		ic4->checksum = 0;
		return ipxlat_set_partial_csum(skb, offsetof(struct icmphdr,
							     checksum));
	}

	l4_len = ipxlat_skb_l4_len(skb);
	ic4->checksum = ipxlat_64_compute_icmp_info_csum(in6, &ic6_copy, ic4,
							 l4_len);
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

int ipxlat_64_icmp_preflight(const struct ipxlat_config *cfg,
			     struct sk_buff *skb)
{
	unsigned int inner_datagram_len, inner_l3_len, inner_payload_len;
	struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct icmp6hdr *icmp6 =
		(const struct icmp6hdr *)(skb->data + cb->l4_off);
	struct frag_hdr inner_fragh;
	struct icmp6hdr inner_icmp6;
	struct icmphdr mapped = {};
	struct ipv6hdr inner6;
	bool ie_forbidden;
	int err;

	if (!cb->is_icmp_err) {
		err = ipxlat_64_icmp_map_info_type_code(icmp6, &mapped);
		return err ? -EOPNOTSUPP : 0;
	}

	err = ipxlat_64_icmp_map_error_type_code(icmp6, &mapped, &ie_forbidden);
	if (err)
		return -EOPNOTSUPP;

	/* quoted headers are not guaranteed to be naturally aligned */
	memcpy(&inner6, skb->data + cb->inner_l3_offset, sizeof(inner6));
	inner_l3_len = cb->inner_l4_offset - cb->inner_l3_offset;
	inner_payload_len = ntohs(inner6.payload_len);
	inner_datagram_len = sizeof(inner6) + inner_payload_len;
	if (unlikely(inner_l3_len > inner_datagram_len))
		return -EINVAL;

	if (inner_datagram_len - inner_l3_len + sizeof(struct iphdr) >
	    IP_MAX_MTU)
		return -EOPNOTSUPP;

	err = ipxlat_64_convert_endpoints(cfg, &inner6, false,
					  &cb->inner_saddr4, &cb->inner_daddr4);
	if (err)
		return -EOPNOTSUPP;

	if (cb->inner_l4_proto != NEXTHDR_ICMP)
		return 0;

	if (cb->inner_fragh_off) {
		memcpy(&inner_fragh, skb->data + cb->inner_fragh_off,
		       sizeof(inner_fragh));
		if (!ipxlat_is_first_frag6(&inner_fragh))
			return 0;
	}

	memcpy(&inner_icmp6, skb->data + cb->inner_l4_offset,
	       sizeof(inner_icmp6));
	err = ipxlat_64_icmp_map_info_type_code(&inner_icmp6, &mapped);
	return err ? -EOPNOTSUPP : 0;
}

struct ipxlat_64_quote {
	struct ipv6hdr ip6;
	struct frag_hdr frag6;
	unsigned int l3_off;
	unsigned int l4_off;
	unsigned int l4_len;
	unsigned int end;
	u16 frag_offset;
	bool has_frag_hdr;
	bool more_fragments;
	bool has_l4;
	bool l4_len_known;
};

static void ipxlat_64_icmp_inner_frag(const struct sk_buff *skb,
				      const struct ipxlat_cb *cb,
				      struct ipxlat_64_quote *quote)
{
	quote->has_frag_hdr = !!cb->inner_fragh_off;
	quote->more_fragments = false;
	quote->frag_offset = 0;
	quote->has_l4 = true;
	quote->l4_len_known = true;
	if (!quote->has_frag_hdr)
		return;

	memcpy(&quote->frag6, skb->data + cb->inner_fragh_off,
	       sizeof(quote->frag6));
	quote->frag_offset = ipxlat_get_frag6_offset(&quote->frag6);
	quote->more_fragments = !!(be16_to_cpu(quote->frag6.frag_off) & IP6_MF);
	/* An atomic fragment has offset zero and M clear, so its L4 header and
	 * complete length are available. A first real fragment exposes L4 but
	 * not the complete length; later fragments expose neither.
	 */
	quote->has_l4 = !quote->frag_offset;
	quote->l4_len_known = quote->has_l4 && !quote->more_fragments;
}

static int ipxlat_64_icmp_inner_l3(struct net *net, struct sk_buff *skb,
				   struct ipxlat_64_quote *quote,
				   int *inner_delta)
{
	unsigned int inner_datagram_len, inner_l3_len, inner_tot_len;
	unsigned int inner_payload_len, input_quote_end, input_quote_len;
	unsigned int new_l4_off, old_l4_off;
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct iphdr outer4_copy = *ip_hdr(skb);
	struct iphdr *inner4;
	u8 inner_l4_proto;
	__be16 frag_off4;
	bool df;
	int adjusted_quote_end;

	quote->l3_off = cb->inner_l3_offset;
	old_l4_off = cb->inner_l4_offset;
	inner_l3_len = old_l4_off - quote->l3_off;

	inner_l4_proto = ipxlat_64_map_nexthdr_proto(cb->inner_l4_proto);

	/* inner header alignment is not guaranteed */
	memcpy(&quote->ip6, skb->data + quote->l3_off, sizeof(quote->ip6));
	input_quote_len = icmp6_hdr(skb)->icmp6_datagram_len << 3;
	input_quote_end = input_quote_len ? cb->payload_off + input_quote_len :
					   skb->len;

	/* the quoted IPv6 length is the full datagram length, not the number
	 * of bytes present in this ICMP quote
	 */
	inner_payload_len = ntohs(quote->ip6.payload_len);
	inner_datagram_len = sizeof(quote->ip6) + inner_payload_len;
	if (unlikely(inner_l3_len > inner_datagram_len))
		return -EINVAL;
	inner_tot_len = inner_datagram_len - inner_l3_len +
			sizeof(struct iphdr);
	if (unlikely(inner_tot_len > IP_MAX_MTU))
		return -EMSGSIZE;
	quote->l4_len = inner_tot_len - sizeof(struct iphdr);
	ipxlat_64_icmp_inner_frag(skb, cb, quote);

	new_l4_off = quote->l3_off + sizeof(struct iphdr);
	*inner_delta = (int)new_l4_off - (int)old_l4_off;
	adjusted_quote_end = (int)input_quote_end + *inner_delta;
	quote->end = adjusted_quote_end;
	quote->end = min(quote->end, quote->l3_off + inner_tot_len);
	quote->l4_off = new_l4_off;

	/* unlike 46, inner 6->4 always shrinks quoted L3 size */
	ipxlat_replace_l3(skb, old_l4_off, new_l4_off,
			  skb_transport_offset(skb));

	*ip_hdr(skb) = outer4_copy;

	inner4 = (struct iphdr *)(skb->data + quote->l3_off);
	/* RFC 7915 Section 5.1 */
	if (likely(!quote->has_frag_hdr)) {
		df = ipxlat_64_should_set_df(inner_tot_len);
		frag_off4 = ipxlat_64_encode_frag_off(df, false, 0);
	} else {
		frag_off4 = ipxlat_64_encode_frag_off(false,
						      quote->more_fragments,
						      quote->frag_offset);
	}

	ipxlat_64_build_l3_hdr(net, inner4, &quote->ip6, inner_tot_len,
			       frag_off4, inner_l4_proto, cb->inner_saddr4,
			       cb->inner_daddr4, quote->ip6.hop_limit,
			       quote->has_frag_hdr ? &quote->frag6 : NULL);

	return 0;
}

static int ipxlat_64_icmp_inner_l4(struct sk_buff *skb,
				   const struct ipxlat_64_quote *quote)
{
	struct icmp6hdr inner_icmp6;
	struct icmphdr *inner_icmp4;
	unsigned int write_end;
	struct iphdr *inner4;
	struct tcphdr *tcp;
	struct udphdr *udp;
	int err;

	if (unlikely(!quote->has_l4))
		return 0;

	inner4 = (struct iphdr *)(skb->data + quote->l3_off);
	switch (inner4->protocol) {
	case IPPROTO_TCP:
		/* Only the pseudo-header addresses change. If the quote reaches
		 * the checksum field, the rest of the TCP message is not needed
		 * for an incremental update.
		 */
		write_end = quote->l4_off + offsetof(struct tcphdr, check) +
			    sizeof(tcp->check);
		if (write_end > quote->end)
			return 0;
		if (unlikely(skb_ensure_writable(skb, write_end)))
			return -ENOMEM;

		inner4 = (struct iphdr *)(skb->data + quote->l3_off);
		tcp = (struct tcphdr *)(skb->data + quote->l4_off);
		tcp->check = ipxlat_64_update_l4_csum(tcp->check, &quote->ip6,
						      inner4);
		return 0;
	case IPPROTO_UDP:
		write_end = quote->l4_off + sizeof(*udp);
		if (unlikely(write_end > quote->end))
			return -EINVAL;
		if (unlikely(skb_ensure_writable(skb, write_end)))
			return -ENOMEM;

		inner4 = (struct iphdr *)(skb->data + quote->l3_off);
		udp = (struct udphdr *)(skb->data + quote->l4_off);
		if (!udp->check)
			return 0;
		udp->check = ipxlat_64_update_l4_csum(udp->check, &quote->ip6,
						      inner4);
		if (!udp->check)
			udp->check = CSUM_MANGLED_0;
		return 0;
	case IPPROTO_ICMP:
		write_end = quote->l4_off + sizeof(inner_icmp6);
		if (unlikely(write_end > quote->end))
			return -EINVAL;
		if (unlikely(skb_ensure_writable(skb, write_end)))
			return -ENOMEM;

		inner4 = (struct iphdr *)(skb->data + quote->l3_off);
		/* inner header alignment is not guaranteed */
		memcpy(&inner_icmp6, skb->data + quote->l4_off,
		       sizeof(inner_icmp6));
		inner_icmp4 = (struct icmphdr *)(skb->data + quote->l4_off);
		err = ipxlat_64_icmp_map_info_type_code(&inner_icmp6,
							inner_icmp4);
		if (unlikely(err))
			return err;
		if (!quote->l4_len_known) {
			/* a first fragment contains enough bytes to map the
			 * ICMP header, but not enough to rebuild its checksum
			 * over the full datagram
			 */
			return 0;
		}
		inner_icmp4->checksum =
			ipxlat_64_compute_icmp_info_csum(&quote->ip6,
							 &inner_icmp6,
							 inner_icmp4,
							 quote->l4_len);
		return 0;
	default:
		return 0;
	}
}

/* Rebuild ICMPv4 quoted-datagram/extensions after inner 6->4 translation.
 *
 * The inner rewrite changes the quoted datagram length. This helper updates
 * the RFC 4884 delimiter/padding and extension bytes, then enforces the IPv4
 * ICMP error size cap.
 *
 * This is intentionally not a mirror of ipxlat_46_icmp_squeeze_ext:
 * - 4->6 always writes icmp6_datagram_len (either computed or 0).
 * - 6->4 updates ICMPv4 datagram-length only when extensions are allowed.
 *   Some mapped ICMPv6 errors set ie_forbidden, and in that case we keep the
 *   ICMPv4 header semantics for that type/code and only relayout/trim payload.
 */
static int ipxlat_64_icmp_squeeze_ext(struct sk_buff *skb,
				      unsigned int icmp6_ipl, int inner_delta,
				      bool ie_forbidden)
{
	struct ipxlat_icmp_layout layout = {};
	unsigned int max_ext_len, output_quote_units = 0;
	unsigned int packet_len_cap, payload_len;
	unsigned int new_tot_len;
	int input_quote_len, err;
	struct icmphdr *ic4;
	struct iphdr *iph4;

	if (likely(!icmp6_ipl))
		goto finalize;

	layout.outer_len = skb_transport_offset(skb) + sizeof(struct icmphdr);
	if (unlikely(skb->len < layout.outer_len))
		return -EINVAL;

	payload_len = skb->len - layout.outer_len;
	input_quote_len = (int)icmp6_ipl + inner_delta;
	if (unlikely(input_quote_len < 0))
		return -EINVAL;
	layout.input_quote_len = input_quote_len;
	if (unlikely(layout.input_quote_len > payload_len))
		return -EINVAL;

	if (likely(layout.input_quote_len == payload_len))
		goto finalize;

	layout.input_ext_len = payload_len - layout.input_quote_len;
	max_ext_len = IPXLAT_ICMP4_ERROR_MAX_LEN -
		      (layout.outer_len + ICMP_EXT_ORIG_DGRAM_MIN_LEN);

	if (unlikely(ie_forbidden)) {
		layout.output_quote_len = layout.input_quote_len;
	} else if (unlikely(layout.input_ext_len > max_ext_len)) {
		packet_len_cap = min_t(unsigned int,
				       skb->len - layout.input_ext_len,
				       IPXLAT_ICMP4_ERROR_MAX_LEN);
		layout.output_quote_len = packet_len_cap - layout.outer_len;
	} else {
		packet_len_cap = min_t(unsigned int, skb->len,
				       IPXLAT_ICMP4_ERROR_MAX_LEN);
		layout.output_quote_len =
			round_down(packet_len_cap - layout.input_ext_len -
				   layout.outer_len,
				   sizeof(u32));
		layout.output_pad_len =
			max_t(unsigned int, ICMP_EXT_ORIG_DGRAM_MIN_LEN,
			      layout.output_quote_len) -
			layout.output_quote_len;
		layout.output_ext_len = layout.input_ext_len;
		/* RFC 4884 field is in 32-bit units for ICMPv4 errors */
		output_quote_units = (layout.output_quote_len +
				      layout.output_pad_len) >> 2;
	}

	/* if no extension bytes are copied and no pad is written, relayout
	 * only trims/updates lengths and doesn't require full data writability
	 */
	if (unlikely(layout.output_ext_len || layout.output_pad_len)) {
		err = skb_ensure_writable(skb, skb->len);
		if (unlikely(err))
			return err;
	}

	err = ipxlat_icmp_relayout(skb, &layout);
	if (unlikely(err))
		return err;

finalize:
	if (!ie_forbidden) {
		ic4 = icmp_hdr(skb);
		ic4->un.reserved[1] = output_quote_units;
	}

	if (unlikely(skb->len > IPXLAT_ICMP4_ERROR_MAX_LEN)) {
		err = pskb_trim(skb, IPXLAT_ICMP4_ERROR_MAX_LEN);
		if (unlikely(err))
			return err;
	}

	iph4 = ip_hdr(skb);
	new_tot_len = skb->len;
	if (unlikely(be16_to_cpu(iph4->tot_len) != new_tot_len)) {
		iph4->tot_len = cpu_to_be16(new_tot_len);
		/* relayout/trim may invalidate precomputed DF decision */
		iph4->frag_off &= cpu_to_be16(~IP_DF);
		iph4->check = 0;
		iph4->check = ip_fast_csum(iph4, iph4->ihl);
	}

	return 0;
}

/**
 * ipxlat_64_icmp_error - translate ICMPv6 error payload to ICMPv4 error form
 * @net: namespace owning translated IPv4 fragment-ID state
 * @skb: packet carrying outer ICMPv6 error
 *
 * Rewrites the quoted inner datagram in place, maps type/code/fields and
 * adjusts RFC 4884 datagram/extension layout before recomputing outer checksum.
 *
 * Return: 0 on success, negative errno on translation failure.
 */
static int ipxlat_64_icmp_error(struct net *net, struct sk_buff *skb)
{
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct icmp6hdr ic6 = *icmp6_hdr(skb);
	unsigned int icmp6_ipl, l4_len, l4_off;
	struct ipxlat_64_quote quote;
	int inner_delta, err;
	struct icmphdr *ic4;
	bool ie_forbidden;

	if (unlikely(!cb->is_icmp_err)) {
		DEBUG_NET_WARN_ON_ONCE(1);
		return -EINVAL;
	}

	/* rewrite the quoted IP hdr, then repair transport data when present */
	err = ipxlat_64_icmp_inner_l3(net, skb, &quote, &inner_delta);
	if (unlikely(err))
		return err;
	err = ipxlat_64_icmp_inner_l4(skb, &quote);
	if (unlikely(err))
		return err;

	/* build outer ICMPv4 error header after inner relayout */
	ic4 = icmp_hdr(skb);
	err = ipxlat_64_icmp_map_error_type_code(&ic6, ic4, &ie_forbidden);
	if (unlikely(err))
		return err;

	icmp6_ipl = ic6.icmp6_datagram_len << 3;
	err = ipxlat_64_icmp_squeeze_ext(skb, icmp6_ipl, inner_delta,
					 ie_forbidden);
	if (unlikely(err))
		return err;

	/* relayout may reallocate the skb, so reload the header pointer */
	ic4 = icmp_hdr(skb);
	/* recompute whole ICMPv4 checksum after error-path relayout */
	l4_off = skb_transport_offset(skb);
	l4_len = ipxlat_skb_l4_len(skb);
	ic4->checksum = 0;
	ic4->checksum = csum_fold(skb_checksum(skb, l4_off, l4_len, 0));
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

int ipxlat_64_icmp(struct net *net, struct sk_buff *skb,
		   const struct ipv6hdr *in6)
{
	if (unlikely(ipxlat_skb_cb(skb)->is_icmp_err))
		return ipxlat_64_icmp_error(net, skb);

	return ipxlat_64_icmp_info_outer(skb, in6);
}
