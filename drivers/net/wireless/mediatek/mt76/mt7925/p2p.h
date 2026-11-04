/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/* Copyright (C) 2026 MediaTek Inc. */

#ifndef __MT7925_P2P_H
#define __MT7925_P2P_H

#include <net/mac80211.h>

#include "../mt76.h"
#include "../mt792x.h"

/* P2P TX timing knobs (values align gen4m FW defaults). */
#define MT7925_P2P_PROBERESP_LIFE_TIME_MS	100
#define MT7925_P2P_PROBERESP_RETRY_LIMIT	2	/* DEFAULT_P2P_PROBERESP_RETRY_LIMIT */

/* How far short of the end of an off-channel dwell an off-channel P2P mgmt
 * frame's TX lifetime is aimed, so that the resulting TX status still reaches
 * cfg80211 while it is waiting for it. Covers the TXS round trip (~4..12 ms
 * observed) plus the head start cfg80211's wait has over phy->roc_timer,
 * which is only armed once the FW grants the channel (~8..20 ms later).
 */
#define MT7925_P2P_OFFCHAN_TXS_MARGIN_MS	40

static inline bool mt7925_is_p2p_go_probe_resp(struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_vif *vif = info->control.vif;
	struct ieee80211_mgmt *mgmt = (struct ieee80211_mgmt *)skb->data;

	if (!vif || ieee80211_vif_type_p2p(vif) != NL80211_IFTYPE_P2P_GO)
		return false;

	if (info->flags & IEEE80211_TX_CTL_HW_80211_ENCAP)
		return false;

	if (skb->len < sizeof(mgmt->frame_control))
		return false;

	return ieee80211_is_probe_resp(mgmt->frame_control);
}

/* SAP event (FW event UNI_EVENT_ID_SAP / enum ENUM_UNI_EVENT_SAP_TAG) */
#define MT7925_SAP_TAG_AGING_TIMEOUT		0

struct mt7925_sap_aging_timeout_tlv {
	__le16 tag;
	__le16 len;
	__le16 wlan_idx;
	u8 pad[2];
} __packed;

struct mt7925_uni_sap_event {
	u8 pad[4];	/* fixed field */
	u8 tlv[];
} __packed;

/* BSS absence/presence event (FW event UNI_EVENT_ID_BSS_IS_ABSENCE) */
#define MT7925_BSS_IS_ABSENCE_TAG_INFO		0

struct mt7925_bss_absence_info_tlv {
	__le16 tag;
	__le16 len;
	u8 is_absent;
	u8 free_quota;
	u8 pad[2];
} __packed;

struct mt7925_uni_bss_is_absence_event {
	u8 bss_idx;
	u8 pad[3];
	u8 tlv[];
} __packed;

/* TX/RX path overrides, BMC wcid bookkeeping and the P2P-only MCU event
 * handlers.
 */
bool mt7925_p2p_rx_drop_chan_mismatch(struct mt792x_dev *dev,
				      struct sk_buff *skb);
void mt7925_p2p_txwi_override(struct mt76_dev *dev, __le32 *txwi,
			      struct sk_buff *skb);

int mt7925_p2p_bmc_add(struct mt792x_dev *dev,
		       struct mt792x_bss_conf *mconf);
void mt7925_p2p_bmc_remove(struct mt792x_dev *dev,
			   struct mt792x_bss_conf *mconf);
bool mt7925_p2p_chanctx_bss_programmed(struct ieee80211_vif *vif,
				       struct ieee80211_bss_conf *link_conf);

void mt7925_p2p_mcu_sap_event(struct mt792x_dev *dev, struct sk_buff *skb);
void mt7925_p2p_mcu_bss_is_absence_event(struct mt792x_dev *dev,
					 struct sk_buff *skb);

#endif /* __MT7925_P2P_H */
