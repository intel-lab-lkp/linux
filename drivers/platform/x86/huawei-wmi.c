// SPDX-License-Identifier: GPL-2.0
/*
 *  Huawei WMI laptop extras driver
 *
 *  Copyright (C) 2018	      Ayman Bagabas <ayman.bagabas@gmail.com>
 */

#include <linux/acpi.h>
#include <linux/cleanup.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/input.h>
#include <linux/input/sparse-keymap.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/platform_profile.h>
#include <linux/power_supply.h>
#include <linux/sysfs.h>
#include <linux/wmi.h>
#include <acpi/battery.h>

/*
 * Huawei WMI GUIDs
 */
#define HWMI_METHOD_GUID "ABBC0F5B-8EA1-11D1-A000-C90629100000"
#define HWMI_EVENT_GUID "ABBC0F5C-8EA1-11D1-A000-C90629100000"

/* Legacy GUIDs */
#define WMI0_EXPENSIVE_GUID "39142400-C6A3-40fa-BADB-8A2652834100"
#define WMI0_EVENT_GUID "59142400-C6A3-40fa-BADB-8A2652834100"

/* HWMI commands */

enum {
	BATTERY_THRESH_GET		= 0x00001103, /* \GBTT */
	BATTERY_THRESH_SET		= 0x00001003, /* \SBTT */
	FN_LOCK_GET			= 0x00000604, /* \GFRS */
	FN_LOCK_SET			= 0x00000704, /* \SFRS */
	FAN_SPEED_GET			= 0x00000802, /* \GFNS */
	MICMUTE_LED_SET			= 0x00000b04, /* \SMLS */
	PERF_MODE_GET			= 0x00000e04, /* \STUB */
	PERF_MODE_SET			= 0x00000f04, /* \STUB */
	KBDLIGHT_TIMEOUT_SET		= 0x00001106, /* \SKBT */
	KBDLIGHT_TIMEOUT_GET		= 0x00001206, /* \GKBT */
	KBDLIGHT_MODE_GET		= 0x00001306, /* \GKBM */
	KBDLIGHT_MODE_SET		= 0x00001406, /* \SKBM */
};

union hwmi_arg {
	u64 cmd;
	u8 args[8];
};

struct quirk_entry {
	bool battery_reset;
	bool ec_micmute;
	bool report_brightness;
};

static struct quirk_entry *quirks;

struct huawei_wmi_debug {
	struct dentry *root;
	u64 arg;
};

struct huawei_wmi {
	bool battery_available;
	bool fn_lock_available;
	unsigned int fan_mask;

	struct huawei_wmi_debug debug;
	struct led_classdev cdev;
	struct led_classdev kbd_cdev;
	bool kbd_available;
	u8 kbd_saved_mode;
	struct device *dev;
	struct device *pp_dev;

	struct mutex wmi_lock;
};

static struct huawei_wmi *huawei_wmi;

static const struct key_entry huawei_wmi_keymap[] = {
	{ KE_KEY,    0x281, { KEY_BRIGHTNESSDOWN } },
	{ KE_KEY,    0x282, { KEY_BRIGHTNESSUP } },
	{ KE_KEY,    0x283, { KEY_TOUCHPAD_ON } },
	{ KE_KEY,    0x284, { KEY_MUTE } },
	{ KE_KEY,    0x285, { KEY_VOLUMEDOWN } },
	{ KE_KEY,    0x286, { KEY_VOLUMEUP } },
	{ KE_KEY,    0x287, { KEY_MICMUTE } },
	{ KE_KEY,    0x288, { KEY_CAMERA_ACCESS_TOGGLE } },
	{ KE_KEY,    0x289, { KEY_WLAN } },
	// Huawei |M| key
	{ KE_KEY,    0x28a, { KEY_CONFIG } },
	// HONOR YOYO key
	{ KE_KEY,    0x28b, { KEY_NOTIFICATION_CENTER } },
	// HONOR print screen
	{ KE_KEY,    0x28e, { KEY_PRINT } },
	// Keyboard backlit
	{ KE_IGNORE, 0x293, { KEY_KBDILLUMTOGGLE } },
	{ KE_IGNORE, 0x294, { KEY_KBDILLUMUP } },
	{ KE_IGNORE, 0x295, { KEY_KBDILLUMUP } },
	/* Performance mode changed by the EC (Fn+P): smart/performance */
	{ KE_IGNORE, 0x2a0, { KEY_RESERVED } },
	{ KE_IGNORE, 0x2a1, { KEY_RESERVED } },
	/* Touchpad disabled by the EC, see 0x283 */
	{ KE_KEY,    0x2a3, { KEY_TOUCHPAD_OFF } },
	{ KE_KEY,    0x2a7, { KEY_REFRESH_RATE_TOGGLE } },
	/* Keyboard backlight mode changed by the EC (Fn+Space) */
	{ KE_IGNORE, 0x2b1, { KEY_KBDILLUMTOGGLE } },
	{ KE_IGNORE, 0x2b2, { KEY_KBDILLUMTOGGLE } },
	{ KE_IGNORE, 0x2b3, { KEY_KBDILLUMTOGGLE } },
	{ KE_IGNORE, 0x2b4, { KEY_KBDILLUMTOGGLE } },
	// Ignore Ambient Light Sensoring
	{ KE_KEY,    0x2c1, { KEY_RESERVED } },
	{ KE_END,	 0 }
};

static int battery_reset = -1;
static int report_brightness = -1;

module_param(battery_reset, bint, 0444);
MODULE_PARM_DESC(battery_reset,
		"Reset battery charge values to (0-0) before disabling it using (0-100)");
module_param(report_brightness, bint, 0444);
MODULE_PARM_DESC(report_brightness,
		"Report brightness keys.");

