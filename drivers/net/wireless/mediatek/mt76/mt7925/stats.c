// SPDX-License-Identifier: BSD-3-Clause-Clear
/* Copyright (C) 2026 MediaTek Inc. */

#include <linux/firmware.h>
#include <linux/fs.h>
#include "mt7925.h"
#include "mcu.h"
#include "mac.h"
#include "stats.h"

#define MT7925_STA_STATS_VERSION 1
#define MT7925_STA_STATS_VALID 1U

#define MT7925_MIB_MAX_CNT			40
#define MT7925_MIB_CNT_MAX_NUM		512  /* firmware UNI_CMD_MIB_CNT_MAX_NUM upper bound */

#define MT7925_LQ_BAND_NUM	4			/* Link quality band */

const char * const mt7925_tx_mode_str[] = {
	"CCK", "OFDM", "MM", "GF", "VHT", "PLR",
	"PLRP", "ALR", "HE_SU", "HE_ER", "HE_TRIG", "HE_MU",
	"EHT_ER", "TOF", "EHT_TRIG", "EHT_MU"
};

const char * const mt7925_tx_rate_cck_str[] = {
	"1M", "2M", "5.5M", "11M", "N/A"
};

const char * const mt7925_tx_rate_bw_str[] = {
	"BW20", "BW40", "BW80", "BW160/BW8080", "BW320", "N/A"
};

struct mt7925_sta_stats_req {
	u8 rsv[4];
	__le16 tag;
	__le16 len;
	u8 sta_rec_idx;
	u8 rsv1;
	u8 lls_read_clear;
	u8 reset_counter;
} __packed;

struct mt7925_sta_stats_event {
	u8 rsv[4];
	__le16 tag;
	__le16 len;
	struct mt7925_sta_stats stats;
} __packed;

/* WTBL auto-rate request TLV, mirror Gen4m struct UNI_CMD_STAT_WTBL.
 * The RA tag reuses UNI_CMD_ID_STATISTICS_WTBL (10).
 */
struct mt7925_wtbl_rate_req {
	u8 rsv[4];
	__le16 tag;
	__le16 len;
	__le16 wlan_idx;
	__le16 rsv1;
} __packed;

/* WTBL auto-rate event TLV. Firmware answers cmd tag 10 with event tag 12. */
struct mt7925_wtbl_rate_event {
	u8 rsv[4];
	struct mt7925_wtbl_rate rate;
} __packed;

/* fixed field, mirror UNI_(CMD|EVENT)_MIB_INFO */
struct mt7925_mib_hdr {
	u8 band_idx;
	u8 rsv[3];
} __packed;

/* One requested/returned MIB counter, mirror UNI_(CMD|EVENT)_MIB_DATA_T. */
struct mt7925_mib_data {
	__le16 tag;	/* UNI_(CMD|EVENT)_MIB_DATA = 0 */
	__le16 len;
	__le32 counter;	/* MIB counter ID (enum mt7925_mib_counter) */
	__le64 data;	/* only valid on event; ignored on cmd */
} __packed;

/* per-band link quality entry, mirror UNI_LINK_QUALITY */
struct mt7925_link_quality {
	s8 rssi;		/* moving-average beacon RSSI of connected AP */
	s8 link_quality;	/* always 0 */
	__le16 link_speed;	/* TX rate1, unit 500 Kb/s */
	u8 medium_busy_pct;	/* always 0 */
	u8 is_ready;		/* 0: fields invalid, 1: valid */
	u8 rsv[2];
} __packed;

/* request TLV, mirror UNI_CMD_LINK_QUALITY (header + tag/len only) */
struct mt7925_lq_req {
	u8 rsv[4];		/* UNI_CMD_GET_STATISTICS fixed field */
	__le16 tag;		/* UNI_CMD_GET_STATISTICS_TAG_LINK_QUALITY = 1 */
	__le16 len;
} __packed;

/* event TLV, mirror UNI_EVENT_LINK_QUALITY */
struct mt7925_lq_event {
	u8 rsv[4];		/* UNI_EVENT_STATISTICS fixed field */
	__le16 tag;		/* UNI_EVENT_ID_STATISTICS_LINK_QUALITY = 1 */
	__le16 len;
	struct mt7925_link_quality lq[MT7925_LQ_BAND_NUM];
} __packed;

static void
mt7925_get_ap_sta_rec_idx_iter(void *data, u8 *mac,
			       struct ieee80211_vif *vif)
{
	struct mt7925_sta_rec_lookup *lookup = data;
	struct mt792x_vif *mvif;
	struct mt792x_sta *msta;

