// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HID driver for Flydigi gaming controllers.
 *
 * Copyright (c) 2026 Mirian Shilakadze <mirian@msh.ge>
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/bug.h>
#include <linux/device.h>
#include <linux/hid.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "hid-ids.h"

#define FLYDIGI_HID_USAGE_PAGE	0xffa00000

#define FLYDIGI_MAGIC1	0x5a
#define FLYDIGI_MAGIC2	0xa5

/*
 * Battery status and level are in the battery byte of the info reply,
 * high nibble is status, low nibble is level.
 */
#define FLYDIGI_BATTERY_LEVEL	GENMASK(3, 0)
#define FLYDIGI_BATTERY_STATUS	GENMASK(7, 4)

#define FLYDIGI_BATTERY_MAX_LEVEL_OLD_PROTO	5
#define FLYDIGI_BATTERY_MAX_LEVEL_NEW_PROTO	10

#define FLYDIGI_LONG_REQ_INTERVAL_MS	30000
#define FLYDIGI_SHORT_REQ_INTERVAL_MS	1500

#define FLYDIGI_REQ_HDR_SIZE		4
#define FLYDIGI_REQ_FRAME_BUF_SIZE	32
#define FLYDIGI_REQ_MAX_PAYLOAD_SIZE	\
	(FLYDIGI_REQ_FRAME_BUF_SIZE - (FLYDIGI_REQ_HDR_SIZE + 1))

#define FLYDIGI_REPLY_HDR_SIZE	5

#define FLYDIGI_CMD_INFO	0x01
#define FLYDIGI_CMD_VERSION	0x07

struct flydigi_drvdata {
	struct hid_device *hdev;
	/*
	 * Protects battery_capacity, battery_status, battery_present and
	 * battery_max_level.
	 */
	spinlock_t lock;

	struct hid_report *report_in, *report_out;

	struct power_supply_desc battery_desc;
	struct power_supply *battery;
	u8 battery_capacity;
	u8 battery_max_level;
	bool battery_present;
	int battery_status;

	struct delayed_work work;
};

static u8 flydigi_calc_checksum(const u8 *data, size_t len)
{
	u8 result = 0;
	size_t i;

	for (i = 0; i < len; i++)
		result += data[i];

	return result;
}