/* Quirks */

static int __init dmi_matched(const struct dmi_system_id *dmi)
{
	quirks = dmi->driver_data;
	return 1;
}

static struct quirk_entry quirk_unknown = {
};

static struct quirk_entry quirk_battery_reset = {
	.battery_reset = true,
};

static struct quirk_entry quirk_matebook_x = {
	.ec_micmute = true,
	.report_brightness = true,
};

static const struct dmi_system_id huawei_quirks[] = {
	{
		.callback = dmi_matched,
		.ident = "Huawei MACH-WX9",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HUAWEI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "MACH-WX9"),
		},
		.driver_data = &quirk_battery_reset
	},
	{
		.callback = dmi_matched,
		.ident = "Huawei MateBook X",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HUAWEI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "HUAWEI MateBook X")
		},
		.driver_data = &quirk_matebook_x
	},
	{  }
};

static const struct dmi_system_id huawei_wmi_hwmon_dmi_table[] = {
	{
		.ident = "HONOR MagicBook Pro 16 (DRA-XX)",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HONOR"),
			DMI_MATCH(DMI_PRODUCT_NAME, "DRA-XX"),
		},
	},
	{  }
};

/* Utils */

static int huawei_wmi_call(struct huawei_wmi *huawei,
			   struct acpi_buffer *in, struct acpi_buffer *out)
{
	acpi_status status;

	mutex_lock(&huawei->wmi_lock);
	status = wmi_evaluate_method(HWMI_METHOD_GUID, 0, 1, in, out);
	mutex_unlock(&huawei->wmi_lock);
	if (ACPI_FAILURE(status)) {
		dev_err(huawei->dev, "Failed to evaluate wmi method\n");
		return -ENODEV;
	}

	return 0;
}

/* HWMI takes a 64 bit input and returns either a package with 2 buffers, one of
 * 4 bytes and the other of 256 bytes, or one buffer of size 0x104 (260) bytes.
 * The first 4 bytes are ignored, we ignore the first 4 bytes buffer if we got a
 * package, or skip the first 4 if a buffer of 0x104 is used. The first byte of
 * the remaining 0x100 sized buffer has the return status of every call. In case
 * the return status is non-zero, we return -ENODEV but still copy the returned
 * buffer to the given buffer parameter (buf).
 */
static int huawei_wmi_cmd(u64 arg, u8 *buf, size_t buflen)
{
	struct huawei_wmi *huawei = huawei_wmi;
	struct acpi_buffer out = { ACPI_ALLOCATE_BUFFER, NULL };
	struct acpi_buffer in;
	union acpi_object *obj;
	size_t len;
	int err, i;

	in.length = sizeof(arg);
	in.pointer = &arg;

	/* Some models require calling HWMI twice to execute a command. We evaluate
	 * HWMI and if we get a non-zero return status we evaluate it again.
	 */
	for (i = 0; i < 2; i++) {
		err = huawei_wmi_call(huawei, &in, &out);
		if (err)
			goto fail_cmd;

		obj = out.pointer;
		if (!obj) {
			err = -EIO;
			goto fail_cmd;
		}

		switch (obj->type) {
		/* Models that implement both "legacy" and HWMI tend to return a 0x104
		 * sized buffer instead of a package of 0x4 and 0x100 buffers.
		 */
		case ACPI_TYPE_BUFFER:
			if (obj->buffer.length == 0x104) {
				// Skip the first 4 bytes.
				obj->buffer.pointer += 4;
				len = 0x100;
			} else {
				dev_err(huawei->dev, "Bad buffer length, got %d\n", obj->buffer.length);
				err = -EIO;
				goto fail_cmd;
			}

			break;
		/* HWMI returns a package with 2 buffer elements, one of 4 bytes and the
		 * other is 256 bytes.
		 */
		case ACPI_TYPE_PACKAGE:
			if (obj->package.count != 2) {
				dev_err(huawei->dev, "Bad package count, got %d\n", obj->package.count);
				err = -EIO;
				goto fail_cmd;
			}

			obj = &obj->package.elements[1];
			if (obj->type != ACPI_TYPE_BUFFER) {
				dev_err(huawei->dev, "Bad package element type, got %d\n", obj->type);
				err = -EIO;
				goto fail_cmd;
			}
			len = obj->buffer.length;

			break;
		/* Shouldn't get here! */
		default:
			dev_err(huawei->dev, "Unexpected obj type, got: %d\n", obj->type);
			err = -EIO;
			goto fail_cmd;
		}

		if (!*obj->buffer.pointer)
			break;
	}

	err = (*obj->buffer.pointer) ? -ENODEV : 0;

	if (buf) {
		len = min(buflen, len);
		memcpy(buf, obj->buffer.pointer, len);
	}

fail_cmd:
	kfree(out.pointer);
	return err;
}

/* LEDs */

static int huawei_wmi_micmute_led_set(struct led_classdev *led_cdev,
		enum led_brightness brightness)
{
	/* This is a workaround until the "legacy" interface is implemented. */
	if (quirks && quirks->ec_micmute) {
		char *acpi_method;
		acpi_handle handle;
		acpi_status status;
		union acpi_object args[3];
		struct acpi_object_list arg_list = {
			.pointer = args,
			.count = ARRAY_SIZE(args),
		};

		handle = ec_get_handle();
		if (!handle)
			return -ENODEV;

		args[0].type = args[1].type = args[2].type = ACPI_TYPE_INTEGER;
		args[1].integer.value = 0x04;

		if (acpi_has_method(handle, "SPIN")) {
			acpi_method = "SPIN";
			args[0].integer.value = 0;
			args[2].integer.value = brightness ? 1 : 0;
		} else if (acpi_has_method(handle, "WPIN")) {
			acpi_method = "WPIN";
			args[0].integer.value = 1;
			args[2].integer.value = brightness ? 0 : 1;
		} else {
			return -ENODEV;
		}

		status = acpi_evaluate_object(handle, acpi_method, &arg_list, NULL);
		if (ACPI_FAILURE(status))
			return -ENODEV;

		return 0;
	} else {
		union hwmi_arg arg;

		arg.cmd = MICMUTE_LED_SET;
		arg.args[2] = brightness;

		return huawei_wmi_cmd(arg.cmd, NULL, 0);
	}
}

