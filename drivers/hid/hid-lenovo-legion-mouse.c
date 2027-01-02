// SPDX-License-Identifier: GPL-2.0-only
/*
 * HID driver for Lenovo Legion gaming mice battery reporting
 *
 * Supported devices:
 *  - Lenovo Legion M600s Wireless Gaming Mouse (2.4 GHz receiver)
 *
 * The mouse exposes a vendor-defined collection on USB interface 2 with
 * unnumbered 64-byte input and output reports. The battery is queried by
 * sending command 0x0b on the interrupt OUT endpoint; the mouse answers on
 * the interrupt IN endpoint with:
 *
 *   byte 0: command echo (0x0b)
 *   byte 1: status (0x01 = ok)
 *   byte 2-3: battery voltage in mV, little endian
 *   byte 4: bit 7 set while charging, bits 6-0 battery capacity in percent
 *
 * The protocol was derived from USB captures of Lenovo Legion Accessory
 * Central.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/hid.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <linux/usb.h>

#include "hid-ids.h"

#define LEGION_VENDOR_INTERFACE		2
#define LEGION_REPORT_LEN		64

#define LEGION_CMD_BATTERY		0x0b
#define LEGION_STATUS_OK		0x01
#define LEGION_BATT_CHARGING		BIT(7)
#define LEGION_BATT_CAPACITY		GENMASK(6, 0)

#define LEGION_CMD_TIMEOUT_MS		500
#define LEGION_CACHE_TIME_NS		(30ULL * NSEC_PER_SEC)

enum legion_mouse_model {
	LEGION_M600S,
};

static const char * const legion_mouse_model_names[] = {
	[LEGION_M600S] = "Legion M600s Wireless Gaming Mouse",
};

struct legion_mouse {
	struct hid_device *hdev;
	const char *model;

	struct power_supply *battery;
	struct power_supply_desc battery_desc;
	char battery_name[64];

	/* serialises device commands and protects the cached battery state */
	struct mutex lock;

	/* protects pending_cmd and resp, which are touched from raw_event */
	spinlock_t rx_lock;
	struct completion resp_done;
	u8 pending_cmd;
	u8 resp[8];

	bool valid;
	bool charging;
	u8 capacity;
	u16 voltage_mv;
	bool queried;
	u64 last_query_ns;	/* boottime: no wrap, counts suspend */
};

static int legion_mouse_cmd(struct legion_mouse *lm, u8 cmd, u8 *resp)
	__must_hold(&lm->lock)
{
	unsigned long flags;
	u8 *buf;
	int ret;

	lockdep_assert_held(&lm->lock);

	/* leading 0 = unnumbered report, stripped by the transport */
	buf = kzalloc(LEGION_REPORT_LEN + 1, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	buf[1] = cmd;

	/* usbhid does not resume an autosuspended device for output reports */
	ret = hid_hw_power(lm->hdev, PM_HINT_FULLON);
	if (ret < 0) {
		kfree(buf);
		return ret;
	}

	spin_lock_irqsave(&lm->rx_lock, flags);
	reinit_completion(&lm->resp_done);
	lm->pending_cmd = cmd;
	spin_unlock_irqrestore(&lm->rx_lock, flags);

	ret = hid_hw_output_report(lm->hdev, buf, LEGION_REPORT_LEN + 1);
	kfree(buf);
	if (ret < 0)
		goto out;

	if (!wait_for_completion_timeout(&lm->resp_done,
					 msecs_to_jiffies(LEGION_CMD_TIMEOUT_MS))) {
		ret = -ETIMEDOUT;
		goto out;
	}

	spin_lock_irqsave(&lm->rx_lock, flags);
	memcpy(resp, lm->resp, sizeof(lm->resp));
	spin_unlock_irqrestore(&lm->rx_lock, flags);
	ret = 0;

out:
	spin_lock_irqsave(&lm->rx_lock, flags);
	lm->pending_cmd = 0;
	spin_unlock_irqrestore(&lm->rx_lock, flags);
	hid_hw_power(lm->hdev, PM_HINT_NORMAL);
	return ret;
}

static void legion_mouse_update_battery(struct legion_mouse *lm)
	__must_hold(&lm->lock)
{
	u8 resp[8];
	u64 now;
	int ret;

	lockdep_assert_held(&lm->lock);

	/*
	 * Rate-limit queries rather than successes: a sleeping mouse does not
	 * answer, and every property read would otherwise wait for the timeout.
	 */
	now = ktime_get_boottime_ns();
	if (lm->queried && now - lm->last_query_ns < LEGION_CACHE_TIME_NS)
		return;

	lm->queried = true;
	lm->last_query_ns = now;

	ret = legion_mouse_cmd(lm, LEGION_CMD_BATTERY, resp);
	if (ret) {
		/* mouse asleep or out of range: keep the last known values */
		hid_dbg(lm->hdev, "battery query failed: %d\n", ret);
		return;
	}

	hid_dbg(lm->hdev, "battery response: %*ph\n", (int)sizeof(resp), resp);

	if (resp[1] != LEGION_STATUS_OK ||
	    FIELD_GET(LEGION_BATT_CAPACITY, resp[4]) > 100)
		return;

	lm->charging = resp[4] & LEGION_BATT_CHARGING;
	lm->capacity = FIELD_GET(LEGION_BATT_CAPACITY, resp[4]);
	lm->voltage_mv = get_unaligned_le16(&resp[2]);
	lm->valid = true;
}

static const enum power_supply_property legion_mouse_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static int legion_mouse_battery_get_property(struct power_supply *psy,
					     enum power_supply_property psp,
					     union power_supply_propval *val)
{
	struct legion_mouse *lm = power_supply_get_drvdata(psy);
	int ret = 0;

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = lm->model;
		return 0;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Lenovo";
		return 0;
	default:
		break;
	}

	mutex_lock(&lm->lock);
	legion_mouse_update_battery(lm);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		if (!lm->valid)
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
		else if (!lm->charging)
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else if (lm->capacity == 100)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (lm->valid)
			val->intval = lm->capacity;
		else
			ret = -ENODATA;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (lm->valid)
			val->intval = lm->voltage_mv * 1000;
		else
			ret = -ENODATA;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&lm->lock);
	return ret;
}

