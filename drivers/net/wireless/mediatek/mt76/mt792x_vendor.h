/* SPDX-License-Identifier: ISC */
/* Copyright (C) 2026 MediaTek Inc. */

#ifndef __MT792X_VENDOR_H
#define __MT792X_VENDOR_H

/* MediaTek nl80211 vendor OUI (24-bit OUI placed in the low 24 bits).
 * This is the value advertised to user space (e.g. wpa_supplicant's
 * wiphy_info_handler) via NL80211_ATTR_VENDOR_DATA in the GET_WIPHY reply.
 */
#define MTK_NL80211_VENDOR_ID		0x000ce7

/* vendor sub-commands (defined by the vendor) */
enum mtk_nl80211_vendor_subcmds {
	MTK_NL80211_VENDOR_SUBCMD_UNSPEC	= 0,
	MTK_NL80211_VENDOR_SUBCMD_GET_CHIP_INFO	= 1,
};

/* vendor event indexes (used by cfg80211_vendor_event*) */
enum mtk_nl80211_vendor_events {
	MTK_NL80211_VENDOR_EVENT_CHIP_INFO	= 0,
};

/* attributes carried in the GET_CHIP_INFO vendor command reply */
enum mtk_vendor_attr_chip_info {
	MTK_VENDOR_ATTR_CHIP_INFO_INVALID	= 0,
	MTK_VENDOR_ATTR_CHIP_INFO_ID		= 1,
	MTK_VENDOR_ATTR_CHIP_INFO_OUI		= 2,

	/* keep last */
	__MTK_VENDOR_ATTR_CHIP_INFO_MAX,
	MTK_VENDOR_ATTR_CHIP_INFO_MAX =
		__MTK_VENDOR_ATTR_CHIP_INFO_MAX - 1,
};

#endif /* __MT792X_VENDOR_H */