#define HWMI_KBD_MODE_OFF	0x02
#define HWMI_KBD_MODE_LOW	0x03
#define HWMI_KBD_MODE_HIGH	0x04
#define HWMI_KBD_MODE_AUTO	0x10

static int huawei_wmi_kbd_mode_to_brightness(u8 mode)
{
	switch (mode) {
	case HWMI_KBD_MODE_OFF:
		return 0;
	case HWMI_KBD_MODE_LOW:
	case HWMI_KBD_MODE_AUTO:
		return 1;
	case HWMI_KBD_MODE_HIGH:
		return 2;
	default:
		return -EINVAL;
	}
}

static int huawei_wmi_kbd_mode_get(u8 *mode)
{
	u8 ret[0x100] = { 0 };
	int err;

	err = huawei_wmi_cmd(KBDLIGHT_MODE_GET, ret, sizeof(ret));
	if (err)
		return err;

	*mode = ret[1];
	return 0;
}

static int huawei_wmi_kbd_mode_set(u8 mode)
{
	union hwmi_arg arg;

	arg.cmd = KBDLIGHT_MODE_SET;
	arg.args[2] = mode;
	return huawei_wmi_cmd(arg.cmd, NULL, 0);
}

static enum led_brightness huawei_wmi_kbd_led_get(struct led_classdev *led_cdev)
{
	u8 mode;
	int b;

	if (huawei_wmi_kbd_mode_get(&mode))
		return 0;

	b = huawei_wmi_kbd_mode_to_brightness(mode);
	return b < 0 ? 0 : b;
}

static int huawei_wmi_kbd_led_set(struct led_classdev *led_cdev,
				  enum led_brightness brightness)
{
	static const u8 modes[] = {
		HWMI_KBD_MODE_OFF, HWMI_KBD_MODE_LOW, HWMI_KBD_MODE_HIGH,
	};

	if (brightness >= ARRAY_SIZE(modes))
		return -EINVAL;

	return huawei_wmi_kbd_mode_set(modes[brightness]);
}

static int huawei_wmi_kbd_timeout_get(u16 *seconds)
{
	u8 ret[0x100] = { 0 };
	int err;

	err = huawei_wmi_cmd(KBDLIGHT_TIMEOUT_GET, ret, sizeof(ret));
	if (err)
		return err;

	*seconds = ret[1] | (ret[2] << 8);
	return 0;
}

static int huawei_wmi_kbd_timeout_set(u16 seconds)
{
	union hwmi_arg arg;

	arg.cmd = KBDLIGHT_TIMEOUT_SET;
	arg.args[2] = seconds & 0xff;
	arg.args[3] = (seconds >> 8) & 0xff;
	return huawei_wmi_cmd(arg.cmd, NULL, 0);
}

static ssize_t stop_timeout_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	u16 seconds = 0;
	int err;

	err = huawei_wmi_kbd_timeout_get(&seconds);
	if (err)
		return err;

	return sysfs_emit(buf, "%us\n", seconds);
}

static ssize_t stop_timeout_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	u32 multiplier = 1;
	u32 seconds = 0;
	size_t len = count;
	u32 max;
	int err;
	size_t i;

	if (len && buf[len - 1] == '\n')
		len--;

	if (len) {
		switch (buf[len - 1]) {
		case 's':
			len--;
			break;
		case 'm':
			multiplier = 60;
			len--;
			break;
		case 'h':
			multiplier = 3600;
			len--;
			break;
		case 'd':
			multiplier = 86400;
			len--;
			break;
		}
	}

	if (!len)
		return -EINVAL;

	max = U16_MAX / multiplier;
	for (i = 0; i < len; i++) {
		u32 digit;

		if (buf[i] < '0' || buf[i] > '9')
			return -EINVAL;

		digit = buf[i] - '0';
		if (seconds > max / 10 ||
		    (seconds == max / 10 && digit > max % 10))
			return -ERANGE;
		seconds = seconds * 10 + digit;
	}

	err = huawei_wmi_kbd_timeout_set(seconds * multiplier);
	if (err)
		return err;

	return count;
}

static DEVICE_ATTR_RW(stop_timeout);

static umode_t huawei_wmi_kbd_attr_is_visible(struct kobject *kobj,
					      struct attribute *attr, int n)
{
	if (!acpi_has_method(NULL, "\\GKBT") || !acpi_has_method(NULL, "\\SKBT"))
		return 0;

	return attr->mode;
}

static struct attribute *huawei_wmi_kbd_attrs[] = {
	&dev_attr_stop_timeout.attr,
	NULL
};

static const struct attribute_group huawei_wmi_kbd_group = {
	.is_visible = huawei_wmi_kbd_attr_is_visible,
	.attrs = huawei_wmi_kbd_attrs,
};

static const struct attribute_group *huawei_wmi_kbd_groups[] = {
	&huawei_wmi_kbd_group,
	NULL
};

