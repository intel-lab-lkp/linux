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
 * @rcu: frees a configuration a harness replaced once its readers are done
 * @has_pref64: whether @pref64 is present
 * @pref64: RFC 6052 prefix for addresses not covered by an EAM
 * @eam_count: number of entries in @eams
 * @eams: RFC 7757 explicit address mappings
 *
 * An address matching several EAMs uses the one with the longest prefix in
 * the address's family. An address matching no EAM uses the RFC 6052 prefix,
 * or cannot be translated when there is none.
 */
struct ipxlat_config {
	struct rcu_head rcu;
	bool has_pref64;
	struct ipxlat_prefix6 pref64;
	u32 eam_count;
	struct ipxlat_eam eams[] __counted_by(eam_count);
};

/**
 * ipxlat_config_alloc - allocate a configuration
 * @eam_count: number of EAM entries to make room for
 * @gfp: allocation flags
 *
 * The caller fills in the configuration, validates it with
 * ipxlat_config_validate and releases it with ipxlat_config_free.
 *
 * Return: a zeroed configuration with @eam_count set, or NULL.
 */
struct ipxlat_config *ipxlat_config_alloc(u32 eam_count, gfp_t gfp);

/**
 * ipxlat_config_free - release a configuration
 * @cfg: configuration from ipxlat_config_alloc, or NULL
 */
void ipxlat_config_free(struct ipxlat_config *cfg);

/**
 * ipxlat_config_free_rcu - release a configuration once its readers are done
 * @cfg: configuration from ipxlat_config_alloc, or NULL
 *
 * For a configuration a harness has replaced while packets may still be
 * translated with it.
 */
void ipxlat_config_free_rcu(struct ipxlat_config *cfg);

/**
 * ipxlat_config_validate - validate a complete translation configuration
 * @cfg: configuration to validate
 *
 * At least one mapping must be present. Prefixes must be canonical, each
 * EAM's IPv6 prefix must provide enough host bits for its IPv4 prefix, and no
 * two EAMs may share an IPv4 or an IPv6 prefix.
 *
 * Return: 0 when valid, otherwise a negative errno.
 */
int ipxlat_config_validate(const struct ipxlat_config *cfg);

/**
 * struct ipxlat_pktinfo - per-packet parser state
 * @l4_off: outer L4 header offset
 * @payload_off: outer payload offset
 * @fragh_off: outer IPv6 Fragment Header offset, or 0 if absent
 * @inner_l3_off: quoted inner L3 offset for ICMP errors
 * @inner_l4_off: quoted inner L4 offset for ICMP errors
 * @inner_fragh_off: quoted inner IPv6 Fragment Header offset, or 0
 * @l3_hdr_len: outer L3 header length including extension headers
 * @l4_proto: outer L4 protocol (or nexthdr for IPv6)
 * @inner_l4_proto: quoted inner L4 protocol
 * @is_icmp_err: packet is ICMP error and carries quoted inner packet
 * @saddr6: translated outer IPv6 source address for 4->6
 * @daddr6: translated outer IPv6 destination address for 4->6
 * @inner_saddr6: translated quoted IPv6 source address for ICMP 4->6
 * @inner_daddr6: translated quoted IPv6 destination address for ICMP 4->6
 * @saddr4: translated outer IPv4 source address for 6->4
 * @daddr4: translated outer IPv4 destination address for 6->4
 * @inner_saddr4: translated quoted IPv4 source address for ICMP 6->4
 * @inner_daddr4: translated quoted IPv4 destination address for ICMP 6->4
 * @emit_icmp_err: datapath must emit translator-generated ICMP on drop
 * @pending_icmp_err: ICMP type/code/info cached for deferred emission
 * @pending_icmp_err.type: ICMP type to emit
 * @pending_icmp_err.code: ICMP code to emit
 * @pending_icmp_err.info: ICMP auxiliary info (e.g. pointer/MTU)
 *
 * The IPv6 and IPv4 address fields share storage, since each direction only
 * fills the ones of its target family.
 *
 * Harnesses provide this state, typically on the stack, and pass it unchanged
 * from ipxlat_prepare to ipxlat_translate and ipxlat_emit_icmp_error. Its
 * contents are private to the engine.
 */
struct ipxlat_pktinfo {
	u16 l4_off;
	u16 payload_off;
	u16 fragh_off;
	u16 inner_l3_off;
	u16 inner_l4_off;
	u16 inner_fragh_off;
	u16 l3_hdr_len;
	u8 l4_proto;
	u8 inner_l4_proto;
	bool is_icmp_err;
	union {
		struct {
			struct in6_addr saddr6;
			struct in6_addr daddr6;
			struct in6_addr inner_saddr6;
			struct in6_addr inner_daddr6;
		};
		struct {
			__be32 saddr4;
			__be32 daddr4;
			__be32 inner_saddr4;
			__be32 inner_daddr4;
		};
	};
	bool emit_icmp_err;
	struct {
		u8 type;
		u8 code;
		u32 info;
	} pending_icmp_err;
};

#endif /* _NET_IPXLAT_H_ */
