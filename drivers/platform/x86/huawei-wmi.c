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
	MICMUTE_LED_SET			= 0x00000b04, /* \SMLS */
	POWER_MODE_GET			= 0x00000e04, /* \GTUB */
	POWER_MODE_SET			= 0x00000f04, /* \STUB */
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
	struct wmi_device *wdev;
	bool battery_available;
	bool fn_lock_available;

	struct huawei_wmi_debug debug;
	struct led_classdev cdev;
	struct device *dev;

	struct mutex wmi_lock;
	struct device *profile_dev;
	enum platform_profile_option reported_profile;
};

static struct huawei_wmi *huawei_wmi;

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

/* Utils */

/* Both HWMI reply formats start with four reserved bytes and a status. */
struct hwmi_reply {
	u8 reserved[4];
	u8 status;
	u8 data[];
};

/* Return the number of command data bytes copied, or a negative errno. */
static int huawei_wmi_cmd(struct huawei_wmi *huawei, u64 arg, u8 *buf, size_t buflen)
{
	struct wmi_buffer in = { .length = sizeof(arg), .data = &arg };
	int i;

	lockdep_assert_held(&huawei->wmi_lock);
	for (i = 0; i < 2; i++) {
		struct wmi_buffer out;
		size_t len;
		int err;

		err = wmidev_invoke_method(huawei->wdev, 0, 1, &in, &out,
					   sizeof(struct hwmi_reply));
		if (err)
			return err;

		struct hwmi_reply *reply __free(kfree) = out.data;

		/* Some machines require a second call after a nonzero status. */
		if (reply->status)
			continue;

		len = min(buflen, out.length - sizeof(*reply));
		if (len)
			memcpy(buf, reply->data, len);

		return len;
	}

	return -ENODEV;
}

/* Native firmware profiles: no RAPL writes and no periodic enforcement. */

static int huawei_wmi_read_profile(struct huawei_wmi *huawei, enum platform_profile_option *profile)
{
	u8 state;
	int len;

	len = huawei_wmi_cmd(huawei, POWER_MODE_GET, &state, sizeof(state));
	if (len < 0)
		return len;
	if (!len || state > 1)
		return -ENODATA;

	*profile = state ? PLATFORM_PROFILE_PERFORMANCE : PLATFORM_PROFILE_BALANCED;
	return 0;
}

static int huawei_wmi_profile_get(struct device *dev, enum platform_profile_option *profile)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);

	guard(mutex)(&huawei->wmi_lock);
	*profile = huawei->reported_profile;
	return 0;
}

static int huawei_wmi_profile_set(struct device *dev,
				  enum platform_profile_option profile)
{
	struct huawei_wmi *huawei = dev_get_drvdata(dev);
	union hwmi_arg arg = { .cmd = POWER_MODE_SET };

	if (profile != PLATFORM_PROFILE_BALANCED &&
	    profile != PLATFORM_PROFILE_PERFORMANCE)
		return -EOPNOTSUPP;

	/*
	 * On NbF-XX (BIOS 3.07), firmware has a small bug :
	 * Fn+P enables Turbo at about 20% displayed charge.
	 * STUB enables Turbo at about 20% / battery health.
	 */
	arg.args[2] = (profile == PLATFORM_PROFILE_PERFORMANCE);

	guard(mutex)(&huawei->wmi_lock);
	int err = huawei_wmi_cmd(huawei, arg.cmd, NULL, 0);

	if (!err)
		huawei->reported_profile = profile;

	return err;
}

static bool huawei_wmi_has_profile_method(char *path)
{
	acpi_object_type type;
	acpi_handle handle;

	return ACPI_SUCCESS(acpi_get_handle(NULL, path, &handle)) &&
	       ACPI_SUCCESS(acpi_get_type(handle, &type)) &&
	       type == ACPI_TYPE_METHOD;
}

static int huawei_wmi_profile_probe(void *drvdata, unsigned long *choices)
{
	struct huawei_wmi *huawei = drvdata;

	set_bit(PLATFORM_PROFILE_BALANCED, choices);
	set_bit(PLATFORM_PROFILE_PERFORMANCE, choices);

	guard(mutex)(&huawei->wmi_lock);
	return huawei_wmi_read_profile(huawei, &huawei->reported_profile);
}

static const struct platform_profile_ops huawei_profile_ops = {
	.probe = huawei_wmi_profile_probe,
	.profile_get = huawei_wmi_profile_get,
	.profile_set = huawei_wmi_profile_set,
};

/* Refresh once when the event does not carry a known mode. */
static bool huawei_wmi_profile_sync(struct huawei_wmi *huawei)
{
	enum platform_profile_option profile;
	struct device *dev;
	int err;

	scoped_guard(mutex, &huawei->wmi_lock) {
		if (huawei->reported_profile == PLATFORM_PROFILE_LAST)
			return false;
		err = huawei_wmi_read_profile(huawei, &profile);
		if (err) {
			dev_warn_ratelimited(huawei->dev,
					     "Cannot read firmware profile: %d\n", err);
			return true;
		}
		if (profile == huawei->reported_profile)
			return true;
		huawei->reported_profile = profile;
		dev = huawei->profile_dev;
	}
	if (dev)
		platform_profile_notify(dev);
	return true;
}

