// SPDX-License-Identifier: BSD-3-Clause-Clear
/* Copyright (C) 2026 MediaTek Inc. */

/* Everything in this file is P2P-only logic that the generic mt7925 data
 * paths hook into: RX-side filtering of foreign-channel discovery frames,
 * TX-side TXD (lifetime / retry / timestamp) overrides for off-channel and
 * GO Probe Response frames, the per-P2P-interface BMC wcid bookkeeping,
 * the pre-grant .change_chanctx gate and the P2P-only MCU event handlers
 * (SAP aging timeout, BSS absence).
 */

#include <linux/etherdevice.h>
#include <linux/units.h>
#include <net/mac80211.h>

#include "../mt76.h"
#include "../mt76_connac.h"
#include "../mt792x.h"
#include "mt7925.h"
#include "mac.h"
#include "mcu.h"
#include "p2p.h"

/* ------------------------------------------------------------------ */
/* TX: TXD overrides                                                    */
/* ------------------------------------------------------------------ */

/* DW2 MAX_TX_TIME is a remaining-lifetime counter in units of 64 TU
 * (64 * 1024 us). Only bits [6:0] of the field may be programmed by the host -
 * the MSB is reserved for HW, which replaces the field with its own "max TX
 * time" once the packet is queued - so clamp there. A non-zero request must
 * never round down to 0 either, because 0 means "no lifetime" to the HW.
 */
#define MT7925_TXD_MAX_TX_TIME_LIMIT	0x7f

static u32 mt7925_mac_txd_life_time(u32 ms)
{
	u32 unit;

	if (!ms)
		return 0;

	/* ms -> TU (1024 us) -> 64 TU */
	unit = (ms * USEC_PER_MSEC / 1024) >> 6;

	if (unit > MT7925_TXD_MAX_TX_TIME_LIMIT)
		return MT7925_TXD_MAX_TX_TIME_LIMIT;

	return unit ? unit : 1;
}

/* Bound an off-channel P2P mgmt frame to the dwell window it was queued for.
 *
 * mt76 leaves DW2 MAX_TX_TIME at 0 (= no limit) for everything except a P2P
 * GO Probe Response, so an off-channel frame that cannot win the medium
 * inside its dwell stays in the PLE ALTX queue and keeps contending after
 * the window is gone: UNI_ROC_ABORT only pauses and resumes the STA, so
 * nothing drops the frame. If it does reach the air then, cfg80211 has
 * already emitted NL80211_CMD_FRAME_WAIT_CANCEL and wpa_supplicant has
 * dropped the cookie, so the TX status lands on an unknown cookie,
 * 'p2p-send-action' radio work is never freed and wpa_supplicant's
 * serialized radio-work queue stalls - p2p_find dies.
 *
 * Program the lifetime from the ROC instead: whatever is left of the
 * granted interval that mt7925_mcu_roc_handle_grant() armed phy->roc_timer
 * with, so the HW ages the frame out rather than transmitting it long
 * after the window is gone.
 *
 * Granularity: DW2 MAX_TX_TIME counts 64 TU (~65.5 ms) units and
 * mt7925_mac_txd_life_time() floors, with a floor of one unit, so it never
 * writes 0 (= no lifetime) for a non-zero input.
 */
static void
mt7925_mac_txwi_p2p_offchan_life_time(struct mt76_dev *mdev, __le32 *txwi,
				      struct sk_buff *skb)
{
	struct mt792x_dev *dev = container_of(mdev, struct mt792x_dev, mt76);
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_vif *vif = info->control.vif;
	struct mt792x_phy *phy = &dev->phy;
	struct ieee80211_hdr *hdr;
	unsigned long expires;
	u32 life_time, dwell_ms;

	if (!(info->flags & IEEE80211_TX_CTL_TX_OFFCHAN))
		return;

	if (!vif)
		return;

	switch (ieee80211_vif_type_p2p(vif)) {
	case NL80211_IFTYPE_P2P_DEVICE:
	case NL80211_IFTYPE_P2P_GO:
	case NL80211_IFTYPE_P2P_CLIENT:
		break;
	default:
		return;
	}