	if (lookup->sta_rec_idx >= 0)
		return;

	if (vif->type != NL80211_IFTYPE_STATION || !vif->cfg.assoc)
		return;

	mvif = (struct mt792x_vif *)vif->drv_priv;
	msta = mvif->wep_sta;
	if (!msta)
		return;

	if (!msta->deflink.wcid.sta)
		return;

	lookup->sta_rec_idx = msta->deflink.wcid.idx;
}

int
mt7925_get_ap_sta_rec_idx(struct mt792x_dev *dev, u8 *sta_rec_idx)
{
	struct mt7925_sta_rec_lookup lookup = {
		.sta_rec_idx = -1,
	};

	lockdep_assert_held(&dev->mt76.mutex);

	ieee80211_iterate_active_interfaces(dev->mphy.hw,
					    IEEE80211_IFACE_ITER_RESUME_ALL,
					    mt7925_get_ap_sta_rec_idx_iter,
					    &lookup);

	if (lookup.sta_rec_idx < 0)
		return -ENOTCONN;

	if (lookup.sta_rec_idx > U8_MAX)
		return -ERANGE;

	*sta_rec_idx = lookup.sta_rec_idx;

	return 0;
}

/* Decode the TX Vector BBP latch and print the last TX rate */
void
mt7925_print_last_tx_rate(struct seq_file *s, const __le32 le_txv[3])
{
	const char *mode_str = "N/A";
	u8 rate, txmode, frmode, sgi, ldpc, nsts, stbc, spe, dcm, ersu106t;
	s8 txpwr, pos_txpwr;
	u32 txv[3];

	txv[0] = le32_to_cpu(le_txv[0]);
	txv[1] = le32_to_cpu(le_txv[1]);
	txv[2] = le32_to_cpu(le_txv[2]);

	if (txv[0] == 0xffffffff) {
		seq_printf(s, "%-22s  %s = %s\n", " ", "Last TX Rate", "N/A");
		seq_printf(s, "%-22s  %s = %s\n",
			   " ", "Chip Out TX Power", "N/A");
		return;
	}

	rate = MT7925_TXV_GET_TX_RATE(txv);
	txmode = MT7925_TXV_GET_TX_MODE(txv);
	frmode = MT7925_TXV_GET_TX_FRMODE(txv);
	nsts = MT7925_TXV_GET_TX_NSTS(txv) + 1;
	sgi = MT7925_TXV_GET_TX_SGI(txv);
	ldpc = MT7925_TXV_GET_TX_LDPC(txv);
	stbc = MT7925_TXV_GET_TX_STBC(txv);
	txpwr = MT7925_TXV_GET_TX_PWR(txv);
	spe = MT7925_TXV_GET_TX_SPE_IDX(txv);
	dcm = MT7925_TXV_GET_TX_DCM(txv);
	ersu106t = MT7925_TXV_GET_TX_106T(txv);

	if (dcm)
		rate = MT7925_TXV_RATE_UNMASK_DCM(rate);
	if (ersu106t)
		rate = MT7925_TXV_RATE_UNMASK_106T(rate);

	if (txmode < ARRAY_SIZE(mt7925_tx_mode_str))
		mode_str = mt7925_tx_mode_str[txmode];

	seq_printf(s, "%-22s  %s = ", " ", "Last TX Rate");

	/* rate/MCS field */
	if (txmode == MT7925_TX_RATE_MODE_CCK)
		seq_printf(s, "%s, ",
			   rate < 4 ? mt7925_tx_rate_cck_str[rate] :
			   (((rate >= 5) && (rate <= 7)) ?
			    mt7925_tx_rate_cck_str[rate - 4] :
			    mt7925_tx_rate_cck_str[4]));
	else if (txmode == MT7925_TX_RATE_MODE_OFDM)
		seq_printf(s, "%s, ", mt7925_hw_rate_ofdm_str(rate));
	else if (txmode == MT7925_TX_RATE_MODE_HTMIX ||
		 txmode == MT7925_TX_RATE_MODE_HTGF)
		seq_printf(s, "MCS%d, ", rate);
	else
		seq_printf(s, "%s%d_MCS%d, ",
			   stbc ? "NSTS" : "NSS", nsts, rate);

	/* bandwidth */
	seq_printf(s, "%s, ",
		   frmode < 5 ? mt7925_tx_rate_bw_str[frmode] :
		   mt7925_tx_rate_bw_str[5]);

	/* GI / preamble */
	if (txmode == MT7925_TX_RATE_MODE_CCK)
		seq_printf(s, "%s, ", rate < 4 ? "LP" : "SP");
	else if (txmode == MT7925_TX_RATE_MODE_OFDM)
		; /* OFDM has no GI/preamble to print */
	else if (txmode == MT7925_TX_RATE_MODE_HTMIX ||
		 txmode == MT7925_TX_RATE_MODE_HTGF ||
		 txmode == MT7925_TX_RATE_MODE_VHT ||
		 txmode == MT7925_TX_RATE_MODE_PLR)
		seq_printf(s, "%s, ", sgi == 0 ? "LGI" : "SGI");
	else
		seq_printf(s, "%s, ",
			   sgi == 0 ? "SGI" : (sgi == 1 ? "MGI" : "LGI"));

	/* mode, DCM, 106t, STBC, coding, SPE */
	seq_printf(s, "%s%s%s%s%s%s%d\n",
		   mode_str,
		   dcm ? ", DCM" : "", ersu106t ? ", 106t" : "",
		   stbc ? ", STBC, " : ", ", ldpc == 0 ? "BCC" : "LDPC",
		   ", SPE", spe);

	/* chip out TX power (unit: 0.5 dBm) */
	pos_txpwr = (txpwr < 0) ? (~txpwr + 1) : txpwr;
	seq_printf(s, "%-22s  %s = %c%d.%1d dBm\n",
		   " ", "Chip Out TX Power",
		   (txpwr < 0) ? '-' : '+',
		   (pos_txpwr / 2), 5 * (pos_txpwr % 2));
}

