/* SPDX-License-Identifier: ISC */
/*
 * Copyright (c) 2026 Andre Eikmeyer <dev@deq.rocks>
 *
 * AWDL interface of the Apple firmware, see awdl.c
 */
#ifndef BRCMFMAC_AWDL_H
#define BRCMFMAC_AWDL_H

#include <linux/completion.h>
#include <linux/if_ether.h>
#include <linux/spinlock.h>

struct brcmf_pub;
struct brcmf_if;
struct net_device;
struct sk_buff;

/**
 * struct brcmf_awdl - AWDL interface of a device.
 *
 * @lock: protects @mac, @adding, @abandoned, @abandoned_mac, @removing and
 *	@ifp against the firmware event worker. Changes of @ifp also hold RTNL
 *	and the wiphy mutex.
 * @if_event: completed by the interface event of the AWDL interface.
 * @mac: MAC address requested for the AWDL interface.
 * @adding: interface_create was sent, its interface event is awaited.
 * @abandoned: the interface event did not come in time, an AWDL interface
 *	with @abandoned_mac that shows up later is removed again. No new
 *	interface is created until then.
 * @abandoned_mac: MAC address of the abandoned AWDL interface.
 * @removing: interface_remove was sent, its interface event is awaited.
 * @detached: the device goes away, no new AWDL interface is created.
 * @ifp: the AWDL interface, NULL when there is none.
 * @tx_seq: sequence number of the next data frame sent.
 */
struct brcmf_awdl {
	spinlock_t lock; /* AWDL state against the event worker */
	struct completion if_event;
	u8 mac[ETH_ALEN];
	bool adding;
	bool abandoned;
	u8 abandoned_mac[ETH_ALEN];
	bool removing;
	bool detached;
	struct brcmf_if *ifp;
	u16 tx_seq;
};

/* Length of the LLC/SNAP and AWDL data header of AWDL data frames */
#define BRCMF_AWDL_HDR_LEN		16

void brcmf_awdl_attach(struct brcmf_pub *drvr);
void brcmf_awdl_detach(struct brcmf_pub *drvr);
int brcmf_awdl_add(struct brcmf_pub *drvr, const u8 *mac,
		   struct net_device **ndev);
int brcmf_awdl_del(struct brcmf_pub *drvr);
bool brcmf_awdl_if_added(struct brcmf_pub *drvr, struct brcmf_if *ifp);
bool brcmf_awdl_if_removed(struct brcmf_pub *drvr, struct brcmf_if *ifp);
int brcmf_awdl_encap(struct brcmf_if *ifp, struct sk_buff *skb);
int brcmf_awdl_decap(struct sk_buff *skb);

#endif /* BRCMFMAC_AWDL_H */