	/* skb->data is an 802.3 header in the HW-encap path, not a frame ctl */
	if (info->flags & IEEE80211_TX_CTL_HW_80211_ENCAP)
		return;

	if (skb->len < sizeof(hdr->frame_control))
		return;

	hdr = (struct ieee80211_hdr *)skb->data;
	if (!ieee80211_is_mgmt(hdr->frame_control))
		return;

	/* Only meaningful while a dwell window actually exists. roc_timer is
	 * armed from the grant event only, so timer_pending() also means the
	 * FW has confirmed the channel.
	 */
	if (!test_bit(MT76_STATE_ROC, &phy->mt76->state) ||
	    !timer_pending(&phy->roc_timer))
		return;

	expires = phy->roc_timer.expires;
	if (time_after_eq(jiffies, expires))
		return;

	dwell_ms = jiffies_to_msecs(expires - jiffies);

	/* Aim the expiry short of the end of the dwell, not at it. Two things
	 * have to fit in front of cfg80211's deadline:
	 *
	 *   - the TXS round trip, ~4..12 ms observed on healthy frames;
	 *   - the head start cfg80211's wait has over phy->roc_timer. The
	 *     wait starts when ieee80211_mgmt_tx() queues the frame, while
	 *     the timer is only armed when the FW grants the channel, and
	 *     the grant costs ~8..20 ms. So the ROC deadline this function
	 *     reads is ~17..20 ms later than the deadline that actually
	 *     matters: the frame wait expires just ahead of roc_work.
	 *
	 * 40 ms covers both with slack. Because mt7925_mac_txd_life_time()
	 * floors, subtracting first guarantees life_time <= dwell - margin.
	 * Without it the margin would swing between ~0 and ~65 ms depending
	 * on where the remaining dwell lands inside a unit.
	 */
	if (dwell_ms > MT7925_P2P_OFFCHAN_TXS_MARGIN_MS)
		dwell_ms -= MT7925_P2P_OFFCHAN_TXS_MARGIN_MS;

	/* mt7925_mac_txd_life_time() only returns 0 for a 0 ms input, which
	 * time_after_eq() above already excluded, and otherwise floors to a
	 * minimum of one 64 TU unit (~65.5 ms) - it never writes 0, because
	 * 0 means "no lifetime" to the HW.
	 *
	 * The flip side is that a dwell shorter than ~65 ms cannot be
	 * expressed: it is rounded *up* to ~65.5 ms, so for e.g. a 50 ms
	 * off-channel wait the frame is bounded but not necessarily reported
	 * inside the wait. That is still strictly better than the unlimited
	 * lifetime it has today; capping the damage is the goal, and the
	 * short-dwell case would need a finer-grained field than DW2
	 * MAX_TX_TIME to do better.
	 */
	life_time = mt7925_mac_txd_life_time(dwell_ms);
	if (!life_time)
		return;

	txwi[2] &= ~cpu_to_le32(MT_TXD2_MAX_TX_TIME);
	txwi[2] |= cpu_to_le32(FIELD_PREP(MT_TXD2_MAX_TX_TIME, life_time));
}

/* A P2P GO's Probe Response is only useful while the requester is still
 * on the listen channel, so give it a short TX lifetime and a small retry
 * limit: a response that cannot get on air in time is aged out by the HW
 * instead of being transmitted long after the requester has left the
 * channel.
 *
 * Bound the lifetime, keep the small retry limit, and otherwise align the
 * TXD with a regular management frame.
 */
#define MT7925_TXD_PROBERESP_TIMESTAMP_IDX	0	/* WH_TXD_PROBERSP_TIMESTAMP_IDX */

static void
mt7925_mac_txwi_p2p_go_probe_resp(struct mt76_dev *dev, __le32 *txwi,
				  struct sk_buff *skb)
{
	u32 life_time, val;

	if (!mt7925_is_p2p_go_probe_resp(skb))
		return;

	life_time = mt7925_mac_txd_life_time(MT7925_P2P_PROBERESP_LIFE_TIME_MS);

