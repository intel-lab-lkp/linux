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
#include <net/ip.h>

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

/**
 * ipxlat_prepare - validate a packet and cache translation metadata
 * @cfg: validated, immutable translation configuration
 * @skb: packet to prepare
 *
 * The caller must own @skb exclusively. This function uses @skb->cb as parser
 * storage but does not rewrite packet bytes. On success it sets the transport
 * header offset. %-EOPNOTSUPP means ipxlat does not handle the packet. A caller
 * that passes such a packet back to the original stack must restore the old
 * control buffer.
 *
 * Return: 0 when @skb is ready for ipxlat_translate, or a negative errno.
 */
int ipxlat_prepare(const struct ipxlat_config *cfg, struct sk_buff *skb);

/**
 * ipxlat_translate - translate one prepared skb without consuming it
 * @cfg: configuration used by the preceding ipxlat_prepare call
 * @net: namespace in which translation runs and whose IPv4 ID state is used
 * @skb: prepared packet to translate
 *
 * The caller must provide a non-NULL @net and must not change @cfg, @skb or
 * its cached metadata between preparation and translation. Successful
 * Translation of a DF-clear IPv4 packet sets @skb->ignore_df and marks the
 * resulting IPv6 packet as locally owned for target-family fragmentation. A
 * harness which scrubs the skb must preserve both properties.
 *
 * Return: 0 with @skb in the translated representation, or a negative errno
 * with the packet representation unspecified, in which case the caller must
 * discard it.
 */
int ipxlat_translate(const struct ipxlat_config *cfg, struct net *net,
		     struct sk_buff *skb);

/**
 * ipxlat_emit_icmp_error - emit a pending error for a received packet
 * @dev: real ingress device, required for IPv4 ICMP routing
 * @skb: original-family input packet; IPv6 emission also uses @skb->dev
 *
 * Callers must retain the original headers and must not use it for locally
 * originated errors. A forwarded packet may reach an output LWT callback, but
 * it still has an ingress device and a remote sender which needs the error.
 * It does nothing when the engine did not record an ICMP error.
 */
void ipxlat_emit_icmp_error(struct net_device *dev, struct sk_buff *skb);

#endif /* _NET_IPXLAT_H_ */