static int flydigi_send_report(struct flydigi_drvdata *drvdata, const u8 *frame,
			       size_t frame_len)
{
	struct hid_report *report_out = drvdata->report_out;
	u32 report_len = hid_report_len(report_out);
	u8 *buf;
	int ret;

	/*
	 * hid_report_len does not count the report id slot for
	 * unnumbered reports.
	 */
	if (report_out->id == 0)
		report_len++;

	if (frame_len >= report_len)
		return -EINVAL;

	buf = hid_alloc_report_buf(report_out, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf[0] = report_out->id;
	memcpy(&buf[1], frame, frame_len);

	ret = hid_hw_output_report(drvdata->hdev, buf, report_len);
	kfree(buf);

	if (ret < 0)
		return ret;
	if ((u32)ret != report_len)
		return -EIO;

	return 0;
}

/*
 * Frame of the requests this driver sends:
 *
 * Offset | Meaning
 * -------+---------------------------------------------
 *  0     | FLYDIGI_MAGIC1
 *  1     | FLYDIGI_MAGIC2
 *  2     | Command of the request, one of FLYDIGI_CMD_*
 *  3     | Length: p + 2 (the length of the body)
 *  4     | Payload, p bytes, may be empty (p = 0)
 *  4 + p | Checksum: 8-bit sum of the body
 *
 *  body   = the command, length and payload
 *  header = bytes 0-3
 *
 * The rest of the report is zero.
 */
static int flydigi_send_cmd(struct flydigi_drvdata *drvdata, u8 cmd,
			    const u8 *payload, size_t payload_len)
{
	u8 frame[FLYDIGI_REQ_FRAME_BUF_SIZE] = {};
	size_t frame_len;
	size_t body_len;

	if (WARN_ON_ONCE(payload_len > FLYDIGI_REQ_MAX_PAYLOAD_SIZE))
		return -EINVAL;

	body_len = payload_len + 2;

	frame[0] = FLYDIGI_MAGIC1;
	frame[1] = FLYDIGI_MAGIC2;
	frame[2] = cmd;
	frame[3] = body_len;
	frame_len = FLYDIGI_REQ_HDR_SIZE;

	if (payload_len > 0) {
		memcpy(&frame[frame_len], payload, payload_len);
		frame_len += payload_len;
	}

	frame[frame_len] = flydigi_calc_checksum(&frame[2], body_len);
	frame_len++;

	return flydigi_send_report(drvdata, frame, frame_len);
}

static bool flydigi_is_single_packet(const u8 *frame)
{
	return frame[3] == 1 && frame[4] == 0;
}

static void flydigi_handle_info_reply(struct flydigi_drvdata *drvdata,
				      const u8 *frame, int frame_len)
{
	u8 battery, battery_level, battery_max_level, battery_capacity;
	int battery_status;
	unsigned long flags;
	bool changed;

	/* Info reply fits in one packet. */
	if (!flydigi_is_single_packet(frame))
		return;

	/* Battery status and level are in byte 11. */
	if (frame_len <= 11)
		return;
	battery = frame[11];

	spin_lock_irqsave(&drvdata->lock, flags);
	battery_max_level = drvdata->battery_max_level;
	spin_unlock_irqrestore(&drvdata->lock, flags);
	if (!battery_max_level)
		return;

	battery_level = FIELD_GET(FLYDIGI_BATTERY_LEVEL, battery);
	if (battery_level > battery_max_level) {
		hid_warn_once(drvdata->hdev,
			      "unexpected battery level %u (max %u), ignoring reply\n",
			      battery_level, battery_max_level);
		return;
	}
	battery_capacity = battery_level * 100 / battery_max_level;

	switch (FIELD_GET(FLYDIGI_BATTERY_STATUS, battery)) {
	case 0:
		battery_status = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	case 1:
		battery_status = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case 2:
		battery_status = POWER_SUPPLY_STATUS_FULL;
		battery_capacity = 100;
		break;
	default:
		battery_status = POWER_SUPPLY_STATUS_UNKNOWN;
		break;
	}

	spin_lock_irqsave(&drvdata->lock, flags);
	changed = !drvdata->battery_present ||
		  drvdata->battery_capacity != battery_capacity ||
		  drvdata->battery_status != battery_status;
	drvdata->battery_capacity = battery_capacity;
	drvdata->battery_status = battery_status;
	drvdata->battery_present = true;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	/*
	 * drvdata->battery is set before hid_device_io_start(), so it is always
	 * set here.
	 */
	if (changed) {
		power_supply_changed(drvdata->battery);
		hid_dbg(drvdata->hdev, "battery: status=%d capacity=%u\n",
			battery_status, battery_capacity);
	}
}

static bool flydigi_is_version_echo(const u8 *frame)
{
	return frame[3] == 2 &&
	       frame[4] == flydigi_calc_checksum(&frame[2], 2);
}

static void flydigi_handle_version_reply(struct flydigi_drvdata *drvdata,
					 const u8 *frame)
{
	unsigned long flags;
	u8 battery_max_level;

	/*
	 * The old protocol echoes back the request. The new protocol replies
	 * with a single packet.
	 */
	if (flydigi_is_single_packet(frame))
		battery_max_level = FLYDIGI_BATTERY_MAX_LEVEL_NEW_PROTO;
	else if (flydigi_is_version_echo(frame))
		battery_max_level = FLYDIGI_BATTERY_MAX_LEVEL_OLD_PROTO;
	else
		return;

	spin_lock_irqsave(&drvdata->lock, flags);
	if (!drvdata->battery_max_level) {
		drvdata->battery_max_level = battery_max_level;
		mod_delayed_work(system_dfl_wq, &drvdata->work, 0);
	}
	spin_unlock_irqrestore(&drvdata->lock, flags);
}

/*
 * Frame of the replies this driver parses:
 *
 * Offset | Meaning
 * -------+-------------------------------------------------------------
 *  0     | FLYDIGI_MAGIC1
 *  1     | FLYDIGI_MAGIC2
 *  2     | Command of the reply, normally the command of the request it
 *        | answers
 *  3     | Number of packets in the reply
 *  4     | Index of the current packet, starting at 0
 *  5-end | Payload, length depends on the command
 *
 *  header = bytes 0-4
 *
 * An unknown command is echoed back as the request frame. Depending on the
 * model, the last byte of the report can hold a checksum. The driver does
 * not check it.
 */
static int flydigi_raw_event(struct hid_device *hdev, struct hid_report *report,
			     u8 *data, int size)
{
	struct flydigi_drvdata *drvdata;
	const u8 *frame;
	int frame_len;

	drvdata = hid_get_drvdata(hdev);
	if (!drvdata)
		return 0;

	if (report != drvdata->report_in)
		return 0;

	if (report->id > 0) {
		frame = &data[1];
		frame_len = size - 1;
	} else {
		frame = data;
		frame_len = size;
	}

	if (frame_len < FLYDIGI_REPLY_HDR_SIZE)
		return 0;
	if (frame[0] != FLYDIGI_MAGIC1 || frame[1] != FLYDIGI_MAGIC2)
		return 0;

	switch (frame[2]) {
	case FLYDIGI_CMD_INFO:
		flydigi_handle_info_reply(drvdata, frame, frame_len);
		break;
	case FLYDIGI_CMD_VERSION:
		flydigi_handle_version_reply(drvdata, frame);
		break;
	default:
		break;
	}

	return 0;
}

static struct hid_report *flydigi_find_report(struct hid_device *hdev,
					      enum hid_report_type report_type)
{
	struct hid_report_enum *report_enum = &hdev->report_enum[report_type];
	struct hid_report *report;

	list_for_each_entry(report, &report_enum->report_list, list) {
		unsigned int usage_page = report->application & HID_USAGE_PAGE;

		if (usage_page != FLYDIGI_HID_USAGE_PAGE)
			continue;
		return report;
	}

	return NULL;
}

static int flydigi_battery_get_property(struct power_supply *psy,
					enum power_supply_property psp,
					union power_supply_propval *val)
{
	struct flydigi_drvdata *drvdata = power_supply_get_drvdata(psy);
	unsigned long flags;
	int ret = 0;
	u8 battery_capacity;
	bool battery_present;
	int battery_status;

	spin_lock_irqsave(&drvdata->lock, flags);
	battery_capacity = drvdata->battery_capacity;
	battery_status = drvdata->battery_status;
	battery_present = drvdata->battery_present;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	switch (psp) {
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = battery_status;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = battery_present;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = battery_capacity;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = drvdata->hdev->name;
		break;
	default:
		ret = -EINVAL;
	}

	return ret;
}

static const enum power_supply_property flydigi_battery_props[] = {
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_MODEL_NAME,
};

static int flydigi_register_battery(struct flydigi_drvdata *drvdata)
{
	struct power_supply_config battery_cfg = { .drv_data = drvdata };
	char *name = devm_kasprintf(&drvdata->hdev->dev, GFP_KERNEL,
				    "flydigi-%s-battery",
				    dev_name(&drvdata->hdev->dev));
	int ret;

	if (!name)
		return -ENOMEM;

	drvdata->battery_desc.name = name;
	drvdata->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	drvdata->battery_desc.properties = flydigi_battery_props;
	drvdata->battery_desc.num_properties = ARRAY_SIZE(flydigi_battery_props);
	drvdata->battery_desc.get_property = flydigi_battery_get_property;

	drvdata->battery = devm_power_supply_register(&drvdata->hdev->dev,
						      &drvdata->battery_desc,
						      &battery_cfg);
	if (IS_ERR(drvdata->battery)) {
		ret = PTR_ERR(drvdata->battery);
		hid_err(drvdata->hdev, "failed to register battery: %d\n", ret);
		drvdata->battery = NULL;
		return ret;
	}

	ret = power_supply_powers(drvdata->battery, &drvdata->hdev->dev);
	if (ret < 0)
		hid_warn(drvdata->hdev,
			 "failed to create battery powers link: %d\n", ret);

	return 0;
}

static void flydigi_request_work(struct work_struct *work)
{
	struct flydigi_drvdata *drvdata =
		container_of(work, struct flydigi_drvdata, work.work);
	int ret;
	u8 battery_max_level, battery_capacity, cmd;
	unsigned long delay_ms, flags;

	spin_lock_irqsave(&drvdata->lock, flags);
	battery_max_level = drvdata->battery_max_level;
	battery_capacity = drvdata->battery_capacity;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	cmd = battery_max_level ? FLYDIGI_CMD_INFO : FLYDIGI_CMD_VERSION;

	/*
	 * Ask again soon while the protocol generation is unknown or the
	 * capacity is 0.
	 */
	delay_ms = (!battery_capacity || !battery_max_level) ?
		FLYDIGI_SHORT_REQ_INTERVAL_MS :
		FLYDIGI_LONG_REQ_INTERVAL_MS;

	ret = flydigi_send_cmd(drvdata, cmd, NULL, 0);
	if (ret)
		hid_dbg(drvdata->hdev, "failed to send cmd 0x%02x: %d\n",
			cmd, ret);

	queue_delayed_work(system_dfl_wq, &drvdata->work,
			   msecs_to_jiffies(delay_ms));
}

static int flydigi_probe(struct hid_device *hdev,
			 const struct hid_device_id *id)
{
	struct flydigi_drvdata *drvdata;
	struct hid_report *report_in, *report_out;
	int ret;

	/* Match hid-generic. */
	hdev->quirks |= HID_QUIRK_INPUT_PER_APP;

	ret = hid_parse(hdev);
	if (ret < 0) {
		hid_err(hdev, "parse failed: %d\n", ret);
		return ret;
	}

	report_in = flydigi_find_report(hdev, HID_INPUT_REPORT);
	report_out = flydigi_find_report(hdev, HID_OUTPUT_REPORT);
	if (!report_in || !report_out)
		return hid_hw_start(hdev, HID_CONNECT_DEFAULT);

	drvdata = devm_kzalloc(&hdev->dev, sizeof(*drvdata), GFP_KERNEL);
	if (!drvdata)
		return -ENOMEM;

	drvdata->hdev = hdev;
	drvdata->report_in = report_in;
	drvdata->report_out = report_out;
	drvdata->battery_status = POWER_SUPPLY_STATUS_UNKNOWN;
	spin_lock_init(&drvdata->lock);
	INIT_DELAYED_WORK(&drvdata->work, flydigi_request_work);

	hid_set_drvdata(hdev, drvdata);

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret < 0) {
		hid_err(hdev, "failed to hw start: %d\n", ret);
		return ret;
	}

	ret = hid_hw_open(hdev);
	if (ret < 0) {
		hid_err(hdev, "failed to hw open: %d\n", ret);
		goto err_stop;
	}

	ret = flydigi_register_battery(drvdata);
	if (ret < 0)
		goto err_close;

	hid_device_io_start(hdev);
	queue_delayed_work(system_dfl_wq, &drvdata->work, 0);

	return 0;
err_close:
	hid_hw_close(hdev);
err_stop:
	hid_hw_stop(hdev);
	return ret;
}

static void flydigi_remove(struct hid_device *hdev)
{
	struct flydigi_drvdata *drvdata = hid_get_drvdata(hdev);

	if (!drvdata) {
		hid_hw_stop(hdev);
		return;
	}

	disable_delayed_work_sync(&drvdata->work);

	hid_hw_close(hdev);
	hid_hw_stop(hdev);
}

static const struct hid_device_id flydigi_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_FLYDIGI, USB_DEVICE_ID_FLYDIGI_APEX5) },
	{ HID_USB_DEVICE(USB_VENDOR_ID_FLYDIGI, USB_DEVICE_ID_FLYDIGI_APEX6) },
	{ }
};
MODULE_DEVICE_TABLE(hid, flydigi_devices);

static struct hid_driver flydigi_driver = {
	.name = "flydigi",
	.id_table = flydigi_devices,
	.probe = flydigi_probe,
	.remove = flydigi_remove,
	.raw_event = flydigi_raw_event,
};
module_hid_driver(flydigi_driver);

MODULE_AUTHOR("Mirian Shilakadze <mirian@msh.ge>");
MODULE_DESCRIPTION("HID driver for Flydigi gaming controllers");
MODULE_LICENSE("GPL");