	txwi[2] &= ~cpu_to_le32(MT_TXD2_MAX_TX_TIME);
	txwi[2] |= cpu_to_le32(FIELD_PREP(MT_TXD2_MAX_TX_TIME, life_time));

	txwi[3] &= ~cpu_to_le32(MT_TXD3_REM_TX_COUNT);
	txwi[3] |= cpu_to_le32(FIELD_PREP(MT_TXD3_REM_TX_COUNT,
					  MT7925_P2P_PROBERESP_RETRY_LIMIT));

	if (is_mt7928(dev)) {
		txwi[6] &= ~cpu_to_le32(MT_TXD6_MSDU_CNT_V2 |
					MT_TXD6_TIMESTAMP_OFS_EN_V2 |
					MT_TXD6_TIMESTAMP_OFS_IDX_V2);
		val = FIELD_PREP(MT_TXD6_TIMESTAMP_OFS_EN_V2, 1) |
		      FIELD_PREP(MT_TXD6_TIMESTAMP_OFS_IDX_V2,
				 MT7925_TXD_PROBERESP_TIMESTAMP_IDX);
	} else {
		txwi[6] &= ~cpu_to_le32(MT_TXD6_TIMESTAMP_OFS_EN |
					MT_TXD6_TIMESTAMP_OFS_IDX);
		val = MT_TXD6_TIMESTAMP_OFS_EN |
		      FIELD_PREP(MT_TXD6_TIMESTAMP_OFS_IDX,
				 MT7925_TXD_PROBERESP_TIMESTAMP_IDX);
	}
	txwi[6] |= cpu_to_le32(val | MT_TXD6_VTA);
}

void mt7925_p2p_txwi_override(struct mt76_dev *dev, __le32 *txwi,
			      struct sk_buff *skb)
{
	/* Ordered so that the more specific lifetime wins if a frame ever
	 * matches both composers.
	 */
	mt7925_mac_txwi_p2p_offchan_life_time(dev, txwi, skb);
	mt7925_mac_txwi_p2p_go_probe_resp(dev, txwi, skb);
}

/* ------------------------------------------------------------------ */
/* RX: foreign-channel discovery frames                                 */
/* ------------------------------------------------------------------ */

/* Channel number a management frame advertises in its own IEs: DSSS Parameter
 * Set, or the HT Operation primary channel when there is no DS Params element.
 */
static u8 mt7925_rx_ie_chan(const u8 *ies, int ies_len)
{
	const struct ieee80211_ht_operation *ht_oper;
	const struct element *elem;

	elem = cfg80211_find_elem(WLAN_EID_DS_PARAMS, ies, ies_len);
	if (elem && elem->datalen == 1)
		return elem->data[0];

	elem = cfg80211_find_elem(WLAN_EID_HT_OPERATION, ies, ies_len);
	if (elem && elem->datalen >= sizeof(*ht_oper)) {
		ht_oper = (const void *)elem->data;
		return ht_oper->primary_chan;
	}

	return 0;
}

/* A Probe Response received while P2P discovery walks the social channels may
 * carry IEs advertising a band/channel other than the one it was received on.
 * Scope: only Probe Responses that carry the WFA P2P IE.
 */
static bool
mt7925_rx_drop_p2p_probe_resp(struct sk_buff *skb,
			      struct mt76_rx_status *status)
{
	struct ieee80211_mgmt *mgmt = (struct ieee80211_mgmt *)skb->data;
	int hdr_len = offsetof(struct ieee80211_mgmt, u.probe_resp.variable);
	const u8 *ies;
	int ies_len;
	u8 ie_chan;

	if (skb->len <= hdr_len)
		return false;

	ies = mgmt->u.probe_resp.variable;
	ies_len = skb->len - hdr_len;

	if (!cfg80211_find_vendor_ie(WLAN_OUI_WFA, WLAN_OUI_TYPE_WFA_P2P,
				     ies, ies_len))
		return false;

	ie_chan = mt7925_rx_ie_chan(ies, ies_len);
	if (!ie_chan)
		return false;

