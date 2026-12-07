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

#ifndef _NET_IPXLAT_ADDRESS_H_
#define _NET_IPXLAT_ADDRESS_H_

#include <linux/ip.h>
#include <net/ipv6.h>

#include <net/ipxlat.h>

/**
 * ipxlat_v4_validate_addr - check that an IPv4 address may be translated
 * @addr4: address to check
 *
 * Addresses no node may use as a unicast endpoint are never translated,
 * whatever the mapping: neither accepted in a packet nor produced by a
 * mapping. RFC 6052 adds its own limits for the Well-Known Prefix.
 *
 * Return: false for unspecified, loopback, multicast and limited broadcast
 * addresses, true otherwise.
 */
static inline bool ipxlat_v4_validate_addr(__be32 addr4)
{
	return !(ipv4_is_zeronet(addr4) || ipv4_is_loopback(addr4) ||
		 ipv4_is_multicast(addr4) || ipv4_is_lbcast(addr4));
}

/**
 * ipxlat_v6_validate_addr - check that an IPv6 address may be translated
 * @addr6: address to check
 *
 * The IPv6 counterpart of ipxlat_v4_validate_addr.
 *
 * Return: false for unspecified, loopback and multicast addresses, true
 * otherwise.
 */
static inline bool ipxlat_v6_validate_addr(const struct in6_addr *addr6)
{
	return !(ipv6_addr_any(addr6) || ipv6_addr_loopback(addr6) ||
		 ipv6_addr_is_multicast(addr6));
}

/**
 * ipxlat_46_convert_endpoints - convert both endpoints of an IPv4 header
 * @cfg: validated translation configuration
 * @iph4: original IPv4 header
 * @allow_dummy_src: permit the RFC 7600 dummy IPv4 source (for an ICMP error)
 * @src: translated IPv6 source
 * @dst: translated IPv6 destination
 *
 * A matching RFC 7757 EAM takes precedence for each endpoint. Endpoints not
 * covered by an EAM are converted with the RFC 6052 prefix, if there is one.
 *
 * If the source address cannot be converted and @allow_dummy_src is true,
 * INADDR_DUMMY is converted in its place.
 *
 * Return: zero on success, %-ENOENT when an endpoint has no mapping, or
 * %-EPERM when both have one but RFC 6052 forbids the translation or a
 * mapping yields an address no node may use, which the caller must drop.
 */
int ipxlat_46_convert_endpoints(const struct ipxlat_config *cfg,
				const struct iphdr *iph4, bool allow_dummy_src,
				struct in6_addr *src, struct in6_addr *dst);

/**
 * ipxlat_64_convert_endpoints - convert both endpoints of an IPv6 header
 * @cfg: validated translation configuration
 * @iph6: original IPv6 header
 * @allow_dummy_src: permit the RFC 7600 dummy IPv4 source (for an ICMP error)
 * @src: translated IPv4 source
 * @dst: translated IPv4 destination
 *
 * A matching RFC 7757 EAM takes precedence for each endpoint. Endpoints not
 * covered by an EAM are converted with the RFC 6052 prefix, if there is one.
 *
 * If the source address cannot be converted and @allow_dummy_src is true,
 * INADDR_DUMMY is used in its place.
 *
 * Return: zero on success, %-ENOENT when an endpoint has no mapping, or
 * %-EPERM when both have one but RFC 6052 forbids the translation or a
 * mapping yields an address no node may use, which the caller must drop.
 */
int ipxlat_64_convert_endpoints(const struct ipxlat_config *cfg,
				const struct ipv6hdr *iph6,
				bool allow_dummy_src, __be32 *src, __be32 *dst);

#endif /* _NET_IPXLAT_ADDRESS_H_ */
