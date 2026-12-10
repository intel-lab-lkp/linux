// SPDX-License-Identifier: GPL-2.0-only
/*
 * HID driver for the Lenovo Tab P12 Pro (TB-Q706F) keyboard dock
 *
 * The detachable keyboard of the Lenovo Tab P12 Pro attaches through a pogo
 * connector. On the tablet side it is served by a host MCU that is always
 * present as an I2C-HID device (17EF:6127), whether or not a keyboard is
 * attached; there is no detect GPIO. The keyboard touchpad is a second
 * I2C-HID device (Elan 04F3:31F3) behind the same MCU and is handled by
 * hid-multitouch.
 *
 * The MCU reports its state in a vendor defined input report (ID 6). Byte 1
 * is a status bitmap, as used by the Lenovo downstream kernel:
 *
 *   bit 0    keyboard online
 *   bit 3    charging cradle connected
 *   bit 4-5  keyboard state (0 working, 1 sleeping, 2 stopped)
 *   bit 6    touchpad suspended
 *   bit 7    keyboard cover closed
 *
 * Byte 7 is the battery level of the keyboard in percent (the keyboard has
 * its own battery and also works detached, over Bluetooth).
 *
 * This driver exposes:
 *  - "keyboard not attached or stopped" as SW_TABLET_MODE,
 *  - the keyboard battery as a power supply,
 *  - the touchpad state, which the keyboard switches itself with its
 *    touchpad key, as KEY_TOUCHPAD_ON / KEY_TOUCHPAD_OFF,
 *  - the speaker-mute and mic-mute key LEDs. They are driven, like the
 *    Lenovo Android HAL does, with the undeclared output report 4: one byte,
 *    bit 0 speaker mute, bit 1 mic mute.
 *
 * The touchpad forgets its Windows Precision Touchpad mode whenever the MCU
 * is reset, which i2c-hid does when it probes this device, and then stays
 * silent, interrupt included, until the host sends the PTP start sequence
 * again. hid-multitouch only does that when the touchpad itself is probed or
 * opened, so after probe and resume this driver sends the sequence the stock
 * Android stack sends: read the contact count maximum and the PTP
 * certificate, then set normal latency, touchpad input mode and the surface
 * and button switches.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/device/bus.h>
#include <linux/hid.h>
#include <linux/input.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "hid-ids.h"

#define Q706F_STATUS_REPORT		0x06
#define Q706F_STATUS_SIZE		14
#define Q706F_STATUS_ONLINE		BIT(0)
#define Q706F_STATUS_STATE		GENMASK(5, 4)
#define Q706F_STATUS_TP_OFF		BIT(6)
#define Q706F_STATE_STOPPED		2
#define Q706F_BATTERY_BYTE		7
#define Q706F_LED_REPORT		0x04
#define Q706F_LED_MUTE			BIT(0)
#define Q706F_LED_MICMUTE		BIT(1)

#define Q706F_TP_INIT_DELAY_MS		1000
#define Q706F_TP_INIT_TRIES		15

struct q706f_kbd {
	struct hid_device *hdev;
	struct input_dev *input;
	struct power_supply *battery;
	struct power_supply_desc battery_desc;
	struct led_classdev led_mute;
	struct led_classdev led_micmute;
	struct mutex led_lock;		/* led_bits and the output report */
	u8 led_bits;
	struct work_struct led_work;
	struct delayed_work tp_work;
	int tp_tries;
	bool online;
	int tp_off;			/* -1: unknown */
	int capacity;			/* -1: not reported yet */
};