/* Guard interval used for the auto-rate entries, mirror Gen4m
 * connac3x_get_sgi_info_from_fw(): pick the per-mode/per-BW flag.
 */
u8
mt7925_wtbl_get_sgi(const struct mt7925_wtbl_rate *wr, u8 txmode, u8 fcap)
{
	bool he = (txmode == MT7925_TX_RATE_MODE_HE_SU ||
		   txmode == MT7925_TX_RATE_MODE_HE_ER ||
		   txmode == MT7925_TX_RATE_MODE_HE_TRIG ||
		   txmode == MT7925_TX_RATE_MODE_HE_MU);
	bool eht = (txmode == MT7925_TX_RATE_MODE_EHT_ER ||
		    txmode == MT7925_TX_RATE_MODE_EHT_TRIG ||
		    txmode == MT7925_TX_RATE_MODE_EHT_MU);

	if (eht)
		return wr->gi_eht;

	switch (fcap) {
	case MT7925_BW_20:
		return he ? wr->g2_he : wr->g2;
	case MT7925_BW_40:
		return he ? wr->g4_he : wr->g4;
	case MT7925_BW_80:
		return he ? wr->g8_he : wr->g8;
	case MT7925_BW_160:
		return he ? wr->g16_he : wr->g16;
	default:
		return 0;
	}
}

/* Coding used for the auto-rate entries, mirror Gen4m
 * connac3x_wtbl_get_ldpc_info_from_fw(): 0 = BCC, 1 = LDPC.
 */
u8
mt7925_wtbl_get_ldpc(const struct mt7925_wtbl_rate *wr, u8 txmode)
{
	switch (txmode) {
	case MT7925_TX_RATE_MODE_HTMIX:
	case MT7925_TX_RATE_MODE_HTGF:
		return wr->ht_ldpc;
	case MT7925_TX_RATE_MODE_VHT:
		return wr->vht_ldpc;
	case MT7925_TX_RATE_MODE_HE_SU:
	case MT7925_TX_RATE_MODE_HE_ER:
	case MT7925_TX_RATE_MODE_HE_TRIG:
	case MT7925_TX_RATE_MODE_HE_MU:
		return wr->he_ldpc;
	case MT7925_TX_RATE_MODE_EHT_ER:
	case MT7925_TX_RATE_MODE_EHT_TRIG:
	case MT7925_TX_RATE_MODE_EHT_MU:
		return wr->eht_ldpc;
	default:
		return 0;
	}
}

int mt792x_mcu_get_stat(struct mt792x_dev *dev,
			struct mt7925_sta_stats *stats)
{
	u16 len = 0;
	int ret = 0;
	struct mt7925_sta_stats_event *event = NULL;
	struct sk_buff *skb = NULL;
	struct mt7925_sta_stats_req req = {
		.tag = cpu_to_le16(UNI_CMD_ID_STATISTICS_STA),
		.len = cpu_to_le16(sizeof(req) - sizeof(req.rsv)),
		.lls_read_clear = false,
		.reset_counter = false,
	};

