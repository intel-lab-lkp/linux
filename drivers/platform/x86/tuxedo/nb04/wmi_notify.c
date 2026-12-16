// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * This driver implements keyboard hotkeys found on TUXEDO notebooks with
 * board vendor NB04.
 *
 * Copyright (C) 2023-2024 Christoffer Sandberg <cs@tuxedo.de>
 * Copyright (C) 2024-2025 Werner Sembach <wse@tuxedocomputers.com>
 * Copyright (C) 2026 Aaron Erhardt <aer@tuxedocomputers.com>
 */

#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/dmi.h>
#include <linux/input.h>
#include <linux/input/sparse-keymap.h>
#include <linux/module.h>
#include <linux/wmi.h>

static const struct wmi_device_id tux_device_ids[] = {
	{ .guid_string = "96A786FA-690C-48FB-9EB3-FA9BC3D92300" },
	{ }
};
MODULE_DEVICE_TABLE(wmi, tux_device_ids);

struct tux_drv_data {
	struct input_dev *idev;
};

enum tux_wmi_notify_event {
	TUX_WMI_NOTIFY_EVENT_TOUCHPAD			= 0x06,
	TUX_WMI_NOTIFY_EVENT_MICROPHONE_MICMUTE		= 0x07,
	TUX_WMI_NOTIFY_EVENT_KB_BRIGHTNESS_UP		= 0x08,
	TUX_WMI_NOTIFY_EVENT_KB_BRIGHTNESS_DOWN		= 0x09,
};

static const struct key_entry tux_key_map[] = {
	{ KE_KEY, TUX_WMI_NOTIFY_EVENT_MICROPHONE_MICMUTE,	{ KEY_MICMUTE } },
	{ KE_KEY, TUX_WMI_NOTIFY_EVENT_TOUCHPAD,		{ KEY_TOUCHPAD_TOGGLE } },
	{ KE_KEY, TUX_WMI_NOTIFY_EVENT_KB_BRIGHTNESS_DOWN,	{ KEY_KBDILLUMDOWN } },
	{ KE_KEY, TUX_WMI_NOTIFY_EVENT_KB_BRIGHTNESS_UP,	{ KEY_KBDILLUMUP } },
	{ KE_END, 0 }
};

static int tux_probe(struct wmi_device *wdev, const void *context __always_unused)
{
	struct tux_drv_data *drv_data;
	struct input_dev *idev;
	int ret;

	drv_data = devm_kzalloc_obj(&wdev->dev, *drv_data);
	if (!drv_data)
		return -ENOMEM;

	dev_set_drvdata(&wdev->dev, drv_data);

	idev = devm_input_allocate_device(&wdev->dev);
	if (!idev)
		return -ENOMEM;

	drv_data->idev = idev;
	idev->name = "TUXEDO NB04 WMI notify";
	idev->phys = "tuxedo_nb04_wmi_notify/input0";
	idev->id.bustype = BUS_HOST;

	ret = sparse_keymap_setup(idev, tux_key_map, NULL);
	if (ret)
		return ret;

	return input_register_device(idev);
}

static void tux_notify(struct wmi_device *wdev, const struct wmi_buffer *data)
{
	struct tux_drv_data *drv_data = dev_get_drvdata(&wdev->dev);
	const u8 *payload = data->data;
	struct key_entry *entry;
	/* min_event_size = 2 prevents invalid access. payload[0] is not relevant. */
	u8 code = payload[1];

	entry = sparse_keymap_entry_from_scancode(drv_data->idev, code);

	if (!entry) {
		dev_dbg(&wdev->dev, "Unknown event: %x\n", code);
		return;
	}

	sparse_keymap_report_entry(drv_data->idev, entry, 1, true);
}

static struct wmi_driver tuxedo_nb04_wmi_notify_driver = {
	.driver = {
		.name = "tuxedo_nb04_wmi_notify",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = tux_device_ids,
	.probe = tux_probe,
	.min_event_size = 2,
	.notify_new = tux_notify,
	.no_singleton = true,
};

/*
 * We don't know if the WMI API is stable and how unique the GUID is for this
 * ODM. To be on the safe side we only run this driver on tested devices defined
 * by this list.
 */
static const struct dmi_system_id tux_tested_devices_dmi_table[] __initconst = {
	{
		/* TUXEDO Sirius 16 Gen1 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "TUXEDO"),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "APX958"),
		},
	},
	{
		/* TUXEDO Sirius 16 Gen2 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "TUXEDO"),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "AHP958"),
		},
	},
	{ }
};

static int __init tuxedo_nb04_wmi_notify_init(void)
{
	if (!dmi_check_system(tux_tested_devices_dmi_table))
		return -ENODEV;

	return wmi_driver_register(&tuxedo_nb04_wmi_notify_driver);
}
module_init(tuxedo_nb04_wmi_notify_init);

static void __exit tuxedo_nb04_wmi_notify_exit(void)
{
	wmi_driver_unregister(&tuxedo_nb04_wmi_notify_driver);
}
module_exit(tuxedo_nb04_wmi_notify_exit);

MODULE_DESCRIPTION("Virtual keyboard for hotkeys of TUXEDO NB04 devices");
MODULE_AUTHOR("Christoffer Sandberg <cs@tuxedo.de>");
MODULE_AUTHOR("Werner Sembach <wse@tuxedocomputers.com>");
MODULE_AUTHOR("Aaron Erhardt <aer@tuxedocomputers.com>");
MODULE_LICENSE("GPL");
