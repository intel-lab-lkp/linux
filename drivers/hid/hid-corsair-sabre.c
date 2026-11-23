// SPDX-License-Identifier: GPL-2.0-only
/*
 * HID driver for the Corsair Sabre v2 Pro wireless receiver
 *
 * Exposes the battery level, charging state and voltage of the paired
 * mouse as a power_supply.
 *
 * The receiver's vendor interface accepts output report 0x08 with 16 data
 * bytes: a command byte, zero padding, and a trailing checksum chosen so
 * that all 17 bytes (including the report ID) sum to 0x55. Replies arrive
 * as input report 0x08 with the same layout:
 *
 *   [0] report ID (0x08)
 *   [1] command
 *   [5] payload length
 *   [6] payload ...
 *   [16] checksum
 *
 * Command 0x03 (status): payload[0] is 1 if the mouse is connected.
 * Command 0x04 (battery): payload[0] is the level in percent, payload[1] is
 * 1 while charging, payload[2..3] is the battery voltage in mV (big endian).
 *
 * The level is derived from the voltage and therefore reads high while the
 * mouse is charging, and settles over a minute or two after the charging
 * cable is removed. The charging flag stays set at 100%, so it cannot be
 * used to detect a full battery.
 *
 * The receiver also sends unsolicited event reports (command 0x0a) whose
 * payload[0] holds flags: 0x40 when the power state changes (charging cable
 * plugged or unplugged, mouse switched on) and 0x01 when the DPI changes.
 * A power event triggers an immediate refresh. Switching the mouse off is
 * not reported, so polling is still needed to notice it.
 */

#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/hid.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "hid-ids.h"

#define SABRE_REPORT_ID		0x08
#define SABRE_REPORT_SIZE	17
#define SABRE_CHECKSUM		0x55

#define SABRE_CMD_STATUS	0x03
#define SABRE_CMD_BATTERY	0x04
#define SABRE_CMD_EVENT		0x0a

#define SABRE_EVENT_POWER	BIT(6)

#define SABRE_PAYLOAD		6
#define SABRE_TIMEOUT_MS	500
#define SABRE_POLL_INTERVAL_S	30
/*
 * Used while the mouse is disconnected, as the receiver doesn't always report
 * it (re)connecting, and after a failed read.
 */
#define SABRE_POLL_RETRY_S	5
/*
 * The receiver can take a few seconds to answer again after a system resume,
 * so only warn if reads keep failing.
 */
#define SABRE_MAX_FAILURES	3

struct sabre_drvdata {
	struct hid_device *hdev;
	struct power_supply *battery;
	struct power_supply_desc battery_desc;
	struct delayed_work poll_work;

	/* Serialises commands sent to the receiver */
	struct mutex cmd_lock;
	/* Protects pending_cmd, response and polling */
	spinlock_t lock;
	struct completion done;
	u8 pending_cmd;
	u8 response[SABRE_REPORT_SIZE];
	bool polling;

	/* Consecutive failed reads, only touched by poll_work */
	unsigned int failures;
	bool connected;
	bool charging;
	int capacity;
	int voltage_mv;
};

static enum power_supply_property sabre_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static u8 sabre_checksum(const u8 *buf, size_t len)
{
	u8 sum = 0;

	while (len--)
		sum += *buf++;
	return sum;
}