static int q706f_leds_write(struct q706f_kbd *kbd)
{
	u8 *buf;
	int ret;

	buf = kmalloc(2, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	buf[0] = Q706F_LED_REPORT;
	buf[1] = kbd->led_bits;
	ret = hid_hw_output_report(kbd->hdev, buf, 2);
	kfree(buf);

	return ret < 0 ? ret : 0;
}

static int q706f_led_set(struct q706f_kbd *kbd, u8 bit,
			 enum led_brightness value)
{
	guard(mutex)(&kbd->led_lock);

	if (value)
		kbd->led_bits |= bit;
	else
		kbd->led_bits &= ~bit;

	/* Detached: the bits are sent again when the keyboard comes back. */
	return kbd->online ? q706f_leds_write(kbd) : 0;
}

static int q706f_led_mute_set(struct led_classdev *cdev,
			      enum led_brightness value)
{
	struct q706f_kbd *kbd = container_of(cdev, struct q706f_kbd, led_mute);

	return q706f_led_set(kbd, Q706F_LED_MUTE, value);
}

static int q706f_led_micmute_set(struct led_classdev *cdev,
				 enum led_brightness value)
{
	struct q706f_kbd *kbd = container_of(cdev, struct q706f_kbd,
					     led_micmute);

	return q706f_led_set(kbd, Q706F_LED_MICMUTE, value);
}

static void q706f_led_work(struct work_struct *work)
{
	struct q706f_kbd *kbd = container_of(work, struct q706f_kbd, led_work);

	guard(mutex)(&kbd->led_lock);

	if (kbd->online)
		q706f_leds_write(kbd);
}

static int q706f_tp_match(struct device *dev, const void *data)
{
	struct hid_device *hdev = to_hid_device(dev);

	return hdev->bus == BUS_I2C && hdev->vendor == USB_VENDOR_ID_ELAN &&
	       hdev->product == I2C_DEVICE_ID_ELAN_Q706F_TOUCHPAD;
}

static int q706f_tp_start(struct hid_device *tp)
{
	static const struct {
		u8 id;
		u16 len;
		u8 val;
		bool set;
	} seq[] = {
		{ 0x02, 2, 0, false },		/* contact count maximum */
		{ 0x06, 257, 0, false },	/* PTP certificate */
		{ 0x07, 2, 0x00, true },	/* latency mode: normal */
		{ 0x03, 2, 0x03, true },	/* input mode: touchpad */
		{ 0x05, 2, 0x03, true },	/* surface and button switch on */
	};
	u8 *buf;
	int i, ret = 0;

	buf = kmalloc(257, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(seq); i++) {
		buf[0] = seq[i].id;
		buf[1] = seq[i].val;
		ret = hid_hw_raw_request(tp, seq[i].id, buf, seq[i].len,
					 HID_FEATURE_REPORT,
					 seq[i].set ? HID_REQ_SET_REPORT :
						      HID_REQ_GET_REPORT);
		/* Only the writes have to succeed. */
		if (ret < 0 && seq[i].set)
			break;
		ret = 0;
	}
	kfree(buf);

	return ret;
}

static void q706f_tp_work(struct work_struct *work)
{
	struct q706f_kbd *kbd = container_of(to_delayed_work(work),
					     struct q706f_kbd, tp_work);
	struct device *dev;
	int ret = -ENODEV;

	dev = bus_find_device(&hid_bus_type, NULL, NULL, q706f_tp_match);
	if (dev) {
		device_lock(dev);
		/* Only once hid-multitouch has started it. */
		if (dev->driver)
			ret = q706f_tp_start(to_hid_device(dev));
		device_unlock(dev);
		put_device(dev);
	}

	if (!ret)
		hid_dbg(kbd->hdev, "touchpad started\n");
	else if (++kbd->tp_tries < Q706F_TP_INIT_TRIES)
		schedule_delayed_work(&kbd->tp_work,
				      msecs_to_jiffies(Q706F_TP_INIT_DELAY_MS));
	else
		hid_warn(kbd->hdev, "touchpad not started: %d\n", ret);
}

static void q706f_tp_schedule(struct q706f_kbd *kbd)
{
	kbd->tp_tries = 0;
	/* The touchpad does not answer for a moment after an MCU reset. */
	mod_delayed_work(system_wq, &kbd->tp_work,
			 msecs_to_jiffies(Q706F_TP_INIT_DELAY_MS));
}

static const enum power_supply_property q706f_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_MODEL_NAME,
};