	ret = mt7925_get_ap_sta_rec_idx(dev, &req.sta_rec_idx);
	if (ret)
		return ret;

	if (!stats)
		return -EINVAL;

	ret = mt76_mcu_send_and_get_msg(&dev->mt76,
					MCU_UNI_QUERY(GET_STAT_INFO),
					&req, sizeof(req), true, &skb);

	if (ret)
		return ret;

	event = (struct mt7925_sta_stats_event *)skb->data;

	if (le16_to_cpu(event->tag) != UNI_CMD_ID_STATISTICS_STA) {
		ret = -EPROTO;
		goto out;
	}

	len = le16_to_cpu(event->len);
	if (len < sizeof(*event) - sizeof(event->rsv) ||
	    len > skb->len - sizeof(event->rsv) || !IS_ALIGNED(len, 4)) {
		ret = -EMSGSIZE;
		goto out;
	}

	if (event->stats.version != MT7925_STA_STATS_VERSION) {
		ret = -EPROTO;
		goto out;
	}

	if (!(le32_to_cpu(event->stats.flags) & MT7925_STA_STATS_VALID)) {
		ret = -ENOENT;
		goto out;
	}

	memcpy(stats, &event->stats, sizeof(*stats));

out:
	dev_kfree_skb(skb);
	return ret;
}

