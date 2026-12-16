/* SPDX-License-Identifier: GPL-2.0+ WITH Linux-syscall-note */
#ifndef __UAPI_HSR_PTP_H
#define __UAPI_HSR_PTP_H

#include <linux/types.h>

#define HSR_INLINE_HDR  0xaf485352
#define HSR_INLINE_HDR_PORT_A	1
#define HSR_INLINE_HDR_PORT_B	2

/**
 * struct hsr_inline_header - An inline header to pass HSR options
 * @req_tx_port: The port on which the packet should be sent. Must be
 *		HSR_INLINE_HDR_PORT_A or HSR_INLINE_HDR_PORT_B
 * @has_hsr_header: True if the packet already contains a HSR header. In
 *		this case the stack will not prepend the header of the system.
 *		Otherwise false.
 * @__pad0: Must be zero initialized as part of the data structure.
 * @magic: Fix, has to be htonl(HSR_INLINE_HDR)
 * @__pad1: Must be zero initialized as part of the data structure.
 * @eth_type: Fix, has to be htons(ETH_P_1588)
 *
 * This header prepended before a PTP packet selecting the HSR port on which the
 * packet should be sent and if it already contains a HSR header or if the
 * system must prepend one.
 */
struct hsr_inline_header {
	__u8 req_tx_port;
	__u8 has_hsr_header;
	__be32 __pad0;
	__be32 magic;
	__be16 __pad1;
	__be16 eth_type;
} __attribute__ ((packed));

#endif