static int q706f_battery_get(struct power_supply *psy,
			     enum power_supply_property psp,
			     union power_supply_propval *val)
{
	struct q706f_kbd *kbd = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = kbd->online && kbd->capacity >= 0;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (!kbd->online || kbd->capacity < 0)
			return -ENODATA;
		val->intval = kbd->capacity;
		return 0;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "Lenovo Tab P12 Pro keyboard";
		return 0;
	default:
		return -EINVAL;
	}
}

static void q706f_report_key(struct input_dev *input, unsigned int key)
{
	input_report_key(input, key, 1);
	input_sync(input);
	input_report_key(input, key, 0);
	input_sync(input);
}

static void q706f_handle_status(struct q706f_kbd *kbd, const u8 *data,
				int size)
{
	bool online, was_online;
	int capacity = -1;
	u8 state;

	if (size < 2)
		return;

	online = data[1] & Q706F_STATUS_ONLINE;
	state = FIELD_GET(Q706F_STATUS_STATE, data[1]);
	if (online && size > Q706F_BATTERY_BYTE &&
	    data[Q706F_BATTERY_BYTE] <= 100)
		capacity = data[Q706F_BATTERY_BYTE];

	input_report_switch(kbd->input, SW_TABLET_MODE,
			    !online || state == Q706F_STATE_STOPPED);
	input_sync(kbd->input);

	if (online) {
		int tp_off = !!(data[1] & Q706F_STATUS_TP_OFF);

		/* Only changes: nothing to show at attach or probe. */
		if (kbd->tp_off >= 0 && tp_off != kbd->tp_off)
			q706f_report_key(kbd->input, tp_off ? KEY_TOUCHPAD_OFF :
							      KEY_TOUCHPAD_ON);
		kbd->tp_off = tp_off;
	}

	scoped_guard(mutex, &kbd->led_lock) {
		was_online = kbd->online;
		kbd->online = online;
	}
	if (capacity >= 0 || !online)
		kbd->capacity = capacity;
	power_supply_changed(kbd->battery);

	/* This can run in atomic context, the LED update sleeps. */
	if (online && !was_online && kbd->led_bits)
		schedule_work(&kbd->led_work);
}

static int q706f_raw_event(struct hid_device *hdev, struct hid_report *report,
			   u8 *data, int size)
{
	struct q706f_kbd *kbd = hid_get_drvdata(hdev);

	if (report->id == Q706F_STATUS_REPORT)
		q706f_handle_status(kbd, data, size);

	return 0;
}

/*
 * The MCU sends the status report on its own only on changes and once after
 * reset, i.e. while i2c-hid is still probing. Ask for it.
 */
static void q706f_read_status(struct q706f_kbd *kbd)
{
	u8 *buf;
	int ret;

	buf = kzalloc(Q706F_STATUS_SIZE, GFP_KERNEL);
	if (!buf)
		return;

	ret = hid_hw_raw_request(kbd->hdev, Q706F_STATUS_REPORT, buf,
				 Q706F_STATUS_SIZE, HID_INPUT_REPORT,
				 HID_REQ_GET_REPORT);
	if (ret > 0)
		q706f_handle_status(kbd, buf, ret);
	else
		hid_warn(kbd->hdev, "cannot read the keyboard status: %d\n",
			 ret);
	kfree(buf);
}

static int q706f_register_led(struct q706f_kbd *kbd, struct led_classdev *led,
			      const char *function, const char *trigger,
			      int (*set)(struct led_classdev *,
					 enum led_brightness))
{
	struct device *dev = &kbd->hdev->dev;

	led->name = devm_kasprintf(dev, GFP_KERNEL, "%s::%s", dev_name(dev),
				   function);
	if (!led->name)
		return -ENOMEM;
	led->default_trigger = trigger;
	led->max_brightness = 1;
	led->flags = LED_HW_PLUGGABLE;
	led->brightness_set_blocking = set;

	return devm_led_classdev_register(dev, led);
}