static int sabre_command(struct sabre_drvdata *drvdata, u8 cmd, u8 *resp)
{
	struct hid_device *hdev = drvdata->hdev;
	unsigned long flags;
	u8 *buf;
	int ret;

	buf = kzalloc(SABRE_REPORT_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf[0] = SABRE_REPORT_ID;
	buf[1] = cmd;
	buf[SABRE_REPORT_SIZE - 1] = SABRE_CHECKSUM -
		sabre_checksum(buf, SABRE_REPORT_SIZE - 1);

	mutex_lock(&drvdata->cmd_lock);

	spin_lock_irqsave(&drvdata->lock, flags);
	drvdata->pending_cmd = cmd;
	reinit_completion(&drvdata->done);
	spin_unlock_irqrestore(&drvdata->lock, flags);

	ret = hid_hw_raw_request(hdev, SABRE_REPORT_ID, buf, SABRE_REPORT_SIZE,
				 HID_OUTPUT_REPORT, HID_REQ_SET_REPORT);
	if (ret < 0)
		goto out;

	if (!wait_for_completion_timeout(&drvdata->done,
					 msecs_to_jiffies(SABRE_TIMEOUT_MS))) {
		ret = -ETIMEDOUT;
		goto out;
	}

	spin_lock_irqsave(&drvdata->lock, flags);
	memcpy(resp, drvdata->response, SABRE_REPORT_SIZE);
	spin_unlock_irqrestore(&drvdata->lock, flags);
	ret = 0;

out:
	spin_lock_irqsave(&drvdata->lock, flags);
	drvdata->pending_cmd = 0;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	mutex_unlock(&drvdata->cmd_lock);
	kfree(buf);
	return ret;
}

static int sabre_refresh(struct sabre_drvdata *drvdata)
{
	u8 resp[SABRE_REPORT_SIZE];
	bool connected, charging = false;
	/* Keep the last known values while the mouse is disconnected */
	int capacity = drvdata->capacity, voltage_mv = drvdata->voltage_mv;
	bool changed;
	int ret;

	ret = sabre_command(drvdata, SABRE_CMD_STATUS, resp);
	if (ret)
		return ret;

	connected = resp[SABRE_PAYLOAD];
	if (connected) {
		ret = sabre_command(drvdata, SABRE_CMD_BATTERY, resp);
		if (ret)
			return ret;

		capacity = clamp_t(int, resp[SABRE_PAYLOAD], 0, 100);
		charging = resp[SABRE_PAYLOAD + 1];
		voltage_mv = get_unaligned_be16(&resp[SABRE_PAYLOAD + 2]);
	}

	changed = connected != drvdata->connected ||
		  charging != drvdata->charging ||
		  capacity != drvdata->capacity;

	drvdata->connected = connected;
	drvdata->charging = charging;
	drvdata->capacity = capacity;
	drvdata->voltage_mv = voltage_mv;

	/* The first refresh runs in probe, before the battery is registered */
	if (changed && drvdata->battery)
		power_supply_changed(drvdata->battery);

	return 0;
}

static void sabre_poll_work(struct work_struct *work)
{
	struct sabre_drvdata *drvdata = container_of(to_delayed_work(work),
		struct sabre_drvdata, poll_work);
	unsigned int interval = SABRE_POLL_INTERVAL_S;
	int ret;

	ret = sabre_refresh(drvdata);
	if (!ret) {
		drvdata->failures = 0;
	} else if (++drvdata->failures == SABRE_MAX_FAILURES) {
		hid_warn(drvdata->hdev, "failed to read battery status: %d\n",
			 ret);
	} else {
		hid_dbg(drvdata->hdev, "failed to read battery status: %d\n",
			ret);
	}

	if (ret || !drvdata->connected)
		interval = SABRE_POLL_RETRY_S;

	schedule_delayed_work(&drvdata->poll_work, secs_to_jiffies(interval));
}

static void sabre_start_polling(struct sabre_drvdata *drvdata,
				unsigned long delay)
{
	unsigned long flags;

	spin_lock_irqsave(&drvdata->lock, flags);
	drvdata->polling = true;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	schedule_delayed_work(&drvdata->poll_work, delay);
}

static void sabre_stop_polling(struct sabre_drvdata *drvdata)
{
	unsigned long flags;

	spin_lock_irqsave(&drvdata->lock, flags);
	drvdata->polling = false;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	cancel_delayed_work_sync(&drvdata->poll_work);
}

static int sabre_battery_get_property(struct power_supply *psy,
				      enum power_supply_property prop,
				      union power_supply_propval *val)
{
	struct sabre_drvdata *drvdata = power_supply_get_drvdata(psy);

	switch (prop) {
	case POWER_SUPPLY_PROP_PRESENT:
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = drvdata->connected;
		return 0;
	/*
	 * UPower ignores a device-scope supply for good if capacity can't be
	 * read when it first sees it, e.g. at boot before the first poll or
	 * with the mouse asleep. It uses online to hide it while disconnected.
	 */
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = drvdata->capacity;
		return 0;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = drvdata->hdev->name;
		return 0;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Corsair";
		return 0;
	default:
		break;
	}

	if (!drvdata->connected)
		return -ENODATA;

	switch (prop) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = drvdata->charging ?
			POWER_SUPPLY_STATUS_CHARGING :
			POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = drvdata->voltage_mv * 1000;
		return 0;
	default:
		return -EINVAL;
	}
}

static int sabre_raw_event(struct hid_device *hdev, struct hid_report *report,
			   u8 *data, int size)
{
	struct sabre_drvdata *drvdata = hid_get_drvdata(hdev);
	unsigned long flags;

	if (!drvdata || report->id != SABRE_REPORT_ID ||
	    size < SABRE_REPORT_SIZE)
		return 0;

	if (sabre_checksum(data, SABRE_REPORT_SIZE) != SABRE_CHECKSUM)
		return 0;

	spin_lock_irqsave(&drvdata->lock, flags);
	if (drvdata->pending_cmd && data[1] == drvdata->pending_cmd) {
		memcpy(drvdata->response, data, SABRE_REPORT_SIZE);
		drvdata->pending_cmd = 0;
		complete(&drvdata->done);
	} else if (drvdata->polling && data[1] == SABRE_CMD_EVENT &&
		   (data[SABRE_PAYLOAD] & SABRE_EVENT_POWER)) {
		/* Charging cable plugged or unplugged, or mouse switched on */
		mod_delayed_work(system_percpu_wq, &drvdata->poll_work,
				 msecs_to_jiffies(100));
	}
	spin_unlock_irqrestore(&drvdata->lock, flags);

	/* Let hidraw see the report as well */
	return 0;
}

