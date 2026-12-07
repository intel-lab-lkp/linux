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

#include <linux/errno.h>
#include <linux/inetdevice.h>
#include <linux/kernel.h>

#include "address.h"

static bool ipxlat_prefix4_contains(const struct ipxlat_prefix4 *prefix,
				    __be32 addr)
{
	return (addr & inet_make_mask(prefix->len)) == prefix->addr;
}

static bool ipxlat_prefix6_contains(const struct ipxlat_prefix6 *prefix,
				    const struct in6_addr *addr)
{
	return ipv6_prefix_equal(&prefix->addr, addr, prefix->len);
}

/* IPv4 addresses which are not global, as RFC 6052 Section 3.1 requires for
 * the Well-Known Prefix, following the IANA IPv4 Special-Purpose Address
 * Registry. 192.0.0.0/24 is deliberately not listed: it holds the RFC 7600
 * dummy address other translators source ICMP errors from and the RFC 7335
 * block CLATs use.
 */
static bool ipxlat_v4_is_global(__be32 addr4)
{
	return !(ipv4_is_zeronet(addr4) || ipv4_is_private_10(addr4) ||
		 /* RFC 6598 shared address space, 100.64.0.0/10 */
		 (addr4 & htonl(0xffc00000)) == htonl(0x64400000) ||
		 ipv4_is_loopback(addr4) || ipv4_is_linklocal_169(addr4) ||
		 ipv4_is_private_172(addr4) || ipv4_is_test_192(addr4) ||
		 ipv4_is_private_192(addr4) || ipv4_is_test_198(addr4) ||
		 /* RFC 5737 TEST-NET-2 and TEST-NET-3 */
		 (addr4 & htonl(0xffffff00)) == htonl(0xc6336400) ||
		 (addr4 & htonl(0xffffff00)) == htonl(0xcb007100) ||
		 ipv4_is_multicast(addr4) ||
		 /* reserved 240.0.0.0/4, limited broadcast included */
		 (addr4 & htonl(0xf0000000)) == htonl(0xf0000000));
}

/* RFC 6052 Section 2.1 Well-Known Prefix, 64:ff9b::/96 */
static const struct in6_addr ipxlat_wkp = {
	.s6_addr = { 0x00, 0x64, 0xff, 0x9b },
};

/* RFC 6052 Section 3.1: the Well-Known Prefix must only represent global
 * IPv4 addresses, and translators must drop packets which use it for others
 */
static bool ipxlat_rfc6052_allowed(const struct ipxlat_prefix6 *prefix,
				   __be32 addr4)
{
	return prefix->len != 96 ||
	       !ipv6_addr_equal(&prefix->addr, &ipxlat_wkp) ||
	       ipxlat_v4_is_global(addr4);
}

static void ipxlat_rfc6052_46_embed(__be32 addr4, struct in6_addr *dst,
				    unsigned int q1, unsigned int q2,
				    unsigned int q3, unsigned int q4)
{
	const u32 src = ntohl(addr4);

	dst->s6_addr[q1] = src >> 24;
	dst->s6_addr[q2] = src >> 16;
	dst->s6_addr[q3] = src >> 8;
	dst->s6_addr[q4] = src;
}

/* RFC 6052 Section 2.2 embeds the IPv4 address right after the prefix, around
 * the reserved "u" octet, and leaves the remaining suffix zero
 */
static int ipxlat_rfc6052_46(const struct ipxlat_prefix6 *pref64,
			     __be32 addr4, struct in6_addr *addr6)
{
	if (!ipxlat_rfc6052_allowed(pref64, addr4))
		return -EPERM;

	*addr6 = pref64->addr;

	/* always skip the 9th (idx 8) byte which is the reserved "u" octet */
	switch (pref64->len) {
	case 96:
		addr6->s6_addr32[3] = addr4;
		break;
	case 64:
		ipxlat_rfc6052_46_embed(addr4, addr6, 9, 10, 11, 12);
		break;
	case 56:
		ipxlat_rfc6052_46_embed(addr4, addr6, 7, 9, 10, 11);
		break;
	case 48:
		ipxlat_rfc6052_46_embed(addr4, addr6, 6, 7, 9, 10);
		break;
	case 40:
		ipxlat_rfc6052_46_embed(addr4, addr6, 5, 6, 7, 9);
		break;
	case 32:
		addr6->s6_addr32[1] = addr4;
		break;
	default:
		DEBUG_NET_WARN_ON_ONCE(1);
		return -EINVAL;
	}
	return 0;
}

