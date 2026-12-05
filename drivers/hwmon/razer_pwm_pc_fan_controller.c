// SPDX-License-Identifier: GPL-2.0
/*
 * Razer PWM PC Fan Controller driver
 *
 * Based on a userspace C# driver by Evan Mulawski, a kernel driver
 * derived from it by SlimRG, and partly on code from the OpenRazer project.
 *
 * Copyright (C) 2026 Victor Chernyakin <chernyakin.victor.j@outlook.com>
 *
 * As with all Razer device drivers, this driver was developed by reverse
 * engineering Razer's config program Synapse. The controller's protocol
 * is still not 100% understood, hence some fields here have funny
 * names like "always_1".
 *
 * This driver was developed against firmware version 1.1.0.0. If you're seeing
 * issues, one thing to check is whether your firmware version differs.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/hid.h>
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/sysfs.h>
#include <linux/usb.h>

#define RAZER_PWM_CHANNEL_COUNT		8

#define RAZER_PWM_STATUS_BUSY		0x01
#define RAZER_PWM_STATUS_SUCCESS	0x02
#define RAZER_PWM_STATUS_ERROR		0x03
#define RAZER_PWM_STATUS_TIMEDOUT	0x04
#define RAZER_PWM_STATUS_INVALID	0x05

#define RAZER_PWM_CMD(_command, _payload_len)	\
	.command = cpu_to_be16(_command),	\
	.payload_len = (_payload_len)

#define RAZER_PWM_CMD_GET_SERIAL_NUMBER		RAZER_PWM_CMD(0x0082, 16)
#define RAZER_PWM_CMD_GET_FIRMWARE_VERSION	RAZER_PWM_CMD(0x0087,  4)
#define RAZER_PWM_CMD_GET_FAN_INFO		RAZER_PWM_CMD(0x00B5, 80)
#define RAZER_PWM_CMD_SET_CHANNEL_MODE		RAZER_PWM_CMD(0x0D02,  4)
#define RAZER_PWM_CMD_SET_DUTY_CYCLE		RAZER_PWM_CMD(0x0D0D,  3)
#define RAZER_PWM_CMD_GET_RPM			RAZER_PWM_CMD(0x0D81,  6)

#define RAZER_PWM_CHANNEL_MODE_MANUAL		0x04
#define RAZER_PWM_CHANNEL_MODE_QUIET		0x05
#define RAZER_PWM_CHANNEL_MODE_NORMAL		0x06
#define RAZER_PWM_CHANNEL_MODE_PERFORMANCE	0x07

#define RAZER_PWM_FAN_TYPE_NOT_PRESENT	0
#define RAZER_PWM_FAN_TYPE_4WIRE	1
#define RAZER_PWM_FAN_TYPE_3WIRE	2

struct __packed razer_pwm_report {
	u8 status;
	u8 sequence_number;
	__be16 remaining_count;
	u8 protocol_type;
	u8 payload_len;
	__be16 command;
	union {
		u8 payload[80];

		char serial_number[16]; /* ASCII string, null terminated. */

		struct __packed {
			u8 major;
			u8 minor;
			u8 patch;
			u8 hotfix;
		} firmware_version;

		struct __packed {
			u8 always_5; /* Is this why the channels below are + 5? */
			u8 always_8; /* The number of channels? */
			u8 fan_type[RAZER_PWM_CHANNEL_COUNT];
		} fan_info;

		struct __packed {
			u8 always_1;
			u8 channel_plus_5;
			u8 percent;
		} set_duty_cycle;

		struct __packed {
			u8 always_1;
			u8 channel_plus_5;
			u8 mode;
		} set_channel_mode;

		struct __packed {
			u8 always_1;
			u8 channel_plus_5;
			__be32 rpm;
		} get_rpm;
	};
	u8 checksum;
	u8 reserved;
};
static_assert(sizeof(struct razer_pwm_report) == 90);

struct razer_pwm_dev {
	__dma_from_device_group_begin();
	struct razer_pwm_report report;
	__dma_from_device_group_end();
	struct usb_device *usbdev;
	u8 cached_pwm[RAZER_PWM_CHANNEL_COUNT]; /* [0, 255] */
	bool cached_pwm_might_be_stale[RAZER_PWM_CHANNEL_COUNT];
	u8 fan_type[RAZER_PWM_CHANNEL_COUNT];
	u8 current_sequence_number;
};

static u8 razer_pwm_compute_checksum(const struct razer_pwm_report *report)
{
	u8 checksum = 0;

	/* Not all the report's bytes participate in the checksum. */
	for (int i = 2; i < 88; i++)
		checksum ^= ((const u8 *)report)[i];

	return checksum;
}

