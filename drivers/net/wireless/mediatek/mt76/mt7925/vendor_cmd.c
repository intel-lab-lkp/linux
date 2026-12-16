// SPDX-License-Identifier: BSD-3-Clause-Clear
/* Copyright (C) 2026 MediaTek Inc. */

#include <net/netlink.h>
#include <net/mac80211.h>

#include "../mt76.h"
#include "mt7925.h"
#include "mcu.h"
#include "vendor_cmd.h"

static const struct nla_policy
mt7925_ant_sar_policy[NUM_MT7925_VENDOR_ATTR_ANT_SAR] = {
	[MT7925_VENDOR_ATTR_ANT_SAR_ENTRY] = { .type = NLA_NESTED },
};

static const struct nla_policy
mt7925_ant_sar_entry_policy[NUM_MT7925_VENDOR_ATTR_ANT_SAR_ENTRY] = {
	[MT7925_VENDOR_ATTR_ANT_SAR_ENTRY_ANT_IDX] = { .type = NLA_U8 },
	[MT7925_VENDOR_ATTR_ANT_SAR_ENTRY_LIMITS]  = {
		.type = NLA_BINARY,
		.len  = MT76_SAR_BAND_GRP_NUM,
	},
};

static int
mt7925_vendor_set_ant_sar(struct wiphy *wiphy, struct wireless_dev *wdev,
			  const void *data, int data_len)
{
	struct ieee80211_hw *hw = wiphy_to_ieee80211_hw(wiphy);
	struct mt792x_dev *dev = mt792x_hw_dev(hw);
	struct mt76_phy *mphy = hw->priv;
	const struct cfg80211_sar_capa *capa = wiphy->sar_capa;
	struct nlattr *entry, *tb[NUM_MT7925_VENDOR_ATTR_ANT_SAR_ENTRY];
	u8 ant_seen = 0;
	int rem, err, i;

	if (!is_mt7928(&dev->mt76))
		return -EOPNOTSUPP;

	if (!capa)
		return -EOPNOTSUPP;

	if (!data)
		return -EINVAL;

	mt792x_mutex_acquire(dev);

	/* Reset per-antenna state so a repeated command fully replaces the
	 * previous limits rather than accumulating stale values for band
	 * groups not present in the new call.
	 */
	for (i = 0; i < capa->num_freq_ranges && i < MT76_SAR_BAND_GRP_NUM; i++) {
		mphy->frp[i].has_per_ant = false;
		memset(mphy->frp[i].power_ant, 0, sizeof(mphy->frp[i].power_ant));
	}

	/*
	 * VENDOR_DATA carries one ENTRY attr per antenna and a single command
	 * must describe ALL antennas: the firmware overwrites every antenna's
	 * limits atomically on each command, so a partial update would leave
	 * the un-described antennas with stale/garbage values.  nla_parse()
	 * would overwrite duplicates, so iterate the raw stream instead.
	 */
	nla_for_each_attr(entry, (void *)data, data_len, rem) {
		const s8 *limits;
		u8 ant_idx;

		if (nla_type(entry) != MT7925_VENDOR_ATTR_ANT_SAR_ENTRY)
			continue;

		err = nla_parse_nested(tb, MAX_MT7925_VENDOR_ATTR_ANT_SAR_ENTRY,
				       entry, mt7925_ant_sar_entry_policy,
				       NULL);
		if (err)
			goto out;

		if (!tb[MT7925_VENDOR_ATTR_ANT_SAR_ENTRY_ANT_IDX] ||
		    !tb[MT7925_VENDOR_ATTR_ANT_SAR_ENTRY_LIMITS]) {
			err = -EINVAL;
			goto out;
		}

		ant_idx = nla_get_u8(tb[MT7925_VENDOR_ATTR_ANT_SAR_ENTRY_ANT_IDX]);
		if (ant_idx >= MT76_SAR_ANT_NUM) {
			err = -EINVAL;
			goto out;
		}

		if (nla_len(tb[MT7925_VENDOR_ATTR_ANT_SAR_ENTRY_LIMITS]) !=
		    MT76_SAR_BAND_GRP_NUM) {
			err = -EINVAL;
			goto out;
		}
		limits = nla_data(tb[MT7925_VENDOR_ATTR_ANT_SAR_ENTRY_LIMITS]);

		for (i = 0; i < capa->num_freq_ranges && i < MT76_SAR_BAND_GRP_NUM; i++) {
			mphy->frp[i].range = &capa->freq_ranges[i];
			mphy->frp[i].power_ant[ant_idx] = limits[i];
		}
		ant_seen |= BIT(ant_idx);
	}

	/* Every antenna must be described so the atomic firmware update never
	 * pushes a stale value for an antenna omitted from this command.
	 */
	if (ant_seen != GENMASK(MT76_SAR_ANT_NUM - 1, 0)) {
		err = -EINVAL;
		goto out;
	}

	/* All antennas present -> mark populated ranges as per-antenna. */
	for (i = 0; i < capa->num_freq_ranges && i < MT76_SAR_BAND_GRP_NUM; i++) {
		if (mphy->frp[i].range)
			mphy->frp[i].has_per_ant = true;
	}

	err = mt7925_mcu_send_ant_sar(mphy);

out:
	mt792x_mutex_release(dev);
	return err;
}

static const struct wiphy_vendor_command mt7925_vendor_commands[] = {
	{
		.info = {
			.vendor_id = MTK_OUI,
			.subcmd    = MTK_VENDOR_SUBCMD_ANT_SAR,
		},
		.flags   = WIPHY_VENDOR_CMD_NEED_WDEV |
			   WIPHY_VENDOR_CMD_NEED_RUNNING,
		.doit    = mt7925_vendor_set_ant_sar,
		.policy  = mt7925_ant_sar_policy,
		.maxattr = MAX_MT7925_VENDOR_ATTR_ANT_SAR,
	},
};

void mt7925_init_vendor_cmd(struct wiphy *wiphy)
{
	wiphy->vendor_commands   = mt7925_vendor_commands;
	wiphy->n_vendor_commands = ARRAY_SIZE(mt7925_vendor_commands);
}