static __be32 ipxlat_rfc6052_64_extract(const struct in6_addr *src,
					unsigned int q1, unsigned int q2,
					unsigned int q3, unsigned int q4)
{
	const u32 a = src->s6_addr[q1];
	const u32 b = src->s6_addr[q2];
	const u32 c = src->s6_addr[q3];
	const u32 d = src->s6_addr[q4];

	return htonl((a << 24) | (b << 16) | (c << 8) | d);
}

/* extract the IPv4 address embedded by ipxlat_rfc6052_46 */
static int ipxlat_rfc6052_64(const struct ipxlat_prefix6 *pref64,
			     const struct in6_addr *addr6, __be32 *addr4)
{
	/* only addresses under the prefix, with a zero "u" octet, embed one */
	if (!ipxlat_prefix6_contains(pref64, addr6) ||
	    addr6->s6_addr[8])
		return -ENOENT;

	/* always skip the 9th (idx 8) byte which is the reserved "u" octet */
	switch (pref64->len) {
	case 96:
		*addr4 = addr6->s6_addr32[3];
		break;
	case 64:
		*addr4 = ipxlat_rfc6052_64_extract(addr6, 9, 10, 11, 12);
		break;
	case 56:
		*addr4 = ipxlat_rfc6052_64_extract(addr6, 7, 9, 10, 11);
		break;
	case 48:
		*addr4 = ipxlat_rfc6052_64_extract(addr6, 6, 7, 9, 10);
		break;
	case 40:
		*addr4 = ipxlat_rfc6052_64_extract(addr6, 5, 6, 7, 9);
		break;
	case 32:
		*addr4 = addr6->s6_addr32[1];
		break;
	default:
		DEBUG_NET_WARN_ON_ONCE(1);
		return -EINVAL;
	}

	if (!ipxlat_rfc6052_allowed(pref64, *addr4))
		return -EPERM;
	return 0;
}

static void ipxlat_set_bit(struct in6_addr *addr, unsigned int bit, bool value)
{
	/* IPv6 prefix bits are numbered from the most significant bit */
	u8 *p = &addr->s6_addr[bit >> 3];
	u8 mask = BIT(7 - (bit & 7));

	if (value)
		*p |= mask;
	else
		*p &= ~mask;
}

static bool ipxlat_get_bit(const struct in6_addr *addr, unsigned int bit)
{
	return addr->s6_addr[bit >> 3] & BIT(7 - (bit & 7));
}

static void ipxlat_eam_46(__be32 addr4, const struct ipxlat_eam *eam,
			  struct in6_addr *addr6)
{
	const u8 host_bits = 32 - eam->prefix4.len;
	const u32 host = ntohl(addr4);
	unsigned int i;

	/* append the IPv4 suffix to EAM6 and leave the unused tail zero */
	*addr6 = eam->prefix6.addr;
	for (i = 0; i < host_bits; ++i)
		ipxlat_set_bit(addr6, eam->prefix6.len + i,
			       host & BIT(host_bits - 1 - i));
}

static void ipxlat_eam_64(const struct in6_addr *addr6,
			  const struct ipxlat_eam *eam, __be32 *addr4)
{
	const u8 host_bits = 32 - eam->prefix4.len;
	unsigned int i;
	u32 host = 0;

	/* RFC 7757 discards IPv6 suffix bits which do not fit in IPv4 */
	for (i = 0; i < host_bits; ++i)
		host = (host << 1) |
		       ipxlat_get_bit(addr6, eam->prefix6.len + i);

	*addr4 = eam->prefix4.addr | htonl(host);
}

/* RFC 7757 resolves overlapping entries by longest prefix match. The table
 * is searched linearly.
 */