static int legion_mouse_raw_event(struct hid_device *hdev,
				  struct hid_report *report, u8 *data, int size)
{
	struct legion_mouse *lm = hid_get_drvdata(hdev);
	unsigned long flags;

	if (!lm || size != LEGION_REPORT_LEN)
		return 0;

	spin_lock_irqsave(&lm->rx_lock, flags);
	if (lm->pending_cmd && data[0] == lm->pending_cmd) {
		memcpy(lm->resp, data, sizeof(lm->resp));
		lm->pending_cmd = 0;
		complete(&lm->resp_done);
	}
	spin_unlock_irqrestore(&lm->rx_lock, flags);

	/* let hidraw users see the report too */
	return 0;
}

static bool legion_mouse_is_vendor_intf(struct hid_device *hdev)
{
	struct usb_interface *intf = to_usb_interface(hdev->dev.parent);
	struct hid_report *in, *out;

	if (intf->cur_altsetting->desc.bInterfaceNumber != LEGION_VENDOR_INTERFACE)
		return false;

	in = hdev->report_enum[HID_INPUT_REPORT].report_id_hash[0];
	out = hdev->report_enum[HID_OUTPUT_REPORT].report_id_hash[0];

	return in && out &&
	       hid_report_len(in) == LEGION_REPORT_LEN &&
	       hid_report_len(out) == LEGION_REPORT_LEN;
}

static int legion_mouse_probe(struct hid_device *hdev,
			      const struct hid_device_id *id)
{
	struct power_supply_config cfg = {};
	struct legion_mouse *lm;
	int ret;

	if (!hid_is_usb(hdev))
		return -ENODEV;

	/*
	 * hid-generic yields every interface of the receiver to this driver;
	 * keep its behaviour of one input device per application collection.
	 */
	hdev->quirks |= HID_QUIRK_INPUT_PER_APP;

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	if (!legion_mouse_is_vendor_intf(hdev))
		return hid_hw_start(hdev, HID_CONNECT_DEFAULT);

	lm = devm_kzalloc(&hdev->dev, sizeof(*lm), GFP_KERNEL);
	if (!lm)
		return -ENOMEM;

	lm->hdev = hdev;
	/* driver_data may come from userspace through new_id: validate it */
	if (id->driver_data < ARRAY_SIZE(legion_mouse_model_names))
		lm->model = legion_mouse_model_names[id->driver_data];
	else
		lm->model = hdev->name;
	mutex_init(&lm->lock);
	spin_lock_init(&lm->rx_lock);
	init_completion(&lm->resp_done);
	hid_set_drvdata(hdev, lm);

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret)
		return ret;

	/* keep the interrupt IN endpoint running to receive responses */
	ret = hid_hw_open(hdev);
	if (ret)
		goto err_stop;

	hid_device_io_start(hdev);

	snprintf(lm->battery_name, sizeof(lm->battery_name),
		 "legion_mouse_%s_battery", dev_name(&hdev->dev));
	lm->battery_desc.name = lm->battery_name;
	lm->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	lm->battery_desc.properties = legion_mouse_battery_props;
	lm->battery_desc.num_properties = ARRAY_SIZE(legion_mouse_battery_props);
	lm->battery_desc.get_property = legion_mouse_battery_get_property;

	cfg.drv_data = lm;
	lm->battery = power_supply_register(&hdev->dev, &lm->battery_desc, &cfg);
	if (IS_ERR(lm->battery)) {
		ret = PTR_ERR(lm->battery);
		hid_err(hdev, "failed to register battery: %d\n", ret);
		goto err_close;
	}

	power_supply_powers(lm->battery, &hdev->dev);

	return 0;

err_close:
	hid_hw_close(hdev);
err_stop:
	hid_hw_stop(hdev);
	return ret;
}

static void legion_mouse_remove(struct hid_device *hdev)
{
	struct legion_mouse *lm = hid_get_drvdata(hdev);

	if (lm) {
		/* no more property reads, hence no more device commands */
		power_supply_unregister(lm->battery);
		hid_hw_close(hdev);
	}

	hid_hw_stop(hdev);
}

static int legion_mouse_reset_resume(struct hid_device *hdev)
{
	if (hdev->claimed & HID_CLAIMED_INPUT)
		hidinput_reset_resume(hdev);

	return 0;
}

static const struct hid_device_id legion_mouse_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_LENOVO,
			 USB_DEVICE_ID_LENOVO_LEGION_M600S_RECEIVER),
	  .driver_data = LEGION_M600S },
	{ }
};
MODULE_DEVICE_TABLE(hid, legion_mouse_devices);

static struct hid_driver legion_mouse_driver = {
	.name = "lenovo-legion-mouse",
	.id_table = legion_mouse_devices,
	.probe = legion_mouse_probe,
	.remove = legion_mouse_remove,
	.raw_event = legion_mouse_raw_event,
	.reset_resume = legion_mouse_reset_resume,
};
module_hid_driver(legion_mouse_driver);

MODULE_DESCRIPTION("HID driver for Lenovo Legion gaming mice battery reporting");
MODULE_LICENSE("GPL");
