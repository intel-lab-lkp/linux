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
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <net/ipv6.h>

#include <net/ipxlat.h>

/* RFC 6052 Section 2.2 defines exactly these IPv4-embedded prefix lengths */
static bool ipxlat_prefix6_len_valid(u8 len)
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

struct ipxlat_config *ipxlat_config_alloc(u32 eam_count, gfp_t gfp)
{
	struct ipxlat_config *cfg;

	cfg = kzalloc(struct_size(cfg, eams, eam_count), gfp);
	if (cfg)
		cfg->eam_count = eam_count;
	return cfg;
}
EXPORT_SYMBOL_GPL(ipxlat_config_alloc);

void ipxlat_config_free(struct ipxlat_config *cfg)
{
	kfree(cfg);
}
EXPORT_SYMBOL_GPL(ipxlat_config_free);

void ipxlat_config_free_rcu(struct ipxlat_config *cfg)
{
	if (cfg)
		kfree_rcu(cfg, rcu);
}
EXPORT_SYMBOL_GPL(ipxlat_config_free_rcu);

static int ipxlat_eam_validate(const struct ipxlat_eam *eam)
{
	u8 host4, host6;

	/* both prefixes must be well formed, without host bits set */
	if (eam->prefix4.len > 32 || eam->prefix6.len > 128)
		return -EINVAL;
	if (!ipxlat_v4_prefix_canonical(&eam->prefix4) ||
	    !ipxlat_v6_prefix_canonical(&eam->prefix6))
		return -EINVAL;

	host4 = 32 - eam->prefix4.len;
	host6 = 128 - eam->prefix6.len;
	/* every IPv4 host bit must fit into the mapped IPv6 host space */
	if (host4 > host6)
		return -EINVAL;

	return 0;
}

static bool ipxlat_eams_collide(const struct ipxlat_eam *a,
				const struct ipxlat_eam *b)
{
	return (a->prefix4.len == b->prefix4.len &&
		a->prefix4.addr == b->prefix4.addr) ||
	       (a->prefix6.len == b->prefix6.len &&
		ipv6_addr_equal(&a->prefix6.addr, &b->prefix6.addr));
}

int ipxlat_config_validate(const struct ipxlat_config *cfg)
{
	u32 i, j;
	int err;

	/* a configuration must be able to translate something */
	if (!cfg->has_pref64 && !cfg->eam_count)
		return -EINVAL;

	if (cfg->has_pref64) {
		if (!ipxlat_prefix6_len_valid(cfg->pref64.len))
			return -EINVAL;
		if (!ipxlat_v6_prefix_canonical(&cfg->pref64))
			return -EINVAL;
		/* RFC 6052 requires bits 64 to 71 (the "u" octet) to be zero.
		 * Shorter prefixes leave them to translation, which keeps them
		 * zero, but a /96 prefix contains them and must not set them.
		 */
		if (cfg->pref64.addr.s6_addr[8])
			return -EINVAL;
	}

	for (i = 0; i < cfg->eam_count; i++) {
		err = ipxlat_eam_validate(&cfg->eams[i]);
		if (err)
			return err;

		/* two entries with the same prefix on either side would make
		 * the mapping ambiguous, while nested prefixes are resolved by
		 * longest prefix match
		 */
		for (j = 0; j < i; j++)
			if (ipxlat_eams_collide(&cfg->eams[i], &cfg->eams[j]))
				return -EEXIST;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(ipxlat_config_validate);
