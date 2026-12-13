/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _BITLAND_MIFS_WMI_H_
#define _BITLAND_MIFS_WMI_H_

#include <linux/types.h>

struct device;
struct notifier_block;

enum bitland_notifier_actions {
	BITLAND_NOTIFY_KBD_BRIGHTNESS,
	BITLAND_NOTIFY_PLATFORM_PROFILE,
	BITLAND_NOTIFY_PLATFORM_PROFILE_CYCLE,
	BITLAND_NOTIFY_HWMON,
};

struct bitland_fan_notify_data {
	int channel; /* 0 = CPU, 1 = GPU */
	u16 speed;
};

int devm_bitland_mifs_register_notifier(struct device *dev, struct notifier_block *nb);

#endif
