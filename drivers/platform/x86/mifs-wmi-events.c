// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MIFS WMI events
 *
 * Copyright (C) 2026 Mingyou Chen <qby140326@gmail.com>
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/input-event-codes.h>
#include <linux/input.h>
#include <linux/input/sparse-keymap.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/wmi.h>

#include "mifs-wmi-events.h"

#define MIFS_WMI_EVENT_GUID	"46C93E13-EE9B-4262-8488-563BCA757FEF"
#define AI_KEY_VALUE_MASK	BIT(8)

enum mifs_wmi_event_id {
	WMI_EVENT_SWITCHVIDEOMODE	= 1,
	WMI_EVENT_SELECTIVE_SCREENSHOT	= 2,
	WMI_EVENT_ALL_APPLICATIONS	= 3,
	WMI_EVENT_AIRPLANE_MODE		= 4,
	WMI_EVENT_KBD_BRIGHTNESS	= 5,
	WMI_EVENT_TOUCHPAD_STATE	= 6,
	WMI_EVENT_FNLOCK_STATE		= 7,
	WMI_EVENT_KBD_MODE		= 8,
	WMI_EVENT_CAPSLOCK_STATE	= 9,
	WMI_EVENT_CALCULATOR_START	= 11,
	WMI_EVENT_BROWSER_START		= 12,
	WMI_EVENT_NUMLOCK_STATE		= 13,
	WMI_EVENT_SCROLLLOCK_STATE	= 14,
	WMI_EVENT_PERFORMANCE_PLAN	= 15,
	WMI_EVENT_FN_J			= 16,
	WMI_EVENT_FN_F			= 17,
	WMI_EVENT_FN_0			= 18,
	WMI_EVENT_FN_1			= 19,
	WMI_EVENT_FN_2			= 20,
	WMI_EVENT_FN_3			= 21,
	WMI_EVENT_PERFORMANCE_PLAN_ALT	= 22,
	WMI_EVENT_FN_5			= 24,
	WMI_EVENT_REFRESH_RATE		= 25,
	WMI_EVENT_CPU_FAN_SPEED		= 26,
	WMI_EVENT_CONFIG		= 27,
	WMI_EVENT_GPU_FAN_SPEED		= 32,
	WMI_EVENT_MIC_MUTE		= 33,
	WMI_EVENT_RESERVED_23		= 34,
	WMI_EVENT_OPEN_APP		= 35,
	WMI_EVENT_PERFORMANCE_CYCLE	= 40,
};

enum mifs_wmi_event_type {
	WMI_EVENT_TYPE_HOTKEY	= 1,
};

#define MIFS_HOTKEY_CODE(id, low, high) \
	(((u32)(high) << 24) | ((u32)(low) << 16) | ((u32)(id) << 8) | WMI_EVENT_TYPE_HOTKEY)

struct mifs_wmi_data {
	struct input_dev *input_dev;
	struct mutex lock;	/* Serializes key reports */
};

struct mifs_wmi_event {
	u8 event_type;
	u8 event_id;
	u8 value_low;	/* For most events, this is the value */
	u8 value_high;	/* For fan speed events, combined with value_low */
	u8 reserved[4];
} __packed;

static BLOCKING_NOTIFIER_HEAD(mifs_wmi_chain);

/**
 * devm_mifs_wmi_register_notifier() - Subscribe to MIFS WMI events
 * @dev: Device whose lifetime bounds the subscription
 * @nb: Notifier block for the events
 *
 * Return: 0 on success or a negative error code on failure.
 */
int devm_mifs_wmi_register_notifier(struct device *dev, struct notifier_block *nb)
{
	return devm_blocking_notifier_chain_register(dev, &mifs_wmi_chain, nb);
}
EXPORT_SYMBOL_NS_GPL(devm_mifs_wmi_register_notifier, "MIFS_WMI_EVENTS");

