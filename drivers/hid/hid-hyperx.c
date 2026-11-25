// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  HID driver for HyperX microphones and headsets
 *
 *  QuadCast 2 microphone:
 *  The tap-to-mute button is handled entirely in the device firmware: it gates
 *  the audio internally and does not send the Telephony "Phone Mute" usage its
 *  own report descriptor advertises.  The resulting mute state is only reported
 *  through a vendor-defined collection, which hid-input cannot map, so the
 *  button is invisible to userspace.
 *
 *  Cloud Alpha Wireless headset:
 *  The USB dongle reports the headset's battery level and charging state
 *  through vendor-defined reports, which are exposed as a power_supply.
 *  Protocol (vendor page 0xff43, report id 0x21, 31 byte reports):
 *    request:  21 bb <cmd> 00 ...
 *    response: 21 bb <cmd> <value> ...
 *    cmd 0x03: connection state (1 = headset off/unpaired, 2 = connected)
 *    cmd 0x0b: battery level in percent
 *    cmd 0x0c: charging (0 = no, 1 = yes)
 *  State changes are announced unsolicited with their own command codes:
 *    0x24: connection state, same values as 0x03
 *    0x26: charging, same values as 0x0c
 *  The battery level is not announced, so it is polled.
 *
 *  Copyright (c) 2026 Benjamin Blume <benjaminblume@posteo.de>
 *  Copyright (c) 2026 Miffe <miffe@miffe.org>
 */

#include <linux/hid.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "hid-ids.h"

#define HYPERX_QC2_REPORT_ID	0x77
#define HYPERX_QC2_EVENT_MUTE	0x06
#define HYPERX_QC2_MUTE_LEN	3

#define HYPERX_CAW_REPORT_ID		0x21
#define HYPERX_CAW_MAGIC		0xbb
#define HYPERX_CAW_REPORT_SIZE		31

#define HYPERX_CAW_CMD_CONNECTION	0x03
#define HYPERX_CAW_CMD_BATTERY		0x0b
#define HYPERX_CAW_CMD_CHARGING		0x0c
#define HYPERX_CAW_EVT_CONNECTION	0x24
#define HYPERX_CAW_EVT_CHARGING		0x26

#define HYPERX_CAW_CONNECTED		0x02

#define HYPERX_CAW_POLL_INTERVAL	60	/* seconds */

enum hyperx_model {
	HYPERX_QUADCAST_2,
	HYPERX_CLOUD_ALPHA_WIRELESS,
};

struct hyperx_drvdata {
	struct hid_device *hdev;
	enum hyperx_model model;

	/* QuadCast 2 */
	struct input_dev *input;
	bool muted;
	bool have_state;

	/* Cloud Alpha Wireless */
	struct power_supply *battery;
	struct power_supply_desc battery_desc;
	struct delayed_work poll_work;
	struct work_struct battery_work;
	/* Protects battery, removed and the headset state below. */
	spinlock_t lock;
	bool battery_iface;
	bool removed;
	bool connected;
	bool capacity_valid;
	u8 capacity;
	bool charging;
};

static int hyperx_input_configured(struct hid_device *hdev,
				   struct hid_input *hi)
{
	struct hyperx_drvdata *drvdata = hid_get_drvdata(hdev);

	if (drvdata->model != HYPERX_QUADCAST_2)
		return 0;

	/*
	 * The device exposes several application collections.  Prefer the
	 * telephony one, which already advertises KEY_MICMUTE, and fall back
	 * to the first collection otherwise.
	 */
	if (!drvdata->input || test_bit(KEY_MICMUTE, hi->input->keybit)) {
		drvdata->input = hi->input;
		input_set_capability(drvdata->input, EV_KEY, KEY_MICMUTE);
	}

	return 0;
}

