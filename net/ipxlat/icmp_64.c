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

#include "icmp.h"
#include "packet.h"
#include "transport.h"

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
	const struct ipxlat_cb *cb = ipxlat_skb_cb(skb);
	const struct icmp6hdr *icmp6;
	struct icmphdr mapped = {};
	int err;

	if (cb->is_icmp_err)
		return -EOPNOTSUPP;

	icmp6 = (const struct icmp6hdr *)(skb->data + cb->l4_off);
	err = ipxlat_64_icmp_map_info_type_code(icmp6, &mapped);
	return err ? -EOPNOTSUPP : 0;
}

int ipxlat_64_icmp(struct net *net, struct sk_buff *skb,
		   const struct ipv6hdr *in6)
{
	if (unlikely(ipxlat_skb_cb(skb)->is_icmp_err))
		return -EINVAL;

	return ipxlat_64_icmp_info_outer(skb, in6);
}
