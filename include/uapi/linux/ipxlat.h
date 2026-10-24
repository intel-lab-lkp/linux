/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*  IPXLAT - Stateless IP/ICMP Translation (SIIT) LWT configuration
 *
 *  Copyright (C) 2026- Mandelbit SRL
 *  Copyright (C) 2026- Daniel Gröber <dxld@darkboxed.org>
 *
 *  Author:	Antonio Quartulli <antonio@mandelbit.com>
 *		Daniel Gröber <dxld@darkboxed.org>
 *		Ralf Lici <ralf@mandelbit.com>
 */

/*
 * IPXLAT lightweight-tunnel configuration.
 *
 * The attributes below are carried in RTA_ENCAP for
 * LWTUNNEL_ENCAP_IPXLAT. Prefix addresses are raw network-byte-order
 * address values; prefix lengths are expressed in bits.
 */
#ifndef _UAPI_LINUX_IPXLAT_H
#define _UAPI_LINUX_IPXLAT_H

#include <linux/types.h>

enum {
	IPXLAT_A_UNSPEC,
	IPXLAT_A_RFC6052_PREFIX6,
	/* nested array: each indexed element contains IPXLAT_A_EAM_*
	 * attributes
	 */
	IPXLAT_A_EAMT,
	__IPXLAT_A_MAX,
};

#define IPXLAT_A_MAX (__IPXLAT_A_MAX - 1)

enum {
	IPXLAT_A_PREFIX6_UNSPEC,
	IPXLAT_A_PREFIX6_ADDR,
	IPXLAT_A_PREFIX6_LEN,
	__IPXLAT_A_PREFIX6_MAX,
};

#define IPXLAT_A_PREFIX6_MAX (__IPXLAT_A_PREFIX6_MAX - 1)

enum {
	IPXLAT_A_EAM_UNSPEC,
	IPXLAT_A_EAM_PREFIX4,
	IPXLAT_A_EAM_PREFIX4_LEN,
	IPXLAT_A_EAM_PREFIX6,
	IPXLAT_A_EAM_PREFIX6_LEN,
	__IPXLAT_A_EAM_MAX,
};

#define IPXLAT_A_EAM_MAX (__IPXLAT_A_EAM_MAX - 1)

#endif /* _UAPI_LINUX_IPXLAT_H */
