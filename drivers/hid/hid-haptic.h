/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 *  HID Haptic support for Linux
 *
 *  Copyright (c) 2021 Angela Czubak <acz@semihalf.com>
 */

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/container_of.h>
#include <linux/err.h>
#include <linux/hid.h>

#include "hid-plugin.h"

#define HID_HAPTIC_ORDINAL_WAVEFORMNONE 1
#define HID_HAPTIC_ORDINAL_WAVEFORMSTOP 2

#define HID_HAPTIC_MODE_DEVICE 0
#define HID_HAPTIC_MODE_HOST 1

#define HID_HAPTIC_QUIRK_NO_RETRIGGER	BIT(0)

struct hid_haptic_effect {
	u8 *report_buf;
	struct input_dev *input_dev;
	struct work_struct work;
	struct list_head control;
	struct mutex control_mutex;
};

struct hid_haptic_effect_node {
	struct list_head node;
	struct file *file;
};

struct hid_haptic_device {
	struct input_dev *input_dev;
	struct hid_device *hdev;
	struct hid_report *waveform_list_report;
	struct hid_report *duration_list_report;
	struct hid_report *auto_trigger_report;
	struct mutex auto_trigger_mutex;
	struct workqueue_struct *wq;
	struct hid_report *manual_trigger_report;
	struct hid_field *pressure_field;
	struct mutex manual_trigger_mutex;
	size_t manual_trigger_report_len;
	int pressed_state;
	s32 pressure_sum;
	s32 force_resolution;
	u32 mode;
	u32 default_auto_trigger;
	u32 vendor_page;
	u32 vendor_id;
	u32 max_waveform_id;
	u32 max_duration_id;
	u16 *hid_usage_map;
	u32 *duration_map;
	u16 press_ordinal;
	u16 release_ordinal;

	u32 quirks;

	struct hid_haptic_effect *effect;
	struct hid_haptic_effect stop_effect;

	const struct hid_plugin_haptic *plugin;
};

struct hid_plugin_haptic {
	struct hid_plugin hp;
	void (*feature_mapping)(struct hid_device *hdev, struct hid_haptic_device *haptic,
				struct hid_field *field, struct hid_usage *usage);
	bool (*check_pressure_unit)(struct hid_haptic_device *haptic,
				    struct hid_input *hi, struct hid_field *field);
	int (*input_configured)(struct hid_device *hdev, struct hid_haptic_device *haptic,
				struct hid_input *hi);
};

static inline struct hid_haptic_device *hid_plugin_to_haptic(struct hid_device *hdev)
{
	return hid_plugin_to_priv(hdev, HID_PLUGIN_HAPTIC);
}

static inline bool hid_haptic_connected_to_input(struct hid_device *hdev, struct input_dev *input)
{
	struct hid_haptic_device *haptic = hid_plugin_to_haptic(hdev);

	if (IS_ERR_OR_NULL(haptic))
		return false;

	if (!input)
		return !IS_ERR_OR_NULL(haptic->input_dev);

	return haptic->input_dev == input;
}

static inline struct hid_haptic_device *hid_haptic_connect(struct hid_device *hdev)
{
	return hid_plugin_connect(hdev, HID_PLUGIN_HAPTIC);
}

static inline void hid_haptic_disconnect(struct hid_device *hdev)
{
	hid_plugin_disconnect(hdev, HID_PLUGIN_HAPTIC);
}

static inline void hid_haptic_feature_mapping(struct hid_device *hdev, struct hid_field *field,
					      struct hid_usage *usage)
{
	struct hid_haptic_device *haptic;

	if ((field->logical & HID_USAGE_PAGE) != HID_UP_HAPTIC &&
	    (usage->hid & HID_USAGE_PAGE) != HID_UP_HAPTIC)
		return;

	haptic = hid_plugin_to_haptic(hdev);
	if (unlikely(!haptic))
		haptic = hid_haptic_connect(hdev);
	if (IS_ERR(haptic))
		return;

	haptic->plugin->feature_mapping(hdev, haptic, field, usage);
}

static inline bool hid_haptic_check_pressure_unit(struct hid_device *hdev, struct hid_input *hi,
						  struct hid_field *field)
{
	struct hid_haptic_device *haptic = hid_plugin_to_haptic(hdev);

	if (IS_ERR_OR_NULL(haptic))
		return false;

	return haptic->plugin->check_pressure_unit(haptic, hi, field);
}

static inline int hid_haptic_input_mapping(struct hid_device *hdev, struct hid_input *hi,
					   struct hid_field *field, struct hid_usage *usage,
					   unsigned long **bit, int *max)
{
	struct hid_haptic_device *haptic = hid_plugin_to_haptic(hdev);

	if (IS_ERR_OR_NULL(haptic))
		return 0;

	if (usage->hid == HID_HP_MANUALTRIGGER) {
		haptic->manual_trigger_report = field->report;
		/* we don't really want to map these fields */
		return -1;
	}

	return 0;
}

static inline int hid_haptic_input_configured(struct hid_device *hdev, struct hid_input *hi)
{
	struct hid_haptic_device *haptic = hid_plugin_to_haptic(hdev);
	int ret;

	if (IS_ERR_OR_NULL(haptic))
		return -EOPNOTSUPP;

	ret = haptic->plugin->input_configured(hdev, haptic, hi);
	if (ret < 0)
		hid_haptic_disconnect(hdev);

	return ret;
}

static inline void hid_haptic_pressure_reset(struct hid_device *hdev)
{
	struct hid_haptic_device *haptic = hid_plugin_to_haptic(hdev);

	if (IS_ERR_OR_NULL(haptic))
		return;

	haptic->pressure_sum = 0;
}

static inline void hid_haptic_pressure_increase(struct hid_device *hdev, __s32 pressure)
{
	struct hid_haptic_device *haptic = hid_plugin_to_haptic(hdev);

	if (IS_ERR_OR_NULL(haptic))
		return;

	haptic->pressure_sum += pressure;
}
