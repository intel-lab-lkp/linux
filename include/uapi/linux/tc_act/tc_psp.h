/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef __LINUX_TC_PSP_H
#define __LINUX_TC_PSP_H

#include <linux/pkt_cls.h>

#define TCA_PSP_ACT_ENCAP	1	/* PSP tunnel metadata, offload only */
#define TCA_PSP_ACT_DECAP	2	/* drop PSP Rx state, offload only */

struct tc_psp {
	tc_gen;
};

enum {
	TCA_PSP_UNSPEC,
	TCA_PSP_TM,
	TCA_PSP_PARMS,
	TCA_PSP_PAD,
	TCA_PSP_ACTION,		/* u32, TCA_PSP_ACT_* */
	TCA_PSP_ASSOC_ID,	/* u32, encap only: Tx association ID from
				 * the PSP netlink family (assoc-add)
				 */
	TCA_PSP_ENC_IPV4_SRC,	/* be32, encap only: outer header */
	TCA_PSP_ENC_IPV4_DST,	/* be32 */
	TCA_PSP_ENC_IPV6_SRC,	/* struct in6_addr */
	TCA_PSP_ENC_IPV6_DST,	/* struct in6_addr */
	TCA_PSP_ENC_TOS,	/* u8 */
	TCA_PSP_ENC_TTL,	/* u8, 0: the route's hop limit */
	__TCA_PSP_MAX,
};

#define TCA_PSP_MAX (__TCA_PSP_MAX - 1)

#endif
