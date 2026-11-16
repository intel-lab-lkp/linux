/* SPDX-License-Identifier: GPL-2.0-only
 * Copyright (C) 2014 Broadcom Corporation
 */

/* Included by drivers/net/ethernet/broadcom/bcmsysport.c and
 * net/dsa/tag_brcm.c
 */
#ifndef _NET_DSA_BRCM_H
#define _NET_DSA_BRCM_H

#include <linux/list.h>
#include <linux/types.h>

struct net_device;
struct sk_buff;

/* Original FA control packets arrive through the auxiliary CPU port. */
struct brcm_fa_control {
	struct list_head list;
	struct net_device *conduit;
	void (*receive)(void *priv, struct sk_buff *skb, unsigned int port);
	void (*state_change)(void *priv, bool ready);
	void *priv;
};

void brcm_fa_control_register(struct brcm_fa_control *control);
void brcm_fa_control_unregister(struct brcm_fa_control *control);
void brcm_fa_control_set_ready(struct net_device *conduit, bool ready);

/* Broadcom tag specific helpers to insert and extract queue/port number */
#define BRCM_TAG_SET_PORT_QUEUE(p, q)	((p) << 8 | q)
#define BRCM_TAG_GET_PORT(v)		((v) >> 8)
#define BRCM_TAG_GET_QUEUE(v)		((v) & 0xff)

#endif
