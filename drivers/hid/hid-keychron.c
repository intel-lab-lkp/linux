// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HID driver for the Keychron Link 2.4 GHz mouse receiver
 *
 * The receiver used by Keychron mice (M1, M2, M3, M6, M7, ...) does not
 * answer battery requests. Instead, its second interface sends input report
 * 0x54 when the mouse connects or wakes up, and that report carries the
 * battery level. This driver listens for the report and exposes the level
 * as a power_supply.
 *
 * Copyright (c) 2026 Zamiul Rashid
 */

#include <linux/device.h>
#include <linux/hid.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "hid-ids.h"

#define KEYCHRON_EVENT_REPORT	0x54
#define KEYCHRON_EV_STATUS	0xe2

/* Offsets in the status event */
#define KEYCHRON_OFF_EVENT	1
#define KEYCHRON_OFF_BATTERY	5	/* percent */
#define KEYCHRON_OFF_MARKER	6	/* 0x02 0x02 in a battery event */
#define KEYCHRON_EVENT_MIN_LEN	8

struct keychron_device {
	struct hid_device *hdev;
	struct power_supply *battery;
	struct power_supply_desc battery_desc;
	struct work_struct work;

	spinlock_t lock;	/* protects capacity */
	int capacity;
};

static enum power_supply_property keychron_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_MODEL_NAME,
};

static int keychron_battery_get_property(struct power_supply *psy,
					 enum power_supply_property psp,
					 union power_supply_propval *val)
{
	struct keychron_device *kdev = power_supply_get_drvdata(psy);
	unsigned long flags;

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		spin_lock_irqsave(&kdev->lock, flags);
		val->intval = kdev->capacity;
		spin_unlock_irqrestore(&kdev->lock, flags);
		break;
	case POWER_SUPPLY_PROP_STATUS:
		/* The event does not say whether the mouse is charging. */
		val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = kdev->hdev->name;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static void keychron_work(struct work_struct *work)
{
	struct keychron_device *kdev = container_of(work, struct keychron_device,
						    work);
	struct hid_device *hdev = kdev->hdev;
	struct power_supply_config psy_cfg = { .drv_data = kdev };
	struct power_supply *battery;

	if (kdev->battery) {
		power_supply_changed(kdev->battery);
		return;
	}

	/*
	 * Register only once a level is known: userspace (UPower) skips a
	 * battery that appears without a reading.
	 */
	battery = power_supply_register(&hdev->dev, &kdev->battery_desc,
					&psy_cfg);
	if (IS_ERR(battery)) {
		hid_err(hdev, "cannot register battery: %ld\n",
			PTR_ERR(battery));
		return;
	}

	power_supply_powers(battery, &hdev->dev);
	kdev->battery = battery;
}

static int keychron_raw_event(struct hid_device *hdev,
			      struct hid_report *report, u8 *data, int size)
{
	struct keychron_device *kdev = hid_get_drvdata(hdev);
	unsigned long flags;

	if (!kdev || size < KEYCHRON_EVENT_MIN_LEN ||
	    data[0] != KEYCHRON_EVENT_REPORT ||
	    data[KEYCHRON_OFF_EVENT] != KEYCHRON_EV_STATUS ||
	    data[KEYCHRON_OFF_MARKER] != 0x02 ||
	    data[KEYCHRON_OFF_MARKER + 1] != 0x02 ||
	    data[KEYCHRON_OFF_BATTERY] > 100)
		return 0;

	spin_lock_irqsave(&kdev->lock, flags);
	kdev->capacity = data[KEYCHRON_OFF_BATTERY];
	spin_unlock_irqrestore(&kdev->lock, flags);

	/* Registering the battery may sleep; do it outside the IRQ path. */
	schedule_work(&kdev->work);

	return 0;
}

static int keychron_probe(struct hid_device *hdev,
			  const struct hid_device_id *id)
{
	struct keychron_device *kdev = NULL;
	int ret;

	hid_set_drvdata(hdev, NULL);

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	/* Only the interface that declares the status event gets a battery. */
	if (hdev->report_enum[HID_INPUT_REPORT].report_id_hash[KEYCHRON_EVENT_REPORT]) {
		kdev = devm_kzalloc(&hdev->dev, sizeof(*kdev), GFP_KERNEL);
		if (!kdev)
			return -ENOMEM;

		kdev->battery_desc.name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
							 "hid-%s-battery",
							 dev_name(&hdev->dev));
		if (!kdev->battery_desc.name)
			return -ENOMEM;

		kdev->hdev = hdev;
		spin_lock_init(&kdev->lock);
		INIT_WORK(&kdev->work, keychron_work);
		kdev->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
		kdev->battery_desc.properties = keychron_battery_props;
		kdev->battery_desc.num_properties =
			ARRAY_SIZE(keychron_battery_props);
		kdev->battery_desc.get_property = keychron_battery_get_property;

		/* Set before starting I/O: raw_event can run right away. */
		hid_set_drvdata(hdev, kdev);
	}

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret)
		goto err_cancel;

	if (!kdev)
		return 0;

	/*
	 * This interface also carries a joystick, which desktops do not open.
	 * Keep it open, or usbhid never reads the status event.
	 */
	ret = hid_hw_open(hdev);
	if (ret) {
		hid_hw_stop(hdev);
		goto err_cancel;
	}

	return 0;

err_cancel:
	if (kdev) {
		cancel_work_sync(&kdev->work);
		if (kdev->battery)
			power_supply_unregister(kdev->battery);
	}
	return ret;
}

static void keychron_remove(struct hid_device *hdev)
{
	struct keychron_device *kdev = hid_get_drvdata(hdev);

	/* Stop I/O first so raw_event cannot queue the work again. */
	if (kdev)
		hid_hw_close(hdev);
	hid_hw_stop(hdev);

	if (kdev) {
		cancel_work_sync(&kdev->work);
		if (kdev->battery)
			power_supply_unregister(kdev->battery);
	}
}

static const struct hid_device_id keychron_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_KEYCHRON,
			 USB_DEVICE_ID_KEYCHRON_LINK_TYPE_C) },
	{ }
};
MODULE_DEVICE_TABLE(hid, keychron_devices);

static struct hid_driver keychron_driver = {
	.name = "keychron",
	.id_table = keychron_devices,
	.probe = keychron_probe,
	.remove = keychron_remove,
	.raw_event = keychron_raw_event,
};
module_hid_driver(keychron_driver);

MODULE_AUTHOR("Zamiul Rashid");
MODULE_DESCRIPTION("HID driver for the Keychron Link mouse receiver");
MODULE_LICENSE("GPL");