static void huawei_wmi_kbd_led_setup(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);
	u8 mode = 0;
	int err;

	huawei->kbd_available = false;

	if (!acpi_has_method(NULL, "\\GKBM") || !acpi_has_method(NULL, "\\SKBM"))
		return;

	err = huawei_wmi_kbd_mode_get(&mode);
	if (err || huawei_wmi_kbd_mode_to_brightness(mode) < 0)
		return;

	huawei->kbd_cdev.name = "platform::kbd_backlight";
	huawei->kbd_cdev.max_brightness = 2;
	huawei->kbd_cdev.brightness_set_blocking = huawei_wmi_kbd_led_set;
	huawei->kbd_cdev.brightness_get = huawei_wmi_kbd_led_get;
	huawei->kbd_cdev.flags = LED_BRIGHT_HW_CHANGED;
	huawei->kbd_cdev.groups = huawei_wmi_kbd_groups;

	if (!devm_led_classdev_register(dev, &huawei->kbd_cdev))
		huawei->kbd_available = true;
}

static void huawei_wmi_kbd_led_notify(int code)
{
	static const u8 modes[] = {
		HWMI_KBD_MODE_OFF, HWMI_KBD_MODE_LOW,
		HWMI_KBD_MODE_HIGH, HWMI_KBD_MODE_AUTO,
	};
	int b;

	if (!huawei_wmi || !huawei_wmi->kbd_available)
		return;

	b = huawei_wmi_kbd_mode_to_brightness(modes[code - 0x2b1]);
	if (b < 0)
		return;

	mutex_lock(&huawei_wmi->kbd_cdev.led_access);
	huawei_wmi->kbd_cdev.brightness = b;
	led_classdev_notify_brightness_hw_changed(&huawei_wmi->kbd_cdev, b);
	mutex_unlock(&huawei_wmi->kbd_cdev.led_access);
}

static void huawei_wmi_leds_setup(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	huawei->cdev.name = "platform::micmute";
	huawei->cdev.max_brightness = 1;
	huawei->cdev.brightness_set_blocking = &huawei_wmi_micmute_led_set;
	huawei->cdev.default_trigger = "audio-micmute";
	huawei->cdev.dev = dev;
	huawei->cdev.flags = LED_CORE_SUSPENDRESUME;

	devm_led_classdev_register(dev, &huawei->cdev);
}

/* Battery protection */

static int huawei_wmi_battery_get(int *start, int *end)
{
	u8 ret[0x100];
	int err, i;

	err = huawei_wmi_cmd(BATTERY_THRESH_GET, ret, sizeof(ret));
	if (err)
		return err;

	/* Find the last two non-zero values. Return status is ignored. */
	i = ARRAY_SIZE(ret) - 1;
	do {
		if (start)
			*start = ret[i-1];
		if (end)
			*end = ret[i];
	} while (i > 2 && !ret[i--]);

	return 0;
}

static int huawei_wmi_battery_set(int start, int end)
{
	union hwmi_arg arg;
	int err;

	if (start < 0 || end < 0 || start > 100 || end > 100)
		return -EINVAL;

	arg.cmd = BATTERY_THRESH_SET;
	arg.args[2] = start;
	arg.args[3] = end;

	/* This is an edge case were some models turn battery protection
	 * off without changing their thresholds values. We clear the
	 * values before turning off protection. Sometimes we need a sleep delay to
	 * make sure these values make their way to EC memory.
	 */
	if (quirks && quirks->battery_reset && start == 0 && end == 100) {
		err = huawei_wmi_battery_set(0, 0);
		if (err)
			return err;

		msleep(1000);
	}

	err = huawei_wmi_cmd(arg.cmd, NULL, 0);

	return err;
}

static ssize_t charge_control_start_threshold_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	int err, start;

	err = huawei_wmi_battery_get(&start, NULL);
	if (err)
		return err;

	return sysfs_emit(buf, "%d\n", start);
}

static ssize_t charge_control_end_threshold_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	int err, end;

	err = huawei_wmi_battery_get(NULL, &end);
	if (err)
		return err;

	return sysfs_emit(buf, "%d\n", end);
}

static ssize_t charge_control_thresholds_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	int err, start, end;

	err = huawei_wmi_battery_get(&start, &end);
	if (err)
		return err;

	return sysfs_emit(buf, "%d %d\n", start, end);
}

static ssize_t charge_control_start_threshold_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf, size_t size)
{
	int err, start, end;

	err = huawei_wmi_battery_get(NULL, &end);
	if (err)
		return err;

	if (sscanf(buf, "%d", &start) != 1)
		return -EINVAL;

	err = huawei_wmi_battery_set(start, end);
	if (err)
		return err;

	return size;
}

static ssize_t charge_control_end_threshold_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf, size_t size)
{
	int err, start, end;

	err = huawei_wmi_battery_get(&start, NULL);
	if (err)
		return err;

	if (sscanf(buf, "%d", &end) != 1)
		return -EINVAL;

	err = huawei_wmi_battery_set(start, end);
	if (err)
		return err;

	return size;
}

static ssize_t charge_control_thresholds_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf, size_t size)
{
	int err, start, end;

	if (sscanf(buf, "%d %d", &start, &end) != 2)
		return -EINVAL;

	err = huawei_wmi_battery_set(start, end);
	if (err)
		return err;

	return size;
}

static DEVICE_ATTR_RW(charge_control_start_threshold);
static DEVICE_ATTR_RW(charge_control_end_threshold);
static DEVICE_ATTR_RW(charge_control_thresholds);

static int huawei_wmi_battery_add(struct power_supply *battery, struct acpi_battery_hook *hook)
{
	int err = 0;

	err = device_create_file(&battery->dev, &dev_attr_charge_control_start_threshold);
	if (err)
		return err;

	err = device_create_file(&battery->dev, &dev_attr_charge_control_end_threshold);
	if (err)
		device_remove_file(&battery->dev, &dev_attr_charge_control_start_threshold);

	return err;
}

