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

/* RFC 7915 Section 5.2: only echo request and reply are translated, other
 * informational messages such as Neighbor Discovery stay in IPv6
 */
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

static __sum16 ipxlat_64_icmp_info_csum(const struct icmp6hdr *in,
					const struct icmphdr *out,
					const struct ipv6hdr *in_ip6,
					unsigned int l4_len)
{
	struct icmp6hdr icmp6_zero = *in;
	struct icmphdr icmp4_zero = *out;
	__wsum csum, pseudo_csum;

	icmp6_zero.icmp6_cksum = 0;
	icmp4_zero.checksum = 0;

	csum = ~csum_unfold(in->icmp6_cksum);
	pseudo_csum = ~csum_unfold(csum_ipv6_magic(&in_ip6->saddr,
						   &in_ip6->daddr, l4_len,
						   NEXTHDR_ICMP, 0));
	csum = csum_sub(csum, pseudo_csum);
	csum = csum_sub(csum, csum_partial(&icmp6_zero, sizeof(icmp6_zero), 0));
	csum = csum_add(csum, csum_partial(&icmp4_zero, sizeof(icmp4_zero), 0));
	return csum_fold(csum);
}

static int ipxlat_64_icmp_info_outer(struct sk_buff *skb,
				     const struct ipv6hdr *in_ip6)
{
	const struct icmp6hdr icmp6 = *icmp6_hdr(skb);
	struct icmphdr *icmp4 = icmp_hdr(skb);
	unsigned int l4_len;
	int err;

	err = ipxlat_64_icmp_map_info_type_code(&icmp6, icmp4);
	if (unlikely(err))
		return err;

	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		/* ICMPv4 has no pseudo-header so discard the IPv6 seed and let
		 * checksum completion cover the translated ICMPv4 message
		 */
		icmp4->checksum = 0;
		return ipxlat_set_partial_csum(skb, offsetof(struct icmphdr,
							     checksum));
	}

	l4_len = ipxlat_skb_l4_len(skb);
	icmp4->checksum = ipxlat_64_icmp_info_csum(&icmp6, icmp4, in_ip6,
						   l4_len);
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

int ipxlat_64_icmp_preflight(const struct ipxlat_config *cfg,
			     struct sk_buff *skb, struct ipxlat_pktinfo *pi)
{
	const struct icmp6hdr *icmp6;
	struct icmphdr mapped = {};
	int err;

	if (pi->is_icmp_err)
		return -EOPNOTSUPP;

	icmp6 = (const struct icmp6hdr *)(skb->data + pi->l4_off);
	err = ipxlat_64_icmp_map_info_type_code(icmp6, &mapped);
	return err ? -EOPNOTSUPP : 0;
}

int ipxlat_64_icmp(struct net *net, struct sk_buff *skb,
		   const struct ipxlat_pktinfo *pi, const struct ipv6hdr *in6)
{
	if (unlikely(pi->is_icmp_err))
		return -EINVAL;

	return ipxlat_64_icmp_info_outer(skb, in6);
}