int mt7925_mcu_get_mib_info(struct mt792x_dev *dev, u8 band_idx,
			    const u32 *counters, u8 counter_num,
			    u64 *values)
{
	u8 *req;
	u8 *tlv, *tlv_end;
	u16 req_len;
	int i, ret;
	struct mt7925_mib_hdr *req_hdr;
	struct mt7925_mib_data *req_tlv;
	struct sk_buff *skb;

	if (!counters || !values || !counter_num ||
	    counter_num > MT7925_MIB_MAX_CNT)
		return -EINVAL;

	/* clear output; counters not returned by firmware stay 0 */
	memset(values, 0, counter_num * sizeof(*values));

	req_len = sizeof(struct mt7925_mib_hdr) +
		  counter_num * sizeof(struct mt7925_mib_data);

	req = kzalloc(req_len, GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	req_hdr = (struct mt7925_mib_hdr *)req;
	req_hdr->band_idx = band_idx;

	req_tlv = (struct mt7925_mib_data *)(req + sizeof(*req_hdr));
	for (i = 0; i < counter_num; i++) {
		req_tlv[i].tag = cpu_to_le16(UNI_CMD_MIB_DATA);
		req_tlv[i].len = cpu_to_le16(sizeof(struct mt7925_mib_data));
		req_tlv[i].counter = cpu_to_le32(counters[i]);
	}

	ret = mt76_mcu_send_and_get_msg(&dev->mt76,
					MCU_UNI_QUERY(GET_MIB_INFO), req,
					req_len, true, &skb);
	kfree(req);
	if (ret)
		return ret;

	if (skb->len < sizeof(struct mt7925_mib_hdr)) {
		ret = -EMSGSIZE;
		goto out;
	}

	/* walk the returned TLVs, match each counter ID to the request */
	tlv = skb->data + sizeof(struct mt7925_mib_hdr);
	tlv_end = skb->data + skb->len;

	while (tlv + sizeof(struct mt7925_mib_data) <= tlv_end) {
		struct mt7925_mib_data *evt_tlv =
			(struct mt7925_mib_data *)tlv;
		u16 tag = le16_to_cpu(evt_tlv->tag);
		u16 len = le16_to_cpu(evt_tlv->len);
		u32 counter;

		if (len < sizeof(struct mt7925_mib_data) ||
		    tlv + len > tlv_end)
			break;

		if (tag == UNI_CMD_MIB_DATA) {
			counter = le32_to_cpu(evt_tlv->counter);

			if (counter < MT7925_MIB_CNT_MAX_NUM) {
				for (i = 0; i < counter_num; i++) {
					if (counters[i] == counter) {
						values[i] =
						  le64_to_cpu(evt_tlv->data);
						break;
					}
				}
			}
		}

		tlv += len;
	}

	ret = 0;

out:
	dev_kfree_skb(skb);

	return ret;
}

char *mt7925_hw_rate_ofdm_str(u8 ofdm_idx)
{
	char * const ofdm_str[] = {
		"6M", "9M", "12M", "18M", "24M", "36M", "48M", "54M", "N/A"
	};

	switch (ofdm_idx) {
	case 11: return ofdm_str[0];	/* 6M */
	case 15: return ofdm_str[1];	/* 9M */
	case 10: return ofdm_str[2];	/* 12M */
	case 14: return ofdm_str[3];	/* 18M */
	case 9:  return ofdm_str[4];	/* 24M */
	case 13: return ofdm_str[5];	/* 36M */
	case 8:  return ofdm_str[6];	/* 48M */
	case 12: return ofdm_str[7];	/* 54M */
	default: return ofdm_str[8];
	}
}

/* mt792x_mcu_get_wtbl_rate - fetch the firmware auto-rate table for a WCID
 * @dev:	device
 * @wlan_idx:	HW WTBL / WCID index (see mt7925_sta_stats.wtbl_idx)
 * @rate:	out, filled with the auto-rate table snapshot
 *
 * Mirror of Gen4m wlanoidGetStatWtbl(): send UNI_CMD_GET_STAT_INFO with the
 * WTBL rate TLV (cmd tag 10) and parse the reply (event tag 12) into @rate.
 *
 * Return: 0 on success, negative errno otherwise.
 */
int mt792x_mcu_get_wtbl_rate(struct mt792x_dev *dev, u16 wlan_idx,
			     struct mt7925_wtbl_rate *rate)
{
	int ret;
	struct mt7925_wtbl_rate_event *event = NULL;
	struct sk_buff *skb = NULL;
	struct mt7925_wtbl_rate_req req = {
		.tag = cpu_to_le16(UNI_CMD_ID_STATISTICS_WTBL),
		.len = cpu_to_le16(sizeof(req) - sizeof(req.rsv)),
		.wlan_idx = cpu_to_le16(wlan_idx),
	};

	if (!rate)
		return -EINVAL;

	ret = mt76_mcu_send_and_get_msg(&dev->mt76,
					MCU_UNI_QUERY(GET_STAT_INFO),
					&req, sizeof(req), true, &skb);
	if (ret)
		return ret;

	if (skb->len < sizeof(*event)) {
		ret = -EMSGSIZE;
		goto out;
	}

	event = (struct mt7925_wtbl_rate_event *)skb->data;

	if (le16_to_cpu(event->rate.tag) != MT7925_UNI_EVENT_STATISTICS_WTBL) {
		ret = -EPROTO;
		goto out;
	}

	memcpy(rate, &event->rate, sizeof(*rate));
	ret = 0;

out:
	dev_kfree_skb(skb);
	return ret;
}

/* mt7925_mcu_get_chan_mib_info - refresh per-channel survey airtime from FW.
 *
 * Unlike mt7921 (which reads the MT_MIB_SDR* registers directly), MT7925/MT7935
 * obtain channel airtime through the firmware GET_MIB_INFO query. The firmware
 * reports *accumulated* counters (unit: microseconds), so we keep the previous
 * snapshot in phy->state_ts and accumulate only the delta into chan_state,
 * mirroring mt7996_mcu_get_chan_mib_info().
 */
int mt7925_mcu_get_chan_mib_info(struct mt792x_phy *phy)
{
	enum {
		IDX_TX_TIME,
		IDX_RX_TIME,
		IDX_OBSS_TIME,
		IDX_NON_WIFI_TIME,
		IDX_CHANNEL_IDLE,
		IDX_NUM
	};
	static const u32 counters[IDX_NUM] = {
		[IDX_TX_TIME]      = UNI_CMD_MIB_CNT_TX_DUR_CNT,
		[IDX_RX_TIME]      = UNI_CMD_MIB_CNT_RX_DUR_CNT,
		[IDX_OBSS_TIME]    = UNI_CMD_RMAC_CNT_OBSS_AIRTIME,
		[IDX_NON_WIFI_TIME] = UNI_CMD_RMAC_CNT_NONWIFI_AIRTIME,
		[IDX_CHANNEL_IDLE] = UNI_CMD_MIB_CNT_CHANNEL_IDLE,
	};
	struct mt76_channel_state *state = phy->mt76->chan_state;
	struct mt76_channel_state *state_ts = &phy->state_ts;
	u64 busy, active;
	u64 val[IDX_NUM];
	int ret;

	ret = mt7925_mcu_get_mib_info(phy->dev, phy->mt76->band_idx,
				      counters, IDX_NUM, val);
	if (ret)
		return ret;

	/* FW counters are accumulated (us); add only the delta since the last
	 * snapshot. busy = tx + rx + obss + nonwifi; active = busy + idle.
	 *
	 * active is sourced from the FW here (not the host clock) because
	 * mt7925 runtime-suspends between activity: the host-side survey_time
	 * accounting in mt76_update_survey_active_time() only advances while
	 * the host is awake, which badly under-counts active and can make
	 * active < busy. Deriving active from the FW busy/idle counters keeps
	 * both in the same (firmware) clock domain, so busy <= active always
	 * holds and the channel-utilisation ratio stays correct across PM
	 * sleep. The host-clock contribution is neutralised in
	 * mt7925_update_channel() by re-basing phy->survey_time to now.
	 */
	busy   = val[IDX_TX_TIME] + val[IDX_RX_TIME] +
		 val[IDX_OBSS_TIME] + val[IDX_NON_WIFI_TIME];
	active = busy + val[IDX_CHANNEL_IDLE];

	state->cc_tx     += val[IDX_TX_TIME] - state_ts->cc_tx;
	state->cc_bss_rx += val[IDX_RX_TIME] - state_ts->cc_bss_rx;
	state->cc_rx     += val[IDX_RX_TIME] + val[IDX_OBSS_TIME] -
			    state_ts->cc_rx;
	state->cc_busy   += busy   - state_ts->cc_busy;
	state->cc_active += active - state_ts->cc_active;

	state_ts->cc_tx     = val[IDX_TX_TIME];
	state_ts->cc_bss_rx = val[IDX_RX_TIME];
	state_ts->cc_rx     = val[IDX_RX_TIME] + val[IDX_OBSS_TIME];
	state_ts->cc_busy   = busy;
	state_ts->cc_active = active;

	return 0;
}

/* mt7925_update_channel - survey update_survey callback for MT7925/MT7935.
 *
 * Replaces mt792x_update_channel() (register-based) for chips that source
 * channel airtime from the firmware MIB query.
 */
void mt7925_update_channel(struct mt76_phy *mphy)
{
	struct mt792x_dev *dev = container_of(mphy->dev, struct mt792x_dev,
					      mt76);
	struct mt792x_phy *phy = mphy->priv;

	if (mt76_connac_pm_wake(mphy, &dev->pm))
		goto out;

	mt7925_mcu_get_chan_mib_info(phy);

	mt76_connac_power_save_sched(mphy, &dev->pm);

out:
	/* cc_active is sourced from the FW busy/idle counters above, so
	 * neutralise the host-clock contribution the framework is about to
	 * add in mt76_update_survey_active_time(): re-base survey_time to now
	 * so its delta is ~0. This must happen on every call (including the
	 * pm_wake failure path) or the host clock would otherwise charge the
	 * whole suspend/off-channel gap to cc_active.
	 */
	mphy->survey_time = ktime_get_boottime();
}
EXPORT_SYMBOL_GPL(mt7925_update_channel);

/* mt7925_survey_switch_channel - re-target op-channel survey accounting.
 *
 * mt7925 is firmware/chanctx managed and never goes through
 * __mt76_set_channel(), so phy->chan_state stays pinned to its init default
 * and the periodic mac_work survey (both cc_active time and the FW-MIB airtime
 * delta) is charged to the wrong channel. Call this when the operating channel
 * is (re)assigned so that:
 *   1) the airtime accrued so far is settled into the old channel;
 *   2) chan_state/chandef are re-pointed to the new operating channel;
 *   3) the FW-MIB snapshot (state_ts) is re-based to the current counters so
 *      the first delta on the new channel is measured from now, not
 *      underflowed.
 */
void mt7925_survey_switch_channel(struct mt792x_phy *phy,
				  struct ieee80211_channel *chan)
{
	enum {
		IDX_TX_TIME,
		IDX_RX_TIME,
		IDX_OBSS_TIME,
		IDX_NON_WIFI_TIME,
		IDX_CHANNEL_IDLE,
		IDX_NUM
	};
	static const u32 counters[IDX_NUM] = {
		[IDX_TX_TIME]       = UNI_CMD_MIB_CNT_TX_DUR_CNT,
		[IDX_RX_TIME]       = UNI_CMD_MIB_CNT_RX_DUR_CNT,
		[IDX_OBSS_TIME]     = UNI_CMD_RMAC_CNT_OBSS_AIRTIME,
		[IDX_NON_WIFI_TIME] = UNI_CMD_RMAC_CNT_NONWIFI_AIRTIME,
		[IDX_CHANNEL_IDLE]  = UNI_CMD_MIB_CNT_CHANNEL_IDLE,
	};
	struct mt76_phy *mphy = phy->mt76;
	struct mt76_channel_state *state_ts = &phy->state_ts;
	struct mt76_channel_state *new_state;
	u64 val[IDX_NUM];

	if (!chan)
		return;

	new_state = mt76_channel_state(mphy, chan);
	if (new_state == mphy->chan_state)
		return;	/* same channel, nothing to switch */

	/* 1) settle the old channel with airtime accrued up to now */
	if (mphy->chan_state)
		mt76_update_survey(mphy);

	/* 2) re-target accounting to the new operating channel */
	mphy->chan_state = new_state;
	mphy->chandef.chan = chan;

	/* drop any stale airtime left on this channel from a previous session
	 * so cc_active/cc_busy start fresh for this association (mt7925 never
	 * clears per-channel state via __mt76_set_channel()).
	 */
	memset(new_state, 0, sizeof(*new_state));

	/* 3) re-base the FW-MIB snapshot so the next delta starts from now.
	 * active = busy + idle (see mt7925_mcu_get_chan_mib_info()).
	 */
	if (!mt7925_mcu_get_mib_info(phy->dev, mphy->band_idx,
				     counters, IDX_NUM, val)) {
		u64 busy = val[IDX_TX_TIME] + val[IDX_RX_TIME] +
			   val[IDX_OBSS_TIME] + val[IDX_NON_WIFI_TIME];

		state_ts->cc_tx     = val[IDX_TX_TIME];
		state_ts->cc_bss_rx = val[IDX_RX_TIME];
		state_ts->cc_rx     = val[IDX_RX_TIME] + val[IDX_OBSS_TIME];
		state_ts->cc_busy   = busy;
		state_ts->cc_active = busy + val[IDX_CHANNEL_IDLE];
	}

	/* reset the host-clock reference so the framework's
	 * mt76_update_survey_active_time() does not charge the switch gap
	 * to cc_active (which is now FW-sourced).
	 */
	mphy->survey_time = ktime_get_boottime();
}
EXPORT_SYMBOL_GPL(mt7925_survey_switch_channel);

/* Map a firmware scan-done channel entry (band + channel number) back to the
 * corresponding ieee80211_channel. The firmware band uses CMD_BAND_* encoding
 * (1=2G, 2=5G, 3=6G).
 *
 * For 2G/5G, the reported number is the real channel number (== hw_value).
 * For 6G, the firmware reports an internal channel id produced by
 * rlmUtilGetChnlId(): chnl_id = ((real_ch - 1) >> 2) + CHNL_NUM_BASE_6G, where
 * CHNL_NUM_BASE_6G is 181. We invert it back to the real 6G channel number
 * (1, 5, 9, ... == hw_value) before looking it up.
 */
/* firmware CMD_BAND_* encoding used in scan-done per-channel entries */
enum mt7925_fw_cmd_band {
	MT7925_FW_CMD_BAND_2G = 1,
	MT7925_FW_CMD_BAND_5G = 2,
	MT7925_FW_CMD_BAND_6G = 3,
};

/* firmware rlmUtilGetChnlId() 6G base (CHNL_NUM_BASE_6G) */
#define MT7925_FW_CHNL_NUM_BASE_6G	181

/* invert rlmUtilGetChnlId() 6G encoding: chnl_id -> real 6G channel number */
#define MT7925_FW_6G_CHNL_ID_TO_NUM(_id) \
	((((_id) - MT7925_FW_CHNL_NUM_BASE_6G) << 2) + 1)

static struct ieee80211_channel *
mt7925_scan_survey_get_chan(struct mt76_phy *mphy, u8 fw_band, u8 chan_num)
{
	struct mt76_sband *msband;
	int i;

	switch (fw_band) {
	case MT7925_FW_CMD_BAND_2G:
		msband = &mphy->sband_2g;
		break;
	case MT7925_FW_CMD_BAND_5G:
		msband = &mphy->sband_5g;
		break;
	case MT7925_FW_CMD_BAND_6G:
		msband = &mphy->sband_6g;
		if (chan_num >= MT7925_FW_CHNL_NUM_BASE_6G)
			chan_num = MT7925_FW_6G_CHNL_ID_TO_NUM(chan_num);
		break;
	default:
		return NULL;
	}

	for (i = 0; i < msband->sband.n_channels; i++) {
		if (msband->sband.channels[i].hw_value == chan_num)
			return &msband->sband.channels[i];
	}

	return NULL;
}

/* mt7925_scan_update_survey - fold per-channel scan airtime into survey state.
 *
 * The scan-done CHNLINFO event carries a per-channel array. When the firmware
 * is built with the Ch-Survey extension, each entry also reports the airtime
 * (tx/rx/busy/active, unit: us) accumulated while scanning that channel. We
 * accumulate those deltas into each channel's mt76_channel_state so that
 * "iw survey dump" shows non-zero airtime for scanned channels, not only the
 * connected home channel.
 *
 * @tlv_len is the total CHNLINFO TLV payload length (after the tlv header),
 * used to (a) detect whether the airtime extension is present from the entry
 * stride and (b) bound the array walk safely.
 */
void mt7925_scan_update_survey(struct mt792x_phy *phy,
			       struct mt7925_mcu_scan_chinfo_event *evt,
			       int tlv_len)
{
	struct mt76_phy *mphy = phy->mt76;
	struct mt76_dev *dev = mphy->dev;
	size_t hdr_len = sizeof(*evt);
	size_t stride, avail;
	const u8 *p;
	int i;

	if (tlv_len <= (int)hdr_len || !evt->nr_chan)
		return;

	avail = (size_t)tlv_len - hdr_len;

	/* The airtime extension is only present when each entry is at least as
	 * large as the extended layout. Older firmware sends only the base
	 * entry and thus reports no airtime; nothing to accumulate then.
	 */
	stride = avail / evt->nr_chan;
	if (stride < sizeof(struct mt7925_mcu_scan_chinfo_survey))
		return;

	p = evt->chan_info;

	spin_lock_bh(&dev->cc_lock);
	for (i = 0; i < evt->nr_chan; i++, p += stride) {
		const struct mt7925_mcu_scan_chinfo_survey *ci;
		struct ieee80211_channel *chan;
		struct mt76_channel_state *state;

		ci = (const void *)p;

		/* ensure the full extended entry is within the payload */
		if ((size_t)((i + 1) * stride) > avail)
			break;

		chan = mt7925_scan_survey_get_chan(mphy, ci->band,
						   ci->base.channel_num);
		if (!chan)
			continue;

		state = mt76_channel_state(mphy, chan);
		state->cc_tx     += le32_to_cpu(ci->tx_time_us);
		state->cc_rx     += le32_to_cpu(ci->rx_time_us);
		state->cc_busy   += le32_to_cpu(ci->busy_time_us);
		state->cc_active += le32_to_cpu(ci->active_time_us);
	}
	spin_unlock_bh(&dev->cc_lock);
}
EXPORT_SYMBOL_GPL(mt7925_scan_update_survey);

/**
 * mt7925_mcu_get_link_quality - query RSSI and TX link speed for a band
 * @dev:	device
 * @band_idx:	band/BSS index (0..3)
 * @rssi:	out, moving-average beacon RSSI in dBm (may be NULL)
 * @tx_link_speed_kbps: out, TX rate in kbit/s (may be NULL)
 *
 * Return: 0 on success, -ENOENT if the band's link quality is not ready.
 *
 * Only RSSI and TX rate come from firmware here; for RX rate read wcid->rate.
 */
int mt7925_mcu_get_link_quality(struct mt792x_dev *dev, u8 band_idx,
				s8 *rssi, u32 *tx_link_speed_kbps)
{
	int ret;
	struct mt7925_lq_event *event;
	struct mt7925_link_quality *lq;
	struct sk_buff *skb;
	struct mt7925_lq_req req = {
		.tag = cpu_to_le16(UNI_CMD_ID_STATISTICS_LINK_QUALITY),
		.len = cpu_to_le16(sizeof(req) - sizeof(req.rsv)),
	};

	if (band_idx >= MT7925_LQ_BAND_NUM)
		return -EINVAL;

	ret = mt76_mcu_send_and_get_msg(&dev->mt76,
					MCU_UNI_QUERY(GET_STAT_INFO), &req,
					sizeof(req), true, &skb);
	if (ret)
		return ret;

	if (skb->len < sizeof(*event)) {
		ret = -EMSGSIZE;
		goto out;
	}

	event = (struct mt7925_lq_event *)skb->data;

	if (le16_to_cpu(event->tag) != UNI_CMD_ID_STATISTICS_LINK_QUALITY) {
		ret = -EPROTO;
		goto out;
	}

	lq = &event->lq[band_idx];
	if (!lq->is_ready) {
		ret = -ENOENT;
		goto out;
	}

	if (rssi)
		*rssi = lq->rssi;

	/* firmware reports TX rate in 500 Kb/s units -> kbit/s */
	if (tx_link_speed_kbps)
		*tx_link_speed_kbps = le16_to_cpu(lq->link_speed) * 500;

	ret = 0;

out:
	dev_kfree_skb(skb);

	return ret;
}