	if (ieee80211_channel_to_frequency(ie_chan, status->band) ==
	    status->freq)
		return false;

	return true;
}

struct mt7925_rx_chan_iter_data {
	u16 freq;
	u8 band;
	bool p2p_go_active;
	bool chan_match;
};

static void mt7925_rx_chan_iter(void *priv, u8 *mac, struct ieee80211_vif *vif)
{
	struct mt7925_rx_chan_iter_data *data = priv;
	unsigned int link_id;

	for (link_id = 0; link_id < ARRAY_SIZE(vif->link_conf); link_id++) {
		struct ieee80211_chanctx_conf *ctx;
		struct ieee80211_bss_conf *conf;

		conf = rcu_dereference(vif->link_conf[link_id]);
		if (!conf)
			continue;

		ctx = rcu_dereference(conf->chanctx_conf);
		if (!ctx || !ctx->def.chan)
			continue;

		if (vif->type == NL80211_IFTYPE_AP && vif->p2p)
			data->p2p_go_active = true;

		if (ctx->def.chan->band == data->band &&
		    ctx->def.chan->center_freq == data->freq)
			data->chan_match = true;
	}
}

/* An active P2P GO only cares about broadcast Probe Requests that arrive on its
 * own operating channel. Drop foreign-channel broadcast Probe Requests.
 */
static bool
mt7925_rx_drop_go_probe_req(struct mt792x_dev *dev, struct sk_buff *skb,
			    struct mt76_rx_status *status)
{
	struct ieee80211_mgmt *mgmt = (struct ieee80211_mgmt *)skb->data;
	struct mt7925_rx_chan_iter_data data = {
		.freq = status->freq,
		.band = status->band,
	};

	if (!is_broadcast_ether_addr(mgmt->da))
		return false;

	if (test_bit(MT76_STATE_ROC, &dev->mphy.state))
		return false;

	ieee80211_iterate_active_interfaces_atomic(dev->mt76.hw,
						   IEEE80211_IFACE_ITER_RESUME_ALL,
						   mt7925_rx_chan_iter, &data);

	if (!data.p2p_go_active || data.chan_match)
		return false;

	return true;
}

/* Drop management frames whose own notion of the channel contradicts the
 * channel the hardware reported them on.
 */
bool
mt7925_p2p_rx_drop_chan_mismatch(struct mt792x_dev *dev, struct sk_buff *skb)
{
	struct mt76_rx_status *status = (struct mt76_rx_status *)skb->cb;
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;

	if (skb->len < sizeof(struct ieee80211_hdr_3addr) || !status->freq)
		return false;

	if (ieee80211_is_probe_resp(hdr->frame_control))
		return mt7925_rx_drop_p2p_probe_resp(skb, status);

	if (ieee80211_is_probe_req(hdr->frame_control))
		return mt7925_rx_drop_go_probe_req(dev, skb, status);

	return false;
}

/* ------------------------------------------------------------------ */
/* BMC wcid bookkeeping                                                 */
/* ------------------------------------------------------------------ */

/* The BMC entry itself is set up by the firmware from the
 * bmc_tx_wlan_idx of the BSS_INFO_BASIC tlv, so the driver
 * only has to reserve the index and keep a wcid around for it.
 */
int mt7925_p2p_bmc_add(struct mt792x_dev *dev,
		       struct mt792x_bss_conf *mconf)
{
	struct mt792x_link_sta *mbmc = &mconf->bmc;
	int idx;

	if (mconf->bmc_valid)
		return 0;

	idx = mt76_wcid_alloc(dev->mt76.wcid_mask, MT792x_WTBL_STA - 1);
	if (idx < 0)
		return -ENOSPC;

	memset(mbmc, 0, sizeof(*mbmc));
	INIT_LIST_HEAD(&mbmc->wcid.poll_list);
	mbmc->wcid.idx = idx;
	mbmc->wcid.phy_idx = 0;
	mbmc->wcid.hw_key_idx = -1;
	mbmc->wcid.hw_key_idx2 = -1;
	mbmc->wcid.tx_info |= MT_WCID_TX_INFO_SET;
	mbmc->wcid.link_id = mconf->link_id;
	mt76_wcid_init(&mbmc->wcid, 0);

