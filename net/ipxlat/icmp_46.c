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

#include "address.h"
#include "icmp.h"
#include "packet.h"
#include "translate_46.h"
#include "transport.h"

#define IPXLAT_ICMP4_PP_CODE_PTR 0
#define IPXLAT_ICMP4_PP_CODE_BADLEN 2

/* RFC 7915 Section 4.2, Figure 3 */
static const u8 ipxlat_46_icmp_param_prob_map[] = {
	0, 1, 4, 4, 0xff, 0xff, 0xff, 0xff, 7, 6,
	0xff, 0xff, 8, 8, 8, 8, 24, 24, 24, 24,
};

/* RFC 1191 plateau table used when ICMPv4 FRAG_NEEDED reports MTU=0 */
static const u16 ipxlat_46_mtu_plateaus[] = {
	65535, 32000, 17914, 8166, 4352, 2002, 1492,
};

static u8 ipxlat_icmp4_get_param_ptr(const struct icmphdr *ic4)
{
	return ntohl(ic4->un.gateway) >> 24;
}

static int ipxlat_46_icmp_map_param_prob(const struct icmphdr *in,
					 struct icmp6hdr *out)
{
	u8 ptr;

	if (unlikely(in->code != IPXLAT_ICMP4_PP_CODE_PTR &&
		     in->code != IPXLAT_ICMP4_PP_CODE_BADLEN))
		return -EPROTONOSUPPORT;

	ptr = ipxlat_icmp4_get_param_ptr(in);
	if (unlikely(ptr >= ARRAY_SIZE(ipxlat_46_icmp_param_prob_map) ||
		     ipxlat_46_icmp_param_prob_map[ptr] == 0xff))
		return -EPROTONOSUPPORT;

	out->icmp6_code = ICMPV6_HDR_FIELD;
	out->icmp6_pointer = cpu_to_be32(ipxlat_46_icmp_param_prob_map[ptr]);
	return 0;
}

static int ipxlat_46_icmp_map_info_type_code(const struct icmphdr *in,
					     struct icmp6hdr *out)
{
	switch (in->type) {
	case ICMP_ECHO:
		out->icmp6_type = ICMPV6_ECHO_REQUEST;
		out->icmp6_code = 0;
		out->icmp6_identifier = in->un.echo.id;
		out->icmp6_sequence = in->un.echo.sequence;
		return 0;
	case ICMP_ECHOREPLY:
		out->icmp6_type = ICMPV6_ECHO_REPLY;
		out->icmp6_code = 0;
		out->icmp6_identifier = in->un.echo.id;
		out->icmp6_sequence = in->un.echo.sequence;
		return 0;
	}

	return -EPROTONOSUPPORT;
}

static __be32 ipxlat_46_compute_icmp_mtu6(unsigned int pkt_mtu,
					  u16 tot_len_field)
{
	unsigned int i;
	u32 mtu6;

	/* RFC 7915 Section 4.2:
	 * If the IPv4 router set the MTU field to zero, then the translator
	 * MUST use the plateau values specified in RFC 1191 to determine a
	 * likely path MTU and include that path MTU in the ICMPv6 packet.
	 */
	if (unlikely(pkt_mtu == 0)) {
		for (i = 0; i < ARRAY_SIZE(ipxlat_46_mtu_plateaus); i++) {
			if (ipxlat_46_mtu_plateaus[i] < tot_len_field) {
				pkt_mtu = ipxlat_46_mtu_plateaus[i];
				break;
			}
		}
	}

	/* The engine has no authoritative next-hop routes for the quoted flow.
	 * Preserve the reported path information, adjust for the larger IPv6
	 * header and enforce the IPv6 minimum MTU. The output path handles its
	 * own route PMTU after translation.
	 */
	mtu6 = pkt_mtu + sizeof(struct ipv6hdr) - sizeof(struct iphdr);
	if (mtu6 < IPV6_MIN_MTU)
		mtu6 = IPV6_MIN_MTU;

	return cpu_to_be32(mtu6);
}