static int sabre_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct power_supply_config psy_cfg = {};
	struct sabre_drvdata *drvdata;
	struct hid_report_enum *output;
	bool refreshed;
	int ret;

	ret = hid_parse(hdev);
	if (ret) {
		hid_err(hdev, "parse failed: %d\n", ret);
		return ret;
	}

	/* Only the vendor interface carries the battery protocol */
	output = &hdev->report_enum[HID_OUTPUT_REPORT];
	if (!output->report_id_hash[SABRE_REPORT_ID])
		return hid_hw_start(hdev, HID_CONNECT_DEFAULT);

	drvdata = devm_kzalloc(&hdev->dev, sizeof(*drvdata), GFP_KERNEL);
	if (!drvdata)
		return -ENOMEM;

	drvdata->hdev = hdev;
	mutex_init(&drvdata->cmd_lock);
	spin_lock_init(&drvdata->lock);
	init_completion(&drvdata->done);
	INIT_DELAYED_WORK(&drvdata->poll_work, sabre_poll_work);

	drvdata->battery_desc.name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
						    "corsair-sabre-%d-battery",
						    hdev->id);
	if (!drvdata->battery_desc.name)
		return -ENOMEM;

	drvdata->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	drvdata->battery_desc.properties = sabre_battery_props;
	drvdata->battery_desc.num_properties = ARRAY_SIZE(sabre_battery_props);
	drvdata->battery_desc.get_property = sabre_battery_get_property;

	hid_set_drvdata(hdev, drvdata);

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret) {
		hid_err(hdev, "hw start failed: %d\n", ret);
		return ret;
	}

	/* Keep the interrupt endpoint running so replies reach raw_event */
	ret = hid_hw_open(hdev);
	if (ret) {
		hid_err(hdev, "hw open failed: %d\n", ret);
		goto err_stop;
	}

	/* The HID core drops input reports during probe unless asked not to */
	hid_device_io_start(hdev);

	/*
	 * Read the battery once before registering it, so that the first
	 * capacity UPower sees is a real one rather than 0. If this fails,
	 * the poll below retries soon.
	 */
	ret = sabre_refresh(drvdata);
	if (ret)
		hid_dbg(hdev, "initial battery read failed: %d\n", ret);
	else
		hid_dbg(hdev, "initial read: connected=%d capacity=%d\n",
			drvdata->connected, drvdata->capacity);
	refreshed = !ret;

	/*
	 * Register the battery only once the input devices exist. UPower
	 * derives the battery type (mouse, keyboard, ...) from them, and
	 * otherwise briefly reports it as a system battery.
	 */
	psy_cfg.drv_data = drvdata;
	drvdata->battery = devm_power_supply_register(&hdev->dev,
						      &drvdata->battery_desc,
						      &psy_cfg);
	if (IS_ERR(drvdata->battery)) {
		ret = PTR_ERR(drvdata->battery);
		hid_err(hdev, "failed to register battery: %d\n", ret);
		goto err_close;
	}

	sabre_start_polling(drvdata,
			    secs_to_jiffies(refreshed && drvdata->connected ?
					    SABRE_POLL_INTERVAL_S :
					    SABRE_POLL_RETRY_S));
	return 0;

err_close:
	hid_hw_close(hdev);
err_stop:
	hid_hw_stop(hdev);
	return ret;
}

static void sabre_remove(struct hid_device *hdev)
{
	struct sabre_drvdata *drvdata = hid_get_drvdata(hdev);

	if (drvdata) {
		sabre_stop_polling(drvdata);
		hid_hw_close(hdev);
	}

	hid_hw_stop(hdev);
}

static int sabre_suspend(struct hid_device *hdev, pm_message_t message)
{
	struct sabre_drvdata *drvdata = hid_get_drvdata(hdev);

	if (drvdata)
		sabre_stop_polling(drvdata);

	return 0;
}

static int sabre_resume(struct hid_device *hdev)
{
	struct sabre_drvdata *drvdata = hid_get_drvdata(hdev);

	if (drvdata)
		sabre_start_polling(drvdata, 0);

	return 0;
}

static const struct hid_device_id sabre_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_CORSAIR,
			 USB_DEVICE_ID_CORSAIR_SABRE_V2_PRO_RECEIVER) },
	{ }
};
MODULE_DEVICE_TABLE(hid, sabre_devices);

static struct hid_driver sabre_driver = {
	.name = "hid-corsair-sabre",
	.id_table = sabre_devices,
	.probe = sabre_probe,
	.remove = sabre_remove,
	.raw_event = sabre_raw_event,
	.suspend = pm_ptr(sabre_suspend),
	.resume = pm_ptr(sabre_resume),
	.reset_resume = pm_ptr(sabre_resume),
};
module_hid_driver(sabre_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("HID driver for Corsair Sabre v2 Pro wireless receiver battery");
