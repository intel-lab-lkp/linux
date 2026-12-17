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
#include <linux/input.h>
#include <linux/input/sparse-keymap.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/platform_device.h>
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
#define WMI0_EXPENSIVE_GUID "39142400-C6A3-40FA-BADB-8A2652834100"
#define WMI0_EVENT_GUID "59142400-C6A3-40FA-BADB-8A2652834100"

/* Size of the buffer returned by HWMI, byte 0 is the return status */
#define HWMI_BUF_SIZE			0x100

/* HWMI commands */

enum {
	BATTERY_THRESH_GET		= 0x00001103, /* \GBTT */
	BATTERY_THRESH_SET		= 0x00001003, /* \SBTT */
	BATTERY_CHARGE_MODE_GET		= 0x00001603, /* \GBCM */
	BATTERY_CHARGE_MODE_SET		= 0x00001503, /* \SBCM */
	FN_LOCK_GET			= 0x00000604, /* \GFRS */
	FN_LOCK_SET			= 0x00000704, /* \SFRS */
	MICMUTE_LED_SET			= 0x00000b04, /* \SMLS */
	KBD_BACKLIGHT_GET		= 0x00000602, /* \GLIV */
	KBD_BACKLIGHT_SET		= 0x00000702, /* \SLIV */
};

/* The EC stores the keyboard backlight level doubled: off/low/high = 0/2/4. */
#define KBD_BACKLIGHT_MAX		2
#define KBD_BACKLIGHT_STEP		2
/* Level byte in the \GLIV result (KBLL) and in the \SLIV argument (SOCP) */
#define KBD_BACKLIGHT_GET_LEVEL_OFFSET	2
#define KBD_BACKLIGHT_SET_LEVEL_OFFSET	2

union hwmi_arg {
	u64 cmd;
	u8 args[8];
};

struct quirk_entry {
	bool battery_reset;
	bool ec_micmute;
	bool report_brightness;
	bool kbd_backlight;
};

static struct quirk_entry *quirks;

struct huawei_wmi_debug {
	struct dentry *root;
	u64 arg;
};

struct huawei_wmi {
	bool battery_available;
	bool charge_mode_available;
	bool fn_lock_available;

	struct huawei_wmi_debug debug;
	struct led_classdev cdev;
	struct led_classdev kbd_cdev;
	struct device *dev;

	struct mutex wmi_lock;
};

static struct huawei_wmi *huawei_wmi;

/* The existing platform device owns the system-wide userspace paths. */
static struct platform_device *huawei_pdev;

static BLOCKING_NOTIFIER_HEAD(huawei_wmi_keycode_chain);

static const struct key_entry huawei_wmi_keymap[] = {
	{ KE_KEY,    0x281, { KEY_BRIGHTNESSDOWN } },
	{ KE_KEY,    0x282, { KEY_BRIGHTNESSUP } },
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

static struct quirk_entry quirk_kbd_backlight = {
	.kbd_backlight = true,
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
	{
		.callback = dmi_matched,
		.ident = "Huawei MACHC-WAX9",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HUAWEI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "MACHC-WAX9"),
		},
		.driver_data = &quirk_kbd_backlight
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

/* Keyboard backlight */

static enum led_brightness huawei_wmi_kbd_backlight_get(struct led_classdev *led_cdev)
{
	u8 ret[HWMI_BUF_SIZE];

	if (huawei_wmi_cmd(KBD_BACKLIGHT_GET, ret, sizeof(ret)))
		return 0;

	return ret[KBD_BACKLIGHT_GET_LEVEL_OFFSET] / KBD_BACKLIGHT_STEP;
}

static int huawei_wmi_kbd_backlight_set(struct led_classdev *led_cdev,
					enum led_brightness brightness)
{
	union hwmi_arg arg;

	arg.cmd = KBD_BACKLIGHT_SET;
	arg.args[KBD_BACKLIGHT_SET_LEVEL_OFFSET] = brightness * KBD_BACKLIGHT_STEP;

	return huawei_wmi_cmd(arg.cmd, NULL, 0);
}

static void huawei_wmi_kbd_backlight_setup(struct device *dev)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	if (!quirks || !quirks->kbd_backlight)
		return;

	if (huawei_wmi_cmd(KBD_BACKLIGHT_GET, NULL, 0))
		return;

	huawei->kbd_cdev.name = "platform::kbd_backlight";
	huawei->kbd_cdev.max_brightness = KBD_BACKLIGHT_MAX;
	huawei->kbd_cdev.brightness_get = &huawei_wmi_kbd_backlight_get;
	huawei->kbd_cdev.brightness_set_blocking = &huawei_wmi_kbd_backlight_set;

	devm_led_classdev_register(dev, &huawei->kbd_cdev);
}