static int ipxlat_46_build_icmp_dest_unreach(const struct icmphdr *in,
					     struct icmp6hdr *out,
					     const struct iphdr *inner4,
					     bool *ie_forbidden)
{
	unsigned int inner4_tot_len, in_frag_mtu;

	*ie_forbidden = false;
	switch (in->code) {
	case ICMP_NET_UNREACH:
	case ICMP_HOST_UNREACH:
	case ICMP_SR_FAILED:
	case ICMP_NET_UNKNOWN:
	case ICMP_HOST_UNKNOWN:
	case ICMP_HOST_ISOLATED:
	case ICMP_NET_UNR_TOS:
	case ICMP_HOST_UNR_TOS:
		out->icmp6_type = ICMPV6_DEST_UNREACH;
		out->icmp6_code = ICMPV6_NOROUTE;
		out->icmp6_unused = 0;
		return 0;
	case ICMP_PORT_UNREACH:
		out->icmp6_type = ICMPV6_DEST_UNREACH;
		out->icmp6_code = ICMPV6_PORT_UNREACH;
		out->icmp6_unused = 0;
		return 0;
	case ICMP_NET_ANO:
	case ICMP_HOST_ANO:
	case ICMP_PKT_FILTERED:
	case ICMP_PREC_CUTOFF:
		out->icmp6_type = ICMPV6_DEST_UNREACH;
		out->icmp6_code = ICMPV6_ADM_PROHIBITED;
		out->icmp6_unused = 0;
		return 0;
	case ICMP_PROT_UNREACH:
		out->icmp6_type = ICMPV6_PARAMPROB;
		out->icmp6_code = ICMPV6_UNK_NEXTHDR;
		out->icmp6_pointer =
			cpu_to_be32(offsetof(struct ipv6hdr, nexthdr));
		*ie_forbidden = true;
		return 0;
	case ICMP_FRAG_NEEDED:
		out->icmp6_type = ICMPV6_PKT_TOOBIG;
		out->icmp6_code = 0;
		in_frag_mtu = be16_to_cpu(in->un.frag.mtu);
		inner4_tot_len = be16_to_cpu(inner4->tot_len);
		out->icmp6_mtu =
			ipxlat_46_compute_icmp_mtu6(in_frag_mtu,
						    inner4_tot_len);
		*ie_forbidden = true;
		return 0;
	default:
		return -EPROTONOSUPPORT;
	}
}

static int ipxlat_46_icmp_map_error_type_code(const struct icmphdr *in,
					      struct icmp6hdr *out,
					      const struct iphdr *inner4,
					      bool *ie_forbidden)
{
	int err;

	*ie_forbidden = false;

	switch (in->type) {
	case ICMP_DEST_UNREACH:
		return ipxlat_46_build_icmp_dest_unreach(in, out, inner4,
							 ie_forbidden);
	case ICMP_TIME_EXCEEDED:
		out->icmp6_type = ICMPV6_TIME_EXCEED;
		out->icmp6_code = in->code;
		out->icmp6_unused = 0;
		return 0;
	case ICMP_PARAMETERPROB:
		out->icmp6_type = ICMPV6_PARAMPROB;
		*ie_forbidden = true;
		err = ipxlat_46_icmp_map_param_prob(in, out);
		if (unlikely(err))
			return err;
		return 0;
	}

	return -EPROTONOSUPPORT;
}

int ipxlat_46_icmp_preflight(struct sk_buff *skb)
{
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct icmphdr *icmp4;
	struct icmp6hdr mapped = {};
	struct icmphdr inner_icmp4;
	struct iphdr inner4;
	bool ie_forbidden;
	int err;

	icmp4 = (const struct icmphdr *)(skb->data + cb->l4_off);
	if (!cb->is_icmp_err) {
		err = ipxlat_46_icmp_map_info_type_code(icmp4, &mapped);
		return err ? -EOPNOTSUPP : 0;
	}

	/* quoted headers are not guaranteed to be naturally aligned */
	memcpy(&inner4, skb->data + cb->inner_l3_offset, sizeof(inner4));
	err = ipxlat_46_icmp_map_error_type_code(icmp4, &mapped, &inner4,
						 &ie_forbidden);
	if (err)
		return -EOPNOTSUPP;

	if (!ipxlat_is_first_frag4(&inner4) || inner4.protocol != IPPROTO_ICMP)
		return 0;

	memcpy(&inner_icmp4, skb->data + cb->inner_l4_offset,
	       sizeof(inner_icmp4));
	err = ipxlat_46_icmp_map_info_type_code(&inner_icmp4, &mapped);
	return err ? -EOPNOTSUPP : 0;
}

static void ipxlat_46_icmp_info_update_csum(const struct icmphdr *icmp4,
					    struct icmp6hdr *icmp6,
					    const struct ipv6hdr *ip6,
					    unsigned int l4_len)
{
	struct icmp6hdr icmp6_zero = *icmp6;
	struct icmphdr icmp4_zero = *icmp4;
	__wsum csum;

	icmp4_zero.checksum = 0;
	icmp6_zero.icmp6_cksum = 0;
	csum = ~csum_unfold(icmp4->checksum);
	csum = csum_sub(csum, csum_partial(&icmp4_zero, sizeof(icmp4_zero), 0));
	csum = csum_add(csum, csum_partial(&icmp6_zero, sizeof(icmp6_zero), 0));
	icmp6->icmp6_cksum = csum_ipv6_magic(&ip6->saddr, &ip6->daddr, l4_len,
					     IPPROTO_ICMPV6, csum);
}