static const struct ipxlat_eam *
ipxlat_eam_lookup4(const struct ipxlat_config *cfg, __be32 addr4)
{
	const struct ipxlat_eam *best = NULL;
	u32 i;

	for (i = 0; i < cfg->eam_count; i++) {
		const struct ipxlat_eam *eam = &cfg->eams[i];

		if (ipxlat_prefix4_contains(&eam->prefix4, addr4) &&
		    (!best || eam->prefix4.len > best->prefix4.len))
			best = eam;
	}
	return best;
}

static const struct ipxlat_eam *
ipxlat_eam_lookup6(const struct ipxlat_config *cfg,
		   const struct in6_addr *addr6)
{
	const struct ipxlat_eam *best = NULL;
	u32 i;

	for (i = 0; i < cfg->eam_count; i++) {
		const struct ipxlat_eam *eam = &cfg->eams[i];

		if (ipxlat_prefix6_contains(&eam->prefix6, addr6) &&
		    (!best || eam->prefix6.len > best->prefix6.len))
			best = eam;
	}
	return best;
}

static int ipxlat_46_convert_addr(const struct ipxlat_config *cfg,
				  __be32 addr4, struct in6_addr *addr6)
{
	const struct ipxlat_eam *eam = ipxlat_eam_lookup4(cfg, addr4);
	int err;

	/* explicit mappings take precedence over the RFC 6052 prefix */
	if (eam) {
		ipxlat_eam_46(addr4, eam, addr6);
	} else {
		if (!cfg->has_pref64)
			return -ENOENT;
		err = ipxlat_rfc6052_46(&cfg->pref64, addr4, addr6);
		if (err)
			return err;
	}

	return ipxlat_v6_validate_addr(addr6) ? 0 : -EPERM;
}

static int ipxlat_64_convert_addr(const struct ipxlat_config *cfg,
				  const struct in6_addr *addr6, __be32 *addr4)
{
	const struct ipxlat_eam *eam = ipxlat_eam_lookup6(cfg, addr6);
	int err;

	/* explicit mappings take precedence over the RFC 6052 prefix */
	if (eam) {
		ipxlat_eam_64(addr6, eam, addr4);
	} else {
		if (!cfg->has_pref64)
			return -ENOENT;
		err = ipxlat_rfc6052_64(&cfg->pref64, addr6, addr4);
		if (err)
			return err;
	}

	return ipxlat_v4_validate_addr(*addr4) ? 0 : -EPERM;
}

int ipxlat_46_convert_endpoints(const struct ipxlat_config *cfg,
				const struct iphdr *iph4, bool allow_dummy_src,
				struct in6_addr *src, struct in6_addr *dst)
{
	int serr, derr;

	/* ICMPv4 errors may come from a router whose source address cannot
	 * be embedded
	 */
	serr = ipxlat_46_convert_addr(cfg, iph4->saddr, src);
	if (serr && allow_dummy_src)
		serr = ipxlat_46_convert_addr(cfg, htonl(INADDR_DUMMY), src);
	derr = ipxlat_46_convert_addr(cfg, iph4->daddr, dst);

	/* without a mapping for both endpoints the packet is not translated,
	 * whether or not RFC 6052 forbids translating one of them
	 */
	if (serr == -ENOENT || derr == -ENOENT)
		return -ENOENT;
	return serr ?: derr;
}

int ipxlat_64_convert_endpoints(const struct ipxlat_config *cfg,
				const struct ipv6hdr *iph6,
				bool allow_dummy_src, __be32 *src, __be32 *dst)
{
	int serr, derr;

	/* ICMPv6 errors may come from a router whose source address has no
	 * IPv4 mapping
	 */
	serr = ipxlat_64_convert_addr(cfg, &iph6->saddr, src);
	if (serr && allow_dummy_src) {
		*src = htonl(INADDR_DUMMY);
		serr = 0;
	}
	derr = ipxlat_64_convert_addr(cfg, &iph6->daddr, dst);

	/* as for IPv4, a missing mapping takes precedence */
	if (serr == -ENOENT || derr == -ENOENT)
		return -ENOENT;
	return serr ?: derr;
}
