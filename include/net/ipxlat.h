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

#ifndef _NET_IPXLAT_H_
#define _NET_IPXLAT_H_

#include <linux/in6.h>
#include <linux/types.h>

struct ipxlat_prefix4 {
	__be32 addr;
	u8 len;
};

struct ipxlat_prefix6 {
	struct in6_addr addr;
	u8 len;
};

struct ipxlat_eam {
	struct ipxlat_prefix4 prefix4;
	struct ipxlat_prefix6 prefix6;
};

/**
 * struct ipxlat_config - immutable translation configuration
 * @rfc6052_prefix6: RFC 6052 fallback prefix
 * @has_eam: whether @eam is present
 * @eam: optional RFC 7757 explicit address mapping
 */
struct ipxlat_config {
	struct ipxlat_prefix6 rfc6052_prefix6;
	bool has_eam;
	struct ipxlat_eam eam;
};

/**
 * ipxlat_prefix6_len_valid - check an RFC 6052 prefix length
 * @len: prefix length in bits
 *
 * Return: true when @len is one of the RFC 6052 prefix lengths.
 */
bool ipxlat_prefix6_len_valid(u8 len);

/**
 * ipxlat_config_validate - validate a complete translation configuration
 * @cfg: configuration to validate
 *
 * If present, the EAM's IPv6 prefix must provide enough host bits for its IPv4
 * prefix.
 *
 * Return: 0 when valid, otherwise a negative errno.
 */
int ipxlat_config_validate(const struct ipxlat_config *cfg);

#endif /* _NET_IPXLAT_H_ */
