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

/* RFC 7915 Section 4.2: only echo request and reply are translated, other
 * informational messages stay in their original family
 */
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
	default:
		return -EINVAL;
	}
}

int ipxlat_46_icmp_preflight(const struct ipxlat_config *cfg,
			     struct sk_buff *skb, struct ipxlat_pktinfo *pi)
{
	const struct icmphdr *icmp4;
	struct icmp6hdr mapped = {};
	int err;

	if (pi->is_icmp_err)
		return -EOPNOTSUPP;

	icmp4 = (const struct icmphdr *)(skb->data + pi->l4_off);
	err = ipxlat_46_icmp_map_info_type_code(icmp4, &mapped);
	return err ? -EOPNOTSUPP : 0;
}

static __sum16 ipxlat_46_icmp_info_csum(const struct icmphdr *in,
					const struct icmp6hdr *out,
					const struct ipv6hdr *out_ip6,
					unsigned int l4_len)
{
	struct icmp6hdr icmp6_zero = *out;
	struct icmphdr icmp4_zero = *in;
	__wsum csum;

	icmp4_zero.checksum = 0;
	icmp6_zero.icmp6_cksum = 0;
	csum = ~csum_unfold(in->checksum);
	csum = csum_sub(csum, csum_partial(&icmp4_zero, sizeof(icmp4_zero), 0));
	csum = csum_add(csum, csum_partial(&icmp6_zero, sizeof(icmp6_zero), 0));
	return csum_ipv6_magic(&out_ip6->saddr, &out_ip6->daddr, l4_len,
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
		return err;

	l4_len = ipxlat_skb_l4_len(skb);
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		icmp6->icmp6_cksum = ~csum_ipv6_magic(&ip6->saddr, &ip6->daddr,
						      l4_len, IPPROTO_ICMPV6,
						      0);
		return ipxlat_set_partial_csum(skb, offsetof(struct icmp6hdr,
							     icmp6_cksum));
	}

	icmp6->icmp6_cksum = ipxlat_46_icmp_info_csum(&icmp4, icmp6, ip6,
						      l4_len);
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

int ipxlat_46_icmp(struct sk_buff *skb, const struct ipxlat_pktinfo *pi)
{
	if (unlikely(pi->is_icmp_err))
		return -EINVAL;

	return ipxlat_46_icmp_info_outer(skb);
}