static int hyperx_qc2_raw_event(struct hyperx_drvdata *drvdata, u8 *data,
				int size)
{
	struct hid_device *hdev = drvdata->hdev;
	bool muted;

	if (!(hdev->claimed & HID_CLAIMED_INPUT) || !drvdata->input)
		return 0;

	if (size < HYPERX_QC2_MUTE_LEN || data[0] != HYPERX_QC2_REPORT_ID ||
	    data[1] != HYPERX_QC2_EVENT_MUTE)
		return 0;

	muted = data[2];
	if (drvdata->have_state && muted == drvdata->muted)
		return 0;

	drvdata->muted = muted;
	drvdata->have_state = true;

	/*
	 * The device reports the resulting absolute state, while KEY_MICMUTE is
	 * a momentary key that userspace acts on as a toggle.  Emit one
	 * keypress per state change.
	 */
	input_report_key(drvdata->input, KEY_MICMUTE, 1);
	input_sync(drvdata->input);
	input_report_key(drvdata->input, KEY_MICMUTE, 0);
	input_sync(drvdata->input);

	return 0;
}

static enum power_supply_property hyperx_caw_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static int hyperx_caw_battery_get_property(struct power_supply *psy,
					   enum power_supply_property psp,
					   union power_supply_propval *val)
{
	struct hyperx_drvdata *drvdata = power_supply_get_drvdata(psy);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&drvdata->lock, flags);
	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		/* Registered only while the headset is connected. */
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (drvdata->charging)
			val->intval = drvdata->capacity >= 100 ?
				POWER_SUPPLY_STATUS_FULL :
				POWER_SUPPLY_STATUS_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		/* Registration waits for the first level after connecting. */
		val->intval = drvdata->capacity;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "Cloud Alpha Wireless";
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "HyperX";
		break;
	default:
		ret = -EINVAL;
		break;
	}
	spin_unlock_irqrestore(&drvdata->lock, flags);

	return ret;
}