static const struct key_entry mifs_wmi_keymap[] = {
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_OPEN_APP, 1, 0), { KEY_PROG1 } },

	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_CALCULATOR_START, 1, 0), { KEY_CALC } },

	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_BROWSER_START, 1, 0), { KEY_WWW } },

	{ KE_IGNORE, MIFS_HOTKEY_CODE(WMI_EVENT_FN_J, 0, 0), {} },
	{ KE_IGNORE, MIFS_HOTKEY_CODE(WMI_EVENT_FN_F, 0, 0), {} },
	{ KE_IGNORE, MIFS_HOTKEY_CODE(WMI_EVENT_FN_0, 0, 0), {} },
	{ KE_IGNORE, MIFS_HOTKEY_CODE(WMI_EVENT_FN_1, 0, 0), {} },
	{ KE_IGNORE, MIFS_HOTKEY_CODE(WMI_EVENT_FN_2, 0, 0), {} },
	{ KE_IGNORE, MIFS_HOTKEY_CODE(WMI_EVENT_FN_3, 0, 0), {} },
	{ KE_IGNORE, MIFS_HOTKEY_CODE(WMI_EVENT_FN_5, 0, 0), {} },

	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_SELECTIVE_SCREENSHOT, 0, 0),
		{ KEY_SELECTIVE_SCREENSHOT } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_ALL_APPLICATIONS, 0, 0), { KEY_ALL_APPLICATIONS } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_CONFIG, 0, 0), { KEY_CONFIG } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_CONFIG, 1, 0), { KEY_CONFIG } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_SWITCHVIDEOMODE, 1, 0), { KEY_SWITCHVIDEOMODE } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_SWITCHVIDEOMODE, 0, 0), { KEY_SWITCHVIDEOMODE } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_REFRESH_RATE, 0, 0), { KEY_REFRESH_RATE_TOGGLE } },

	/* Mic-mute key */
	{ KE_KEY,    MIFS_HOTKEY_CODE(WMI_EVENT_MIC_MUTE, 0, 0), { KEY_MICMUTE } },
	{ KE_KEY,    MIFS_HOTKEY_CODE(WMI_EVENT_MIC_MUTE, 1, 0), { KEY_MICMUTE } },

	/* AI button has code for each position */
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_FN_5, 1, 0), { KEY_ASSISTANT } },

	{ KE_KEY, MIFS_HOTKEY_CODE(0x19, 1, 0), { KEY_ASSISTANT } },

	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_KBD_BRIGHTNESS, 0, 0), { KEY_KBDILLUMTOGGLE } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_KBD_BRIGHTNESS, 0x80, 0), { KEY_KBDILLUMTOGGLE } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_KBD_BRIGHTNESS, 5, 0), { KEY_KBDILLUMTOGGLE } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_KBD_BRIGHTNESS, 0x0a, 0), { KEY_KBDILLUMTOGGLE } },

	/* Xiaomi G Command Center */
	{ KE_KEY, MIFS_HOTKEY_CODE(0x0a, 1, 0), { KEY_VENDOR } },

	/* Fn Lock state */
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_FNLOCK_STATE, 0, 0), { KEY_FN_ESC } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_FNLOCK_STATE, 1, 0), { KEY_FN_ESC } },

	/* Fn+`/1/2/3/4 */
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_FN_F, 1, 0), { KEY_F13 } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_FN_0, 1, 0), { KEY_F14 } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_FN_1, 1, 0), { KEY_F15 } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_FN_2, 1, 0), { KEY_F16 } },
	{ KE_KEY, MIFS_HOTKEY_CODE(WMI_EVENT_FN_3, 1, 0), { KEY_F17 } },

	{ KE_END }
};

static bool mifs_wmi_is_ai_key_scancode(unsigned int code)
{
	return code == MIFS_HOTKEY_CODE(WMI_EVENT_FN_5, 1, 0) ||
		code == MIFS_HOTKEY_CODE(0x19, 1, 0);
}

static void mifs_wmi_report_key(struct wmi_device *wdev, u32 payload)
{
	struct mifs_wmi_data *data = dev_get_drvdata(&wdev->dev);
	struct key_entry *entry;
	bool autorelease = true;
	int value = 1;

	entry = sparse_keymap_entry_from_scancode(data->input_dev, payload);
	if (!entry) {
		dev_dbg(&wdev->dev, "Unknown WMI hotkey with payload 0x%08x\n", payload);
		return;
	}

	/* AI key quirk */
	if (mifs_wmi_is_ai_key_scancode(entry->code)) {
		value = !(payload & AI_KEY_VALUE_MASK);
		autorelease = false;
	}

	guard(mutex)(&data->lock);
	sparse_keymap_report_entry(data->input_dev, entry, value, autorelease);
}