static int razer_pwm_send_report(struct razer_pwm_dev *d)
{
	unsigned long timeout;
	int ret;

	++d->current_sequence_number;
	d->current_sequence_number %= 31; /* Synapse also wraps around after 31. */

	d->report.sequence_number = d->current_sequence_number;
	d->report.checksum = razer_pwm_compute_checksum(&d->report);

	ret = usb_control_msg(d->usbdev, usb_sndctrlpipe(d->usbdev, 0),
			      HID_REQ_SET_REPORT,
			      USB_TYPE_CLASS | USB_RECIP_INTERFACE | USB_DIR_OUT,
			      0x300, 0, &d->report, sizeof(d->report),
			      USB_CTRL_SET_TIMEOUT);
	if (ret < 0)
		return ret;
	if (ret != sizeof(d->report))
		return -EIO;

	timeout = jiffies + msecs_to_jiffies(500);
	for (;;) {
		msleep(10); /* Synapse seems to use approximately this delay. */

		ret = usb_control_msg(d->usbdev, usb_rcvctrlpipe(d->usbdev, 0),
				      HID_REQ_GET_REPORT,
				      USB_TYPE_CLASS | USB_RECIP_INTERFACE | USB_DIR_IN,
				      0x300, 0, &d->report, sizeof(d->report),
				      USB_CTRL_GET_TIMEOUT);
		if (ret < 0)
			return ret;
		if (ret != sizeof(d->report))
			return -EIO;

		if (d->report.checksum != razer_pwm_compute_checksum(&d->report))
			return -EIO;

		if (d->report.sequence_number != d->current_sequence_number ||
		    d->report.status == RAZER_PWM_STATUS_BUSY) {
			if (time_after(jiffies, timeout))
				return -ETIMEDOUT;

			continue;
		}

		switch (d->report.status) {
		case RAZER_PWM_STATUS_SUCCESS:
			return 0;
		case RAZER_PWM_STATUS_TIMEDOUT:
			return -ETIMEDOUT;
		case RAZER_PWM_STATUS_INVALID:
			return -EINVAL;
		default:
			return -EIO;
		}
	}
}

static int razer_pwm_set_pwm(struct razer_pwm_dev *d, u8 channel, u8 val)
{
	int ret;

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_SET_CHANNEL_MODE,
		.set_channel_mode = {
			.always_1 = 1,
			.channel_plus_5 = channel + 5,
			.mode = RAZER_PWM_CHANNEL_MODE_MANUAL,
		},
	};
	ret = razer_pwm_send_report(d);
	if (ret)
		return ret;

	/*
	 * The controller's firmware refuses to set any duty cycle lower
	 * than 33% (it rounds up any lower values to 33%, expect of course for
	 * the value 0, which disables the fan). Reflect that behaviour here.
	 */
	if (val != 0)
		val = umax(val, 255 / 3);

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_SET_DUTY_CYCLE,
		.set_duty_cycle = {
			.always_1 = 1,
			.channel_plus_5 = channel + 5,
			.percent = DIV_ROUND_CLOSEST(val * 100, 255),
		},
	};
	ret = razer_pwm_send_report(d);
	d->cached_pwm_might_be_stale[channel] = !!ret;
	if (ret)
		return ret;

	d->cached_pwm[channel] = val;
	return 0;
}

static int razer_pwm_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
				u32 attr, int channel, long *val)
{
	struct razer_pwm_dev *d = dev_get_drvdata(dev);
	int ret;

	switch (type) {
	case hwmon_fan:
		switch (attr) {
		case hwmon_fan_input:
			d->report = (struct razer_pwm_report) {
				RAZER_PWM_CMD_GET_RPM,
				.get_rpm = {
					.always_1 = 1,
					.channel_plus_5 = channel + 5,
				},
			};
			ret = razer_pwm_send_report(d);
			if (ret)
				return ret;

			*val = be32_to_cpu(d->report.get_rpm.rpm);
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
			if (d->cached_pwm_might_be_stale[channel])
				return -ENODATA;

			*val = d->cached_pwm[channel];
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	default:
		return -EOPNOTSUPP;
	}
}

static int razer_pwm_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
				 u32 attr, int channel, long val)
{
	struct razer_pwm_dev *d = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
			if (val < 0 || val > 255)
				return -EINVAL;

			return razer_pwm_set_pwm(d, channel, val);
		default:
			return -EOPNOTSUPP;
		}
	default:
		return -EOPNOTSUPP;
	}
}

static umode_t razer_pwm_hwmon_is_visible(const void *drvdata,
					  enum hwmon_sensor_types type,
					  u32 attr, int channel)
{
	const struct razer_pwm_dev *d = drvdata;

	switch (type) {
	case hwmon_fan:
		switch (attr) {
		case hwmon_fan_input:
			switch (d->fan_type[channel]) {
			case RAZER_PWM_FAN_TYPE_3WIRE:
			case RAZER_PWM_FAN_TYPE_4WIRE:
				return 0444;
			default:
				return 0;
			}
		default:
			return 0;
		}
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
			switch (d->fan_type[channel]) {
			case RAZER_PWM_FAN_TYPE_4WIRE:
				return 0644;
			default:
				return 0;
			}
		default:
			return 0;
		}
	default:
		return 0;
	}
}