static int hyperx_caw_send_cmd(struct hid_device *hdev, u8 cmd)
{
	u8 *buf;
	int ret;

	buf = kzalloc(HYPERX_CAW_REPORT_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf[0] = HYPERX_CAW_REPORT_ID;
	buf[1] = HYPERX_CAW_MAGIC;
	buf[2] = cmd;

	ret = hid_hw_output_report(hdev, buf, HYPERX_CAW_REPORT_SIZE);
	kfree(buf);

	return ret < 0 ? ret : 0;
}

static void hyperx_caw_poll_work(struct work_struct *work)
{
	struct hyperx_drvdata *drvdata = container_of(to_delayed_work(work),
						      struct hyperx_drvdata,
						      poll_work);
	struct hid_device *hdev = drvdata->hdev;
	int ret;

	/*
	 * Responses arrive asynchronously through raw_event.  Battery and
	 * charging are only queried while connected; raw_event polls again
	 * right away when the headset connects.
	 */
	ret = hyperx_caw_send_cmd(hdev, HYPERX_CAW_CMD_CONNECTION);
	if (!ret && READ_ONCE(drvdata->connected))
		ret = hyperx_caw_send_cmd(hdev, HYPERX_CAW_CMD_BATTERY);
	if (!ret && READ_ONCE(drvdata->connected))
		ret = hyperx_caw_send_cmd(hdev, HYPERX_CAW_CMD_CHARGING);
	if (ret)
		hid_dbg(hdev, "failed to query headset: %d\n", ret);

	if (!READ_ONCE(drvdata->removed))
		queue_delayed_work(system_dfl_wq, &drvdata->poll_work,
				   secs_to_jiffies(HYPERX_CAW_POLL_INTERVAL));
}

/*
 * The battery exists only while the headset is connected, so desktops
 * drop it when the headset is switched off.  It is registered only once
 * the first level is known: UPower treats a device-scope supply whose
 * capacity cannot be read as an AC adapter and never looks at it again.
 */
static void hyperx_caw_battery_work(struct work_struct *work)
{
	struct hyperx_drvdata *drvdata = container_of(work,
						      struct hyperx_drvdata,
						      battery_work);
	struct power_supply_config psy_cfg = { .drv_data = drvdata };
	struct hid_device *hdev = drvdata->hdev;
	struct power_supply *battery;
	unsigned long flags;
	bool wanted;

	spin_lock_irqsave(&drvdata->lock, flags);
	wanted = drvdata->connected && drvdata->capacity_valid &&
		 !drvdata->removed;
	battery = drvdata->battery;
	if (!wanted)
		drvdata->battery = NULL;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	if (!wanted) {
		if (battery)
			power_supply_unregister(battery);
		return;
	}
	if (battery)
		return;

	battery = power_supply_register(&hdev->dev, &drvdata->battery_desc,
					&psy_cfg);
	if (IS_ERR(battery)) {
		hid_err(hdev, "failed to register battery: %ld\n",
			PTR_ERR(battery));
		return;
	}
	if (power_supply_powers(battery, &hdev->dev))
		hid_warn(hdev, "failed to link battery to device\n");

	spin_lock_irqsave(&drvdata->lock, flags);
	drvdata->battery = battery;
	spin_unlock_irqrestore(&drvdata->lock, flags);
}

static int hyperx_caw_raw_event(struct hyperx_drvdata *drvdata, u8 *data,
				int size)
{
	unsigned long flags;
	bool changed = false;

	if (!READ_ONCE(drvdata->battery_iface) || size < 4 ||
	    data[0] != HYPERX_CAW_REPORT_ID || data[1] != HYPERX_CAW_MAGIC)
		return 0;

	spin_lock_irqsave(&drvdata->lock, flags);
	switch (data[2]) {
	case HYPERX_CAW_CMD_CONNECTION:
	case HYPERX_CAW_EVT_CONNECTION: {
		bool connected = data[3] == HYPERX_CAW_CONNECTED;

		if (connected != drvdata->connected) {
			WRITE_ONCE(drvdata->connected, connected);
			changed = true;
			if (!connected) {
				drvdata->capacity_valid = false;
				drvdata->charging = false;
			}
			if (!drvdata->removed) {
				/* Drop the battery, or fetch fresh data now. */
				if (connected)
					mod_delayed_work(system_dfl_wq,
							 &drvdata->poll_work, 0);
				else
					queue_work(system_dfl_wq,
						   &drvdata->battery_work);
			}
		}
		break;
	}
	case HYPERX_CAW_CMD_BATTERY:
		/* Ignore the level while the headset is off or unpaired. */
		if (!drvdata->connected || data[3] > 100)
			break;
		if (drvdata->capacity != data[3]) {
			drvdata->capacity = data[3];
			changed = true;
		}
		drvdata->capacity_valid = true;
		if (!drvdata->battery && !drvdata->removed)
			queue_work(system_dfl_wq, &drvdata->battery_work);
		break;
	case HYPERX_CAW_CMD_CHARGING:
	case HYPERX_CAW_EVT_CHARGING:
		if (drvdata->charging != !!data[3]) {
			drvdata->charging = !!data[3];
			changed = true;
		}
		break;
	}
	/* Under the lock so battery_work cannot unregister it meanwhile. */
	if (changed && drvdata->battery)
		power_supply_changed(drvdata->battery);
	spin_unlock_irqrestore(&drvdata->lock, flags);

	return 0;
}

static int hyperx_raw_event(struct hid_device *hdev, struct hid_report *report,
			    u8 *data, int size)
{
	struct hyperx_drvdata *drvdata = hid_get_drvdata(hdev);

	if (!drvdata)
		return 0;

	switch (drvdata->model) {
	case HYPERX_QUADCAST_2:
		return hyperx_qc2_raw_event(drvdata, data, size);
	case HYPERX_CLOUD_ALPHA_WIRELESS:
		return hyperx_caw_raw_event(drvdata, data, size);
	}

	return 0;
}

static int hyperx_caw_probe(struct hyperx_drvdata *drvdata)
{
	struct hid_device *hdev = drvdata->hdev;
	int ret;

	spin_lock_init(&drvdata->lock);
	INIT_DELAYED_WORK(&drvdata->poll_work, hyperx_caw_poll_work);
	INIT_WORK(&drvdata->battery_work, hyperx_caw_battery_work);

	/*
	 * Only the vendor interface carries the battery report.  Check that
	 * it exists first, as hid_validate_values() logs an error otherwise.
	 */
	if (!hid_is_usb(hdev) ||
	    !hdev->report_enum[HID_OUTPUT_REPORT].report_id_hash[HYPERX_CAW_REPORT_ID] ||
	    !hid_validate_values(hdev, HID_OUTPUT_REPORT, HYPERX_CAW_REPORT_ID,
				 0, HYPERX_CAW_REPORT_SIZE - 1))
		return hid_hw_start(hdev, HID_CONNECT_DEFAULT);

	drvdata->battery_desc.name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
						    "hyperx-calphaw-%d",
						    hdev->id);
	if (!drvdata->battery_desc.name)
		return -ENOMEM;
	drvdata->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	drvdata->battery_desc.properties = hyperx_caw_battery_props;
	drvdata->battery_desc.num_properties =
		ARRAY_SIZE(hyperx_caw_battery_props);
	drvdata->battery_desc.get_property = hyperx_caw_battery_get_property;

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret) {
		hid_err(hdev, "hw start failed\n");
		return ret;
	}

	/* Keep the device open so unsolicited reports reach raw_event. */
	ret = hid_hw_open(hdev);
	if (ret) {
		hid_err(hdev, "hw open failed\n");
		hid_hw_stop(hdev);
		return ret;
	}

	WRITE_ONCE(drvdata->battery_iface, true);
	queue_delayed_work(system_dfl_wq, &drvdata->poll_work, 0);

	return 0;
}