static void huawei_wmi_profile_setup(struct huawei_wmi *huawei)
{
	struct device *dev;

	if (!huawei_wmi_has_profile_method("\\GTUB") ||
	    !huawei_wmi_has_profile_method("\\STUB"))
		return;

	dev = platform_profile_register(huawei->dev, "huawei-wmi", huawei,
					&huawei_profile_ops);
	if (IS_ERR(dev)) {
		scoped_guard(mutex, &huawei->wmi_lock)
			huawei->reported_profile = PLATFORM_PROFILE_LAST;
		dev_warn(huawei->dev, "Native platform profiles unavailable: %pe\n", dev);
		return;
	}
	scoped_guard(mutex, &huawei->wmi_lock)
		huawei->profile_dev = dev;
	/* Publish changes captured between the initial sample and registration. */
	platform_profile_notify(dev);
}

/* Call after removing the WMI event handlers. */
static void huawei_wmi_profile_exit(struct huawei_wmi *huawei)
{
	if (!huawei->profile_dev)
		return;
	platform_profile_remove(huawei->profile_dev);
	huawei->profile_dev = NULL;
	huawei->reported_profile = PLATFORM_PROFILE_LAST;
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

		guard(mutex)(&huawei_wmi->wmi_lock);
		return huawei_wmi_cmd(huawei_wmi, arg.cmd, NULL, 0);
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

/* Battery protection */

static int huawei_wmi_battery_get(int *start, int *end)
{
	u8 data[0xff];
	int len;

	scoped_guard(mutex, &huawei_wmi->wmi_lock)
		len = huawei_wmi_cmd(huawei_wmi, BATTERY_THRESH_GET, data, sizeof(data));
	if (len < 0)
		return len;
	if (len < 2)
		return -ENODATA;

	/* The threshold pair can be followed by zero padding. */
	while (len > 2 && !data[len - 1])
		len--;
	if (start)
		*start = data[len - 2];
	if (end)
		*end = data[len - 1];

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

	guard(mutex)(&huawei_wmi->wmi_lock);
	return huawei_wmi_cmd(huawei_wmi, arg.cmd, NULL, 0);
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
	u8 data[0xff];
	int len;

	if (acpi_has_method(NULL, "\\GFRS"))
		return huawei_acpi_fn_lock_get(on);

	scoped_guard(mutex, &huawei_wmi->wmi_lock)
		len = huawei_wmi_cmd(huawei_wmi, FN_LOCK_GET, data, sizeof(data));
	if (len < 0)
		return len;
	if (!len)
		return -ENODATA;

	if (on) {
		const u8 *state = memchr_inv(data, 0, len);

		/* -1 undefined, 0 off, 1 on. */
		*on = state ? *state - 1 : -1;
	}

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

	guard(mutex)(&huawei_wmi->wmi_lock);
	return huawei_wmi_cmd(huawei_wmi, arg.cmd, NULL, 0);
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

/* The raw debugfs dump also prints the original ACPI object types. */
static acpi_status huawei_wmi_debugfs_call(struct huawei_wmi *huawei,
					   struct acpi_buffer *in, struct acpi_buffer *out)
{
	guard(mutex)(&huawei->wmi_lock);
	return wmidev_evaluate_method(huawei->wdev, 0, 1, in, out);
}

static int huawei_wmi_debugfs_call_show(struct seq_file *m, void *data)
{
	struct huawei_wmi *huawei = m->private;
	struct acpi_buffer out = { ACPI_ALLOCATE_BUFFER, NULL };
	struct acpi_buffer in;

	in.length = sizeof(u64);
	in.pointer = &huawei->debug.arg;

	if (ACPI_FAILURE(huawei_wmi_debugfs_call(huawei, &in, &out)))
		return -ENODEV;

	union acpi_object *obj __free(kfree) = out.pointer;

	if (!obj)
		return -EIO;

	huawei_wmi_debugfs_call_dump(m, huawei, obj);
	return 0;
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
	struct device *profile_dev;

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

	switch (code) {
	case 0x2a0: // firmware report turbo closed
	case 0x2a1: // firmware report turbo enabled
		{
			guard(mutex)(&huawei_wmi->wmi_lock);

			if (huawei_wmi->reported_profile == PLATFORM_PROFILE_LAST)
				break;
			huawei_wmi->reported_profile = code == 0x2a0 ?
				PLATFORM_PROFILE_BALANCED : PLATFORM_PROFILE_PERFORMANCE;
			profile_dev = huawei_wmi->profile_dev;
		}
		if (profile_dev)
			platform_profile_notify(profile_dev);
		return;
	case 0x2a6: // firmware reject your profile change request
		if (huawei_wmi_profile_sync(huawei_wmi))
			return;
		break;
	}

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

/* Huawei driver */

static const struct wmi_device_id huawei_wmi_events_id_table[] = {
	{ .guid_string = WMI0_EVENT_GUID },
	{ .guid_string = HWMI_EVENT_GUID },
	{  }
};

static int huawei_wmi_probe(struct platform_device *pdev)
{
	const struct wmi_device_id *guid;
	struct wmi_device **method = dev_get_platdata(&pdev->dev);
	int err;

	huawei_wmi = devm_kzalloc(&pdev->dev, sizeof(*huawei_wmi), GFP_KERNEL);
	if (!huawei_wmi)
		return -ENOMEM;

	huawei_wmi->wdev = method ? *method : NULL;
	platform_set_drvdata(pdev, huawei_wmi);
	huawei_wmi->dev = &pdev->dev;
	mutex_init(&huawei_wmi->wmi_lock);
	huawei_wmi->reported_profile = PLATFORM_PROFILE_LAST;

	for (guid = huawei_wmi_events_id_table; *guid->guid_string; guid++) {
		if (!wmi_has_guid(guid->guid_string))
			continue;

		err = huawei_wmi_input_setup(&pdev->dev, guid->guid_string);
		if (!err)
			continue;

		dev_err(&pdev->dev, "Failed to setup input on %s\n", guid->guid_string);
		while (guid != huawei_wmi_events_id_table) {
			guid--;
			if (wmi_has_guid(guid->guid_string))
				huawei_wmi_input_exit(&pdev->dev, guid->guid_string);
		}
		return err;
	}

	if (huawei_wmi->wdev) {
		huawei_wmi_leds_setup(&pdev->dev);
		huawei_wmi_fn_lock_setup(&pdev->dev);
		huawei_wmi_battery_setup(&pdev->dev);
		huawei_wmi_debugfs_setup(&pdev->dev);
		huawei_wmi_profile_setup(huawei_wmi);
	}

	return 0;
}

static void huawei_wmi_remove(struct platform_device *pdev)
{
	const struct wmi_device_id *guid = huawei_wmi_events_id_table;

	while (*guid->guid_string) {
		if (wmi_has_guid(guid->guid_string))
			huawei_wmi_input_exit(&pdev->dev, guid->guid_string);

		guid++;
	}

	huawei_wmi_profile_exit(huawei_wmi);
	if (huawei_wmi->wdev) {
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

/*
 * Keep the platform device and its existing userspace paths on both
 * method-capable and older event-only machines.
 */
static struct platform_device *legacy_pdev;

static int huawei_wmi_method_probe(struct wmi_device *wdev, const void *context)
{
	struct platform_device *pdev;

	pdev = platform_device_register_data(NULL, "huawei-wmi", PLATFORM_DEVID_NONE,
					     &wdev, sizeof(wdev));
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);

	dev_set_drvdata(&wdev->dev, pdev);
	return 0;
}

static void huawei_wmi_method_remove(struct wmi_device *wdev)
{
	platform_device_unregister(dev_get_drvdata(&wdev->dev));
}

static const struct wmi_device_id huawei_wmi_method_ids[] = {
	{ HWMI_METHOD_GUID },
	{ }
};
MODULE_DEVICE_TABLE(wmi, huawei_wmi_method_ids);

static struct wmi_driver huawei_wmi_method_driver = {
	.driver.name = "huawei-wmi-method",
	.id_table = huawei_wmi_method_ids,
	.probe = huawei_wmi_method_probe,
	.remove = huawei_wmi_method_remove,
};

static __init int huawei_wmi_init(void)
{
	int err;

	quirks = &quirk_unknown;
	dmi_check_system(huawei_quirks);
	if (battery_reset != -1)
		quirks->battery_reset = battery_reset;
	if (report_brightness != -1)
		quirks->report_brightness = report_brightness;

	err = platform_driver_register(&huawei_wmi_driver);
	if (err)
		return err;

	if (wmi_has_guid(HWMI_METHOD_GUID)) {
		err = wmi_driver_register(&huawei_wmi_method_driver);
	} else {
		legacy_pdev = platform_device_register_simple("huawei-wmi", PLATFORM_DEVID_NONE,
							      NULL, 0);
		err = PTR_ERR_OR_ZERO(legacy_pdev);
	}
	if (err)
		platform_driver_unregister(&huawei_wmi_driver);

	return err;
}

static __exit void huawei_wmi_exit(void)
{
	if (legacy_pdev)
		platform_device_unregister(legacy_pdev);
	else
		wmi_driver_unregister(&huawei_wmi_method_driver);

	platform_driver_unregister(&huawei_wmi_driver);
}

module_init(huawei_wmi_init);
module_exit(huawei_wmi_exit);

MODULE_DEVICE_TABLE(wmi, huawei_wmi_events_id_table);
MODULE_AUTHOR("Ayman Bagabas <ayman.bagabas@gmail.com>");
MODULE_DESCRIPTION("Huawei WMI laptop extras driver");
MODULE_LICENSE("GPL v2");