static int ipxlat_46_icmp_info_outer(struct sk_buff *skb)
{
	const struct icmphdr icmp4 = *icmp_hdr(skb);
	const struct ipv6hdr *ip6 = ipv6_hdr(skb);
	struct icmp6hdr *icmp6 = icmp6_hdr(skb);
	unsigned int l4_len;
	int err;

	err = ipxlat_46_icmp_map_info_type_code(&icmp4, icmp6);
	if (unlikely(err))
		return -EINVAL;

	l4_len = ipxlat_skb_l4_len(skb);
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		icmp6->icmp6_cksum = ~csum_ipv6_magic(&ip6->saddr, &ip6->daddr,
						      l4_len, IPPROTO_ICMPV6,
						      0);
		return ipxlat_set_partial_csum(skb, offsetof(struct icmp6hdr,
							     icmp6_cksum));
	}

	ipxlat_46_icmp_info_update_csum(&icmp4, icmp6, ip6, l4_len);
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

struct ipxlat_46_quote {
	struct iphdr ip4;
	unsigned int l3_off;
	unsigned int l4_off;
	unsigned int l4_len;
	unsigned int end;
	bool is_frag;
};

static int ipxlat_46_icmp_inner_l3(const struct ipxlat_config *cfg,
				   struct sk_buff *skb,
				   struct ipxlat_46_quote *quote,
				   int *inner_delta)
{
	unsigned int inner_l3_payload, inner_l3_len, inner_tot_len;
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	unsigned int input_quote_end, input_quote_len;
	unsigned int old_l4_off, new_l4_off;
	struct ipv6hdr outer_ip6_copy;
	struct ipv6hdr *inner_ip6;
	int adjusted_quote_end;
	struct frag_hdr *fh6;
	u8 next_hdr;

	/* inner header alignment is not guaranteed */
	quote->l3_off = cb->inner_l3_offset;
	memcpy(&quote->ip4, skb->data + quote->l3_off, sizeof(quote->ip4));
	inner_l3_len = quote->ip4.ihl << 2;
	quote->is_frag = ip_is_fragment(&quote->ip4);
	input_quote_len = icmp_hdr(skb)->un.reserved[1] << 2;
	input_quote_end = input_quote_len ? cb->payload_off + input_quote_len :
					    skb->len;

	/* save outer IPv6 hdr because pull+push destroys that hdr region */
	outer_ip6_copy = *ipv6_hdr(skb);

	old_l4_off = quote->l3_off + inner_l3_len;
	new_l4_off = quote->l3_off + sizeof(struct ipv6hdr) +
		     (quote->is_frag ? sizeof(struct frag_hdr) : 0);
	*inner_delta = (int)new_l4_off - (int)old_l4_off;
	adjusted_quote_end = (int)input_quote_end + *inner_delta;
	quote->end = adjusted_quote_end;

	if (unlikely(skb_cow_head(skb, max_t(int, 0, *inner_delta))))
		return -ENOMEM;

	ipxlat_replace_l3(skb, old_l4_off, new_l4_off,
			  skb_transport_offset(skb));

	*ipv6_hdr(skb) = outer_ip6_copy;
	ipv6_hdr(skb)->payload_len = htons(skb->len - sizeof(struct ipv6hdr));

	inner_ip6 = (struct ipv6hdr *)(skb->data + quote->l3_off);
	/* Use quoted IPv4 total-length, not skb->len: skb->len also includes
	 * ICMP extension bytes at the end, which are not part of the quoted
	 * inner IP datagram length.
	 */
	inner_tot_len = ntohs(quote->ip4.tot_len);
	quote->l4_len = inner_tot_len - inner_l3_len;
	quote->l4_off = new_l4_off;
	quote->end = min(quote->end, quote->l4_off + quote->l4_len);
	inner_l3_payload = inner_tot_len - inner_l3_len +
			   (quote->is_frag ? sizeof(struct frag_hdr) : 0);
	if (quote->is_frag)
		next_hdr = NEXTHDR_FRAGMENT;
	else
		next_hdr = ipxlat_46_map_proto_to_nexthdr(quote->ip4.protocol);

	ipxlat_46_build_l3_hdr(inner_ip6, &quote->ip4, inner_l3_payload,
			       next_hdr, quote->ip4.ttl);

	ipxlat_46_convert_endpoints(cfg, &quote->ip4, &inner_ip6->saddr,
				    &inner_ip6->daddr);

	if (quote->is_frag) {
		fh6 = (struct frag_hdr *)(inner_ip6 + 1);
		ipxlat_46_build_frag_hdr(fh6, &quote->ip4, quote->ip4.protocol);
	}

	return 0;
}

