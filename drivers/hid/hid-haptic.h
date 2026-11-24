/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 *  HID Haptic support for Linux
 *
 *  Copyright (c) 2021 Angela Czubak <acz@semihalf.com>
 */

#include <linux/container_of.h>
#include <linux/err.h>
#include <linux/hid.h>

#include "hid-plugin.h"

#define HID_HAPTIC_ORDINAL_WAVEFORMNONE 1
#define HID_HAPTIC_ORDINAL_WAVEFORMSTOP 2

#define HID_HAPTIC_MODE_DEVICE 0
#define HID_HAPTIC_MODE_HOST 1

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
	struct hid_haptic_effect *effect;
	struct hid_haptic_effect stop_effect;

	struct hid_plugin_haptic *self_plugin;
};

struct hid_plugin_haptic {
	struct hid_plugin hp;
	int (*init)(struct hid_device *hdev, struct hid_haptic_device *haptic,
		    struct input_dev *dev);
};

#if IS_ENABLED(CONFIG_HID_HAPTIC)
static inline struct hid_haptic_device *hid_haptic_alloc(struct hid_device *hdev)
{
	struct hid_haptic_device *haptic;

	haptic = kzalloc_obj(struct hid_haptic_device);
	if (haptic)
		haptic->hdev = hdev;

	return haptic;
}

static inline bool hid_haptic_connected_to_input(struct hid_haptic_device *haptic,
						 struct input_dev *input)
{
	return haptic->input_dev == input;
}

static inline void hid_haptic_feature_mapping(struct hid_device *hdev,
					      struct hid_haptic_device *haptic,
					      struct hid_field *field, struct hid_usage *usage)
{
	u16 usage_hid;

	if (usage->hid == HID_HP_AUTOTRIGGER) {
		if (usage->usage_index >= field->report_count) {
			dev_err(&hdev->dev, "HID_HP_AUTOTRIGGER out of range\n");
			return;
		}

		haptic->auto_trigger_report = field->report;
	} else if ((usage->hid & HID_USAGE_PAGE) == HID_UP_ORDINAL) {
		usage_hid = usage->hid & HID_USAGE;
		switch (field->logical) {
		case HID_HP_WAVEFORMLIST:
			if (usage_hid > haptic->max_waveform_id)
				haptic->max_waveform_id = usage_hid;
			break;
		case HID_HP_DURATIONLIST:
			if (usage_hid > haptic->max_duration_id)
				haptic->max_duration_id = usage_hid;
			break;
		default:
			break;
		}
	}
}

static inline void hid_haptic_check_pressure_unit(struct hid_haptic_device *haptic,
						  struct hid_input *hi, struct hid_field *field)
{
	if (hi->application != HID_DG_TOUCHPAD)
		return;

	if (IS_ERR(haptic->input_dev))
		return;

	if (field->unit != HID_UNIT_GRAM && field->unit != HID_UNIT_NEWTON)
		goto reject;

	if (!haptic->input_dev) {
		haptic->input_dev = hi->input;
		haptic->pressure_field = field;
		haptic->force_resolution = input_abs_get_res(hi->input, ABS_MT_PRESSURE);
		return;
	}

	if (hid_haptic_connected_to_input(haptic, hi->input) &&
	    haptic->pressure_field->unit == field->unit &&
	    haptic->pressure_field->logical_minimum == field->logical_minimum &&
	    haptic->pressure_field->physical_minimum == field->physical_minimum &&
	    haptic->force_resolution == input_abs_get_res(hi->input, ABS_MT_PRESSURE))
		return;

reject:
	/*
	 * Reject if:
	 * - there are multiple input devices with pressure sensors
	 * - there is any touchpad application with a non-force unit
	 * - pressure annotations mismatch among HID_DG_TIPPRESSURE usages
	 */
	haptic->input_dev = ERR_PTR(-EPROTO);
}

static inline int hid_haptic_input_mapping(struct hid_device *hdev,
					   struct hid_haptic_device *haptic, struct hid_input *hi,
					   struct hid_field *field, struct hid_usage *usage,
					   unsigned long **bit, int *max)
{
	if (usage->hid == HID_HP_MANUALTRIGGER) {
		haptic->manual_trigger_report = field->report;
		/* we don't really want to map these fields */
		return -1;
	}
	return 0;
}

static inline int hid_haptic_init(struct hid_device *hdev, struct hid_haptic_device *haptic,
				  struct input_dev *dev)
{
	struct hid_plugin_haptic *self_plugin;
	struct hid_plugin *plugin;

	plugin = hid_plugin_get(HID_PLUGIN_HAPTIC);
	if (IS_ERR(plugin))
		return PTR_ERR(plugin);

	self_plugin = container_of(plugin, struct hid_plugin_haptic, hp);

	haptic->self_plugin = self_plugin;

	return self_plugin->init(hdev, haptic, dev);
}

static inline bool hid_haptic_input_configured(struct hid_device *hdev,
					       struct hid_haptic_device *haptic,
					       struct hid_input *hi)
{
	if (IS_ERR_OR_NULL(haptic->input_dev) ||
	    !hid_haptic_connected_to_input(haptic, hi->input) ||
	    !haptic->auto_trigger_report || !haptic->manual_trigger_report)
		return false;

	__set_bit(INPUT_PROP_PRESSUREPAD, hi->input->propbit);

	return hid_haptic_init(hdev, haptic, hi->input) == 0;
}

static inline void hid_haptic_pressure_reset(struct hid_haptic_device *haptic)
{
	haptic->pressure_sum = 0;
}

static inline void hid_haptic_pressure_increase(struct hid_haptic_device *haptic,
						__s32 pressure)
{
	haptic->pressure_sum += pressure;
}
#else
static inline struct hid_haptic_device *hid_haptic_alloc(struct hid_device *hdev)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static inline bool hid_haptic_connected_to_input(struct hid_haptic_device *haptic,
						 struct input_dev *input)
{
	return false;
}

static inline
void hid_haptic_feature_mapping(struct hid_device *hdev,
				struct hid_haptic_device *haptic,
				struct hid_field *field, struct hid_usage
				*usage)
{}
static inline
void hid_haptic_check_pressure_unit(struct hid_haptic_device *haptic,
				    struct hid_input *hi, struct hid_field *field)
{}
static inline
int hid_haptic_input_mapping(struct hid_device *hdev,
			     struct hid_haptic_device *haptic,
			     struct hid_input *hi,
			     struct hid_field *field, struct hid_usage *usage,
			     unsigned long **bit, int *max)
{
	return 0;
}
static inline
bool hid_haptic_input_configured(struct hid_device *hdev,
				 struct hid_haptic_device *haptic, struct hid_input *hi)
{
	return false;
}
static inline
int hid_haptic_init(struct hid_device *hdev, struct hid_haptic_device *haptic,
		    struct input_dev *dev)
{
	return 0;
}
static inline
void hid_haptic_pressure_reset(struct hid_haptic_device *haptic) {}
static inline
void hid_haptic_pressure_increase(struct hid_haptic_device *haptic,
				  __s32 pressure)
{}
#endif