static ssize_t firmware_version_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct razer_pwm_dev *d = dev_get_drvdata(dev);
	int ret;

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_GET_FIRMWARE_VERSION,
	};
	ret = razer_pwm_send_report(d);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u.%u.%u.%u\n",
			  d->report.firmware_version.major,
			  d->report.firmware_version.minor,
			  d->report.firmware_version.patch,
			  d->report.firmware_version.hotfix);
}

static ssize_t serial_number_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct razer_pwm_dev *d = dev_get_drvdata(dev);
	int ret;

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_GET_SERIAL_NUMBER,
	};
	ret = razer_pwm_send_report(d);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%.*s\n",
			  (int)sizeof(d->report.serial_number),
			  d->report.serial_number);
}

static const DEVICE_ATTR_RO(firmware_version);
static const DEVICE_ATTR_RO(serial_number);

static const struct attribute *const razer_pwm_attrs[] = {
	&dev_attr_firmware_version.attr,
	&dev_attr_serial_number.attr,
	NULL
};

ATTRIBUTE_GROUPS(razer_pwm);

static const struct hwmon_ops razer_pwm_hwmon_ops = {
	.is_visible = razer_pwm_hwmon_is_visible,
	.read = razer_pwm_hwmon_read,
	.write = razer_pwm_hwmon_write,
};

static const struct hwmon_channel_info *const razer_pwm_hwmon_info[] = {
	HWMON_CHANNEL_INFO(fan,
			   HWMON_F_INPUT, HWMON_F_INPUT,
			   HWMON_F_INPUT, HWMON_F_INPUT,
			   HWMON_F_INPUT, HWMON_F_INPUT,
			   HWMON_F_INPUT, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm,
			   HWMON_PWM_INPUT, HWMON_PWM_INPUT,
			   HWMON_PWM_INPUT, HWMON_PWM_INPUT,
			   HWMON_PWM_INPUT, HWMON_PWM_INPUT,
			   HWMON_PWM_INPUT, HWMON_PWM_INPUT),
	NULL
};

static const struct hwmon_chip_info razer_pwm_chip_info = {
	.ops = &razer_pwm_hwmon_ops,
	.info = razer_pwm_hwmon_info,
};

static int razer_pwm_suspend(struct usb_interface *intf, pm_message_t message)
{
	return 0;
}

static int razer_pwm_resume(struct usb_interface *intf)
{
	struct razer_pwm_dev *d = usb_get_intfdata(intf);

	for (int channel = 0; channel < RAZER_PWM_CHANNEL_COUNT; channel++) {
		if (d->fan_type[channel] == RAZER_PWM_FAN_TYPE_4WIRE)
			(void)razer_pwm_set_pwm(d, channel, d->cached_pwm[channel]);
	}

	return 0;
}

static int razer_pwm_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct device *hwmon_dev;
	struct razer_pwm_dev *d;
	int ret;

	d = devm_kzalloc(&intf->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	d->usbdev = interface_to_usbdev(intf);
	usb_set_intfdata(intf, d);

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_GET_FAN_INFO,
	};
	ret = razer_pwm_send_report(d);
	if (ret)
		return ret;

	memcpy(d->fan_type, d->report.fan_info.fan_type, sizeof(d->fan_type));

	/* Set fans to 50% by default. */
	memset(d->cached_pwm, 127, sizeof(d->cached_pwm));
	razer_pwm_resume(intf);

	hwmon_dev = devm_hwmon_device_register_with_info(&intf->dev,
							 "razer_pwm_pc_fan_controller",
							 d,
							 &razer_pwm_chip_info,
							 razer_pwm_groups);
	return PTR_ERR_OR_ZERO(hwmon_dev);
}

static void razer_pwm_disconnect(struct usb_interface *intf) {}

static const struct usb_device_id razer_pwm_table[] = {
	{ USB_DEVICE_INTERFACE_NUMBER(0x1532, 0x0F3C, 0x00) },
	{ }
};
MODULE_DEVICE_TABLE(usb, razer_pwm_table);

static struct usb_driver razer_pwm_driver = {
	.name = "razer_pwm_pc_fan_controller",
	.id_table = razer_pwm_table,
	.probe = razer_pwm_probe,
	.disconnect = razer_pwm_disconnect,
	.suspend = razer_pwm_suspend,
	.resume = razer_pwm_resume,
};
module_usb_driver(razer_pwm_driver);

MODULE_AUTHOR("Victor Chernyakin <chernyakin.victor.j@outlook.com>");
MODULE_DESCRIPTION("Razer PWM PC Fan Controller driver");
MODULE_LICENSE("GPL");