	rcu_assign_pointer(dev->mt76.wcid[idx], &mbmc->wcid);
	mt7925_mac_wtbl_update(dev, idx, MT_WTBL_UPDATE_ADM_COUNT_CLEAR);
	mconf->mt76.bmc_wcid = idx;
	mconf->bmc_valid = true;

	dev_info(dev->mt76.dev,
		 "[James] p2p bss%d BMC wcid=%d (bss default wcid=%d)\n",
		 mconf->mt76.idx, idx, mconf->vif->sta.deflink.wcid.idx);

	return 0;
}

void mt7925_p2p_bmc_remove(struct mt792x_dev *dev,
			   struct mt792x_bss_conf *mconf)
{
	struct mt76_wcid *wcid = &mconf->bmc.wcid;

	if (!mconf->bmc_valid)
		return;

	mconf->bmc_valid = false;
	mconf->mt76.bmc_wcid = 0;

	mt76_connac_free_pending_tx_skbs(&dev->pm, wcid);
	rcu_assign_pointer(dev->mt76.wcid[wcid->idx], NULL);

	spin_lock_bh(&dev->mt76.sta_poll_lock);
	if (!list_empty(&wcid->poll_list))
		list_del_init(&wcid->poll_list);
	spin_unlock_bh(&dev->mt76.sta_poll_lock);

	mt76_wcid_cleanup(&dev->mt76, wcid);
	mt76_wcid_mask_clear(dev->mt76.wcid_mask, wcid->idx);
}

/* ------------------------------------------------------------------ */
/* .change_chanctx gate                                                 */
/* ------------------------------------------------------------------ */

/* Is this link's BSS already programmed in FW on a granted channel, i.e. is an
 * RLM-only BSS_INFO_UPDATE from .change_chanctx a genuine *channel update*?
 *
 * mac80211 runs ieee80211_link_use_channel() -> ieee80211_assign_link_chanctx()
 * before .start_ap and before the auth exchange, and that path calls
 * ieee80211_recalc_chanctx_min_def() -> drv_change_chanctx(). For a P2P link
 * that is still coming up the resulting RLM TLV therefore reaches the FW
 * *before* the channel privilege request: CNM creates its channel-info entry
 * from a band it has to guess, because mconf->mt76.band_idx is still the 0xff
 * "auto" value that only the ROC grant fills in (mt7925_mcu_roc_iter).
 *
 * Nothing is lost by skipping it: once the grant has supplied the real
 * band_idx both roles send a full BASIC+RLM BSS_INFO_UPDATE anyway, and every
 * later .change_chanctx (bandwidth change, CSA) passes the test.
 */
bool mt7925_p2p_chanctx_bss_programmed(struct ieee80211_vif *vif,
				       struct ieee80211_bss_conf *link_conf)
{
	if (!vif->p2p || !link_conf)
		return true;

	switch (vif->type) {
	case NL80211_IFTYPE_AP:
		return link_conf->enable_beacon;	/* P2P GO */
	case NL80211_IFTYPE_STATION:
		return vif->cfg.assoc;			/* P2P GC */
	default:
		return true;
	}
}

/* ------------------------------------------------------------------ */
/* P2P-only MCU events                                                  */
/* ------------------------------------------------------------------ */

/* FW reported that a peer of our AP/GO aged out (no traffic/no ack for the FW
 * inactivity period); the expected reaction is a deauth with
 * REASON_CODE_DISASSOC_INACTIVITY. Here the AP MLME lives in
 * wpa_supplicant (softmac, device_ap_sme=0), so instead of tearing the
 * STA down in the driver we synthesize the deauth frame the GO would
 * have received from the GC and hand it to userspace via
 * NL80211_CMD_FRAME.
 */
