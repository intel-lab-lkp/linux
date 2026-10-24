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
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/module.h>
#include <net/ipv6.h>

#include <net/ipxlat.h>

bool ipxlat_prefix6_len_valid(u8 len)
{
	switch (len) {
	case 32:
	case 40:
	case 48:
	case 56:
	case 64:
	case 96:
		return true;
	default:
		return false;
	}
}
EXPORT_SYMBOL_GPL(ipxlat_prefix6_len_valid);

static bool ipxlat_v4_prefix_canonical(const struct ipxlat_prefix4 *prefix)
{
	__be32 mask = inet_make_mask(prefix->len);

	return (prefix->addr & mask) == prefix->addr;
}

static bool ipxlat_v6_prefix_canonical(const struct ipxlat_prefix6 *prefix)
{
	struct in6_addr masked = prefix->addr;

	ipv6_addr_prefix(&masked, &prefix->addr, prefix->len);
	return ipv6_addr_equal(&masked, &prefix->addr);
}

int ipxlat_config_validate(const struct ipxlat_config *cfg)
{
	u8 host4, host6;

	if (!ipxlat_prefix6_len_valid(cfg->rfc6052_prefix6.len))
		return -EINVAL;
	if (!ipxlat_v6_prefix_canonical(&cfg->rfc6052_prefix6))
		return -EINVAL;
	if (cfg->rfc6052_prefix6.addr.s6_addr[8])
		return -EINVAL;

	if (!cfg->has_eam)
		return 0;

	if (cfg->eam.prefix4.len > 32 || cfg->eam.prefix6.len > 128)
		return -EINVAL;
	if (!ipxlat_v4_prefix_canonical(&cfg->eam.prefix4) ||
	    !ipxlat_v6_prefix_canonical(&cfg->eam.prefix6))
		return -EINVAL;

	host4 = 32 - cfg->eam.prefix4.len;
	host6 = 128 - cfg->eam.prefix6.len;
	/* every IPv4 host bit must fit into the mapped IPv6 host space */
	if (host4 > host6)
		return -EINVAL;

	return 0;
}
EXPORT_SYMBOL_GPL(ipxlat_config_validate);
