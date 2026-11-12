/* SPDX-License-Identifier: ISC */
/*
 * Copyright (c) 2010 Broadcom Corporation
 */

#ifndef _BRCMU_BAND_H_
#define _BRCMU_BAND_H_

#include <net/cfg80211.h>

#define BRCMU_NUM_2GHZ_CHANNELS		14
#define BRCMU_NUM_5GHZ_CHANNELS		24
#define BRCMU_NUM_LEGACY_RATES		12

/*
 * Starting index for 5G rates in the
 * legacy rate table.
 */
#define BRCMS_LEGACY_5G_RATE_OFFSET	4

/* Drivers register copies of these, as cfg80211 updates their flags. */
extern const struct ieee80211_channel brcmu_2ghz_chantable[BRCMU_NUM_2GHZ_CHANNELS];
extern const struct ieee80211_channel brcmu_5ghz_nphy_chantable[BRCMU_NUM_5GHZ_CHANNELS];
extern const struct ieee80211_rate brcmu_legacy_ratetable[BRCMU_NUM_LEGACY_RATES];

#endif /* _BRCMU_BAND_H_ */