static int ipxlat_46_icmp_inner_l4(struct sk_buff *skb,
				   const struct ipxlat_46_quote *quote)
{
	struct icmp6hdr *inner_icmp6;
	struct icmphdr inner_icmp4;
	struct ipv6hdr *inner_ip6;
	unsigned int write_end;
	struct tcphdr *tcp;
	struct udphdr *udp;
	int err;

	if (unlikely(!ipxlat_is_first_frag4(&quote->ip4)))
		return 0;

	inner_ip6 = (struct ipv6hdr *)(skb->data + quote->l3_off);
	switch (quote->ip4.protocol) {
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

		inner_ip6 = (struct ipv6hdr *)(skb->data + quote->l3_off);
		tcp = (struct tcphdr *)(skb->data + quote->l4_off);
		tcp->check = ipxlat_46_update_l4_csum(tcp->check, &quote->ip4,
						      inner_ip6);
		return 0;
	case IPPROTO_UDP:
		write_end = quote->l4_off + sizeof(*udp);
		if (unlikely(write_end > quote->end))
			return -EINVAL;
		if (unlikely(skb_ensure_writable(skb, write_end)))
			return -ENOMEM;

		inner_ip6 = (struct ipv6hdr *)(skb->data + quote->l3_off);
		udp = (struct udphdr *)(skb->data + quote->l4_off);
		if (!udp->check)
			return 0;
		udp->check = ipxlat_46_update_l4_csum(udp->check, &quote->ip4,
						      inner_ip6);
		if (!udp->check)
			udp->check = CSUM_MANGLED_0;
		return 0;
	case IPPROTO_ICMP:
		write_end = quote->l4_off + sizeof(inner_icmp4);
		if (unlikely(write_end > quote->end))
			return -EINVAL;
		if (unlikely(skb_ensure_writable(skb, write_end)))
			return -ENOMEM;

		inner_ip6 = (struct ipv6hdr *)(skb->data + quote->l3_off);
		/* inner header alignment is not guaranteed */
		memcpy(&inner_icmp4, skb->data + quote->l4_off,
		       sizeof(inner_icmp4));
		inner_icmp6 = (struct icmp6hdr *)(skb->data + quote->l4_off);
		err = ipxlat_46_icmp_map_info_type_code(&inner_icmp4,
							inner_icmp6);
		if (unlikely(err))
			return -EINVAL;
		if (quote->is_frag) {
			/* a first fragment contains enough bytes to map the
			 * ICMP header, but not enough to rebuild its checksum
			 * over the full datagram
			 */
			return 0;
		}
		ipxlat_46_icmp_info_update_csum(&inner_icmp4, inner_icmp6,
						inner_ip6, quote->l4_len);
		return 0;
	default:
		return 0;
	}
}

/* Adjust ICMP error quoted-datagram/extensions after inner 4->6 translation.
 * The inner rewrite changes quoted datagram length; this helper recomputes
 * RFC 4884 delimiter/padding, preserves extensions only when allowed, and
 * enforces IPv6 minimum-MTU packet size constraints.
 */
