// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HID driver for Compx 2.4 GHz mouse receivers
 *
 * Mice from several brands (Ajazz, Delux, Genesis, Inphic, ...) ship with a
 * Compx receiver. The receiver does not describe the mouse battery with
 * standard HID usages. Its vendor collection answers a read-only status
 * query on feature report 0x0c instead. This driver polls that report and
 * exposes the battery as a power_supply.
 *
 * Copyright (c) 2026 Zamiul Rashid
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/hid.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "hid-ids.h"

#define COMPX_REPORT_ID		0x0c
#define COMPX_REPORT_LEN	33	/* including the report ID */
#define COMPX_CMD_STATUS	0x20

/* Offsets in the status reply */
#define COMPX_OFF_CMD		0x02
#define COMPX_OFF_PAYLOAD_LEN	0x06	/* 0 = receiver not ready */
#define COMPX_OFF_BATTERY	0x12	/* percent, 0 = no reading yet */
#define COMPX_OFF_STATE		0x13	/* 1 = charging, 2 = full */

#define COMPX_STATE_CHARGING	1
#define COMPX_STATE_FULL	2

#define COMPX_POLL_INTERVAL	(300 * HZ)
#define COMPX_RETRY_INTERVAL	(30 * HZ)
#define COMPX_REPLY_DELAY_MS	30
#define COMPX_REPLY_TRIES	2

struct compx_device {
	struct hid_device *hdev;
	struct power_supply *battery;
	struct power_supply_desc battery_desc;
	struct delayed_work work;
	u8 *buf;

	spinlock_t lock;	/* protects the fields below */
	bool valid;
	int capacity;
	int status;
};

static enum power_supply_property compx_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_MODEL_NAME,
};

static int compx_battery_get_property(struct power_supply *psy,
				      enum power_supply_property psp,
				      union power_supply_propval *val)
{
	struct compx_device *cdev = power_supply_get_drvdata(psy);
	unsigned long flags;
	int ret = 0;

	/* The battery is only registered once a reading has arrived. */
	spin_lock_irqsave(&cdev->lock, flags);
	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = cdev->capacity;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = cdev->status;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = cdev->hdev->name;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	spin_unlock_irqrestore(&cdev->lock, flags);

	return ret;
}

/* Returns true and updates the cached state if @rx is a valid status reply. */
static bool compx_parse_status(struct compx_device *cdev, const u8 *rx, int len,
			       bool *changed)
{
	unsigned long flags;
	int capacity, status;

	if (len <= COMPX_OFF_STATE || rx[0] != COMPX_REPORT_ID ||
	    rx[COMPX_OFF_CMD] != COMPX_CMD_STATUS ||
	    rx[COMPX_OFF_PAYLOAD_LEN] == 0)
		return false;

	/*
	 * A freshly plugged receiver answers 0 before the mouse has reported.
	 * A mouse that can answer is never really empty, so treat 0 as no
	 * reading yet.
	 */
	capacity = rx[COMPX_OFF_BATTERY];
	if (capacity == 0 || capacity > 100)
		return false;

	switch (rx[COMPX_OFF_STATE]) {
	case COMPX_STATE_CHARGING:
		status = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case COMPX_STATE_FULL:
		status = POWER_SUPPLY_STATUS_FULL;
		break;
	default:
		status = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	}

	spin_lock_irqsave(&cdev->lock, flags);
	*changed = !cdev->valid || cdev->capacity != capacity ||
		   cdev->status != status;
	cdev->valid = true;
	cdev->capacity = capacity;
	cdev->status = status;
	spin_unlock_irqrestore(&cdev->lock, flags);

	return true;
}

static int compx_query_status(struct compx_device *cdev, bool *changed)
{
	struct hid_device *hdev = cdev->hdev;
	u8 *buf = cdev->buf;
	int i, ret;

	memset(buf, 0, COMPX_REPORT_LEN);
	buf[0] = COMPX_REPORT_ID;
	buf[1] = 0x01;
	buf[2] = COMPX_CMD_STATUS;
	buf[4] = 0x01;

	ret = hid_hw_raw_request(hdev, COMPX_REPORT_ID, buf, COMPX_REPORT_LEN,
				 HID_FEATURE_REPORT, HID_REQ_SET_REPORT);
	if (ret < 0)
		return ret;

	for (i = 0; i < COMPX_REPLY_TRIES; i++) {
		msleep(COMPX_REPLY_DELAY_MS);

		memset(buf, 0, COMPX_REPORT_LEN);
		buf[0] = COMPX_REPORT_ID;
		ret = hid_hw_raw_request(hdev, COMPX_REPORT_ID, buf,
					 COMPX_REPORT_LEN, HID_FEATURE_REPORT,
					 HID_REQ_GET_REPORT);
		if (ret < 0)
			return ret;

		if (compx_parse_status(cdev, buf, ret, changed))
			return 0;
	}

	/* The receiver answered, but the mouse is asleep or out of range. */
	return -ENODATA;
}

