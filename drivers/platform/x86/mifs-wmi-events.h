/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _MIFS_WMI_EVENTS_H_
#define _MIFS_WMI_EVENTS_H_

#include <linux/types.h>

struct device;
struct notifier_block;

enum mifs_wmi_action {
	MIFS_WMI_KBD_BRIGHTNESS,
	MIFS_WMI_PROFILE_CHANGED,
	MIFS_WMI_PROFILE_CYCLE,
	MIFS_WMI_FAN_SPEED,
};

struct mifs_wmi_fan_data {
	int channel; /* 0 = CPU, 1 = GPU */
	u16 speed;
};

int devm_mifs_wmi_register_notifier(struct device *dev, struct notifier_block *nb);

#endif