/* Battery protection */

/*
 * Newer firmware also has \GBCM and \SBCM ("battery charge mode"). \GBCM
 * returns the charge mode, a parameter of unknown meaning and the two
 * thresholds in bytes 1 to 4, and \SBCM takes them in bytes 2 to 5.
 *
 * On the MateBook 16 (CREM-WXX9), the EC only enforces the end threshold
 * from \GBTT in charge modes 1 to 3, and 0/0 means no limit. \GBTT also
 * returns thresholds set through \SBCM, but not the other way round.
 * \SBTT 0/0 switches the EC to mode 4 ("smart charge"), which ignores the
 * thresholds, and a later \SBTT write does not always switch it back, so
 * write through \SBCM in mode 1 instead.
 */
#define HWMI_CHARGE_MODE_THRESHOLDS	1
#define HWMI_CHARGE_MODE_PRESET_LAST	3

struct hwmi_charge_mode {
	u8 mode;
	u8 param;
	u8 start;
	u8 end;
};

union hwmi_charge_mode_arg {
	u64 cmd;
	struct {
		u8 func[2];
		struct hwmi_charge_mode values;
	};
};

static int huawei_wmi_charge_mode_get(struct hwmi_charge_mode *values)
{
	u8 ret[HWMI_BUF_SIZE] = {};
	int err;

	err = huawei_wmi_cmd(BATTERY_CHARGE_MODE_GET, ret, sizeof(ret));
	if (err)
		return err;

	/* Skip the status byte. */
	memcpy(values, &ret[1], sizeof(*values));

	return 0;
}

static int huawei_wmi_charge_mode_set(int start, int end)
{
	union hwmi_charge_mode_arg arg = { .cmd = BATTERY_CHARGE_MODE_SET };
	int err;

	/* Keep the parameter byte reported by the firmware. */
	err = huawei_wmi_charge_mode_get(&arg.values);
	if (err)
		return err;

	if (start == 0 && end == 100)
		end = 0;

	arg.values.mode = HWMI_CHARGE_MODE_THRESHOLDS;
	arg.values.start = start;
	arg.values.end = end;

	return huawei_wmi_cmd(arg.cmd, NULL, 0);
}

static int huawei_wmi_battery_get(struct huawei_wmi *huawei, int *start, int *end)
{
	u8 ret[HWMI_BUF_SIZE];
	int err, i, s, e;

	if (huawei->charge_mode_available) {
		struct hwmi_charge_mode values;

		err = huawei_wmi_charge_mode_get(&values);
		if (err)
			return err;

		/* The thresholds are not used in the other charge modes. */
		if (values.mode < HWMI_CHARGE_MODE_THRESHOLDS ||
		    values.mode > HWMI_CHARGE_MODE_PRESET_LAST) {
			if (start)
				*start = 0;
			if (end)
				*end = 100;
			return 0;
		}
	}

	err = huawei_wmi_cmd(BATTERY_THRESH_GET, ret, sizeof(ret));
	if (err)
		return err;

	/* Find the last two non-zero values. Return status is ignored. */
	i = ARRAY_SIZE(ret) - 1;
	do {
		s = ret[i - 1];
		e = ret[i];
	} while (i > 2 && !ret[i--]);

	/* A 0/0 pair means that charging is not limited. */
	if (huawei->charge_mode_available && !s && !e)
		e = 100;

	if (start)
		*start = s;
	if (end)
		*end = e;

	return 0;
}