static int q706f_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct power_supply_config psy_cfg = {};
	struct q706f_kbd *kbd;
	int ret;

	kbd = devm_kzalloc(&hdev->dev, sizeof(*kbd), GFP_KERNEL);
	if (!kbd)
		return -ENOMEM;

	kbd->hdev = hdev;
	kbd->capacity = -1;
	kbd->tp_off = -1;
	ret = devm_mutex_init(&hdev->dev, &kbd->led_lock);
	if (ret)
		return ret;
	INIT_WORK(&kbd->led_work, q706f_led_work);
	INIT_DELAYED_WORK(&kbd->tp_work, q706f_tp_work);
	hid_set_drvdata(hdev, kbd);

	kbd->input = devm_input_allocate_device(&hdev->dev);
	if (!kbd->input)
		return -ENOMEM;

	kbd->input->name = "Lenovo Tab P12 Pro keyboard dock";
	kbd->input->phys = hdev->phys;
	kbd->input->id.bustype = hdev->bus;
	kbd->input->id.vendor = hdev->vendor;
	kbd->input->id.product = hdev->product;
	kbd->input->id.version = hdev->version;
	input_set_capability(kbd->input, EV_SW, SW_TABLET_MODE);
	input_set_capability(kbd->input, EV_KEY, KEY_TOUCHPAD_ON);
	input_set_capability(kbd->input, EV_KEY, KEY_TOUCHPAD_OFF);
	/* No keyboard until the MCU says otherwise. */
	__set_bit(SW_TABLET_MODE, kbd->input->sw);

	ret = input_register_device(kbd->input);
	if (ret)
		return ret;

	kbd->battery_desc.name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
						"lenovo-q706f-keyboard-%s",
						dev_name(&hdev->dev));
	if (!kbd->battery_desc.name)
		return -ENOMEM;
	kbd->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	kbd->battery_desc.properties = q706f_battery_props;
	kbd->battery_desc.num_properties = ARRAY_SIZE(q706f_battery_props);
	kbd->battery_desc.get_property = q706f_battery_get;
	psy_cfg.drv_data = kbd;
	kbd->battery = devm_power_supply_register(&hdev->dev,
						  &kbd->battery_desc, &psy_cfg);
	if (IS_ERR(kbd->battery))
		return PTR_ERR(kbd->battery);

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret)
		return ret;

	/* Keep the device open so that status reports are always delivered. */
	ret = hid_hw_open(hdev);
	if (ret)
		goto err_stop;

	q706f_read_status(kbd);

	ret = q706f_register_led(kbd, &kbd->led_mute, "mute", "audio-mute",
				 q706f_led_mute_set);
	if (!ret)
		ret = q706f_register_led(kbd, &kbd->led_micmute, "micmute",
					 "audio-micmute",
					 q706f_led_micmute_set);
	if (ret)
		goto err_close;

	q706f_tp_schedule(kbd);

	return 0;

err_close:
	hid_hw_close(hdev);
err_stop:
	hid_hw_stop(hdev);
	return ret;
}

static void q706f_remove(struct hid_device *hdev)
{
	struct q706f_kbd *kbd = hid_get_drvdata(hdev);

	/* The LEDs are unregistered (devm) after this: no more output reports. */
	scoped_guard(mutex, &kbd->led_lock)
		kbd->online = false;
	cancel_work_sync(&kbd->led_work);
	cancel_delayed_work_sync(&kbd->tp_work);
	hid_hw_close(hdev);
	hid_hw_stop(hdev);
}

static int q706f_resume(struct hid_device *hdev)
{
	q706f_tp_schedule(hid_get_drvdata(hdev));

	return 0;
}

static const struct hid_device_id q706f_devices[] = {
	{ HID_I2C_DEVICE(USB_VENDOR_ID_LENOVO,
			 I2C_DEVICE_ID_LENOVO_Q706F_KEYBOARD) },
	{ }
};
MODULE_DEVICE_TABLE(hid, q706f_devices);

static struct hid_driver q706f_driver = {
	.name = "lenovo-q706f",
	.id_table = q706f_devices,
	.probe = q706f_probe,
	.remove = q706f_remove,
	.raw_event = q706f_raw_event,
	.resume = pm_ptr(q706f_resume),
	.reset_resume = pm_ptr(q706f_resume),
};
module_hid_driver(q706f_driver);

MODULE_DESCRIPTION("HID driver for the Lenovo Tab P12 Pro keyboard dock");
MODULE_LICENSE("GPL");