static void hyperx_caw_remove(struct hyperx_drvdata *drvdata)
{
	struct power_supply *battery;
	unsigned long flags;

	if (!drvdata->battery_iface)
		return;

	spin_lock_irqsave(&drvdata->lock, flags);
	drvdata->removed = true;
	spin_unlock_irqrestore(&drvdata->lock, flags);
	cancel_work_sync(&drvdata->battery_work);
	cancel_delayed_work_sync(&drvdata->poll_work);
	hid_hw_close(drvdata->hdev);

	spin_lock_irqsave(&drvdata->lock, flags);
	battery = drvdata->battery;
	drvdata->battery = NULL;
	spin_unlock_irqrestore(&drvdata->lock, flags);
	if (battery)
		power_supply_unregister(battery);
}

static int hyperx_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct hyperx_drvdata *drvdata;
	int ret;

	drvdata = devm_kzalloc(&hdev->dev, sizeof(*drvdata), GFP_KERNEL);
	if (!drvdata)
		return -ENOMEM;

	drvdata->hdev = hdev;
	drvdata->model = id->driver_data;
	hid_set_drvdata(hdev, drvdata);

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	if (drvdata->model == HYPERX_CLOUD_ALPHA_WIRELESS)
		return hyperx_caw_probe(drvdata);

	return hid_hw_start(hdev, HID_CONNECT_DEFAULT);
}

static void hyperx_remove(struct hid_device *hdev)
{
	struct hyperx_drvdata *drvdata = hid_get_drvdata(hdev);

	if (drvdata->model == HYPERX_CLOUD_ALPHA_WIRELESS)
		hyperx_caw_remove(drvdata);

	hid_hw_stop(hdev);
}

/* The headset may have been switched on, off or plugged in meanwhile. */
static int hyperx_resume(struct hid_device *hdev)
{
	struct hyperx_drvdata *drvdata = hid_get_drvdata(hdev);

	if (drvdata->model == HYPERX_CLOUD_ALPHA_WIRELESS &&
	    drvdata->battery_iface)
		mod_delayed_work(system_dfl_wq, &drvdata->poll_work, 0);

	return 0;
}

static const struct hid_device_id hyperx_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_HP,
			 USB_PRODUCT_ID_HP_HYPERX_QUADCAST_2),
	  .driver_data = HYPERX_QUADCAST_2 },
	{ HID_USB_DEVICE(USB_VENDOR_ID_HP,
			 USB_PRODUCT_ID_HP_HYPERX_CLOUD_ALPHA_WIRELESS),
	  .driver_data = HYPERX_CLOUD_ALPHA_WIRELESS },
	{ }
};
MODULE_DEVICE_TABLE(hid, hyperx_devices);

static struct hid_driver hyperx_driver = {
	.name			= "hyperx",
	.id_table		= hyperx_devices,
	.probe			= hyperx_probe,
	.remove			= hyperx_remove,
	.input_configured	= hyperx_input_configured,
	.raw_event		= hyperx_raw_event,
	.resume			= pm_ptr(hyperx_resume),
	.reset_resume		= pm_ptr(hyperx_resume),
};
module_hid_driver(hyperx_driver);

MODULE_DESCRIPTION("HID driver for HyperX microphones and headsets");
MODULE_AUTHOR("Benjamin Blume <benjaminblume@posteo.de>");
MODULE_AUTHOR("Miffe <miffe@miffe.org>");
MODULE_LICENSE("GPL");