static void
mt7925_mcu_sap_aging_timeout(struct mt792x_dev *dev, u16 wlan_idx)
{
	struct {
		struct ieee80211_hdr_3addr hdr;
		__le16 reason_code;
	} __packed deauth = {};
	u8 peer[ETH_ALEN], own[ETH_ALEN], bssid[ETH_ALEN];
	struct ieee80211_chanctx_conf *ctx;
	struct mt792x_bss_conf *mconf;
	struct mt792x_link_sta *mlink;
	struct ieee80211_vif *vif;
	struct ieee80211_sta *sta;
	struct mt792x_vif *mvif;
	struct mt792x_sta *msta;
	struct mt76_wcid *wcid;
	struct wireless_dev *wdev;
	int freq = 0;
	u8 link_id;

	rcu_read_lock();

	wcid = mt76_wcid_ptr(dev, wlan_idx);
	if (!wcid || !wcid->sta)
		goto unlock;

	mlink = container_of(wcid, struct mt792x_link_sta, wcid);
	msta = mlink->sta;
	if (!msta || !msta->vif)
		goto unlock;

	vif = container_of((void *)msta->vif, struct ieee80211_vif, drv_priv);
	if (vif->type != NL80211_IFTYPE_AP &&
	    vif->type != NL80211_IFTYPE_P2P_GO)
		goto unlock;

	mvif = (struct mt792x_vif *)vif->drv_priv;
	sta = container_of((void *)msta, struct ieee80211_sta, drv_priv);
	link_id = wcid->link_id;

	ether_addr_copy(peer, sta->addr);
	ether_addr_copy(own, vif->addr);
	ether_addr_copy(bssid, vif->bss_conf.bssid);
	mconf = &mvif->bss_conf;

	if (ieee80211_vif_is_mld(vif) && link_id < IEEE80211_LINK_UNSPECIFIED) {
		struct ieee80211_link_sta *link_sta;
		struct ieee80211_bss_conf *link_conf;
		struct mt792x_bss_conf *link_mconf;

		link_sta = rcu_dereference(sta->link[link_id]);
		if (link_sta)
			ether_addr_copy(peer, link_sta->addr);

		link_conf = rcu_dereference(vif->link_conf[link_id]);
		if (link_conf) {
			ether_addr_copy(own, link_conf->addr);
			ether_addr_copy(bssid, link_conf->bssid);
		}

		link_mconf = rcu_dereference(mvif->link_conf[link_id]);
		if (link_mconf)
			mconf = link_mconf;
	}

	ctx = mconf->mt76.ctx;
	if (ctx && ctx->def.chan)
		freq = ctx->def.chan->center_freq;
	else if (dev->mphy.chandef.chan)
		freq = dev->mphy.chandef.chan->center_freq;

	rcu_read_unlock();

	deauth.hdr.frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					       IEEE80211_STYPE_DEAUTH);
	ether_addr_copy(deauth.hdr.addr1, own);	/* DA: the GO itself */
	ether_addr_copy(deauth.hdr.addr2, peer);	/* SA: the aged-out GC */
	ether_addr_copy(deauth.hdr.addr3, bssid);
	deauth.reason_code = cpu_to_le16(WLAN_REASON_DISASSOC_DUE_TO_INACTIVITY);

	wdev = ieee80211_vif_to_wdev(vif);
	if (!wdev)
		return;

	cfg80211_rx_mgmt_khz(wdev, MHZ_TO_KHZ(freq), 0, (const u8 *)&deauth,
			     sizeof(deauth), 0);

	return;

unlock:
	rcu_read_unlock();
}

void mt7925_p2p_mcu_sap_event(struct mt792x_dev *dev, struct sk_buff *skb)
{
	struct mt7925_uni_sap_event *event;
	u32 tlv_len;
	u8 *tlv;

	skb_pull(skb, sizeof(struct mt7925_mcu_rxd));
	if (skb->len < sizeof(*event))
		return;

	event = (struct mt7925_uni_sap_event *)skb->data;
	tlv = event->tlv;
	tlv_len = skb->len - sizeof(*event);

	while (tlv_len >= sizeof(struct tlv)) {
		struct tlv *hdr = (struct tlv *)tlv;
		u16 tag = le16_to_cpu(hdr->tag);
		u16 len = le16_to_cpu(hdr->len);

		if (len < sizeof(*hdr) || len > tlv_len)
			break;

		if (tag == MT7925_SAP_TAG_AGING_TIMEOUT &&
		    len >= sizeof(struct mt7925_sap_aging_timeout_tlv)) {
			struct mt7925_sap_aging_timeout_tlv *aging =
				(struct mt7925_sap_aging_timeout_tlv *)tlv;

			mt7925_mcu_sap_aging_timeout(dev,
						     le16_to_cpu(aging->wlan_idx));
		}

		tlv += len;
		tlv_len -= len;
	}
}