static int huawei_wmi_battery_remove(struct power_supply *battery, struct acpi_battery_hook *hook)
{
	device_remove_file(&battery->dev, &dev_attr_charge_control_start_threshold);
	device_remove_file(&battery->dev, &dev_attr_charge_control_end_threshold);

	return 0;
}

static struct acpi_battery_hook huawei_wmi_battery_hook = {
	.add_battery = huawei_wmi_battery_add,
	.remove_battery = huawei_wmi_battery_remove,
	.name = "Huawei Battery Extension"
};

static void huawei_wmi_battery_setup(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	huawei->battery_available = true;
	if (huawei_wmi_battery_get(NULL, NULL)) {
		huawei->battery_available = false;
		return;
	}

	battery_hook_register(&huawei_wmi_battery_hook);
	device_create_file(dev, &dev_attr_charge_control_thresholds);
}

static void huawei_wmi_battery_exit(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	if (huawei->battery_available) {
		battery_hook_unregister(&huawei_wmi_battery_hook);
		device_remove_file(dev, &dev_attr_charge_control_thresholds);
	}
}

/* Fn lock */

/* GFRS byte[1] / SFRS byte[2] (FRSR) fn-lock state values */
#define FN_LOCK_ACPI_OFF	1
#define FN_LOCK_ACPI_ON		2
#define FN_LOCK_ACPI_STAT_OK	0

/*
 * Newer Huawei models (e.g. HUAWEI FLMH-XX / MateBook 14 2024) use direct
 * ACPI methods \GFRS / \SFRS (Get/Set Fn key Reversal Status) to control
 * Fn-lock via EC registers 0x6B (read) and 0x6C (write).
 *
 * GFRS response buffer layout:
 *   byte[0] = STAT (FN_LOCK_ACPI_STAT_OK = success)
 *   byte[1] = FN_LOCK_ACPI_OFF (fn-lock off) or FN_LOCK_ACPI_ON (fn-lock on)
 *
 * SFRS argument layout (CreateByteField(Arg0, 0x02, FRSR)):
 *   Value is read from byte[2] of the integer argument, so it must be
 *   passed as (value << 16):
 *   (FN_LOCK_ACPI_OFF << 16) = fn-lock off (writes 0x55 to EC 0x6C)
 *   (FN_LOCK_ACPI_ON  << 16) = fn-lock on  (writes 0x5A to EC 0x6C)
 */

static int huawei_acpi_fn_lock_get(int *on)
{
	union acpi_object acpi_arg;
	struct acpi_object_list arg_list = { .count = 1, .pointer = &acpi_arg };
	struct acpi_buffer output = { ACPI_ALLOCATE_BUFFER, NULL };
	acpi_status status;

	acpi_arg.type = ACPI_TYPE_INTEGER;
	acpi_arg.integer.value = 0;

	status = acpi_evaluate_object(NULL, "\\GFRS", &arg_list, &output);
	if (ACPI_FAILURE(status))
		return -EIO;

	union acpi_object *obj __free(kfree) = output.pointer;
	if (!obj || obj->type != ACPI_TYPE_BUFFER || obj->buffer.length < 2)
		return -ENODATA;

	/* byte[0] = STAT, byte[1] = fn-lock state */
	if (obj->buffer.pointer[0] != FN_LOCK_ACPI_STAT_OK)
		return -EIO;

	switch (obj->buffer.pointer[1]) {
	case FN_LOCK_ACPI_OFF:
		if (on)
			*on = 0;
		break;
	case FN_LOCK_ACPI_ON:
		if (on)
			*on = 1;
		break;
	default:
		return -ENODATA;
	}

	return 0;
}

static int huawei_acpi_fn_lock_set(int on)
{
	union acpi_object acpi_arg;
	struct acpi_object_list arg_list = { .count = 1, .pointer = &acpi_arg };
	struct acpi_buffer output = { ACPI_ALLOCATE_BUFFER, NULL };
	acpi_status status;

	/*
	 * SFRS reads byte[2] of its argument via CreateByteField(Arg0, 0x02).
	 * on=0 → FRSR=FN_LOCK_ACPI_OFF → EC gets 0x55 (fn-lock off)
	 * on=1 → FRSR=FN_LOCK_ACPI_ON  → EC gets 0x5A (fn-lock on)
	 */
	acpi_arg.type = ACPI_TYPE_INTEGER;
	acpi_arg.integer.value = (on ? FN_LOCK_ACPI_ON : FN_LOCK_ACPI_OFF) << 16;

	status = acpi_evaluate_object(NULL, "\\SFRS", &arg_list, &output);
	if (ACPI_FAILURE(status))
		return -EIO;

	union acpi_object *obj __free(kfree) = output.pointer;
	if (!obj || obj->type != ACPI_TYPE_BUFFER || obj->buffer.length < 1)
		return -ENODATA;

	if (obj->buffer.pointer[0] != FN_LOCK_ACPI_STAT_OK)
		return -EIO;

	return 0;
}

static int huawei_wmi_fn_lock_get(int *on)
{
	u8 ret[0x100] = { 0 };
	int err, i;

	/* Newer models: use direct ACPI \GFRS method */
	if (acpi_has_method(NULL, "\\GFRS"))
		return huawei_acpi_fn_lock_get(on);

	/* WMI fallback */
	err = huawei_wmi_cmd(FN_LOCK_GET, ret, 0x100);
	if (err)
		return err;

	/* Find the first non-zero value. Return status is ignored. */
	i = 1;
	do {
		if (on)
			*on = ret[i] - 1; // -1 undefined, 0 off, 1 on.
	} while (i < 0xff && !ret[i++]);

	return 0;
}