static int compx_register_battery(struct compx_device *cdev)
{
	struct hid_device *hdev = cdev->hdev;
	struct power_supply_config psy_cfg = { .drv_data = cdev };
	struct power_supply *battery;

	battery = power_supply_register(&hdev->dev, &cdev->battery_desc,
					&psy_cfg);
	if (IS_ERR(battery)) {
		hid_err(hdev, "cannot register battery: %ld\n",
			PTR_ERR(battery));
		return PTR_ERR(battery);
	}

	power_supply_powers(battery, &hdev->dev);
	cdev->battery = battery;
	return 0;
}

static void compx_work(struct work_struct *work)
{
	struct compx_device *cdev = container_of(to_delayed_work(work),
						 struct compx_device, work);
	struct hid_device *hdev = cdev->hdev;
	bool changed = false;
	int ret;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0) {
		hid_dbg(hdev, "cannot wake receiver: %d\n", ret);
		schedule_delayed_work(&cdev->work, COMPX_RETRY_INTERVAL);
		return;
	}

	ret = compx_query_status(cdev, &changed);
	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0) {
		/* Keep the last reading; the mouse is usually just asleep. */
		if (ret != -ENODATA)
			hid_dbg(hdev, "status query failed: %d\n", ret);
		schedule_delayed_work(&cdev->work, COMPX_RETRY_INTERVAL);
		return;
	}

	if (!cdev->battery) {
		/*
		 * Register only now: userspace (UPower) skips a battery that
		 * appears without a reading and does not look at it again.
		 */
		ret = compx_register_battery(cdev);
		if (ret) {
			schedule_delayed_work(&cdev->work, COMPX_RETRY_INTERVAL);
			return;
		}
	} else if (changed) {
		power_supply_changed(cdev->battery);
	}

	schedule_delayed_work(&cdev->work, COMPX_POLL_INTERVAL);
}

static int compx_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct compx_device *cdev;
	struct hid_report *report;
	int ret;

	hid_set_drvdata(hdev, NULL);

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret)
		return ret;

	/* Only the vendor interface carries the status report. */
	report = hdev->report_enum[HID_FEATURE_REPORT].report_id_hash[COMPX_REPORT_ID];
	if (!report || hid_report_len(report) < COMPX_REPORT_LEN)
		return 0;

	cdev = devm_kzalloc(&hdev->dev, sizeof(*cdev), GFP_KERNEL);
	if (!cdev) {
		ret = -ENOMEM;
		goto err_stop;
	}

	cdev->buf = devm_kzalloc(&hdev->dev, COMPX_REPORT_LEN, GFP_KERNEL);
	if (!cdev->buf) {
		ret = -ENOMEM;
		goto err_stop;
	}

	cdev->hdev = hdev;
	spin_lock_init(&cdev->lock);
	INIT_DELAYED_WORK(&cdev->work, compx_work);

	cdev->battery_desc.name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
						 "hid-%s-battery",
						 dev_name(&hdev->dev));
	if (!cdev->battery_desc.name) {
		ret = -ENOMEM;
		goto err_stop;
	}
	cdev->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	cdev->battery_desc.properties = compx_battery_props;
	cdev->battery_desc.num_properties = ARRAY_SIZE(compx_battery_props);
	cdev->battery_desc.get_property = compx_battery_get_property;

	hid_set_drvdata(hdev, cdev);
	schedule_delayed_work(&cdev->work, 0);

	return 0;

err_stop:
	hid_hw_stop(hdev);
	return ret;
}

static void compx_remove(struct hid_device *hdev)
{
	struct compx_device *cdev = hid_get_drvdata(hdev);

	if (cdev) {
		cancel_delayed_work_sync(&cdev->work);
		if (cdev->battery)
			power_supply_unregister(cdev->battery);
	}

	hid_hw_stop(hdev);
}

static const struct hid_device_id compx_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_TELINK,
			 USB_DEVICE_ID_TELINK_COMPX_RECEIVER) },
	{ }
};
MODULE_DEVICE_TABLE(hid, compx_devices);

static struct hid_driver compx_driver = {
	.name = "compx",
	.id_table = compx_devices,
	.probe = compx_probe,
	.remove = compx_remove,
};
module_hid_driver(compx_driver);

MODULE_AUTHOR("Zamiul Rashid");
MODULE_DESCRIPTION("HID driver for Compx 2.4 GHz mouse receivers");
MODULE_LICENSE("GPL");
