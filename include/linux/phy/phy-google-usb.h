/* SPDX-License-Identifier: GPL-2.0 */
/*
 * phy-google-usb.h - Google USB PHY interface for the Tensor DWC3 glue
 *
 * Copyright (C) 2026, Google LLC
 */

#ifndef __PHY_GOOGLE_USB_H
#define __PHY_GOOGLE_USB_H

#include <linux/errno.h>
#include <linux/types.h>

struct phy;

#if IS_ENABLED(CONFIG_PHY_GOOGLE_USB)
int google_usb3_phy_set_ss_rxdet_disable_override(struct phy *phy, bool ovrd_en);
int google_usb3_phy_mplla_force_off(struct phy *phy);
int google_usb3_phy_mplla_override_release(struct phy *phy);
#else
static inline int google_usb3_phy_set_ss_rxdet_disable_override(struct phy *phy,
								bool ovrd_en)
{
	return -EOPNOTSUPP;
}

static inline int google_usb3_phy_mplla_force_off(struct phy *phy)
{
	return -EOPNOTSUPP;
}

static inline int google_usb3_phy_mplla_override_release(struct phy *phy)
{
	return -EOPNOTSUPP;
}
#endif

#endif /* __PHY_GOOGLE_USB_H */