static int huawei_wmi_fn_lock_set(int on)
{
	union hwmi_arg arg;

	/* Newer models: use direct ACPI \SFRS method */
	if (acpi_has_method(NULL, "\\SFRS"))
		return huawei_acpi_fn_lock_set(on);

	/* WMI fallback */
	arg.cmd = FN_LOCK_SET;
	arg.args[2] = on + 1; // 0 undefined, 1 off, 2 on.

	return huawei_wmi_cmd(arg.cmd, NULL, 0);
}

static ssize_t fn_lock_state_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	int err, on;

	err = huawei_wmi_fn_lock_get(&on);
	if (err)
		return err;

	return sysfs_emit(buf, "%d\n", on);
}

static ssize_t fn_lock_state_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf, size_t size)
{
	int on, err;

	if (kstrtoint(buf, 10, &on) ||
			on < 0 || on > 1)
		return -EINVAL;

	err = huawei_wmi_fn_lock_set(on);
	if (err)
		return err;

	return size;
}

static DEVICE_ATTR_RW(fn_lock_state);

static void huawei_wmi_fn_lock_setup(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	huawei->fn_lock_available = true;
	if (huawei_wmi_fn_lock_get(NULL)) {
		huawei->fn_lock_available = false;
		return;
	}

	device_create_file(dev, &dev_attr_fn_lock_state);
}

static void huawei_wmi_fn_lock_exit(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	if (huawei->fn_lock_available)
		device_remove_file(dev, &dev_attr_fn_lock_state);
}

/* debugfs */

static void huawei_wmi_debugfs_call_dump(struct seq_file *m, void *data,
		union acpi_object *obj)
{
	struct huawei_wmi *huawei = m->private;
	int i;

	switch (obj->type) {
	case ACPI_TYPE_INTEGER:
		seq_printf(m, "0x%llx", obj->integer.value);
		break;
	case ACPI_TYPE_STRING:
		seq_printf(m, "\"%.*s\"", obj->string.length, obj->string.pointer);
		break;
	case ACPI_TYPE_BUFFER:
		seq_puts(m, "{");
		for (i = 0; i < obj->buffer.length; i++) {
			seq_printf(m, "0x%02x", obj->buffer.pointer[i]);
			if (i < obj->buffer.length - 1)
				seq_puts(m, ",");
		}
		seq_puts(m, "}");
		break;
	case ACPI_TYPE_PACKAGE:
		seq_puts(m, "[");
		for (i = 0; i < obj->package.count; i++) {
			huawei_wmi_debugfs_call_dump(m, huawei, &obj->package.elements[i]);
			if (i < obj->package.count - 1)
				seq_puts(m, ",");
		}
		seq_puts(m, "]");
		break;
	default:
		dev_err(huawei->dev, "Unexpected obj type, got %d\n", obj->type);
		return;
	}
}

static int huawei_wmi_debugfs_call_show(struct seq_file *m, void *data)
{
	struct huawei_wmi *huawei = m->private;
	struct acpi_buffer out = { ACPI_ALLOCATE_BUFFER, NULL };
	struct acpi_buffer in;
	union acpi_object *obj;
	int err;

	in.length = sizeof(u64);
	in.pointer = &huawei->debug.arg;

	err = huawei_wmi_call(huawei, &in, &out);
	if (err)
		return err;

	obj = out.pointer;
	if (!obj) {
		err = -EIO;
		goto fail_debugfs_call;
	}

	huawei_wmi_debugfs_call_dump(m, huawei, obj);

fail_debugfs_call:
	kfree(out.pointer);
	return err;
}

DEFINE_SHOW_ATTRIBUTE(huawei_wmi_debugfs_call);

static void huawei_wmi_debugfs_setup(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	huawei->debug.root = debugfs_create_dir("huawei-wmi", NULL);

	debugfs_create_x64("arg", 0644, huawei->debug.root,
		&huawei->debug.arg);
	debugfs_create_file("call", 0400,
		huawei->debug.root, huawei, &huawei_wmi_debugfs_call_fops);
}

static void huawei_wmi_debugfs_exit(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	debugfs_remove_recursive(huawei->debug.root);
}

/* Input */

static void huawei_wmi_process_key(struct input_dev *idev, int code)
{
	const struct key_entry *key;

	/*
	 * WMI0 uses code 0x80 to indicate a hotkey event.
	 * The actual key is fetched from the method WQ00
	 * using WMI0_EXPENSIVE_GUID.
	 */
	if (code == 0x80) {
		struct acpi_buffer response = { ACPI_ALLOCATE_BUFFER, NULL };
		union acpi_object *obj;
		acpi_status status;

		status = wmi_query_block(WMI0_EXPENSIVE_GUID, 0, &response);
		if (ACPI_FAILURE(status))
			return;

		obj = (union acpi_object *)response.pointer;
		if (obj && obj->type == ACPI_TYPE_INTEGER)
			code = obj->integer.value;

		kfree(response.pointer);
	}

	if (code >= 0x2b1 && code <= 0x2b4)
		huawei_wmi_kbd_led_notify(code);
	if ((code == 0x2a0 || code == 0x2a1) && huawei_wmi->pp_dev)
		platform_profile_notify(huawei_wmi->pp_dev);

	key = sparse_keymap_entry_from_scancode(idev, code);
	if (!key) {
		dev_info(&idev->dev, "Unknown key pressed, code: 0x%04x\n", code);
		return;
	}

	if (quirks && !quirks->report_brightness &&
			(key->sw.code == KEY_BRIGHTNESSDOWN ||
			key->sw.code == KEY_BRIGHTNESSUP))
		return;

	sparse_keymap_report_entry(idev, key, 1, true);
}

static void huawei_wmi_input_notify(union acpi_object *obj, void *context)
{
	struct input_dev *idev = (struct input_dev *)context;

	if (obj && obj->type == ACPI_TYPE_INTEGER)
		huawei_wmi_process_key(idev, obj->integer.value);
	else
		dev_err(&idev->dev, "Bad response type\n");
}