static int ipxlat_46_icmp_squeeze_ext(struct sk_buff *skb,
				      unsigned int icmp4_ipl, int inner_delta,
				      bool ie_forbidden)
{
	unsigned int max_ext_len, output_quote_units = 0;
	unsigned int packet_len_cap, payload_len;
	struct ipxlat_icmp_layout layout = {};
	int input_quote_len, err;
	struct icmp6hdr *ic6;
	struct ipv6hdr *iph6;

	/* icmp4_ipl marks where quoted dgram ends and extension area starts */
	if (likely(!icmp4_ipl))
		goto no_extensions;

	layout.outer_len = skb_transport_offset(skb) + sizeof(struct icmp6hdr);
	payload_len = skb->len - layout.outer_len;
	input_quote_len = icmp4_ipl + inner_delta;
	if (unlikely(input_quote_len < 0 || input_quote_len > payload_len))
		return -EINVAL;
	layout.input_quote_len = input_quote_len;

	if (likely(layout.input_quote_len == payload_len))
		goto no_extensions;

	layout.input_ext_len = payload_len - layout.input_quote_len;
	max_ext_len = IPV6_MIN_MTU -
		      (layout.outer_len + ICMP_EXT_ORIG_DGRAM_MIN_LEN);

	if (unlikely(ie_forbidden || layout.input_ext_len > max_ext_len)) {
		packet_len_cap = min_t(unsigned int,
				       skb->len - layout.input_ext_len,
				       IPV6_MIN_MTU);
		layout.output_quote_len = packet_len_cap - layout.outer_len;
	} else {
		packet_len_cap = min_t(unsigned int, skb->len, IPV6_MIN_MTU);
		layout.output_quote_len =
			round_down(packet_len_cap - layout.input_ext_len -
				   layout.outer_len,
				   sizeof(u64));
		layout.output_pad_len =
			max_t(unsigned int, ICMP_EXT_ORIG_DGRAM_MIN_LEN,
			      layout.output_quote_len) -
			layout.output_quote_len;
		layout.output_ext_len = layout.input_ext_len;
		output_quote_units = (layout.output_quote_len +
				      layout.output_pad_len) >> 3;
	}

	/* if no ext bytes are copied and no pad is written, relayout only
	 * trims/updates lengths and does not require full data writability
	 */
	if (unlikely(layout.output_ext_len || layout.output_pad_len)) {
		err = skb_ensure_writable(skb, skb->len);
		if (unlikely(err))
			return err;
	}

	err = ipxlat_icmp_relayout(skb, &layout);
	if (unlikely(err))
		return err;

	iph6 = ipv6_hdr(skb);
	iph6->payload_len = htons(skb->len - sizeof(*iph6));

no_extensions:
	if (unlikely(skb->len > IPV6_MIN_MTU)) {
		err = pskb_trim(skb, IPV6_MIN_MTU);
		if (unlikely(err))
			return err;

		iph6 = ipv6_hdr(skb);
		iph6->payload_len = htons(skb->len - sizeof(*iph6));
	}

	ic6 = icmp6_hdr(skb);
	ic6->icmp6_datagram_len = output_quote_units;
	return 0;
}

/**
 * ipxlat_46_icmp_error - translate ICMPv4 error payload to ICMPv6 error form
 * @cfg: immutable route translation configuration
 * @skb: packet carrying outer ICMPv4 error
 *
 * Rewrites the quoted inner datagram in place, maps type/code/fields and
 * adjusts RFC 4884 datagram/extension layout before recomputing outer checksum.
 *
 * Return: 0 on success, negative errno on translation failure.
 */
static int ipxlat_46_icmp_error(const struct ipxlat_config *cfg,
				struct sk_buff *skb)
{
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct icmphdr icmp4 = *icmp_hdr(skb);
	struct ipxlat_46_quote quote;
	unsigned int l4_len, l4_off;
	struct icmp6hdr *icmp6;
	struct ipv6hdr *iph6;
	int inner_delta, err;
	bool ie_forbidden;

	if (unlikely(!cb->is_icmp_err)) {
		DEBUG_NET_WARN_ON_ONCE(1);
		return -EINVAL;
	}

	/* rewrite the quoted IP hdr, then repair transport data when present */
	err = ipxlat_46_icmp_inner_l3(cfg, skb, &quote, &inner_delta);
	if (unlikely(err))
		return err;
	err = ipxlat_46_icmp_inner_l4(skb, &quote);
	if (unlikely(err))
		return err;

	err = ipxlat_46_icmp_map_error_type_code(&icmp4, icmp6_hdr(skb),
						 &quote.ip4, &ie_forbidden);
	if (unlikely(err))
		return err;

	err = ipxlat_46_icmp_squeeze_ext(skb, icmp4.un.reserved[1] << 2,
					 inner_delta, ie_forbidden);
	if (unlikely(err))
		return err;

	/* error path rewrites quoted packet bytes/lengths, so use full
	 * checksum recomputation instead of incremental update
	 */
	iph6 = ipv6_hdr(skb);
	icmp6 = icmp6_hdr(skb);
	l4_off = skb_transport_offset(skb);
	l4_len = ipxlat_skb_l4_len(skb);
	icmp6->icmp6_cksum = 0;
	icmp6->icmp6_cksum = ipxlat_l4_csum_ipv6(&iph6->saddr, &iph6->daddr,
						 skb, l4_off, l4_len,
						IPPROTO_ICMPV6);
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

int ipxlat_46_icmp(const struct ipxlat_config *cfg, struct sk_buff *skb)
{
	if (unlikely(ipxlat_skb_cb(skb)->is_icmp_err))
		return ipxlat_46_icmp_error(cfg, skb);

	return ipxlat_46_icmp_info_outer(skb);
}