static int huawei_wmi_battery_set(struct huawei_wmi *huawei, int start, int end)
{
	union hwmi_arg arg;
	int err;

	if (start < 0 || end < 0 || start > 100 || end > 100)
		return -EINVAL;

	if (huawei->charge_mode_available)
		return huawei_wmi_charge_mode_set(start, end);

	arg.cmd = BATTERY_THRESH_SET;
	arg.args[2] = start;
	arg.args[3] = end;

	/* This is an edge case were some models turn battery protection
	 * off without changing their thresholds values. We clear the
	 * values before turning off protection. Sometimes we need a sleep delay to
	 * make sure these values make their way to EC memory.
	 */
	if (quirks && quirks->battery_reset && start == 0 && end == 100) {
		err = huawei_wmi_battery_set(huawei, 0, 0);
		if (err)
			return err;

		msleep(1000);
	}

	err = huawei_wmi_cmd(arg.cmd, NULL, 0);

	return err;
}

/*
 * The per-battery files belong to the ACPI battery. They access the platform
 * controller only while its battery hook is registered.
 */
static ssize_t charge_control_start_threshold_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	struct huawei_wmi *huawei = platform_get_drvdata(huawei_pdev);
	int err, start;

	err = huawei_wmi_battery_get(huawei, &start, NULL);
	if (err)
		return err;

	return sysfs_emit(buf, "%d\n", start);
}

static ssize_t charge_control_end_threshold_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	struct huawei_wmi *huawei = platform_get_drvdata(huawei_pdev);
	int err, end;

	err = huawei_wmi_battery_get(huawei, NULL, &end);
	if (err)
		return err;

	return sysfs_emit(buf, "%d\n", end);
}

static ssize_t charge_control_thresholds_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);
	int err, start, end;

	err = huawei_wmi_battery_get(huawei, &start, &end);
	if (err)
		return err;

	return sysfs_emit(buf, "%d %d\n", start, end);
}

static ssize_t charge_control_start_threshold_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf, size_t size)
{
	struct huawei_wmi *huawei = platform_get_drvdata(huawei_pdev);
	int err, start, end;

	err = huawei_wmi_battery_get(huawei, NULL, &end);
	if (err)
		return err;

	if (sscanf(buf, "%d", &start) != 1)
		return -EINVAL;

	err = huawei_wmi_battery_set(huawei, start, end);
	if (err)
		return err;

	return size;
}

static ssize_t charge_control_end_threshold_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf, size_t size)
{
	struct huawei_wmi *huawei = platform_get_drvdata(huawei_pdev);
	int err, start, end;

	err = huawei_wmi_battery_get(huawei, &start, NULL);
	if (err)
		return err;

	if (sscanf(buf, "%d", &end) != 1)
		return -EINVAL;

	err = huawei_wmi_battery_set(huawei, start, end);
	if (err)
		return err;

	return size;
}