static int huawei_wmi_input_setup(struct device *dev, const char *guid)
{
	struct input_dev *idev;
	acpi_status status;
	int err;

	idev = devm_input_allocate_device(dev);
	if (!idev)
		return -ENOMEM;

	idev->name = "Huawei WMI hotkeys";
	idev->phys = "wmi/input0";
	idev->id.bustype = BUS_HOST;
	idev->dev.parent = dev;

	err = sparse_keymap_setup(idev, huawei_wmi_keymap, NULL);
	if (err)
		return err;

	err = input_register_device(idev);
	if (err)
		return err;

	status = wmi_install_notify_handler(guid, huawei_wmi_input_notify, idev);
	if (ACPI_FAILURE(status))
		return -EIO;

	return 0;
}

static void huawei_wmi_input_exit(struct device *dev, const char *guid)
{
	wmi_remove_notify_handler(guid);
}

/* hwmon fan sensors (\GFNS / 0x0802) */

static int huawei_wmi_fan_read_rpm(int channel, long *val)
{
	u8 ret[0x100] = { 0 };
	u64 cmd = FAN_SPEED_GET | ((u64)channel << 16);
	int err, rpm;

	err = huawei_wmi_cmd(cmd, ret, sizeof(ret));
	if (err)
		return err;

	rpm = ret[1] | (ret[2] << 8);
	if (rpm > 8000) {
		fsleep(5000);
		err = huawei_wmi_cmd(cmd, ret, sizeof(ret));
		if (err)
			return err;

		rpm = ret[1] | (ret[2] << 8);
		if (rpm > 8000)
			return -EAGAIN;
	}

	*val = rpm;
	return 0;
}

static umode_t huawei_wmi_hwmon_is_visible(const void *drvdata,
					   enum hwmon_sensor_types type,
					   u32 attr, int channel)
{
	const struct huawei_wmi *huawei = drvdata;

	if (type == hwmon_fan && attr == hwmon_fan_input &&
	    channel < 2 && (huawei->fan_mask & BIT(channel)))
		return 0444;

	return 0;
}

static int huawei_wmi_hwmon_read(struct device *dev,
				 enum hwmon_sensor_types type,
				 u32 attr, int channel, long *val)
{
	if (type == hwmon_fan && attr == hwmon_fan_input)
		return huawei_wmi_fan_read_rpm(channel, val);

	return -EOPNOTSUPP;
}

static const struct hwmon_ops huawei_wmi_hwmon_ops = {
	.is_visible = huawei_wmi_hwmon_is_visible,
	.read = huawei_wmi_hwmon_read,
};

static const struct hwmon_channel_info * const huawei_wmi_hwmon_info[] = {
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT, HWMON_F_INPUT),
	NULL
};

static const struct hwmon_chip_info huawei_wmi_hwmon_chip_info = {
	.ops = &huawei_wmi_hwmon_ops,
	.info = huawei_wmi_hwmon_info,
};

static void huawei_wmi_hwmon_setup(struct device *dev)
{
	struct device *hwmon;
	long val;
	int channel;

	huawei_wmi->fan_mask = 0;

	if (!IS_REACHABLE(CONFIG_HWMON))
		return;

	if (!acpi_has_method(NULL, "\\GFNS"))
		return;

	if (!dmi_check_system(huawei_wmi_hwmon_dmi_table))
		return;

	for (channel = 0; channel < 2; channel++) {
		if (!huawei_wmi_fan_read_rpm(channel, &val))
			huawei_wmi->fan_mask |= BIT(channel);
	}

	if (!huawei_wmi->fan_mask)
		return;

	hwmon = devm_hwmon_device_register_with_info(dev, "huawei_wmi",
						     huawei_wmi,
						     &huawei_wmi_hwmon_chip_info,
						     NULL);
	if (IS_ERR(hwmon))
		dev_warn(dev, "Failed to register hwmon device: %ld\n",
			 PTR_ERR(hwmon));
}

/* Platform profile (\STUB / 0x0E04 get, 0x0F04 set) */

static int huawei_wmi_pp_probe(void *drvdata, unsigned long *choices)
{
	set_bit(PLATFORM_PROFILE_BALANCED, choices);
	set_bit(PLATFORM_PROFILE_PERFORMANCE, choices);
	return 0;
}

static int huawei_wmi_pp_get(struct device *dev,
			     enum platform_profile_option *profile)
{
	u8 ret[0x100] = { 0 };
	int err;

	err = huawei_wmi_cmd(PERF_MODE_GET, ret, sizeof(ret));
	if (err)
		return err;

