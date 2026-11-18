// SPDX-License-Identifier: ISC
/* Copyright (C) 2026 MediaTek Inc. */

#include <linux/module.h>
#include <net/netlink.h>
#include <net/cfg80211.h>

#include "mt792x.h"
#include "mt792x_vendor.h"

static const struct nla_policy
mtk_vendor_chip_info_policy[MTK_VENDOR_ATTR_CHIP_INFO_MAX + 1] = {
	[MTK_VENDOR_ATTR_CHIP_INFO_ID]  = { .type = NLA_U32 },
	[MTK_VENDOR_ATTR_CHIP_INFO_OUI] = { .type = NLA_U32 },
};

static int
mt792x_vendor_get_chip_info(struct wiphy *wiphy, struct wireless_dev *wdev,
			    const void *data, int data_len)
{
	struct ieee80211_hw *hw = wiphy_to_ieee80211_hw(wiphy);
	struct mt792x_phy *phy = mt792x_hw_phy(hw);
	struct sk_buff *skb;

	/* reply payload: two u32 attributes */
	skb = cfg80211_vendor_cmd_alloc_reply_skb(wiphy,
						  2 * (nla_total_size(sizeof(u32))));
	if (!skb)
		return -ENOMEM;

	if (nla_put_u32(skb, MTK_VENDOR_ATTR_CHIP_INFO_ID,
			phy->dev->mt76.rev) ||
	    nla_put_u32(skb, MTK_VENDOR_ATTR_CHIP_INFO_OUI,
			MTK_NL80211_VENDOR_ID)) {
		kfree_skb(skb);
		return -ENOBUFS;
	}

	return cfg80211_vendor_cmd_reply(skb);
}

static const struct wiphy_vendor_command mt792x_vendor_commands[] = {
	{
		.info = {
			.vendor_id = MTK_NL80211_VENDOR_ID,
			.subcmd    = MTK_NL80211_VENDOR_SUBCMD_GET_CHIP_INFO,
		},
		.flags = WIPHY_VENDOR_CMD_NEED_WDEV |
			 WIPHY_VENDOR_CMD_NEED_NETDEV,
		.doit    = mt792x_vendor_get_chip_info,
		.policy  = mtk_vendor_chip_info_policy,
		.maxattr = MTK_VENDOR_ATTR_CHIP_INFO_MAX,
	},
};

static const struct nl80211_vendor_cmd_info mt792x_vendor_events[] = {
	[MTK_NL80211_VENDOR_EVENT_CHIP_INFO] = {
		.vendor_id = MTK_NL80211_VENDOR_ID,
		.subcmd    = MTK_NL80211_VENDOR_SUBCMD_GET_CHIP_INFO,
	},
};

void mt792x_vendor_register(struct ieee80211_hw *hw)
{
	struct wiphy *wiphy = hw->wiphy;

	wiphy->vendor_commands   = mt792x_vendor_commands;
	wiphy->n_vendor_commands = ARRAY_SIZE(mt792x_vendor_commands);
	wiphy->vendor_events     = mt792x_vendor_events;
	wiphy->n_vendor_events   = ARRAY_SIZE(mt792x_vendor_events);

	dev_info(wiphy->dev.parent,
		 "mt792x: registered %u vendor cmd(s), OUI=0x%06x\n",
		 wiphy->n_vendor_commands, MTK_NL80211_VENDOR_ID);
}
EXPORT_SYMBOL_GPL(mt792x_vendor_register);
