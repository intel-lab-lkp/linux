/* SPDX-License-Identifier: GPL-2.0 */

#ifndef _NET_QRTR_H
#define _NET_QRTR_H

#include <linux/types.h>

/*
 * Base for the node ids the host assigns to endpoints. It sits just above the
 * 16-bit range a v2 header can express, so an endpoint using v2 can never
 * advertise itself with an id in this range, but that is the only guarantee.
 * An endpoint using v1 can advertise any 32-bit id for itself, and a bridged
 * node id travels in a control packet, which is 32-bit for both header
 * versions. So a collision is possible, but unlikely as the firmware assigned
 * node ids are either smaller than this base or in the range of 0x08e5ff85.
 * A collision is caught when the id is added to the node lookup table.
 */
#define QRTR_NODE_HOST_BASE 0x10000u

/*
 * Compute host node id from a per-device index. The index must be unique among
 * the host assigned endpoints.
 */
static inline unsigned int qrtr_host_node_id(unsigned int index)
{
	return QRTR_NODE_HOST_BASE + index;
}

#endif /* _NET_QRTR_H */