static void mifs_wmi_notify(struct wmi_device *wdev, const struct wmi_buffer *buffer)
{
	const struct mifs_wmi_event *event = buffer->data;
	struct mifs_wmi_fan_data fan_data;
	u8 brightness;
	u32 payload;

	/* Validate event type */
	if (event->event_type != WMI_EVENT_TYPE_HOTKEY)
		return;

	dev_dbg(&wdev->dev,
		"WMI event: id=0x%02x value_low=0x%02x value_high=0x%02x\n",
		event->event_id, event->value_low, event->value_high);

	switch (event->event_id) {
	case WMI_EVENT_KBD_BRIGHTNESS:
		brightness = event->value_low;
		blocking_notifier_call_chain(&mifs_wmi_chain,
					     MIFS_WMI_KBD_BRIGHTNESS,
					     &brightness);
		return;

	case WMI_EVENT_PERFORMANCE_PLAN:
	case WMI_EVENT_PERFORMANCE_PLAN_ALT:
		blocking_notifier_call_chain(&mifs_wmi_chain,
					     MIFS_WMI_PROFILE_CHANGED,
					     NULL);
		return;

	case WMI_EVENT_PERFORMANCE_CYCLE:
		blocking_notifier_call_chain(&mifs_wmi_chain,
					     MIFS_WMI_PROFILE_CYCLE,
					     NULL);
		return;

	/*
	 * The device has 3 fans (CPU, GPU, SYS),
	 * but there are only the CPU and GPU fan has events
	 */
	case WMI_EVENT_CPU_FAN_SPEED:
	case WMI_EVENT_GPU_FAN_SPEED:
		/* Redmi refresh rate toggle quirk */
		if (event->event_id == WMI_EVENT_CPU_FAN_SPEED &&
		    event->value_low == 0 && event->value_high == 0) {
			payload = MIFS_HOTKEY_CODE(WMI_EVENT_REFRESH_RATE, 0, 0);
			break;
		}

		if (event->event_id == WMI_EVENT_CPU_FAN_SPEED)
			fan_data.channel = 0;
		else
			fan_data.channel = 1;

		/* Fan speed is 16-bit value (value_low is LSB, value_high is MSB) */
		fan_data.speed = (event->value_high << 8) | event->value_low;
		blocking_notifier_call_chain(&mifs_wmi_chain,
					     MIFS_WMI_FAN_SPEED,
					     &fan_data);
		return;

	default:
		payload = get_unaligned_le32(buffer->data);
		break;
	}

	mifs_wmi_report_key(wdev, payload);
}

static int mifs_wmi_events_probe(struct wmi_device *wdev, const void *context)
{
	struct device *dev = &wdev->dev;
	struct mifs_wmi_data *data;
	int ret;

	data = devm_kzalloc_obj(dev, *data);
	if (!data)
		return -ENOMEM;

	ret = devm_mutex_init(dev, &data->lock);
	if (ret)
		return ret;

	/* Register input device for hotkeys */
	data->input_dev = devm_input_allocate_device(dev);
	if (!data->input_dev)
		return -ENOMEM;

	data->input_dev->name = "Bitland MIFS WMI hotkeys";
	data->input_dev->phys = "wmi/input0";
	data->input_dev->id.bustype = BUS_HOST;

	ret = sparse_keymap_setup(data->input_dev, mifs_wmi_keymap, NULL);
	if (ret)
		return ret;

	dev_set_drvdata(dev, data);
	return input_register_device(data->input_dev);
}

static const struct wmi_device_id mifs_wmi_events_id_table[] = {
	{ MIFS_WMI_EVENT_GUID },
	{}
};
MODULE_DEVICE_TABLE(wmi, mifs_wmi_events_id_table);

static struct wmi_driver mifs_wmi_events_driver = {
	.no_singleton = true,
	.driver = {
		.name = "mifs-wmi-events",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = mifs_wmi_events_id_table,
	.min_event_size = sizeof(struct mifs_wmi_event),
	.probe = mifs_wmi_events_probe,
	.notify_new = mifs_wmi_notify,
};
module_wmi_driver(mifs_wmi_events_driver);

MODULE_AUTHOR("Mingyou Chen <qby140326@gmail.com>");
MODULE_DESCRIPTION("MIFS WMI events and hotkeys");
MODULE_LICENSE("GPL");
