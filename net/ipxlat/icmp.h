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

#ifndef _NET_IPXLAT_ICMP_H_
#define _NET_IPXLAT_ICMP_H_

#include <linux/ipv6.h>

#include <net/ipxlat.h>

/**
 * ipxlat_46_icmp_preflight - check whether an ICMPv4 packet is translatable
 * @cfg: immutable translation configuration
 * @skb: validated packet carrying ICMPv4
 * @pi: parser state of @skb
 *
 * This check includes quoted endpoints and runs before any packet bytes are
 * rewritten.
 *
 * Return: 0 when translatable or %-EOPNOTSUPP when the packet should be left
 * in its original representation.
 */
int ipxlat_46_icmp_preflight(const struct ipxlat_config *cfg,
			     struct sk_buff *skb, struct ipxlat_pktinfo *pi);

/**
 * ipxlat_46_icmp - translate ICMP payload after outer 4->6 L3 rewrite
 * @skb: packet carrying ICMPv4 transport payload
 * @pi: parser state of @skb
 *
 * Handles both ICMP info translation and ICMP error quoted-inner rewriting.
 *
 * Return: 0 on success, negative errno on translation failure.
 */
int ipxlat_46_icmp(struct sk_buff *skb, const struct ipxlat_pktinfo *pi);

/**
 * ipxlat_64_icmp_preflight - check whether an ICMPv6 packet is translatable
 * @cfg: immutable translation configuration
 * @skb: validated packet carrying ICMPv6
 * @pi: parser state of @skb
 *
 * This check includes quoted endpoints and runs before any packet bytes are
 * rewritten.
 *
 * Return: 0 when translatable, %-EOPNOTSUPP when the packet should be left in
 * its original representation, or another negative errno for invalid input.
 */
int ipxlat_64_icmp_preflight(const struct ipxlat_config *cfg,
			     struct sk_buff *skb, struct ipxlat_pktinfo *pi);

/**
 * ipxlat_64_icmp - translate ICMP payload after outer 6->4 L3 rewrite
 * @net: namespace owning the IPv4 identification state
 * @skb: packet carrying ICMPv6 transport payload
 * @pi: parser state of @skb
 * @in6: snapshot of original outer IPv6 header
 *
 * Handles both ICMP info translation and ICMP error quoted-inner rewriting.
 *
 * Return: 0 on success, negative errno on translation failure.
 */
int ipxlat_64_icmp(struct net *net, struct sk_buff *skb,
		   const struct ipxlat_pktinfo *pi, const struct ipv6hdr *in6);

#endif /* _NET_IPXLAT_ICMP_H_ */
