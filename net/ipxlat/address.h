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
 * ipxlat_46_convert_endpoints - convert both endpoints of an IPv4 header
 * @cfg: validated translation configuration
 * @iph4: original IPv4 header
 * @src: translated IPv6 source
 * @dst: translated IPv6 destination
 *
 * A matching RFC 7757 EAM takes precedence for each endpoint. Endpoints not
 * covered by the EAM are converted with the RFC 6052 prefix.
 */
void ipxlat_46_convert_endpoints(const struct ipxlat_config *cfg,
				 const struct iphdr *iph4, struct in6_addr *src,
				 struct in6_addr *dst);

/**
 * ipxlat_64_convert_endpoints - convert both endpoints of an IPv6 header
 * @cfg: validated translation configuration
 * @hdr6: original IPv6 header
 * @allow_dummy_src: permit the RFC 7915 dummy IPv4 source (for an ICMP error)
 * @src: translated IPv4 source
 * @dst: translated IPv4 destination
 *
 * A matching RFC 7757 EAM takes precedence for each endpoint. Endpoints not
 * covered by the EAM are converted with the RFC 6052 prefix.
 *
 * If the source address cannot be converted and @allow_dummy_src is true,
 * INADDR_DUMMY will be used as source.
 *
 * Return: zero on success or a negative errno when an endpoint cannot be
 * represented in IPv4.
 */
int ipxlat_64_convert_endpoints(const struct ipxlat_config *cfg,
				const struct ipv6hdr *hdr6,
				bool allow_dummy_src, __be32 *src, __be32 *dst);

#endif /* _NET_IPXLAT_ADDRESS_H_ */