struct mt7925_bss_absence_data {
	u8 bss_idx;
	u8 is_absent;
	u8 free_quota;
};

/* Per-BSS handling of the BSS_IS_ABSENCE event: latch the absent /
 * free-quota state, and on the absent->present edge kick the TX path so
 * whatever piled up while the BSS had no channel gets dequeued
 * immediately (the kick is the tx_worker).
 */
static void
mt7925_mcu_bss_absence_iter(void *priv, u8 *mac, struct ieee80211_vif *vif)
{
	struct mt792x_vif *mvif = (struct mt792x_vif *)vif->drv_priv;
	struct mt7925_bss_absence_data *data = priv;
	struct mt792x_bss_conf *mconf = NULL;
	struct mt792x_dev *dev = mvif->phy->dev;
	unsigned long valid_links, now = jiffies;
	unsigned int link_id;
	bool absent, was_absent;

	if (ieee80211_vif_is_mld(vif)) {
		valid_links = mvif->valid_links;
		for_each_set_bit(link_id, &valid_links,
				 IEEE80211_MLD_MAX_NUM_LINKS) {
			struct mt792x_bss_conf *link_mconf;

			link_mconf = rcu_dereference(mvif->link_conf[link_id]);
			if (link_mconf && link_mconf->mt76.idx == data->bss_idx) {
				mconf = link_mconf;
				break;
			}
		}
	} else if (mvif->bss_conf.mt76.idx == data->bss_idx) {
		mconf = &mvif->bss_conf;
	}

	if (!mconf)
		return;

	absent = !!data->is_absent;
	was_absent = mconf->absent;

	mconf->free_quota = data->free_quota;
	if (was_absent != absent) {
		mconf->absent = absent;
		mconf->absence_tstamp = now;
	}

	/* From Absent to Present */
	if (was_absent && !absent)
		mt76_worker_schedule(&dev->mt76.tx_worker);
}

void mt7925_p2p_mcu_bss_is_absence_event(struct mt792x_dev *dev, struct sk_buff *skb)
{
	struct mt7925_uni_bss_is_absence_event *event;
	struct mt7925_bss_absence_data data;
	u32 tlv_len;
	u8 *tlv;

	skb_pull(skb, sizeof(struct mt7925_mcu_rxd));
	if (skb->len < sizeof(*event))
		return;

	event = (struct mt7925_uni_bss_is_absence_event *)skb->data;
	tlv = event->tlv;
	tlv_len = skb->len - sizeof(*event);

	while (tlv_len >= sizeof(struct tlv)) {
		struct tlv *hdr = (struct tlv *)tlv;
		u16 tag = le16_to_cpu(hdr->tag);
		u16 len = le16_to_cpu(hdr->len);

		if (len < sizeof(*hdr) || len > tlv_len)
			break;

		if (tag == MT7925_BSS_IS_ABSENCE_TAG_INFO &&
		    len >= sizeof(struct mt7925_bss_absence_info_tlv)) {
			struct mt7925_bss_absence_info_tlv *info =
				(struct mt7925_bss_absence_info_tlv *)tlv;

			data.bss_idx = event->bss_idx;
			data.is_absent = info->is_absent;
			data.free_quota = info->free_quota;

			ieee80211_iterate_active_interfaces_atomic(dev->mt76.phy.hw,
								   IEEE80211_IFACE_ITER_RESUME_ALL,
								   mt7925_mcu_bss_absence_iter,
								   &data);
		}

		tlv += len;
		tlv_len -= len;
	}
}