static ssize_t charge_control_thresholds_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf, size_t size)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);
	int err, start, end;

	if (sscanf(buf, "%d %d", &start, &end) != 2)
		return -EINVAL;

	err = huawei_wmi_battery_set(huawei, start, end);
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
	struct hwmi_charge_mode values;

	/*
	 * Some HWMI dispatchers may report success for unknown functions, and
	 * a stub \GBCM would return only zeroes.
	 */
	huawei->charge_mode_available = acpi_has_method(NULL, "\\GBCM") &&
					acpi_has_method(NULL, "\\SBCM") &&
					!huawei_wmi_charge_mode_get(&values) &&
					memchr_inv(&values, 0, sizeof(values));
	huawei->battery_available = true;
	if (huawei_wmi_battery_get(huawei, NULL, NULL)) {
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
#define FN_LOCK_OFF		1
#define FN_LOCK_ON		2
#define FN_LOCK_ACPI_STAT_OK	0

/*
 * Newer Huawei models (e.g. HUAWEI FLMH-XX / MateBook 14 2024) use direct
 * ACPI methods \GFRS / \SFRS (Get/Set Fn key Reversal Status) to control
 * Fn-lock via EC registers 0x6B (read) and 0x6C (write).
 *
 * GFRS response buffer layout:
 *   byte[0] = STAT (FN_LOCK_ACPI_STAT_OK = success)
 *   byte[1] = FN_LOCK_OFF (fn-lock off) or FN_LOCK_ON (fn-lock on)
 *
 * SFRS argument layout (CreateByteField(Arg0, 0x02, FRSR)):
 *   Value is read from byte[2] of the integer argument, so it must be
 *   passed as (value << 16):
 *   (FN_LOCK_OFF << 16) = fn-lock off (writes 0x55 to EC 0x6C)
 *   (FN_LOCK_ON  << 16) = fn-lock on  (writes 0x5A to EC 0x6C)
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
	case FN_LOCK_OFF:
		if (on)
			*on = 0;
		break;
	case FN_LOCK_ON:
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
	 * on=0 → FRSR=FN_LOCK_OFF → EC gets 0x55 (fn-lock off)
	 * on=1 → FRSR=FN_LOCK_ON  → EC gets 0x5A (fn-lock on)
	 */
	acpi_arg.type = ACPI_TYPE_INTEGER;
	acpi_arg.integer.value = (on ? FN_LOCK_ON : FN_LOCK_OFF) << 16;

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
	u8 ret[HWMI_BUF_SIZE] = { 0 };
	int err, i;

	/* Newer models: use direct ACPI \GFRS method */
	if (acpi_has_method(NULL, "\\GFRS"))
		return huawei_acpi_fn_lock_get(on);

	/* WMI fallback */
	err = huawei_wmi_cmd(FN_LOCK_GET, ret, sizeof(ret));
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
	arg.args[2] = on ? FN_LOCK_ON : FN_LOCK_OFF;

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

/* WMI0 reports 0x80 and provides the actual scancode in a sibling data block. */
struct huawei_wmi_keycode {
	struct wmi_device *event;
	u32 code;
};

struct huawei_wmi_keyblock {
	struct wmi_device *wdev;
	struct notifier_block notifier;
};

static int huawei_wmi_query_keycode(struct notifier_block *nb, unsigned long action, void *data)
{
	struct huawei_wmi_keyblock *block = container_of(nb, struct huawei_wmi_keyblock, notifier);
	struct huawei_wmi_keycode *key = data;
	struct wmi_buffer out;

	if (block->wdev->dev.parent != key->event->dev.parent)
		return NOTIFY_DONE;

	if (wmidev_query_block(block->wdev, 0, &out, sizeof(__le32)))
		return NOTIFY_BAD;

	u8 *buf __free(kfree) = out.data;

	key->code = le32_to_cpup((const __le32 *)buf);
	return NOTIFY_STOP;
}

static int huawei_wmi_keyblock_probe(struct wmi_device *wdev, const void *context)
{
	struct huawei_wmi_keyblock *block;

	block = devm_kzalloc(&wdev->dev, sizeof(*block), GFP_KERNEL);
	if (!block)
		return -ENOMEM;

	block->wdev = wdev;
	block->notifier.notifier_call = huawei_wmi_query_keycode;
	dev_set_drvdata(&wdev->dev, block);

	return blocking_notifier_chain_register(&huawei_wmi_keycode_chain, &block->notifier);
}

static void huawei_wmi_keyblock_remove(struct wmi_device *wdev)
{
	struct huawei_wmi_keyblock *block = dev_get_drvdata(&wdev->dev);

	blocking_notifier_chain_unregister(&huawei_wmi_keycode_chain, &block->notifier);
}

static const struct wmi_device_id huawei_wmi_keyblock_ids[] = {
	{ WMI0_EXPENSIVE_GUID },
	{}
};
MODULE_DEVICE_TABLE(wmi, huawei_wmi_keyblock_ids);

static struct wmi_driver huawei_wmi_keyblock_driver = {
	.driver.name = "huawei-wmi-keyblock",
	.id_table = huawei_wmi_keyblock_ids,
	.probe = huawei_wmi_keyblock_probe,
	.remove = huawei_wmi_keyblock_remove,
	.no_singleton = true,
};

static void huawei_wmi_input_notify(struct wmi_device *wdev, const struct wmi_buffer *data)
{
	struct input_dev *idev = dev_get_drvdata(&wdev->dev);
	u32 code = le32_to_cpup(data->data);
	const struct key_entry *key;

	if (code == 0x80) {
		struct huawei_wmi_keycode keycode = { .event = wdev };

		if (blocking_notifier_call_chain(&huawei_wmi_keycode_chain, 0, &keycode) !=
		    NOTIFY_STOP)
			return;
		code = keycode.code;
	}

	key = sparse_keymap_entry_from_scancode(idev, code);
	if (!key) {
		dev_info(&idev->dev, "Unknown key pressed, code: 0x%04x\n", code);
		return;
	}

	if (quirks && !quirks->report_brightness &&
	    (key->sw.code == KEY_BRIGHTNESSDOWN || key->sw.code == KEY_BRIGHTNESSUP))
		return;

	sparse_keymap_report_entry(idev, key, 1, true);
}

static int huawei_wmi_input_probe(struct wmi_device *wdev, const void *context)
{
	struct input_dev *idev;
	int err;

	idev = input_allocate_device();
	if (!idev)
		return -ENOMEM;

	idev->name = "Huawei WMI hotkeys";
	idev->phys = "wmi/input0";
	idev->id.bustype = BUS_HOST;
	idev->dev.parent = &huawei_pdev->dev;

	err = sparse_keymap_setup(idev, huawei_wmi_keymap, NULL);
	if (!err)
		err = input_register_device(idev);
	if (err) {
		input_free_device(idev);
		return err;
	}

	dev_set_drvdata(&wdev->dev, idev);
	return 0;
}

static void huawei_wmi_input_remove(struct wmi_device *wdev)
{
	input_unregister_device(dev_get_drvdata(&wdev->dev));
}

static const struct wmi_device_id huawei_wmi_event_ids[] = {
	{ WMI0_EVENT_GUID },
	{ HWMI_EVENT_GUID },
	{}
};
MODULE_DEVICE_TABLE(wmi, huawei_wmi_event_ids);

static struct wmi_driver huawei_wmi_event_driver = {
	.driver.name = "huawei-wmi-events",
	.id_table = huawei_wmi_event_ids,
	.probe = huawei_wmi_input_probe,
	.remove = huawei_wmi_input_remove,
	.notify_new = huawei_wmi_input_notify,
	.min_event_size = sizeof(__le32),
	.no_singleton = true,
};

static int huawei_wmi_probe(struct platform_device *pdev)
{
	int err;

	if (pdev != huawei_pdev)
		return -ENODEV;

	platform_set_drvdata(pdev, huawei_wmi);
	huawei_wmi->dev = &pdev->dev;

	err = wmi_driver_register(&huawei_wmi_keyblock_driver);
	if (err)
		return err;

	err = wmi_driver_register(&huawei_wmi_event_driver);
	if (err)
		goto err_unregister_keyblock;

	if (wmi_has_guid(HWMI_METHOD_GUID)) {
		mutex_init(&huawei_wmi->wmi_lock);

		huawei_wmi_leds_setup(&pdev->dev);
		huawei_wmi_kbd_backlight_setup(&pdev->dev);
		huawei_wmi_fn_lock_setup(&pdev->dev);
		huawei_wmi_battery_setup(&pdev->dev);
		huawei_wmi_debugfs_setup(&pdev->dev);
	}

	return 0;

err_unregister_keyblock:
	wmi_driver_unregister(&huawei_wmi_keyblock_driver);
	return err;
}

static void huawei_wmi_remove(struct platform_device *pdev)
{
	wmi_driver_unregister(&huawei_wmi_event_driver);
	wmi_driver_unregister(&huawei_wmi_keyblock_driver);

	if (wmi_has_guid(HWMI_METHOD_GUID)) {
		huawei_wmi_debugfs_exit(&pdev->dev);
		huawei_wmi_battery_exit(&pdev->dev);
		huawei_wmi_fn_lock_exit(&pdev->dev);
	}
}

static struct platform_driver huawei_wmi_driver = {
	.driver = {
		.name = "huawei-wmi",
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

	pdev = platform_device_register_simple("huawei-wmi", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev)) {
		err = PTR_ERR(pdev);
		goto pdev_err;
	}

	huawei_pdev = pdev;

	err = platform_driver_register(&huawei_wmi_driver);
	if (err)
		goto err_unregister_pdev;

	return 0;

err_unregister_pdev:
	platform_device_unregister(huawei_pdev);
pdev_err:
	kfree(huawei_wmi);
	return err;
}

static void __exit huawei_wmi_exit(void)
{
	platform_driver_unregister(&huawei_wmi_driver);
	platform_device_unregister(huawei_pdev);
	kfree(huawei_wmi);
}

module_init(huawei_wmi_init);
module_exit(huawei_wmi_exit);

MODULE_ALIAS("wmi:"HWMI_METHOD_GUID);
MODULE_AUTHOR("Ayman Bagabas <ayman.bagabas@gmail.com>");
MODULE_DESCRIPTION("Huawei WMI laptop extras driver");
MODULE_LICENSE("GPL v2");