	switch (ret[1]) {
	case 0:
		*profile = PLATFORM_PROFILE_BALANCED;
		break;
	case 1:
	case 3:
		*profile = PLATFORM_PROFILE_PERFORMANCE;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int huawei_wmi_pp_set(struct device *dev,
			     enum platform_profile_option profile)
{
	u64 mode;

	switch (profile) {
	case PLATFORM_PROFILE_BALANCED:
		mode = 0;
		break;
	case PLATFORM_PROFILE_PERFORMANCE:
		mode = 1;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return huawei_wmi_cmd(PERF_MODE_SET | (mode << 16), NULL, 0);
}

static const struct platform_profile_ops huawei_wmi_pp_ops = {
	.probe = huawei_wmi_pp_probe,
	.profile_get = huawei_wmi_pp_get,
	.profile_set = huawei_wmi_pp_set,
};

static void huawei_wmi_pp_setup(struct device *dev)
{
	enum platform_profile_option profile;
	struct device *pp;
	int err;

	huawei_wmi->pp_dev = NULL;

	if (!acpi_has_method(NULL, "\\STUB"))
		return;

	err = huawei_wmi_pp_get(dev, &profile);
	if (err)
		return;

	pp = devm_platform_profile_register(dev, "huawei-wmi", huawei_wmi,
					    &huawei_wmi_pp_ops);
	if (IS_ERR(pp))
		dev_warn(dev, "Failed to register platform_profile: %ld\n",
			 PTR_ERR(pp));
	else
		huawei_wmi->pp_dev = pp;
}

/* Huawei driver */

static const struct wmi_device_id huawei_wmi_events_id_table[] = {
	{ .guid_string = WMI0_EVENT_GUID },
	{ .guid_string = HWMI_EVENT_GUID },
	{  }
};

static int huawei_wmi_probe(struct platform_device *pdev)
{
	const struct wmi_device_id *guid = huawei_wmi_events_id_table;
	int err;

	platform_set_drvdata(pdev, huawei_wmi);
	huawei_wmi->dev = &pdev->dev;

	if (wmi_has_guid(HWMI_METHOD_GUID)) {
		mutex_init(&huawei_wmi->wmi_lock);

		huawei_wmi_leds_setup(&pdev->dev);
		huawei_wmi_kbd_led_setup(&pdev->dev);
		huawei_wmi_fn_lock_setup(&pdev->dev);
		huawei_wmi_battery_setup(&pdev->dev);
		huawei_wmi_hwmon_setup(&pdev->dev);
		huawei_wmi_pp_setup(&pdev->dev);
		huawei_wmi_debugfs_setup(&pdev->dev);
	}

	while (*guid->guid_string) {
		if (wmi_has_guid(guid->guid_string)) {
			err = huawei_wmi_input_setup(&pdev->dev, guid->guid_string);
			if (err) {
				dev_err(&pdev->dev, "Failed to setup input on %s\n", guid->guid_string);
				goto err_input;
			}
		}

		guid++;
	}

	return 0;

err_input:
	while (guid > huawei_wmi_events_id_table) {
		guid--;
		if (wmi_has_guid(guid->guid_string))
			huawei_wmi_input_exit(&pdev->dev, guid->guid_string);
	}

	huawei_wmi->kbd_available = false;
	huawei_wmi->pp_dev = NULL;

	if (wmi_has_guid(HWMI_METHOD_GUID)) {
		huawei_wmi_debugfs_exit(&pdev->dev);
		huawei_wmi_battery_exit(&pdev->dev);
		huawei_wmi_fn_lock_exit(&pdev->dev);
	}

	return err;
}

static void huawei_wmi_remove(struct platform_device *pdev)
{
	const struct wmi_device_id *guid = huawei_wmi_events_id_table;

	while (*guid->guid_string) {
		if (wmi_has_guid(guid->guid_string))
			huawei_wmi_input_exit(&pdev->dev, guid->guid_string);

		guid++;
	}

	huawei_wmi->kbd_available = false;
	huawei_wmi->pp_dev = NULL;

	if (wmi_has_guid(HWMI_METHOD_GUID)) {
		huawei_wmi_debugfs_exit(&pdev->dev);
		huawei_wmi_battery_exit(&pdev->dev);
		huawei_wmi_fn_lock_exit(&pdev->dev);
	}
}

static int huawei_wmi_suspend(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);
	int err;

	if (!huawei->kbd_available)
		return 0;

	err = huawei_wmi_kbd_mode_get(&huawei->kbd_saved_mode);
	if (err)
		return err;

	return huawei_wmi_kbd_mode_set(HWMI_KBD_MODE_OFF);
}

static int huawei_wmi_resume(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	if (!huawei->kbd_available)
		return 0;

	return huawei_wmi_kbd_mode_set(huawei->kbd_saved_mode);
}

static DEFINE_SIMPLE_DEV_PM_OPS(huawei_wmi_pm_ops,
				huawei_wmi_suspend, huawei_wmi_resume);

static struct platform_driver huawei_wmi_driver = {
	.driver = {
		.name = "huawei-wmi",
		.pm = &huawei_wmi_pm_ops,
	},
	.probe = huawei_wmi_probe,
	.remove = huawei_wmi_remove,
};

static __init int huawei_wmi_init(void)
{
	struct platform_device *pdev;
	int err;

	huawei_wmi = kzalloc_obj(struct huawei_wmi);
	if (!huawei_wmi)
		return -ENOMEM;

	quirks = &quirk_unknown;
	dmi_check_system(huawei_quirks);
	if (battery_reset != -1)
		quirks->battery_reset = battery_reset;
	if (report_brightness != -1)
		quirks->report_brightness = report_brightness;

	err = platform_driver_register(&huawei_wmi_driver);
	if (err)
		goto pdrv_err;

	pdev = platform_device_register_simple("huawei-wmi", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev)) {
		err = PTR_ERR(pdev);
		goto pdev_err;
	}

	return 0;

pdev_err:
	platform_driver_unregister(&huawei_wmi_driver);
pdrv_err:
	kfree(huawei_wmi);
	return err;
}

static __exit void huawei_wmi_exit(void)
{
	struct platform_device *pdev = to_platform_device(huawei_wmi->dev);

	platform_device_unregister(pdev);
	platform_driver_unregister(&huawei_wmi_driver);

	kfree(huawei_wmi);
}

module_init(huawei_wmi_init);
module_exit(huawei_wmi_exit);

MODULE_ALIAS("wmi:"HWMI_METHOD_GUID);
MODULE_DEVICE_TABLE(wmi, huawei_wmi_events_id_table);
MODULE_AUTHOR("Ayman Bagabas <ayman.bagabas@gmail.com>");
MODULE_DESCRIPTION("Huawei WMI laptop extras driver");
MODULE_LICENSE("GPL v2");
