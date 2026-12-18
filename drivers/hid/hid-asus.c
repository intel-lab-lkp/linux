// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  HID driver for Asus notebook built-in keyboard.
 *  Fixes small logical maximum to match usage maximum.
 *
 *  Currently supported devices are:
 *    EeeBook X205TA
 *    VivoBook E200HA
 *
 *  Copyright (c) 2016 Yusuke Fujimaki <usk.fujimaki@gmail.com>
 *
 *  This module based on hid-ortek by
 *  Copyright (c) 2010 Johnathon Harris <jmharris@gmail.com>
 *  Copyright (c) 2011 Jiri Kosina
 *
 *  This module has been updated to add support for Asus i2c touchpad.
 *
 *  Copyright (c) 2016 Brendan McGrath <redmcg@redmandi.dyndns.org>
 *  Copyright (c) 2016 Victor Vlasenko <victor.vlasenko@sysgears.com>
 *  Copyright (c) 2016 Frederik Wenigwieser <frederik.wenigwieser@gmail.com>
 */

#include <linux/acpi.h>
#include <linux/cleanup.h>
#include <linux/compiler.h>
#include <linux/compiler_attributes.h>
#include <linux/container_of.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/hid.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/x86/asus-wmi.h>
#include <linux/input/mt.h>
#include <linux/usb.h> /* For to_usb_interface for T100 touchpad intf check */
#include <linux/power_supply.h>
#include <linux/platform_profile.h>
#include <linux/rcupdate.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/leds.h>
#include <linux/lockdep.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#include "hid-ids.h"

MODULE_AUTHOR("Yusuke Fujimaki <usk.fujimaki@gmail.com>");
MODULE_AUTHOR("Brendan McGrath <redmcg@redmandi.dyndns.org>");
MODULE_AUTHOR("Victor Vlasenko <victor.vlasenko@sysgears.com>");
MODULE_AUTHOR("Frederik Wenigwieser <frederik.wenigwieser@gmail.com>");
MODULE_AUTHOR("Denis Benato <denis.benato@linux.dev>");
MODULE_AUTHOR("Luke Jones <luke@ljones.dev>");
MODULE_AUTHOR("Khamunetri Clark <khamunetriclark@gmail.com>");
MODULE_DESCRIPTION("Asus HID Keyboard and TouchPad");

#define T100_TPAD_INTF 2
#define MEDION_E1239T_TPAD_INTF 1

#define E1239T_TP_TOGGLE_REPORT_ID 0x05
#define T100CHI_MOUSE_REPORT_ID 0x06
#define FEATURE_REPORT_ID 0x0d
#define INPUT_REPORT_ID 0x5d
#define FEATURE_KBD_REPORT_ID 0x5a
#define FEATURE_KBD_REPORT_SIZE 64
#define FEATURE_KBD_LED_REPORT_ID1 0x5d
#define FEATURE_KBD_LED_REPORT_ID2 0x5e

/* XG Mobile station protocol on FEATURE_KBD_LED_REPORT_ID2. */
#define ASUS_XGM_CMD_QUERY 0xce
#define ASUS_XGM_QUERY_IDENTITY 0x01
#define ASUS_XGM_QUERY_VERSION 0x03
#define ASUS_XGM_INFO_LEN 32

/* Identity string fields, each "TAG:value;" inside the query answer. */
#define ASUS_XGM_TAG_MAINBOARD	"MB:"
#define ASUS_XGM_TAG_SERIAL	"SN:"
#define ASUS_XGM_TAG_MODEL	"PRO:"
#define ASUS_XGM_TAG_PART	"PNUM:"
#define ASUS_XGM_TAG_GENERATION	"GEN"
#define ASUS_XGM_TAG_FIRMWARE	"VER"

/* A version field is a 3-character tag, one length byte, then the data. */
#define ASUS_XGM_TLV_TAG_LEN	3
#define ASUS_XGM_TLV_HDR_LEN	(ASUS_XGM_TLV_TAG_LEN + 1)

/*
 * Four PCI IDs at the start of the version payload, high byte first:
 * vendor, device, then the two subsystem IDs.
 */
enum {
	ASUS_XGM_PCI_VENDOR,
	ASUS_XGM_PCI_DEVICE,
	ASUS_XGM_PCI_SUBSYS0,
	ASUS_XGM_PCI_SUBSYS1,
	ASUS_XGM_PCI_ID_COUNT,
};

#define ASUS_XGM_PCI_ID_LEN	(ASUS_XGM_PCI_ID_COUNT * sizeof(u16))

/*
 * Every station answer echoes the report id, the opcode and the
 * subcommand, then the payload.
 */
enum {
	ASUS_XGM_RESP_REPORT_ID,
	ASUS_XGM_RESP_OPCODE,
	ASUS_XGM_RESP_SUBCMD,
	ASUS_XGM_RESP_PAYLOAD,
	ASUS_XGM_RESP_HDR_LEN = ASUS_XGM_RESP_PAYLOAD,
};

#define ROG_ALLY_X_MIN_MCU 313
#define ROG_ALLY_MIN_MCU 319

#define HID_ALLY_INTF_KEYBOARD_IN 0x81
#define HID_ALLY_INTF_CFG_IN 0x83
#define HID_ALLY_X_INTF_IN 0x87

#define HID_ALLY_GET_REPORT_ID 0x0D
#define HID_ALLY_FEATURE_CODE_PAGE 0xD1

#define HID_ALLY_X_INPUT_REPORT 0x0B

#define HID_ALLY_READY_MAX_TRIES 6

#define ASUS_ALLY_XBOX_CONTROLLER_ENABLE 0x01
#define ASUS_ALLY_XBOX_CONTROLLER_DISABLE 0x00

#define ASUS_ALLY_CAPABILITY_SUPPORTED 0x01

#define HID_INPUT_KEY_DELETE 0x4c
#define HID_INPUT_KEY_F20 0x6f
#define HID_INPUT_LCTRL_MODIFIER 0x01
#define HID_INPUT_LALT_MODIFIER 0x04
#define HID_INPUT_LCTRL_LALT (HID_INPUT_LCTRL_MODIFIER | HID_INPUT_LALT_MODIFIER)

#define HID_INPUT_REPORT_ID_OFFSET 0
#define HID_INPUT_MODIFIER_OFFSET 1
#define HID_INPUT_RESERVED_OFFSET 2
#define HID_INPUT_KEY_OFFSET 3

#define ASUS_HID_INPUT_KBD_REPORT_ID 0x01

#define ASUS_ALLY_VIBRATION_INTENSITY_MIN 0
#define ASUS_ALLY_VIBRATION_INTENSITY_MAX 100

#define ASUS_ALLY_OUTER_THRESHOLD_MIN 70
#define ASUS_ALLY_OUTER_THRESHOLD_MAX 100

#define ASUS_ALLY_INNER_THRESHOLD_MIN 0
#define ASUS_ALLY_INNER_THRESHOLD_MAX 50

#define ASUS_ALLY_ANTI_DEADZONE_MIN 0
#define ASUS_ALLY_ANTI_DEADZONE_MAX 100

#define ASUS_ALLY_TRIGGER_RANGE_LOWER_MIN 0
#define ASUS_ALLY_TRIGGER_RANGE_LOWER_MAX 50
#define ASUS_ALLY_TRIGGER_RANGE_UPPER_MIN 70
#define ASUS_ALLY_TRIGGER_RANGE_UPPER_MAX 100

#define ASUS_ALLY_BTN_CODE_LEN 0x2C

#define ASUS_ALLY_BTN_FUNCTIONS_LEN 11

/* Spurious HID codes sent by QUIRK_ROG_NKEY_KEYBOARD devices */
#define ASUS_SPURIOUS_CODE_0XEA 0xea
#define ASUS_SPURIOUS_CODE_0XEC 0xec
#define ASUS_SPURIOUS_CODE_0X02 0x02
#define ASUS_SPURIOUS_CODE_0X8A 0x8a
#define ASUS_SPURIOUS_CODE_0X9E 0x9e

/* Special key codes */
#define ASUS_FAN_CTRL_KEY_CODE 0xae

#define SUPPORT_KBD_BACKLIGHT BIT(0)

#define MAX_TOUCH_MAJOR 8
#define MAX_PRESSURE 128

#define BTN_LEFT_MASK 0x01
#define CONTACT_TOOL_TYPE_MASK 0x80
#define CONTACT_X_MSB_MASK 0xf0
#define CONTACT_Y_MSB_MASK 0x0f
#define CONTACT_TOUCH_MAJOR_MASK 0x07
#define CONTACT_PRESSURE_MASK 0x7f

#define	BATTERY_REPORT_ID	(0x03)
#define	BATTERY_REPORT_SIZE	(1 + 8)
#define	BATTERY_LEVEL_MAX	((u8)255)
#define	BATTERY_STAT_DISCONNECT	(0)
#define	BATTERY_STAT_CHARGING	(1)
#define	BATTERY_STAT_FULL	(2)

#define QUIRK_FIX_NOTEBOOK_REPORT	BIT(0)
#define QUIRK_NO_INIT_REPORTS		BIT(1)
#define QUIRK_SKIP_INPUT_MAPPING	BIT(2)
#define QUIRK_IS_MULTITOUCH		BIT(3)
#define QUIRK_NO_CONSUMER_USAGES	BIT(4)
#define QUIRK_USE_KBD_BACKLIGHT		BIT(5)
#define QUIRK_T100_KEYBOARD		BIT(6)
#define QUIRK_T100CHI			BIT(7)
#define QUIRK_G752_KEYBOARD		BIT(8)
#define QUIRK_T90CHI			BIT(9)
#define QUIRK_MEDION_E1239T		BIT(10)
#define QUIRK_ROG_NKEY_KEYBOARD		BIT(11)
#define QUIRK_ROG_CLAYMORE_II_KEYBOARD	BIT(12)
#define QUIRK_ROG_ALLY_XPAD		BIT(13)
#define QUIRK_HID_FN_LOCK		BIT(14)
#define QUIRK_FILTER_CAMERA_COMPANION	BIT(15)
#define QUIRK_ZENBOOK_DUO_KEYBOARD	BIT(16)

#define I2C_KEYBOARD_QUIRKS			(QUIRK_FIX_NOTEBOOK_REPORT | \
						 QUIRK_NO_INIT_REPORTS | \
						 QUIRK_NO_CONSUMER_USAGES)
#define I2C_TOUCHPAD_QUIRKS			(QUIRK_NO_INIT_REPORTS | \
						 QUIRK_SKIP_INPUT_MAPPING | \
						 QUIRK_IS_MULTITOUCH)

#define TRKID_SGN       ((TRKID_MAX + 1) >> 1)

enum asus_work_action_type {
	FN_LOCK_SYNC,
	BRIGHTNESS_SET,
	WMI_FAN,
	PLATFORM_PROFILE_CYCLE,
};

struct hid_raw_event_data {
	u8 report_data[FEATURE_KBD_REPORT_SIZE];
	size_t report_size;
};

struct asus_work_action {
	struct list_head node;
	enum asus_work_action_type type;
	union {
		/* Data for BRIGHTNESS_SET */
		unsigned int brightness;

		/* Data for FN_LOCK_SYNC */
		bool fn_lock;

		/* Data for WMI_FAN */
		struct hid_raw_event_data fan_hid_data;
	} data;
};

struct asus_worker {
	struct hid_device *hdev;
	struct work_struct work;
	struct list_head actions;
	spinlock_t lock;
	bool removed;
};

struct asus_xgm_led {
	struct led_classdev cdev;
	struct hid_device *hdev;
};

struct asus_xgm_info {
	char mainboard[ASUS_XGM_INFO_LEN];
	char serial[ASUS_XGM_INFO_LEN];
	char model[ASUS_XGM_INFO_LEN];
	char part_number[ASUS_XGM_INFO_LEN];
	char firmware_version[ASUS_XGM_INFO_LEN];
	char generation[ASUS_XGM_INFO_LEN];
	u16 pci_id[ASUS_XGM_PCI_ID_COUNT];
};

struct asus_touchpad_info {
	int max_x;
	int max_y;
	int res_x;
	int res_y;
	int contact_size;
	int max_contacts;
	int report_size;
};

/* Output report 0x0D on the gamepad interface. */
struct ally_ff_data {
	u8 enable;
	u8 magnitude_left;
	u8 magnitude_right;
	u8 magnitude_strong;
	u8 magnitude_weak;
	u8 pulse_sustain_10ms;
	u8 pulse_release_10ms;
	u8 loop_count;
} __packed;

struct ally_ff_report {
	u8 report_id;
	struct ally_ff_data ff;
} __packed;

struct ally_btn_sysfs_entry;

struct ally_intf {
	struct hid_device *hdev;
	/* HID-core evdev of this interface. Reports for it land here. */
	struct input_dev *input;
	/* Private gamepad node for report 0x0B. NULL on the other interfaces. */
	struct input_dev *gamepad;
	u8 cad_state;
	unsigned long cad_last_event_time;
	struct delayed_work resume_work;
	/* Set by reset-resume: the resume work must re-apply the config. */
	bool resume_init;
	/*
	 * Sysfs groups hang off this interface's hdev. Numbers live in
	 * ally_prefs so a re-probe can restore them; ownership of the
	 * attributes is per device.
	 */
	bool sysfs_live;
	bool cal_sysfs_live;
	struct ally_btn_sysfs_entry *button_entries;
	struct {
		/* Guards live, update, and packet. */
		spinlock_t lock;
		bool live;
		bool update;
		struct ally_ff_report packet;
		struct work_struct work;
	} ff;
	/* Deferred free through ally_free(): keeps the memory valid for RCU
	 * readers that loaded drvdata->ally before the teardown unpublished
	 * it (see hid_asus_ally_terminate()).
	 */
	struct rcu_head rcu;
};

struct asus_drvdata {
	unsigned long quirks;
	struct hid_device *hdev;
	/*
	 * Serializes command exchanges on the vendor feature reports.
	 * A write (e.g. a deferred keyboard backlight update from the
	 * worker) must not interleave between the SET_REPORT and
	 * GET_REPORT of a request/response pair, or the GET reads the
	 * response of the wrong report. Leaf lock, sleepable only: never
	 * taken from the atomic raw_event/event entry points, which only
	 * enqueue work.
	 */
	struct mutex cmd_lock;
	struct input_dev *input;
	struct input_dev *tp_kbd_input;
	struct asus_worker *worker;
	unsigned int kbd_backlight_brightness;
	struct ally_intf __rcu *ally;
	const struct asus_touchpad_info *tp;
	struct power_supply *battery;
	struct power_supply_desc battery_desc;
	int battery_capacity;
	int battery_stat;
	bool battery_in_query;
	unsigned long battery_next_query;
	struct asus_hid_listener listener;
	bool fn_lock;
	struct asus_xgm_led *xgm_led;
	struct asus_xgm_info *xgm_info;
};

static struct mutex *asus_cmd_lock(struct hid_device *hdev)
{
	return &((struct asus_drvdata *)hid_get_drvdata(hdev))->cmd_lock;
}

/**
 * asus_find_report() - Find a report of the given type by its ID
 * @hdev: HID device
 * @type: report type (HID_INPUT_REPORT, HID_OUTPUT_REPORT or
 * HID_FEATURE_REPORT)
 * @report_id: report ID to look for
 *
 * Return: the report with the given ID, or NULL if the device does not
 * declare such a report.
 */
static struct hid_report *asus_find_report(struct hid_device *hdev,
					   unsigned int type, u8 report_id)
{
	return hdev->report_enum[type].report_id_hash[report_id];
}

/**
 * asus_report_len() - Length of a feature report for the device
 * @hdev: HID device
 * @report_id: report ID of the feature report
 *
 * The same ASUS report ID can have different sizes depending on the device:
 * report 0x5E is a 64-byte report on laptops but a 300-byte report on XG
 * Mobile stations. Always size transfers from the report descriptor of the
 * device at hand instead of hardcoding lengths.
 *
 * Return: the length of the feature report in bytes, or 0 if the device
 * does not declare the report.
 */
static size_t asus_report_len(struct hid_device *hdev, u8 report_id)
{
	struct hid_report *report;

	report = asus_find_report(hdev, HID_FEATURE_REPORT, report_id);

	return report ? hid_report_len(report) : 0;
}

/**
 * asus_kbd_set_report_locked() - Send a feature report without PM handling
 * @hdev: HID device
 * @buf: buffer containing the report data, report ID first
 * @buf_size: size of @buf
 *
 * Locked variant of asus_kbd_set_report() for command exchanges: the
 * caller must hold asus_cmd_lock(hdev) across the whole exchange so no
 * other report write can interleave with the paired GET_REPORT.
 *
 * Return: count of data transferred, negative errno on failure.
 */
static int asus_kbd_set_report_locked(struct hid_device *hdev, const u8 *buf, size_t buf_size)
{
	size_t hw_len;

	lockdep_assert_held(asus_cmd_lock(hdev));

	if (!buf || !buf_size)
		return -EINVAL;

	hw_len = asus_report_len(hdev, buf[0]);

	/*
	 * The payload (including the report ID) must fit the device report.
	 * Devices that do not declare a feature report for the ID (e.g. the
	 * T90CHI dock declares 0x5a only as an input report) accept the
	 * transfer anyway: fall back to the requested size for them.
	 */
	if (hw_len && buf_size > hw_len)
		return -EINVAL;
	if (!hw_len)
		hw_len = buf_size;

	/*
	 * Send a number of bytes exactly the declared size of the report, report ID
	 * included. Sizes differ between devices: most ROG keyboards declare
	 * 64 bytes and the XG Mobile 300, while the Zenbook Duo keyboards, like
	 * the touchpads, declare 16 for report 0x5a, the size of the handshake,
	 * and do not answer the 64 byte writes sized for the ROG keyboards.
	 */
	u8 *dmabuf __free(kfree) = kzalloc(hw_len, GFP_KERNEL);
	if (!dmabuf)
		return -ENOMEM;

	memcpy(dmabuf, buf, buf_size);

	/*
	 * The report ID should be set from the incoming buffer due to LED and
	 * key interfaces having different pages. Short payloads are zero-padded
	 * to the exact report size the hardware expects for this report ID.
	 */
	return hid_hw_raw_request(hdev, buf[0], dmabuf, hw_len, HID_FEATURE_REPORT,
				 HID_REQ_SET_REPORT);
}

static int asus_kbd_set_report(struct hid_device *hdev, const u8 *buf, size_t buf_size)
{
	int ret;

	/* The device may be runtime suspended, e.g. for a deferred backlight change */
	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, asus_cmd_lock(hdev))
		ret = asus_kbd_set_report_locked(hdev, buf, buf_size);

	hid_hw_power(hdev, PM_HINT_NORMAL);

	return ret;
}

/**
 * asus_kbd_get_report_locked() - Read a report sized from the descriptor
 * @hdev: HID device
 * @report_id: report ID to read
 * @buf: buffer to store the report in
 * @buf_size: size of @buf
 *
 * The transfer is performed at the exact report size the device declares
 * for @report_id. The device may answer with a short read, and only the
 * bytes that fit in @buf are copied into it.
 *
 * Locked variant for command exchanges: the caller must hold
 * asus_cmd_lock(hdev) across the whole exchange so no other report write
 * can interleave between the SET_REPORT and this GET_REPORT.
 *
 * Return: count of data transferred, negative if error.
 */
static int asus_kbd_get_report_locked(struct hid_device *hdev, u8 report_id,
				      u8 *buf, size_t buf_size)
{
	size_t hw_len = asus_report_len(hdev, report_id);
	int ret;

	lockdep_assert_held(asus_cmd_lock(hdev));

	/* No declared feature report: read the requested size, as before. */
	if (!hw_len)
		hw_len = buf_size;

	u8 *dmabuf __free(kfree) = kzalloc(hw_len, GFP_KERNEL);
	if (!dmabuf)
		return -ENOMEM;

	ret = hid_hw_raw_request(hdev, report_id, dmabuf, hw_len,
				 HID_FEATURE_REPORT, HID_REQ_GET_REPORT);
	if (ret < 0)
		return ret;

	/* The device may return less than requested (short read). */
	memcpy(buf, dmabuf, min(buf_size, hw_len));

	/* Never report more than the transfer length, even via HID-BPF. */
	if (ret > (int)hw_len)
		ret = hw_len;

	return ret;
}

static int asus_report_battery(struct asus_drvdata *, u8 *, int);

static const struct asus_touchpad_info asus_i2c_tp = {
	.max_x = 2794,
	.max_y = 1758,
	.contact_size = 5,
	.max_contacts = 5,
	.report_size = 28 /* 2 byte header + 5 * 5 + 1 byte footer */,
};

static const struct asus_touchpad_info asus_t100ta_tp = {
	.max_x = 2240,
	.max_y = 1120,
	.res_x = 30, /* units/mm */
	.res_y = 27, /* units/mm */
	.contact_size = 5,
	.max_contacts = 5,
	.report_size = 28 /* 2 byte header + 5 * 5 + 1 byte footer */,
};

static const struct asus_touchpad_info asus_t100ha_tp = {
	.max_x = 2640,
	.max_y = 1320,
	.res_x = 30, /* units/mm */
	.res_y = 29, /* units/mm */
	.contact_size = 5,
	.max_contacts = 5,
	.report_size = 28 /* 2 byte header + 5 * 5 + 1 byte footer */,
};

static const struct asus_touchpad_info asus_t200ta_tp = {
	.max_x = 3120,
	.max_y = 1716,
	.res_x = 30, /* units/mm */
	.res_y = 28, /* units/mm */
	.contact_size = 5,
	.max_contacts = 5,
	.report_size = 28 /* 2 byte header + 5 * 5 + 1 byte footer */,
};

static const struct asus_touchpad_info asus_t100chi_tp = {
	.max_x = 2640,
	.max_y = 1320,
	.res_x = 31, /* units/mm */
	.res_y = 29, /* units/mm */
	.contact_size = 3,
	.max_contacts = 4,
	.report_size = 15 /* 2 byte header + 3 * 4 + 1 byte footer */,
};

static const struct asus_touchpad_info medion_e1239t_tp = {
	.max_x = 2640,
	.max_y = 1380,
	.res_x = 29, /* units/mm */
	.res_y = 28, /* units/mm */
	.contact_size = 5,
	.max_contacts = 5,
	.report_size = 32 /* 2 byte header + 5 * 5 + 5 byte footer */,
};

enum ally_command_codes {
	CMD_SET_GAMEPAD_MODE            = 0x01,
	CMD_SET_MAPPING                 = 0x02,
	CMD_SET_JOYSTICK_MAPPING        = 0x03,
	CMD_SET_JOYSTICK_DEADZONE       = 0x04,
	CMD_SET_TRIGGER_RANGE           = 0x05,
	CMD_SET_VIBRATION_INTENSITY     = 0x06,
	CMD_LED_CONTROL                 = 0x08,
	CMD_CHECK_READY                 = 0x0A,
	CMD_SET_XBOX_CONTROLLER         = 0x0B,
	CMD_CHECK_XBOX_SUPPORT          = 0x0C,
	CMD_USER_CAL_DATA               = 0x0D,
	CMD_CHECK_USER_CAL_SUPPORT      = 0x0E,
	CMD_SET_TURBO_PARAMS            = 0x0F,
	CMD_CHECK_TURBO_SUPPORT         = 0x10,
	CMD_CHECK_RESP_CURVE_SUPPORT    = 0x12,
	CMD_SET_RESP_CURVE              = 0x13,
	CMD_CHECK_DIR_TO_BTN_SUPPORT    = 0x14,
	CMD_SET_GYRO_PARAMS             = 0x15,
	CMD_CHECK_GYRO_TO_JOYSTICK      = 0x16,
	CMD_CHECK_ANTI_DEADZONE         = 0x17,
	CMD_SET_ANTI_DEADZONE           = 0x18,
};

enum ally_gamepad_mode_index {
	ALLY_GAMEPAD_MODE_GAMEPAD = 0x01,
	ALLY_GAMEPAD_MODE_KEYBOARD = 0x02,
};

static const char *const ally_gamepad_mode_text[] = {
	"gamepad", "desktop"
};

static const u8 ally_gamepad_mode_value[] = {
	ALLY_GAMEPAD_MODE_GAMEPAD,
	ALLY_GAMEPAD_MODE_KEYBOARD
};

/* Rumble magnitudes use the hardware's 0..100 intensity range. */
#define ALLY_FF_MAX_INTENSITY 100

static const u8 ally_force_feedback_off[] = {
	0x0D, 0x0F, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0xEB
};

static_assert(sizeof(struct ally_ff_report) == sizeof(ally_force_feedback_off));

/*
 * Each Ally interface owns its own ally_intf. A report is delivered on the
 * evdev of the interface that received it. Nothing here points at another
 * interface.
 */
static void ally_release_vendor_keys(struct input_dev *input)
{
	if (!input)
		return;

	input_report_key(input, KEY_F16, 0);
	input_report_key(input, KEY_F17, 0);
	input_report_key(input, KEY_F18, 0);
	input_report_key(input, KEY_PROG1, 0);
	input_sync(input);
}

static int ally_get_endpoint_address(struct hid_device *hdev);
static int hid_asus_ally_init(struct hid_device *hdev);

static void ally_resume_work_fn(struct work_struct *work)
{
	struct ally_intf *intf = container_of(work, struct ally_intf,
					      resume_work.work);

	/*
	 * On a reset-resume of the configuration interface, re-apply the
	 * stored configuration. hid_asus_ally_reset_resume() only ran the
	 * ready handshake: it cannot send the commands itself because
	 * reset-resume runs while the parent USB device is still
	 * RPM_RESUMING, where taking a runtime PM reference would deadlock.
	 * This work runs in process context, where PM is safe. Normal resumes
	 * leave resume_init clear, so they only release stuck keys and never
	 * wake the device just to re-send the configuration.
	 */
	if (ally_get_endpoint_address(intf->hdev) == HID_ALLY_INTF_CFG_IN &&
	    intf->resume_init) {
		intf->resume_init = false;
		hid_asus_ally_init(intf->hdev);
	}

	/*
	 * Force release vendor buttons to prevent stuck keys on resume
	 * (workaround for Ally X USB re-probing during suspend/resume).
	 */
	ally_release_vendor_keys(intf->input);
}

static void ally_quiesce(struct ally_intf *intf)
{
	if (!intf)
		return;

	/*
	 * Disable so a concurrent asus_resume() cannot re-queue after the
	 * cancel. The disabled state is sticky: a late schedule_delayed_work()
	 * from a reader that loaded drvdata->ally before it was cleared is a
	 * no-op, and the accesses it makes on the intf stay valid thanks to
	 * the kfree_rcu() in ally_free(). drvdata->ally is cleared before
	 * this runs.
	 */
	disable_delayed_work_sync(&intf->resume_work);
}

static void ally_unregister_gamepad(struct ally_intf *intf)
{
	if (!intf || !intf->gamepad)
		return;

	input_unregister_device(intf->gamepad);
	intf->gamepad = NULL;
}

static void ally_free(struct ally_intf *intf)
{
	/*
	 * Readers (asus_raw_event(), asus_resume()) may have loaded
	 * drvdata->ally with rcu_dereference() while it was still published
	 * and still be inside their RCU read-side critical sections: defer
	 * the free to a grace period so they cannot observe freed memory.
	 * The work has been canceled and disabled by ally_quiesce() already,
	 * so nothing can touch intf after the grace period ends. NULL is a
	 * no-op.
	 */
	kfree_rcu(intf, rcu);
}

/**
 * handle_ctrl_alt_del() - detect a left button long press
 * @intf: ally interface holding the sequence state
 * @data: raw report buffer, rewritten in place when the sequence matches
 * @size: length of @data in bytes
 *
 * The Ally left button emits a sequence of ctrl+alt+del events. Capture that
 * and emit only a single code for that single event by rewriting @data in
 * place. The return value tells the caller whether ally processing of this
 * report should stop.
 *
 * Return: true when this step was recognized and @data was rewritten, so the
 * caller stops and the generic parser consumes the rewritten report. false
 * when @data was left unchanged and ally processing should continue.
 */
static bool handle_ctrl_alt_del(struct ally_intf *intf, u8 *data, int size)
{
	bool time_is_past = time_after(jiffies,
				       intf->cad_last_event_time + msecs_to_jiffies(100));

	if (size < 4 || data[HID_INPUT_REPORT_ID_OFFSET] != ASUS_HID_INPUT_KBD_REPORT_ID)
		return false;

	if (intf->cad_state > 0 && time_is_past)
		intf->cad_state = 0;

	intf->cad_last_event_time = jiffies;
	switch (intf->cad_state) {
	case 0:
		if (data[HID_INPUT_MODIFIER_OFFSET] == HID_INPUT_LCTRL_MODIFIER &&
		    data[HID_INPUT_RESERVED_OFFSET] == 0x00 &&
		    data[HID_INPUT_KEY_OFFSET] == 0x00) {
			intf->cad_state = 1;
			data[HID_INPUT_MODIFIER_OFFSET] = 0x00;
			return true;
		}
		break;
	case 1:
		if (data[HID_INPUT_MODIFIER_OFFSET] == HID_INPUT_LCTRL_LALT &&
		    data[HID_INPUT_RESERVED_OFFSET] == 0x00 &&
		    data[HID_INPUT_KEY_OFFSET] == 0x00) {
			intf->cad_state = 2;
			data[HID_INPUT_MODIFIER_OFFSET] = 0x00;
			return true;
		}
		break;
	case 2:
		if (data[HID_INPUT_MODIFIER_OFFSET] == HID_INPUT_LCTRL_LALT &&
		    data[HID_INPUT_RESERVED_OFFSET] == 0x00 &&
		    data[HID_INPUT_KEY_OFFSET] == HID_INPUT_KEY_DELETE) {
			intf->cad_state = 3;
			data[HID_INPUT_MODIFIER_OFFSET] = 0x00;
			data[HID_INPUT_KEY_OFFSET] = HID_INPUT_KEY_F20;
			return true;
		}
		break;
	case 3:
		if (data[HID_INPUT_MODIFIER_OFFSET] == HID_INPUT_LALT_MODIFIER &&
		    data[HID_INPUT_RESERVED_OFFSET] == 0x00 &&
		    data[HID_INPUT_KEY_OFFSET] == HID_INPUT_KEY_DELETE) {
			intf->cad_state = 4;
			data[HID_INPUT_MODIFIER_OFFSET] = 0x00;
			data[HID_INPUT_KEY_OFFSET] = 0x00;
			return true;
		}
		break;
	case 4:
		if (data[HID_INPUT_MODIFIER_OFFSET] == 0x00 &&
		    data[HID_INPUT_RESERVED_OFFSET] == 0x00 &&
		    data[HID_INPUT_KEY_OFFSET] == HID_INPUT_KEY_DELETE) {
			intf->cad_state = 5;
			data[HID_INPUT_KEY_OFFSET] = 0x00;
			return true;
		}
		break;
	}
	intf->cad_state = 0;
	return false;
}

/**
 * ally_vendor_keys() - Report a vendor button on this interface's evdev
 * @input: HID-core input device of the interface that received the report
 * @data: raw report buffer
 * @size: length of @data in bytes
 *
 * Handles report 0x5A. A vendor key is reported down while @data[1] matches
 * its code. @data[1] == 0 releases every known vendor key (and must reach
 * hid-core). Any other code is ignored here and left to hid-core and the
 * later filters. The same decode is used for every Ally interface.
 *
 * Return: true if @data[1] is one of the vendor codes, false otherwise.
 */
static bool ally_vendor_keys(struct input_dev *input, const u8 *data, int size)
{
	bool is_vendor;

	if (size < 2 || data[0] != FEATURE_KBD_REPORT_ID)
		return false;

	is_vendor = data[1] == 0x38 || data[1] == 0xA6 ||
		    data[1] == 0xA7 || data[1] == 0xA8 ||
		    data[1] == 0x93;

	/* Neither a vendor press nor a release: leave it to the other handlers. */
	if (!is_vendor && data[1] != 0)
		return false;

	if (input) {
		/*
		 * Either AC short press on a ROG Ally or AC short
		 * release on a ROG Ally X.
		 */
		input_report_key(input, KEY_PROG1,
				 data[1] == 0x38 || data[1] == 0x93);

		/* CC short press & release */
		input_report_key(input, KEY_F16, data[1] == 0xA6);

		/* AC long press */
		input_report_key(input, KEY_F17, data[1] == 0xA7);

		/* AC long release */
		input_report_key(input, KEY_F18, data[1] == 0xA8);

		input_sync(input);
	}

	/*
	 * Only the vendor codes are consumed. They are reported on this
	 * interface's evdev above, so hid-core never sees them pressed. Note
	 * that 0xA8 ("AC long release") is itself a usage the firmware sends,
	 * not the report that clears one. Everything else, including the 0x00
	 * report that clears a held usage, must still reach hid-core: it can
	 * only release the usages it saw pressed if it sees the report that
	 * clears them.
	 */
	return is_vendor;
}

static const u8 asus_report_id_init[] = {
	FEATURE_KBD_REPORT_ID,
	FEATURE_KBD_LED_REPORT_ID1,
	FEATURE_KBD_LED_REPORT_ID2
};

/**
 * ally_dev_get_report_locked() - Read the response of an ROG Ally command
 * @hdev: HID device
 * @out: buffer to store the response in
 * @len: length of @out
 *
 * Second half of an ROG Ally command exchange: the caller must hold
 * asus_cmd_lock(hdev) across the SET+GET pair.
 *
 * Return: count of data transferred, negative errno on failure.
 */
static int ally_dev_get_report_locked(struct hid_device *hdev, u8 *out, size_t len)
{
	lockdep_assert_held(asus_cmd_lock(hdev));

	return hid_hw_raw_request(hdev, HID_ALLY_GET_REPORT_ID, out, len,
				  HID_FEATURE_REPORT, HID_REQ_GET_REPORT);
}

static int ally_dev_set_report(struct hid_device *hdev, const u8 *buf, size_t len)
{
	return asus_kbd_set_report(hdev, buf, len);
}

/**
 * ally_gamepad_send_packet() - Send a raw packet to the gamepad device
 * @hdev: HID device
 * @buf: buffer containing the packet data
 * @len: length of data to send
 *
 * Return: count of data transferred, negative if error.
 */
static int ally_gamepad_send_packet(struct hid_device *hdev, const u8 *buf, size_t len)
{
	return ally_dev_set_report(hdev, buf, len);
}

/**
 * ally_gamepad_send_receive_packet_locked() - Send a packet and receive the
 * response without runtime PM handling
 * @hdev: HID device
 * @buf: buffer containing the packet data to send and receive response in
 * @len: length of buffer
 *
 * Locked variant for callers that must not take a runtime PM reference,
 * e.g. hid_asus_ally_reset_resume(): during reset-resume the parent USB
 * device is still RPM_RESUMING, so hid_hw_power() would deadlock.
 *
 * Return: positive count of data transferred on success, negative errno on failure.
 */
static int ally_gamepad_send_receive_packet_locked(struct hid_device *hdev,
						   u8 *buf, size_t len)
{
	int ret;

	/*
	 * Hold cmd_lock across the whole SET+GET pair: a concurrent feature
	 * report write (e.g. a deferred backlight update) between the two
	 * requests would make the GET read the response of the wrong report.
	 */
	scoped_guard(mutex, asus_cmd_lock(hdev)) {
		ret = asus_kbd_set_report_locked(hdev, buf, len);
		if (ret >= 0) {
			memset(buf, 0, len);
			ret = ally_dev_get_report_locked(hdev, buf, len);
		}
	}

	return ret;
}

/**
 * ally_alloc_cmd() - Construct a command buffer for the gamepad
 * @hdev: HID device the command is built for
 * @cmd: Command code to send
 * @payload: Optional payload data to include in the command
 * @payload_size: Size of the payload data
 * @size: Where to store the length of the allocated buffer
 *
 * The buffer is sized after the feature report the device declares for
 * the gamepad commands, and it is the caller responsibility to free the
 * buffer using kfree().
 *
 * Return: the newly allocated buffer containing the command, or NULL on
 * allocation failure or if the payload would not fit in the report.
 */
static u8 *ally_alloc_cmd(struct hid_device *hdev, u8 cmd, const u8 *payload,
			  u8 payload_size, size_t *size)
{
	size_t hw_len = asus_report_len(hdev, FEATURE_KBD_REPORT_ID);
	u8 *hidbuf;

	/*
	 * The payload is written after the 4-byte command header:
	 * reject one that would spill past the end of the report.
	 */
	if (hw_len < 4 || payload_size > hw_len - 4)
		return NULL;

	hidbuf = kzalloc(hw_len, GFP_KERNEL);
	if (!hidbuf)
		return NULL;

	hidbuf[0] = FEATURE_KBD_REPORT_ID;
	hidbuf[1] = HID_ALLY_FEATURE_CODE_PAGE;
	hidbuf[2] = cmd;
	hidbuf[3] = payload_size;

	if (payload_size > 0 && payload)
		memcpy(&hidbuf[4], payload, payload_size);

	*size = hw_len;

	return hidbuf;
}

/**
 * ally_gamepad_check_ready_locked() - Wait for the gamepad MCU to report
 * ready without runtime PM handling
 * @hdev: HID device
 *
 * This should be called before any remapping attempts, and on driver
 * init/resume, after the asus handshake has been performed on the
 * configuration endpoint. Locked variant for callers that must not take
 * a runtime PM reference, e.g. hid_asus_ally_reset_resume().
 *
 * Return: 0 on success, negative errno on failure.
 */
static int ally_gamepad_check_ready_locked(struct hid_device *hdev)
{
	const u8 payload[] = { 0x00 };
	size_t buf_len;
	int ret;

	for (int i = 0; i < HID_ALLY_READY_MAX_TRIES; i++) {
		u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_CHECK_READY,
						       payload, sizeof(payload),
						       &buf_len);
		if (!buf)
			return -ENOMEM;

		ret = ally_gamepad_send_receive_packet_locked(hdev, buf, buf_len);
		if (ret < 0)
			hid_dbg(hdev, "ROG Ally check %d/%d failed: %d\n", i,
				HID_ALLY_READY_MAX_TRIES, ret);
		else if (buf[2] == CMD_CHECK_READY)
			return 0;

		/* Back off on a bus error as well as on a not-ready answer. */
		usleep_range(1000, 2000);
	}

	hid_err(hdev, "ROG Ally never responded with a ready\n");
	return -ENODEV;
}

/**
 * ally_gamepad_check_ready() - Wait for the gamepad MCU to report ready
 * @hdev: HID device
 *
 * Return: 0 on success, negative errno on failure.
 */
static int ally_gamepad_check_ready(struct hid_device *hdev)
{
	int ret;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	ret = ally_gamepad_check_ready_locked(hdev);

	hid_hw_power(hdev, PM_HINT_NORMAL);

	return ret;
}

static int ally_get_endpoint_address(struct hid_device *hdev)
{
	struct usb_host_endpoint *ep;
	struct usb_interface *intf;

	if (!hid_is_usb(hdev))
		return -ENODEV;

	intf = to_usb_interface(hdev->dev.parent);
	if (!intf || !intf->cur_altsetting)
		return -ENODEV;

	if (intf->cur_altsetting->desc.bNumEndpoints == 0)
		return -ENODEV;

	ep = intf->cur_altsetting->endpoint;
	if (!ep)
		return -ENODEV;

	return ep->desc.bEndpointAddress;
}

struct ally_joystick_resp_curve_param {
	u8 move;
	u8 resp;
} __packed;

struct ally_joystick_resp_curve {
	struct ally_joystick_resp_curve_param entry_1;
	struct ally_joystick_resp_curve_param entry_2;
	struct ally_joystick_resp_curve_param entry_3;
	struct ally_joystick_resp_curve_param entry_4;
} __packed;

enum ally_button_id {
	ALLY_BTN_A,
	ALLY_BTN_B,
	ALLY_BTN_X,
	ALLY_BTN_Y,
	ALLY_BTN_LB,
	ALLY_BTN_RB,
	ALLY_BTN_DU,
	ALLY_BTN_DD,
	ALLY_BTN_DL,
	ALLY_BTN_DR,
	ALLY_BTN_J0B,
	ALLY_BTN_J1B,
	ALLY_BTN_MENU,
	ALLY_BTN_VIEW,
	ALLY_BTN_M1,
	ALLY_BTN_M2,
	ALLY_BTN_MAX
};

static const char *const ally_button_names[ALLY_BTN_MAX] = {
	[ALLY_BTN_A] = "btn_a",
	[ALLY_BTN_B] = "btn_b",
	[ALLY_BTN_X] = "btn_x",
	[ALLY_BTN_Y] = "btn_y",
	[ALLY_BTN_LB] = "btn_lb",
	[ALLY_BTN_RB] = "btn_rb",
	[ALLY_BTN_DU] = "dpad_up",
	[ALLY_BTN_DD] = "dpad_down",
	[ALLY_BTN_DL] = "dpad_left",
	[ALLY_BTN_DR] = "dpad_right",
	[ALLY_BTN_J0B] = "btn_l3",
	[ALLY_BTN_J1B] = "btn_r3",
	[ALLY_BTN_MENU] = "btn_menu",
	[ALLY_BTN_VIEW] = "btn_view",
	[ALLY_BTN_M1] = "btn_m1",
	[ALLY_BTN_M2] = "btn_m2",
};

struct ally_btn_turbo_params {
	u8 turbo;
	u8 toggle;
} __packed;

#define ALLY_TURBO_PERIOD_MAX 20

/* Payload order. Not the same order as enum ally_button_id. */
struct ally_turbo_config {
	struct ally_btn_turbo_params btn_du;
	struct ally_btn_turbo_params btn_dd;
	struct ally_btn_turbo_params btn_dl;
	struct ally_btn_turbo_params btn_dr;
	struct ally_btn_turbo_params btn_j0b;
	struct ally_btn_turbo_params btn_j1b;
	struct ally_btn_turbo_params btn_lb;
	struct ally_btn_turbo_params btn_rb;
	struct ally_btn_turbo_params btn_a;
	struct ally_btn_turbo_params btn_b;
	struct ally_btn_turbo_params btn_x;
	struct ally_btn_turbo_params btn_y;
	struct ally_btn_turbo_params btn_view;
	struct ally_btn_turbo_params btn_menu;
	struct ally_btn_turbo_params btn_m2;
	struct ally_btn_turbo_params btn_m1;
};

struct button_remap_attr {
	struct device_attribute dev_attr;
	enum ally_button_id button_id;
	bool is_macro;
};

#define to_button_remap_attr(x) container_of(x, struct button_remap_attr, dev_attr)

struct ally_btn_sysfs_entry {
	struct attribute_group group;
	struct attribute *attrs[8];
	enum ally_button_id btn;
	struct device_attribute attr_turbo_period;
	struct device_attribute attr_toggle_period;
	struct button_remap_attr *remap_attr;
	struct button_remap_attr *macro_attr;
	struct device_attribute attr_remap_available;
};

enum btn_map_type {
	BTN_TYPE_NONE = 0,
	BTN_TYPE_PAD = 0x01,
	BTN_TYPE_KB = 0x02,
	BTN_TYPE_MOUSE = 0x03,
	BTN_TYPE_MEDIA = 0x05,
};

struct btn_code_map {
	unsigned char type;
	unsigned char value;
	const char *name;
};

static const struct btn_code_map ally_btn_codes[] = {
	{ BTN_TYPE_NONE, 0x00, "NONE" },
	/* Gamepad button codes */
	{ BTN_TYPE_PAD, 0x01, "BTN_SOUTH" },
	{ BTN_TYPE_PAD, 0x02, "BTN_EAST" },
	{ BTN_TYPE_PAD, 0x03, "BTN_NORTH" },
	{ BTN_TYPE_PAD, 0x04, "BTN_WEST" },
	{ BTN_TYPE_PAD, 0x05, "BTN_TL" },
	{ BTN_TYPE_PAD, 0x06, "BTN_TR" },
	{ BTN_TYPE_PAD, 0x07, "BTN_THUMBL" },
	{ BTN_TYPE_PAD, 0x08, "BTN_THUMBR" },
	{ BTN_TYPE_PAD, 0x09, "ABS_HAT0Y_NEG" },
	{ BTN_TYPE_PAD, 0x0A, "ABS_HAT0Y_POS" },
	{ BTN_TYPE_PAD, 0x0B, "ABS_HAT0X_NEG" },
	{ BTN_TYPE_PAD, 0x0C, "ABS_HAT0X_POS" },
	{ BTN_TYPE_PAD, 0x0D, "ABS_Z" },
	{ BTN_TYPE_PAD, 0x0E, "ABS_RZ" },
	{ BTN_TYPE_PAD, 0x11, "BTN_SELECT" },
	{ BTN_TYPE_PAD, 0x12, "BTN_START" },
	{ BTN_TYPE_PAD, 0x13, "BTN_MODE" },

	/* Keyboard button codes */
	{ BTN_TYPE_KB, 0x8E, "FN_M2" },
	{ BTN_TYPE_KB, 0x8F, "FN_M1" },
	{ BTN_TYPE_KB, 0x76, "KEY_ESC" },
	{ BTN_TYPE_KB, 0x05, "KEY_F1" },
	{ BTN_TYPE_KB, 0x06, "KEY_F2" },
	{ BTN_TYPE_KB, 0x04, "KEY_F3" },
	{ BTN_TYPE_KB, 0x0C, "KEY_F4" },
	{ BTN_TYPE_KB, 0x03, "KEY_F5" },
	{ BTN_TYPE_KB, 0x0B, "KEY_F6" },
	{ BTN_TYPE_KB, 0x80, "KEY_F7" },
	{ BTN_TYPE_KB, 0x0A, "KEY_F8" },
	{ BTN_TYPE_KB, 0x01, "KEY_F9" },
	{ BTN_TYPE_KB, 0x09, "KEY_F10" },
	{ BTN_TYPE_KB, 0x78, "KEY_F11" },
	{ BTN_TYPE_KB, 0x07, "KEY_F12" },
	{ BTN_TYPE_KB, 0x08, "KEY_F13" },
	{ BTN_TYPE_KB, 0x10, "KEY_F14" },
	{ BTN_TYPE_KB, 0x18, "KEY_F15" },
	{ BTN_TYPE_KB, 0x0E, "KEY_GRAVE" }, /* backtick */
	{ BTN_TYPE_KB, 0x16, "KEY_1" },
	{ BTN_TYPE_KB, 0x1E, "KEY_2" },
	{ BTN_TYPE_KB, 0x26, "KEY_3" },
	{ BTN_TYPE_KB, 0x25, "KEY_4" },
	{ BTN_TYPE_KB, 0x2E, "KEY_5" },
	{ BTN_TYPE_KB, 0x36, "KEY_6" },
	{ BTN_TYPE_KB, 0x3D, "KEY_7" },
	{ BTN_TYPE_KB, 0x3E, "KEY_8" },
	{ BTN_TYPE_KB, 0x46, "KEY_9" },
	{ BTN_TYPE_KB, 0x45, "KEY_0" },
	{ BTN_TYPE_KB, 0x4E, "KEY_MINUS" }, /* hyphen */
	{ BTN_TYPE_KB, 0x55, "KEY_EQUAL" },
	{ BTN_TYPE_KB, 0x66, "KEY_BACKSPACE" },
	{ BTN_TYPE_KB, 0x0D, "KEY_TAB" },
	{ BTN_TYPE_KB, 0x15, "KEY_Q" },
	{ BTN_TYPE_KB, 0x1D, "KEY_W" },
	{ BTN_TYPE_KB, 0x24, "KEY_E" },
	{ BTN_TYPE_KB, 0x2D, "KEY_R" },
	{ BTN_TYPE_KB, 0x2C, "KEY_T" },
	{ BTN_TYPE_KB, 0x35, "KEY_Y" },
	{ BTN_TYPE_KB, 0x3C, "KEY_U" },
	{ BTN_TYPE_KB, 0x43, "KEY_I" },
	{ BTN_TYPE_KB, 0x44, "KEY_O" },
	{ BTN_TYPE_KB, 0x4D, "KEY_P" },
	{ BTN_TYPE_KB, 0x54, "KEY_LEFTBRACE" },
	{ BTN_TYPE_KB, 0x5B, "KEY_RIGHTBRACE" },
	{ BTN_TYPE_KB, 0x5D, "KEY_BACKSLASH" },
	{ BTN_TYPE_KB, 0x58, "KEY_CAPSLOCK" },
	{ BTN_TYPE_KB, 0x1C, "KEY_A" },
	{ BTN_TYPE_KB, 0x1B, "KEY_S" },
	{ BTN_TYPE_KB, 0x23, "KEY_D" },
	{ BTN_TYPE_KB, 0x2B, "KEY_F" },
	{ BTN_TYPE_KB, 0x34, "KEY_G" },
	{ BTN_TYPE_KB, 0x33, "KEY_H" },
	{ BTN_TYPE_KB, 0x3B, "KEY_J" },
	{ BTN_TYPE_KB, 0x42, "KEY_K" },
	{ BTN_TYPE_KB, 0x4B, "KEY_L" },
	{ BTN_TYPE_KB, 0x4C, "KEY_SEMICOLON" },
	{ BTN_TYPE_KB, 0x52, "KEY_APOSTROPHE" },
	{ BTN_TYPE_KB, 0x5A, "KEY_ENTER" },
	{ BTN_TYPE_KB, 0x88, "KEY_LEFTSHIFT" },
	{ BTN_TYPE_KB, 0x1A, "KEY_Z" },
	{ BTN_TYPE_KB, 0x22, "KEY_X" },
	{ BTN_TYPE_KB, 0x21, "KEY_C" },
	{ BTN_TYPE_KB, 0x2A, "KEY_V" },
	{ BTN_TYPE_KB, 0x32, "KEY_B" },
	{ BTN_TYPE_KB, 0x31, "KEY_N" },
	{ BTN_TYPE_KB, 0x3A, "KEY_M" },
	{ BTN_TYPE_KB, 0x41, "KEY_COMMA" },
	{ BTN_TYPE_KB, 0x49, "KEY_DOT" },
	{ BTN_TYPE_KB, 0x4A, "KEY_SLASH" },
	{ BTN_TYPE_KB, 0x89, "KEY_RIGHTSHIFT" },
	{ BTN_TYPE_KB, 0x82, "KEY_LEFTMETA" },
	{ BTN_TYPE_KB, 0x8A, "KEY_LEFTALT" },
	{ BTN_TYPE_KB, 0x29, "KEY_SPACE" },
	{ BTN_TYPE_KB, 0x8B, "KEY_RIGHTALT" },
	{ BTN_TYPE_KB, 0x84, "KEY_COMPOSE" },
	{ BTN_TYPE_KB, 0x8D, "KEY_RIGHTCTRL" },
	{ BTN_TYPE_KB, 0xC3, "KEY_SYSRQ" },
	{ BTN_TYPE_KB, 0x7E, "KEY_SCROLLLOCK" },
	{ BTN_TYPE_KB, 0x91, "KEY_PAUSE" },
	{ BTN_TYPE_KB, 0xC2, "KEY_INSERT" },
	{ BTN_TYPE_KB, 0x94, "KEY_HOME" },
	{ BTN_TYPE_KB, 0x96, "KEY_PAGEUP" },
	{ BTN_TYPE_KB, 0xC0, "KEY_DELETE" },
	{ BTN_TYPE_KB, 0x95, "KEY_END" },
	{ BTN_TYPE_KB, 0x97, "KEY_PAGEDOWN" },
	{ BTN_TYPE_KB, 0x98, "KEY_UP" },
	{ BTN_TYPE_KB, 0x99, "KEY_DOWN" },
	{ BTN_TYPE_KB, 0x9A, "KEY_LEFT" },
	{ BTN_TYPE_KB, 0x9B, "KEY_RIGHT" },

	/* Numpad button codes */
	{ BTN_TYPE_KB, 0x77, "KEY_NUMLOCK" },
	{ BTN_TYPE_KB, 0x90, "KEY_KPSLASH" },
	{ BTN_TYPE_KB, 0x7C, "KEY_KPASTERISK" },
	{ BTN_TYPE_KB, 0x7B, "KEY_KPMINUS" },
	{ BTN_TYPE_KB, 0x70, "KEY_KP0" },
	{ BTN_TYPE_KB, 0x69, "KEY_KP1" },
	{ BTN_TYPE_KB, 0x72, "KEY_KP2" },
	{ BTN_TYPE_KB, 0x7A, "KEY_KP3" },
	{ BTN_TYPE_KB, 0x6B, "KEY_KP4" },
	{ BTN_TYPE_KB, 0x73, "KEY_KP5" },
	{ BTN_TYPE_KB, 0x74, "KEY_KP6" },
	{ BTN_TYPE_KB, 0x6C, "KEY_KP7" },
	{ BTN_TYPE_KB, 0x75, "KEY_KP8" },
	{ BTN_TYPE_KB, 0x7D, "KEY_KP9" },
	{ BTN_TYPE_KB, 0x79, "KEY_KPPLUS" },
	{ BTN_TYPE_KB, 0x81, "KEY_KPENTER" },
	{ BTN_TYPE_KB, 0x71, "KEY_KPDOT" },

	/* Mouse button codes */
	{ BTN_TYPE_MOUSE, 0x01, "BTN_LEFT" },
	{ BTN_TYPE_MOUSE, 0x02, "BTN_RIGHT" },
	{ BTN_TYPE_MOUSE, 0x03, "BTN_MIDDLE" },
	{ BTN_TYPE_MOUSE, 0x04, "REL_WHEEL_HI_RES_UP" },
	{ BTN_TYPE_MOUSE, 0x05, "REL_WHEEL_HI_RES_DOWN" },

	/* Media button codes */
	{ BTN_TYPE_MEDIA, 0x16, "MEDIA_SCREENSHOT" },
	{ BTN_TYPE_MEDIA, 0x19, "MEDIA_SHOW_KEYBOARD" },
	{ BTN_TYPE_MEDIA, 0x1C, "MEDIA_SHOW_DESKTOP" },
	{ BTN_TYPE_MEDIA, 0x1E, "MEDIA_START_RECORDING" },
	{ BTN_TYPE_MEDIA, 0x01, "MEDIA_MIC_OFF" },
	{ BTN_TYPE_MEDIA, 0x02, "MEDIA_VOL_DOWN" },
	{ BTN_TYPE_MEDIA, 0x03, "MEDIA_VOL_UP" },
};

/* Button pair indexes for mapping commands */
enum btn_pair_index {
	BTN_PAIR_DPAD_UPDOWN	= 0x01,
	BTN_PAIR_DPAD_LEFTRIGHT	= 0x02,
	BTN_PAIR_STICK_LR	= 0x03,
	BTN_PAIR_BUMPER_LR	= 0x04,
	BTN_PAIR_AB		= 0x05,
	BTN_PAIR_XY		= 0x06,
	BTN_PAIR_VIEW_MENU	= 0x07,
	BTN_PAIR_M1M2		= 0x08,
	BTN_PAIR_TRIGGER_LR	= 0x09,
};

struct button_map {
	const struct btn_code_map *remap;
	const struct btn_code_map *macro;
};

struct button_pair_map {
	enum btn_pair_index pair_index;
	struct button_map first;
	struct button_map second;
};

/* Mappings the firmware is using. One set; a mode switch replaces it. */
struct ally_button_mapping {
	struct button_pair_map button_pairs[9];
};

/*
 * Settings that must survive the controller powering off and coming back.
 * No device or input pointers live here: every transfer uses the interface
 * that is bound right now.
 *
 * One set for the machine is by design. The Ally controller is
 * part of the PC, so two ROG Ally HID devices are not bound at
 * once. The only way to see a second one is to emulate it with
 * uhid, but that would get rejected by the driver meaning that
 * this struct can be used on a per-machine basis.
 */
static struct ally_prefs {
	/*
	 * Guards every field below, including across the feature report.
	 * Lock order: take the hid_hw_power() PM reference before this lock,
	 * never while holding it - hid_hw_power(FULLON) can synchronously
	 * runtime-resume the interface and the resume path
	 * (hid_asus_ally_reset_resume()) takes this lock, which would
	 * self-deadlock. Inside this lock only cmd_lock may be taken.
	 */
	struct mutex lock;

	bool initialized;

	bool is_ally_x;
	bool xbox_controller_support;
	bool user_cal_support;
	bool turbo_support;
	bool resp_curve_support;
	bool dir_to_btn_support;
	bool gyro_support;
	bool anti_deadzone_support;

	bool xbox_controller_enabled;
	u8 gamepad_mode;

	u8 vibration_intensity_left;
	u8 vibration_intensity_right;

	u8 left_deadzone;
	u8 left_outer_threshold;
	u8 right_deadzone;
	u8 right_outer_threshold;

	u8 left_trigger_min;
	u8 left_trigger_max;
	u8 right_trigger_min;
	u8 right_trigger_max;

	u8 left_anti_deadzone;
	u8 right_anti_deadzone;

	struct ally_joystick_resp_curve left_curve;
	struct ally_joystick_resp_curve right_curve;

	struct ally_turbo_config turbo;
	struct ally_button_mapping button_mappings;
} ally_prefs = {
	.lock = __MUTEX_INITIALIZER(ally_prefs.lock),
};

/**
 * find_button_by_name() - Find a button code map by its name
 * @name: name of the button code to look up
 *
 * This function deals with data from userspace therefore it
 * must not trust the input blindly.
 *
 * Return: the matching button code map, or NULL if not found.
 */
static const struct btn_code_map *find_button_by_name(const char *name)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ally_btn_codes); i++)
		if (sysfs_streq(ally_btn_codes[i].name, name))
			return &ally_btn_codes[i];

	return NULL;
}

static void ally_set_button_pair_mappings_default(struct ally_button_mapping *map)
{
	const struct btn_code_map *none_btn = find_button_by_name("NONE");
	int i;

	for (i = 0; i < ARRAY_SIZE(map->button_pairs); i++) {
		map->button_pairs[i].pair_index = i + 1;
		map->button_pairs[i].first.remap = none_btn;
		map->button_pairs[i].first.macro = none_btn;
		map->button_pairs[i].second.remap = none_btn;
		map->button_pairs[i].second.macro = none_btn;
	}
}

static void ally_set_default_gamepad_mapping(struct ally_button_mapping *map)
{
	ally_set_button_pair_mappings_default(map);

	map->button_pairs[BTN_PAIR_AB - 1].first.remap =
		find_button_by_name("BTN_SOUTH");
	map->button_pairs[BTN_PAIR_AB - 1].second.remap =
		find_button_by_name("BTN_EAST");

	map->button_pairs[BTN_PAIR_XY - 1].first.remap =
		find_button_by_name("BTN_NORTH");
	map->button_pairs[BTN_PAIR_XY - 1].second.remap =
		find_button_by_name("BTN_WEST");

	map->button_pairs[BTN_PAIR_BUMPER_LR - 1].first.remap =
		find_button_by_name("BTN_TL");
	map->button_pairs[BTN_PAIR_BUMPER_LR - 1].second.remap =
		find_button_by_name("BTN_TR");

	map->button_pairs[BTN_PAIR_STICK_LR - 1].first.remap =
		find_button_by_name("BTN_THUMBL");
	map->button_pairs[BTN_PAIR_STICK_LR - 1].second.remap =
		find_button_by_name("BTN_THUMBR");

	map->button_pairs[BTN_PAIR_DPAD_UPDOWN - 1].first.remap =
		find_button_by_name("ABS_HAT0Y_NEG");
	map->button_pairs[BTN_PAIR_DPAD_UPDOWN - 1].second.remap =
		find_button_by_name("ABS_HAT0Y_POS");

	map->button_pairs[BTN_PAIR_DPAD_LEFTRIGHT - 1].first.remap =
		find_button_by_name("ABS_HAT0X_NEG");
	map->button_pairs[BTN_PAIR_DPAD_LEFTRIGHT - 1].second.remap =
		find_button_by_name("ABS_HAT0X_POS");

	map->button_pairs[BTN_PAIR_TRIGGER_LR - 1].first.remap =
		find_button_by_name("ABS_Z");
	map->button_pairs[BTN_PAIR_TRIGGER_LR - 1].second.remap =
		find_button_by_name("ABS_RZ");

	map->button_pairs[BTN_PAIR_VIEW_MENU - 1].first.remap =
		find_button_by_name("BTN_SELECT");
	map->button_pairs[BTN_PAIR_VIEW_MENU - 1].second.remap =
		find_button_by_name("BTN_START");

	map->button_pairs[BTN_PAIR_M1M2 - 1].first.remap =
		find_button_by_name("FN_M2");
	map->button_pairs[BTN_PAIR_M1M2 - 1].second.remap =
		find_button_by_name("FN_M1");
}

static void ally_set_default_keyboard_mapping(struct ally_button_mapping *map)
{
	ally_set_button_pair_mappings_default(map);

	/*
	 * Desktop mode defaults: keyboard and mouse mappings.
	 * Buttons not listed here (dpad, view, menu) remain NONE.
	 */

	/* btn_a => KEY_SPACE, btn_b => KEY_E */
	map->button_pairs[BTN_PAIR_AB - 1].first.remap =
		find_button_by_name("KEY_SPACE");
	map->button_pairs[BTN_PAIR_AB - 1].second.remap =
		find_button_by_name("KEY_E");

	/* btn_x => KEY_R, btn_y => KEY_F */
	map->button_pairs[BTN_PAIR_XY - 1].first.remap =
		find_button_by_name("KEY_R");
	map->button_pairs[BTN_PAIR_XY - 1].second.remap =
		find_button_by_name("KEY_F");

	/* LB => wheel up, RB => wheel down */
	map->button_pairs[BTN_PAIR_BUMPER_LR - 1].first.remap =
		find_button_by_name("REL_WHEEL_HI_RES_UP");
	map->button_pairs[BTN_PAIR_BUMPER_LR - 1].second.remap =
		find_button_by_name("REL_WHEEL_HI_RES_DOWN");

	/* left stick click => left click, right stick click => left shift */
	map->button_pairs[BTN_PAIR_STICK_LR - 1].first.remap =
		find_button_by_name("BTN_LEFT");
	map->button_pairs[BTN_PAIR_STICK_LR - 1].second.remap =
		find_button_by_name("KEY_LEFTSHIFT");

	/* LT => left click, RT => right click */
	map->button_pairs[BTN_PAIR_TRIGGER_LR - 1].first.remap =
		find_button_by_name("BTN_LEFT");
	map->button_pairs[BTN_PAIR_TRIGGER_LR - 1].second.remap =
		find_button_by_name("BTN_RIGHT");

	/* M2 => FN_M2, M1 => FN_M1 */
	map->button_pairs[BTN_PAIR_M1M2 - 1].first.remap =
		find_button_by_name("FN_M2");
	map->button_pairs[BTN_PAIR_M1M2 - 1].second.remap =
		find_button_by_name("FN_M1");
}

/**
 * ally_remap_code_valid() - Check if a remap target is valid for a button
 * @btn: button to remap
 * @gamepad_mode: gamepad mode to validate the remap against
 * @code: remap target to check
 * @is_macro: whether the target is assigned to the macro mapping
 *
 * M1 and M2 can be remapped to anything at any time.
 * All other buttons may only be remapped to gamepad buttons (BTN_TYPE_PAD)
 * when in gamepad mode, and to keyboard/mouse/media codes when in desktop
 * (keyboard) mode.  BTN_TYPE_NONE (unmapped) is always allowed.
 * Macro mappings are executed by the MCU as input sequences on the virtual
 * keyboard and are accepted regardless of the current gamepad mode.
 *
 * Return: true if the remap is valid, false otherwise.
 */
static bool ally_remap_code_valid(enum ally_button_id btn, u8 gamepad_mode,
				  const struct btn_code_map *code, bool is_macro)
{
	if (!code)
		return false;

	/* M1 and M2 can be remapped to everything */
	if (btn == ALLY_BTN_M1 || btn == ALLY_BTN_M2)
		return true;

	/* NONE is always valid */
	if (code->type == BTN_TYPE_NONE)
		return true;

	/* Macros are not restricted by the controller emulation mode */
	if (is_macro)
		return true;

	if (gamepad_mode == ALLY_GAMEPAD_MODE_GAMEPAD)
		return code->type == BTN_TYPE_PAD;

	/* Desktop / keyboard mode: allow keyboard, mouse and media */
	return code->type == BTN_TYPE_KB ||
	       code->type == BTN_TYPE_MOUSE ||
	       code->type == BTN_TYPE_MEDIA;
}

/**
 * ally_encode_button_code() - Pack one button code into an MCU mapping slot
 * @buf: command buffer to write
 * @offset: byte offset of the slot in @buf
 * @code: button code to encode
 *
 * The slot is %ASUS_ALLY_BTN_FUNCTIONS_LEN bytes. Byte 0 is the type. A pad
 * value sits at byte 1, a keyboard value at byte 2, a media value at byte 3
 * and a mouse value at byte 4.
 */
static void ally_encode_button_code(u8 *buf, unsigned int offset,
				    const struct btn_code_map *code)
{
	u8 bytes[ASUS_ALLY_BTN_FUNCTIONS_LEN] = {};

	buf[offset] = code->type;
	if (!code->type)
		return;

	bytes[0] = code->type;
	switch (code->type) {
	case BTN_TYPE_NONE:
		break;
	case BTN_TYPE_PAD:
		bytes[1] = code->value;
		break;
	case BTN_TYPE_KB:
		bytes[2] = code->value;
		break;
	case BTN_TYPE_MEDIA:
		bytes[3] = code->value;
		break;
	case BTN_TYPE_MOUSE:
		bytes[4] = code->value;
		break;
	}

	memcpy(&buf[offset], bytes, sizeof(bytes));
}

/**
 * ally_set_button_mapping() - Set the button mapping for a button pair
 * @hdev: HID device
 * @mapping: button pair mapping to send to the device
 *
 * Return: count of data transferred, negative if error.
 */
static int ally_set_button_mapping(struct hid_device *hdev,
				   struct button_pair_map *mapping)
{
	/*
	 * The MCU mapping block is four consecutive 11-byte entries
	 * starting at buf[5]: first remap 5-15, first macro 16-26,
	 * second remap 27-37, second macro 38-48. Each entry is one
	 * ally_encode_button_code() slot.
	 */
	size_t buf_len;

	if (!mapping || !mapping->first.remap || !mapping->first.macro ||
	    !mapping->second.remap || !mapping->second.macro)
		return -EINVAL;

	/*
	 * The mapping block spans buf[4]..buf[48]: give ally_alloc_cmd() its
	 * size so the fit check protects the fixed-offset writes below.
	 */
	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_MAPPING, NULL,
					       1 + ASUS_ALLY_BTN_CODE_LEN,
					       &buf_len);
	if (!buf)
		return -ENOMEM;

	/*
	 * This packet is slightly different from the other
	 * as before the packet length there is an extra byte
	 * which is the pair index.
	 */
	buf[3] = mapping->pair_index;
	buf[4] = ASUS_ALLY_BTN_CODE_LEN;

	/* First remap, first macro, second remap, second macro. */
	ally_encode_button_code(buf, 5, mapping->first.remap);
	ally_encode_button_code(buf, 16, mapping->first.macro);
	ally_encode_button_code(buf, 27, mapping->second.remap);
	ally_encode_button_code(buf, 38, mapping->second.macro);

	return ally_gamepad_send_packet(hdev, buf, buf_len);
}

/**
 * ally_apply_button_mappings() - Push the recorded mappings of the current
 * gamepad mode to the controller
 * @hdev: HID device
 *
 * An MCU reset restores the firmware default mappings: push the recorded
 * ones again so that the hardware keeps matching what userspace
 * configured. The caller holds ally_prefs.lock, as the sysfs stores that
 * update a single pair do.
 */
static void ally_apply_button_mappings(struct hid_device *hdev)
{
	struct ally_button_mapping *mode_map;
	int i, ret;

	mode_map = &ally_prefs.button_mappings;

	for (i = 0; i < ARRAY_SIZE(mode_map->button_pairs); i++) {
		mode_map->button_pairs[i].pair_index = i + 1;

		ret = ally_set_button_mapping(hdev,
					      &mode_map->button_pairs[i]);
		if (ret < 0) {
			hid_warn(hdev,
				 "Failed to restore button mappings: %d\n",
				 ret);
			return;
		}
	}
}

/**
 * get_button_pair_info() - Get the pair index and position of a button
 * @button_id: button to look up
 * @pair_idx: output pointer for the pair index of the button
 * @is_first: output pointer for the position of the button within the pair
 *
 * Return: 0 on success, negative errno on failure.
 */
static int get_button_pair_info(enum ally_button_id button_id,
				enum btn_pair_index *pair_idx,
				bool *is_first)
{
	switch (button_id) {
	case ALLY_BTN_DU:
		*pair_idx = BTN_PAIR_DPAD_UPDOWN;
		*is_first = true;
		break;
	case ALLY_BTN_DD:
		*pair_idx = BTN_PAIR_DPAD_UPDOWN;
		*is_first = false;
		break;
	case ALLY_BTN_DL:
		*pair_idx = BTN_PAIR_DPAD_LEFTRIGHT;
		*is_first = true;
		break;
	case ALLY_BTN_DR:
		*pair_idx = BTN_PAIR_DPAD_LEFTRIGHT;
		*is_first = false;
		break;
	case ALLY_BTN_J0B:
		*pair_idx = BTN_PAIR_STICK_LR;
		*is_first = true;
		break;
	case ALLY_BTN_J1B:
		*pair_idx = BTN_PAIR_STICK_LR;
		*is_first = false;
		break;
	case ALLY_BTN_LB:
		*pair_idx = BTN_PAIR_BUMPER_LR;
		*is_first = true;
		break;
	case ALLY_BTN_RB:
		*pair_idx = BTN_PAIR_BUMPER_LR;
		*is_first = false;
		break;
	case ALLY_BTN_A:
		*pair_idx = BTN_PAIR_AB;
		*is_first = true;
		break;
	case ALLY_BTN_B:
		*pair_idx = BTN_PAIR_AB;
		*is_first = false;
		break;
	case ALLY_BTN_X:
		*pair_idx = BTN_PAIR_XY;
		*is_first = true;
		break;
	case ALLY_BTN_Y:
		*pair_idx = BTN_PAIR_XY;
		*is_first = false;
		break;
	case ALLY_BTN_VIEW:
		*pair_idx = BTN_PAIR_VIEW_MENU;
		*is_first = true;
		break;
	case ALLY_BTN_MENU:
		*pair_idx = BTN_PAIR_VIEW_MENU;
		*is_first = false;
		break;
	case ALLY_BTN_M1:
		*pair_idx = BTN_PAIR_M1M2;
		*is_first = false;
		break;
	case ALLY_BTN_M2:
		*pair_idx = BTN_PAIR_M1M2;
		*is_first = true;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static ssize_t button_remap_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct button_remap_attr *btn_attr = to_button_remap_attr(attr);
	const struct btn_code_map *code;
	enum ally_button_id button_id = btn_attr->button_id;
	enum btn_pair_index pair_idx;
	struct button_pair_map *pair;
	struct button_map *btn_map;
	bool is_first;
	int ret;

	ret = get_button_pair_info(button_id, &pair_idx, &is_first);
	if (ret < 0)
		return ret;

	guard(mutex)(&ally_prefs.lock);

	pair = &ally_prefs.button_mappings.button_pairs[pair_idx - 1];
	btn_map = is_first ? &pair->first : &pair->second;
	code = btn_attr->is_macro ? btn_map->macro : btn_map->remap;

	/*
	 * The mappings are never NULL: the defaults, the mode-switch
	 * re-defaults and the store rollback all guarantee it. A miss
	 * means a broken default table, so fail loudly instead of
	 * dereferencing.
	 */
	if (!code)
		return -EIO;

	return sysfs_emit(buf, "%s\n", code->name);
}

static ssize_t button_remap_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct button_remap_attr *btn_attr = to_button_remap_attr(attr);
	enum ally_button_id button_id = btn_attr->button_id;
	const struct btn_code_map *old_code, *code;
	const struct btn_code_map **target_map;
	struct ally_button_mapping *mode_map;
	enum btn_pair_index pair_idx;
	struct button_pair_map *pair;
	struct button_map *btn_map;
	bool is_first;
	int ret, i;

	code = find_button_by_name(buf);
	if (!code)
		return -EINVAL;

	ret = get_button_pair_info(button_id, &pair_idx, &is_first);
	if (ret < 0)
		return ret;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, &ally_prefs.lock) {
		/*
		 * Validate the remap target while holding the lock: the
		 * gamepad mode can change concurrently, and the check must
		 * be done against the very mode the mapping is written to.
		 */
		if (!ally_remap_code_valid(button_id, ally_prefs.gamepad_mode, code,
					   btn_attr->is_macro)) {
			ret = -EINVAL;
		} else {
			/* Access the mapping for current gamepad mode */
			pair = &ally_prefs.button_mappings.button_pairs[pair_idx - 1];
			btn_map = is_first ? &pair->first : &pair->second;

			target_map = btn_attr->is_macro ? &btn_map->macro : &btn_map->remap;
			old_code = *target_map;
			*target_map = code;

			/* Update pair index */
			pair->pair_index = pair_idx;

			/*
			 * Send mapping to device with the caveat that first
			 * generation devices require individual button pair updates.
			 */
			if (ally_prefs.is_ally_x) {
				ret = ally_set_button_mapping(hdev, pair);
				if (ret < 0) {
					*target_map = old_code;
					hid_err(hdev, "Failed to set button mapping: %d\n", ret);
				}
			} else {
				mode_map = &ally_prefs.button_mappings;
				for (i = 0; i < ARRAY_SIZE(mode_map->button_pairs); i++) {
					mode_map->button_pairs[i].pair_index = i + 1;
					ret = ally_set_button_mapping(hdev,
								      &mode_map->button_pairs[i]);
					if (ret < 0)
						break;
				}

				if (ret < 0) {
					*target_map = old_code;

					/*
					 * Pairs are pushed one at a time. This pair
					 * already reached the hardware when a later
					 * pair is the one that failed: push it again
					 * to recover the mapping presented to the user.
					 */
					if (i > pair_idx - 1)
						ally_set_button_mapping(hdev, pair);

					hid_err(hdev, "Failed to set button mapping: %d\n", ret);
				}
			}
		}
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	sysfs_notify(&dev->kobj, ally_button_names[btn_attr->button_id],
		     btn_attr->is_macro ? "macro" : "remap");
	return count;
}

/**
 * button_remap_attr_create() - Create a button remap attribute
 * @button_id: button the attribute is for
 * @is_macro: whether the attribute controls the macro mapping
 *
 * Return: the newly created attribute, or NULL on allocation failure.
 */
static struct button_remap_attr *button_remap_attr_create(enum ally_button_id button_id,
							  bool is_macro)
{
	struct button_remap_attr *const attr = kzalloc_obj(*attr);

	if (!attr)
		return NULL;

	attr->button_id = button_id;
	attr->is_macro = is_macro;
	sysfs_attr_init(&attr->dev_attr.attr);
	attr->dev_attr.attr.name = is_macro ? "macro" : "remap";
	attr->dev_attr.attr.mode = 0644;
	attr->dev_attr.show = button_remap_show;
	attr->dev_attr.store = button_remap_store;

	return attr;
}

/**
 * btn_remap_available_show() - Show the list of valid remap targets for a button
 * @dev: device the attribute belongs to
 * @attr: attribute being read
 * @buf: buffer to write the list into
 *
 * M1/M2 list everything; other buttons list only the codes valid for the
 * active mode (gamepad buttons in gamepad mode, keyboard / mouse / media
 * in desktop mode).
 *
 * Return: number of characters written.
 */
static ssize_t btn_remap_available_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct ally_btn_sysfs_entry *const entry = container_of(attr,
		struct ally_btn_sysfs_entry, attr_remap_available);
	enum ally_button_id btn = entry->btn;
	u8 mode;
	ssize_t len = 0;
	int i;

	scoped_guard(mutex, &ally_prefs.lock)
		mode = ally_prefs.gamepad_mode;

	for (i = 0; i < ARRAY_SIZE(ally_btn_codes); i++) {
		if (!ally_remap_code_valid(btn, mode, &ally_btn_codes[i], false))
			continue;
		len += sysfs_emit_at(buf, len, "%s ", ally_btn_codes[i].name);
	}

	if (len > 0)
		buf[len - 1] = '\n';

	return len;
}

static void ally_mapping_defaults(void)
{
	guard(mutex)(&ally_prefs.lock);

	if (ally_prefs.initialized)
		return;

	ally_set_default_gamepad_mapping(&ally_prefs.button_mappings);
}

/**
 * ally_check_capability() - Check if a specific capability is supported
 * @hdev: HID device to query
 * @check_cmd: capability command code
 *
 * Return: 1 if the capability is supported, 0 if not, negative on error.
 */
static int ally_check_capability(struct hid_device *hdev,
				 enum ally_command_codes check_cmd)
{
	const u8 payload[] = {};
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, check_cmd, payload,
					       sizeof(payload), &buf_len);

	if (!buf) {
		hid_err(hdev, "Failed to allocate buffer for capability check.\n");
		return -ENOMEM;
	}

	if (buf_len < 5) {
		hid_err(hdev, "Capability check response too short.\n");
		return -EINVAL;
	}

	/* The caller holds a runtime PM reference: use the no-PM variant. */
	ret = ally_gamepad_send_receive_packet_locked(hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to check capability 0x%02x: %d\n", check_cmd, ret);
		return ret;
	}

	/* ret is the received byte count: do not read past it. */
	if (ret < 5) {
		hid_err(hdev, "Capability check response too short: %d\n", ret);
		return -EINVAL;
	}

	return buf[1] == HID_ALLY_FEATURE_CODE_PAGE && buf[2] == check_cmd &&
	       buf[4] == ASUS_ALLY_CAPABILITY_SUPPORTED;
}

static int ally_detect_capabilities(struct hid_device *hdev)
{
	int ret;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, &ally_prefs.lock) {
		ally_prefs.is_ally_x = (hdev->product == USB_DEVICE_ID_ASUSTEK_ROG_NKEY_ALLY_X);

		do {
			ret = ally_check_capability(hdev, CMD_CHECK_XBOX_SUPPORT);
			if (ret < 0)
				break;
			ally_prefs.xbox_controller_support = ret;

			ret = ally_check_capability(hdev, CMD_CHECK_USER_CAL_SUPPORT);
			if (ret < 0)
				break;
			ally_prefs.user_cal_support = ret;

			ret = ally_check_capability(hdev, CMD_CHECK_TURBO_SUPPORT);
			if (ret < 0)
				break;
			ally_prefs.turbo_support = ret;

			ret = ally_check_capability(hdev, CMD_CHECK_RESP_CURVE_SUPPORT);
			if (ret < 0)
				break;
			ally_prefs.resp_curve_support = ret;

			ret = ally_check_capability(hdev, CMD_CHECK_DIR_TO_BTN_SUPPORT);
			if (ret < 0)
				break;
			ally_prefs.dir_to_btn_support = ret;

			ret = ally_check_capability(hdev, CMD_CHECK_GYRO_TO_JOYSTICK);
			if (ret < 0)
				break;
			ally_prefs.gyro_support = ret;

			ret = ally_check_capability(hdev, CMD_CHECK_ANTI_DEADZONE);
			if (ret < 0)
				break;
			ally_prefs.anti_deadzone_support = ret;
		} while (0);
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	/* The loop leaves the last capability answer (0/1) in ret: only a
	 * negative value is an error.
	 */
	if (ret >= 0)
		ret = 0;

	return ret;
}

/**
 * ally_set_xbox_controller() - Enable or disable Xbox controller mode
 * @hdev: HID device on which the command packet is sent
 * @enabled: true to enable Xbox controller mode, false to disable it
 *
 * Builds a %CMD_SET_XBOX_CONTROLLER packet and sends it to the device. On
 * success, the new state is stored in ally_prefs.xbox_controller_enabled.
 *
 * Context: Caller must hold ally_prefs.lock.
 *
 * Return: 0 on success, -%EOPNOTSUPP if Xbox controller mode is not
 * supported, -%ENOMEM if the command buffer allocation fails, or a negative
 * errno from ally_gamepad_send_packet() if sending the packet fails.
 */
static int ally_set_xbox_controller(struct hid_device *hdev, bool enabled)
{
	const u8 payload[] = { enabled ?
				ASUS_ALLY_XBOX_CONTROLLER_ENABLE :
				ASUS_ALLY_XBOX_CONTROLLER_DISABLE };
	size_t buf_len;
	int ret;

	if (!ally_prefs.xbox_controller_support)
		return -EOPNOTSUPP;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_XBOX_CONTROLLER,
					       payload, sizeof(payload),
					       &buf_len);

	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set Xbox controller mode: %d\n", ret);
		return ret;
	}

	ally_prefs.xbox_controller_enabled = enabled;
	return 0;
}

static ssize_t xbox_controller_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	guard(mutex)(&ally_prefs.lock);

	if (!ally_prefs.xbox_controller_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%d\n", ally_prefs.xbox_controller_enabled ? 1 : 0);
}

static ssize_t xbox_controller_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	bool enabled;
	int ret;

	ret = kstrtobool(buf, &enabled);
	if (ret)
		return ret;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, &ally_prefs.lock) {
		if (!ally_prefs.xbox_controller_support)
			ret = -EOPNOTSUPP;
		else
			ret = ally_set_xbox_controller(hdev, enabled);
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	sysfs_notify(&dev->kobj, NULL, "xbox_controller");

	return count;
}

static DEVICE_ATTR_RW(xbox_controller);

/**
 * ally_set_vibration_intensity() - Set the gamepad vibration intensity
 * @hdev: HID device the command packet is sent on
 * @left: left motor intensity
 * @right: right motor intensity
 *
 * Context: Caller holds ally_prefs.lock.
 * Return: 0 on success, negative errno on failure.
 */
static int ally_set_vibration_intensity(struct hid_device *hdev, u8 left, u8 right)
{
	const u8 data[] = { left, right };
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_VIBRATION_INTENSITY,
					       data, sizeof(data), &buf_len);

	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set vibration intensity: %d\n", ret);
		return ret;
	}

	return 0;
}

static void ally_vibration_defaults(void)
{
	guard(mutex)(&ally_prefs.lock);

	if (ally_prefs.initialized)
		return;

	ally_prefs.vibration_intensity_left = 100;
	ally_prefs.vibration_intensity_right = 100;
}

/* Indices into ally_vibration[], in the order ally_set_vibration_intensity() takes them. */
enum ally_vibration {
	ALLY_VIBRATION_LEFT,
	ALLY_VIBRATION_RIGHT,
};

static u8 *const ally_vibration[] = {
	[ALLY_VIBRATION_LEFT]  = &ally_prefs.vibration_intensity_left,
	[ALLY_VIBRATION_RIGHT] = &ally_prefs.vibration_intensity_right,
};

static ssize_t ally_vibration_intensity_show(char *buf, enum ally_vibration which)
{
	guard(mutex)(&ally_prefs.lock);

	return sysfs_emit(buf, "%u\n", *ally_vibration[which]);
}

static ssize_t ally_vibration_intensity_store(struct device *dev, const char *buf,
					      size_t count, enum ally_vibration which,
					      const char *group)
{
	u8 value, v[ARRAY_SIZE(ally_vibration)];
	struct hid_device *hdev = to_hid_device(dev);
	size_t i;
	int ret;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > ASUS_ALLY_VIBRATION_INTENSITY_MAX)
		return -EINVAL;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, &ally_prefs.lock) {
		for (i = 0; i < ARRAY_SIZE(v); i++)
			v[i] = *ally_vibration[i];
		v[which] = value;

		ret = ally_set_vibration_intensity(hdev,
						   v[ALLY_VIBRATION_LEFT],
						   v[ALLY_VIBRATION_RIGHT]);
		if (ret >= 0)
			*ally_vibration[which] = value;
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	sysfs_notify(&dev->kobj, group, "intensity");

	return count;
}

/* Generates <side>_vibration_intensity_{show,store,range_show}. */
#define ALLY_VIBRATION_FUNCS(side, SIDE)						\
static ssize_t side##_vibration_intensity_show(struct device *dev,			\
					       struct device_attribute *attr,		\
					       char *buf)				\
{											\
	return ally_vibration_intensity_show(buf, ALLY_VIBRATION_##SIDE);		\
}											\
											\
static ssize_t side##_vibration_intensity_store(struct device *dev,			\
						struct device_attribute *attr,		\
						const char *buf, size_t count)		\
{											\
	return ally_vibration_intensity_store(dev, buf, count, ALLY_VIBRATION_##SIDE,	\
					      #side "_vibration");			\
}											\
											\
static ssize_t side##_vibration_intensity_range_show(struct device *dev,		\
						     struct device_attribute *attr,	\
						     char *buf)				\
{											\
	return sysfs_emit(buf, "%u %u\n", ASUS_ALLY_VIBRATION_INTENSITY_MIN,		\
			  ASUS_ALLY_VIBRATION_INTENSITY_MAX);				\
}

ALLY_VIBRATION_FUNCS(left,  LEFT)
ALLY_VIBRATION_FUNCS(right, RIGHT)

static struct device_attribute dev_attr_left_vibration_intensity =
	__ATTR(intensity, 0644, left_vibration_intensity_show, left_vibration_intensity_store);

static struct device_attribute dev_attr_left_vibration_intensity_range =
	__ATTR(intensity_range, 0444, left_vibration_intensity_range_show, NULL);

static struct device_attribute dev_attr_right_vibration_intensity =
	__ATTR(intensity, 0644, right_vibration_intensity_show, right_vibration_intensity_store);

static struct device_attribute dev_attr_right_vibration_intensity_range =
	__ATTR(intensity_range, 0444, right_vibration_intensity_range_show, NULL);

static struct attribute *ally_left_vibration_attrs[] = {
	&dev_attr_left_vibration_intensity.attr,
	&dev_attr_left_vibration_intensity_range.attr,
	NULL
};

static struct attribute *ally_right_vibration_attrs[] = {
	&dev_attr_right_vibration_intensity.attr,
	&dev_attr_right_vibration_intensity_range.attr,
	NULL
};

/**
 * ally_send_calibration() - Send a four-value calibration command
 * @hdev: HID device the command packet is sent on
 * @cmd: MCU command code, e.g. CMD_SET_JOYSTICK_DEADZONE or CMD_SET_TRIGGER_RANGE
 * @v0: first payload value, in packet order
 * @v1: second payload value
 * @v2: third payload value
 * @v3: fourth payload value
 * @what: what the command sets, used in the error message
 *
 * The calibration commands (joystick thresholds, trigger ranges) all carry
 * the same four values in the same left/right order, so they share this
 * sender.
 *
 * Context: Caller holds ally_prefs.lock.
 * Return: 0 on success, -ENOMEM if the command buffer cannot be allocated,
 * or a negative errno if sending the packet fails.
 */
static int ally_send_calibration(struct hid_device *hdev, u8 cmd,
				 u8 v0, u8 v1, u8 v2, u8 v3, const char *what)
{
	const u8 payload[] = { v0, v1, v2, v3 };
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, cmd, payload, sizeof(payload),
						       &buf_len);

	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set %s: %d\n", what, ret);
		return ret;
	}

	return 0;
}

static void ally_joystick_defaults(void)
{
	guard(mutex)(&ally_prefs.lock);

	if (ally_prefs.initialized)
		return;

	ally_prefs.left_deadzone = 10;
	ally_prefs.left_outer_threshold = 90;
	ally_prefs.right_deadzone = 10;
	ally_prefs.right_outer_threshold = 90;
}

/* Indices into ally_thresholds[], in the order the MCU packet takes them. */
enum ally_threshold {
	ALLY_LEFT_INNER,
	ALLY_LEFT_OUTER,
	ALLY_RIGHT_INNER,
	ALLY_RIGHT_OUTER,
};

static u8 *const ally_thresholds[] = {
	[ALLY_LEFT_INNER]  = &ally_prefs.left_deadzone,
	[ALLY_LEFT_OUTER]  = &ally_prefs.left_outer_threshold,
	[ALLY_RIGHT_INNER] = &ally_prefs.right_deadzone,
	[ALLY_RIGHT_OUTER] = &ally_prefs.right_outer_threshold,
};

static ssize_t ally_cal_show(char *buf, u8 *const *values, unsigned int which)
{
	guard(mutex)(&ally_prefs.lock);

	if (!ally_prefs.user_cal_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u\n", *values[which]);
}

static ssize_t ally_cal_store(struct device *dev, const char *buf, size_t count,
			      u8 *const *values, unsigned int which, u8 cmd,
			      const char *what, int lo, int hi,
			      const char *group, const char *name)
{
	u8 value, v[4];	/* every calibration table has four entries */
	struct hid_device *hdev = to_hid_device(dev);
	size_t i;
	int ret;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value < lo || value > hi)
		return -EINVAL;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, &ally_prefs.lock) {
		if (!ally_prefs.user_cal_support) {
			ret = -EOPNOTSUPP;
		} else {
			for (i = 0; i < ARRAY_SIZE(v); i++)
				v[i] = *values[i];
			v[which] = value;

			ret = ally_send_calibration(hdev, cmd,
						    v[0], v[1], v[2], v[3], what);
			if (ret >= 0)
				*values[which] = value;
		}
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	sysfs_notify(&dev->kobj, group, name);

	return count;
}

/*
 * Generates <fn>_show, <fn>_store and <fn>_range_show for one calibration
 * attribute backed by @values and MCU command @cmd.
 */
#define ALLY_CAL_FUNCS(fn, values, cmd, what, which, lo, hi, group, name)       \
static ssize_t fn##_show(struct device *dev,				    \
			 struct device_attribute *attr, char *buf)	      \
{									       \
	return ally_cal_show(buf, values, which);			       \
}									       \
\
static ssize_t fn##_store(struct device *dev,				   \
			  struct device_attribute *attr, const char *buf,       \
			  size_t count)					 \
{									       \
	return ally_cal_store(dev, buf, count, values, which, cmd,	      \
				      what, lo, hi, group, name);	       \
}									       \
\
static ssize_t fn##_range_show(struct device *dev,			      \
			       struct device_attribute *attr, char *buf)	\
{									       \
	return sysfs_emit(buf, "%u %u\n", lo, hi);			      \
}									       \

ALLY_CAL_FUNCS(left_joystick_inner_threshold, ally_thresholds,
	       CMD_SET_JOYSTICK_DEADZONE, "joystick ranges", ALLY_LEFT_INNER,
	       ASUS_ALLY_INNER_THRESHOLD_MIN, ASUS_ALLY_INNER_THRESHOLD_MAX,
	       "left_joystick_axis", "inner_threshold")
ALLY_CAL_FUNCS(left_joystick_outer_threshold, ally_thresholds,
	       CMD_SET_JOYSTICK_DEADZONE, "joystick ranges", ALLY_LEFT_OUTER,
	       ASUS_ALLY_OUTER_THRESHOLD_MIN, ASUS_ALLY_OUTER_THRESHOLD_MAX,
	       "left_joystick_axis", "outer_threshold")
ALLY_CAL_FUNCS(right_joystick_inner_threshold, ally_thresholds,
	       CMD_SET_JOYSTICK_DEADZONE, "joystick ranges", ALLY_RIGHT_INNER,
	       ASUS_ALLY_INNER_THRESHOLD_MIN, ASUS_ALLY_INNER_THRESHOLD_MAX,
	       "right_joystick_axis", "inner_threshold")
ALLY_CAL_FUNCS(right_joystick_outer_threshold, ally_thresholds,
	       CMD_SET_JOYSTICK_DEADZONE, "joystick ranges", ALLY_RIGHT_OUTER,
	       ASUS_ALLY_OUTER_THRESHOLD_MIN, ASUS_ALLY_OUTER_THRESHOLD_MAX,
	       "right_joystick_axis", "outer_threshold")

static struct device_attribute dev_attr_left_joystick_inner_threshold =
	__ATTR(inner_threshold, 0644, left_joystick_inner_threshold_show,
	       left_joystick_inner_threshold_store);

static struct device_attribute dev_attr_left_joystick_inner_threshold_range =
	__ATTR(inner_threshold_range, 0444, left_joystick_inner_threshold_range_show, NULL);

static struct device_attribute dev_attr_left_joystick_outer_threshold =
	__ATTR(outer_threshold, 0644, left_joystick_outer_threshold_show,
	       left_joystick_outer_threshold_store);

static struct device_attribute dev_attr_left_joystick_outer_threshold_range =
	__ATTR(outer_threshold_range, 0444, left_joystick_outer_threshold_range_show, NULL);

static struct device_attribute dev_attr_right_joystick_inner_threshold =
	__ATTR(inner_threshold, 0644, right_joystick_inner_threshold_show,
	       right_joystick_inner_threshold_store);

static struct device_attribute dev_attr_right_joystick_inner_threshold_range =
	__ATTR(inner_threshold_range, 0444, right_joystick_inner_threshold_range_show, NULL);

static struct device_attribute dev_attr_right_joystick_outer_threshold =
	__ATTR(outer_threshold, 0644, right_joystick_outer_threshold_show,
	       right_joystick_outer_threshold_store);

static struct device_attribute dev_attr_right_joystick_outer_threshold_range =
	__ATTR(outer_threshold_range, 0444, right_joystick_outer_threshold_range_show, NULL);

/**
 * ally_set_gamepad_mode() - Set the gamepad operating mode
 * @hdev: HID device the command packet is sent on
 * @mode: %ALLY_GAMEPAD_MODE_GAMEPAD or %ALLY_GAMEPAD_MODE_KEYBOARD
 *
 * Context: Caller holds ally_prefs.lock.
 * Return: 0 on success, negative errno on failure.
 */
static int ally_set_gamepad_mode(struct hid_device *hdev, u8 mode)
{
	const u8 payload[] = { mode };
	size_t buf_len;
	int ret;

	if (mode < ALLY_GAMEPAD_MODE_GAMEPAD || mode > ALLY_GAMEPAD_MODE_KEYBOARD) {
		hid_err(hdev, "Invalid gamepad mode: %u\n", mode);
		return -EINVAL;
	}

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_GAMEPAD_MODE,
					       payload, sizeof(payload),
					       &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set gamepad mode: %d\n", ret);
		return ret;
	}

	return 0;
}

static ssize_t gamepad_mode_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	u8 mode_byte;
	int i;

	guard(mutex)(&ally_prefs.lock);

	mode_byte = ally_prefs.gamepad_mode;
	for (i = 0; i < ARRAY_SIZE(ally_gamepad_mode_value); i++) {
		if (ally_gamepad_mode_value[i] == mode_byte)
			return sysfs_emit(buf, "%s\n", ally_gamepad_mode_text[i]);
	}

	/*
	 * The recorded mode only comes from the table above: an unknown
	 * byte means memory corruption, not a userspace-visible value.
	 */
	return -EIO;
}

static ssize_t gamepad_mode_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	int mode, ret, i;
	u8 mode_byte;

	mode = sysfs_match_string(ally_gamepad_mode_text, buf);
	if (mode < 0)
		return mode;

	/* The text index maps to the byte the MCU accepts. */
	mode_byte = ally_gamepad_mode_value[mode];

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, &ally_prefs.lock) {
		ret = ally_set_gamepad_mode(hdev, mode_byte);
		if (ret >= 0) {
			ally_prefs.gamepad_mode = mode_byte;

			/*
			 * The MCU restores its own defaults for the new mode. Refresh the
			 * cache so a later read reports what the firmware is using, then
			 * wake anyone polling the remap, macro, and remap_available files.
			 */
			if (mode_byte == ALLY_GAMEPAD_MODE_GAMEPAD)
				ally_set_default_gamepad_mapping(&ally_prefs.button_mappings);
			else if (mode_byte == ALLY_GAMEPAD_MODE_KEYBOARD)
				ally_set_default_keyboard_mapping(&ally_prefs.button_mappings);
		}
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	hid_dbg(hdev, "Set gamepad mode to %s\n", ally_gamepad_mode_text[mode]);
	sysfs_notify(&dev->kobj, NULL, "gamepad_mode");

	for (i = 0; i < ALLY_BTN_MAX; i++) {
		sysfs_notify(&dev->kobj, ally_button_names[i], "remap");
		sysfs_notify(&dev->kobj, ally_button_names[i], "macro");
		sysfs_notify(&dev->kobj, ally_button_names[i], "remap_available");
	}

	return count;
}

static ssize_t gamepad_mode_index_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	ssize_t len = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(ally_gamepad_mode_text); i++) {
		if (!ally_gamepad_mode_text[i] || ally_gamepad_mode_text[i][0] == '\0')
			continue;

		len += sysfs_emit_at(buf, len, "%s ", ally_gamepad_mode_text[i]);
	}

	/* Replace the last space with a newline. */
	if (len > 0)
		buf[len - 1] = '\n';

	return len;
}

static DEVICE_ATTR_RW(gamepad_mode);
static DEVICE_ATTR_RO(gamepad_mode_index);

/**
 * ally_set_anti_deadzone() - Send the joystick anti-deadzone values to the device
 * @hdev: HID device the packet is sent on
 * @left: Anti-deadzone of the left joystick
 * @right: Anti-deadzone of the right joystick
 *
 * Context: Caller must hold ally_prefs.lock.
 *
 * Return: 0 on success, -%EOPNOTSUPP if the device does not support
 * anti-deadzone, -%ENOMEM if the command buffer cannot be allocated, or a
 * negative error code if sending the packet fails.
 */
static int ally_set_anti_deadzone(struct hid_device *hdev, u8 left, u8 right)
{
	const u8 payload[] = { left, right };
	size_t buf_len;
	int ret;

	if (!ally_prefs.anti_deadzone_support) {
		hid_dbg(hdev, "Anti-deadzone not supported on this device\n");
		return -EOPNOTSUPP;
	}

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_ANTI_DEADZONE,
					       payload, sizeof(payload),
					       &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set anti-deadzone values: %d\n", ret);
		return ret;
	}

	return 0;
}

/* Indices into ally_anti_deadzones[] */
enum ally_joystick {
	ALLY_LEFT_JOYSTICK,
	ALLY_RIGHT_JOYSTICK,
};

static u8 *const ally_anti_deadzones[] = {
	[ALLY_LEFT_JOYSTICK]  = &ally_prefs.left_anti_deadzone,
	[ALLY_RIGHT_JOYSTICK] = &ally_prefs.right_anti_deadzone,
};

static ssize_t ally_anti_deadzone_show(struct device *dev, char *buf,
				       enum ally_joystick which)
{
	guard(mutex)(&ally_prefs.lock);

	if (!ally_prefs.anti_deadzone_support) {
		hid_dbg(to_hid_device(dev), "Anti-deadzone not supported on this device\n");
		return -EOPNOTSUPP;
	}

	return sysfs_emit(buf, "%u\n", *ally_anti_deadzones[which]);
}

static ssize_t ally_anti_deadzone_store(struct device *dev, const char *buf,
					size_t count, enum ally_joystick which,
					const char *group)
{
	u8 value, dz[ARRAY_SIZE(ally_anti_deadzones)];
	struct hid_device *hdev = to_hid_device(dev);
	unsigned int i;
	int ret;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > ASUS_ALLY_ANTI_DEADZONE_MAX)
		return -EINVAL;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, &ally_prefs.lock) {
		if (!ally_prefs.anti_deadzone_support) {
			hid_dbg(hdev, "Anti-deadzone not supported on this device\n");
			ret = -EOPNOTSUPP;
		} else {
			for (i = 0; i < ARRAY_SIZE(dz); i++)
				dz[i] = *ally_anti_deadzones[i];
			dz[which] = value;

			ret = ally_set_anti_deadzone(hdev, dz[ALLY_LEFT_JOYSTICK],
						     dz[ALLY_RIGHT_JOYSTICK]);
			if (ret >= 0)
				*ally_anti_deadzones[which] = value;
		}
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	sysfs_notify(&dev->kobj, group, "anti_deadzone");

	return count;
}

/* Generates <side>_joystick_anti_deadzone_{show,store,range_show}. */
#define ALLY_ANTI_DEADZONE_FUNCS(side, SIDE)						\
static ssize_t side##_joystick_anti_deadzone_show(struct device *dev,			\
						struct device_attribute *attr,		\
						char *buf)				\
{											\
	return ally_anti_deadzone_show(dev, buf, ALLY_##SIDE##_JOYSTICK);		\
}											\
											\
static ssize_t side##_joystick_anti_deadzone_store(struct device *dev,			\
						struct device_attribute *attr,		\
						const char *buf, size_t count)		\
{											\
	return ally_anti_deadzone_store(dev, buf, count, ALLY_##SIDE##_JOYSTICK,	\
					#side "_joystick_axis");			\
}											\
											\
static ssize_t side##_joystick_anti_deadzone_range_show(struct device *dev,		\
							struct device_attribute *attr,	\
							char *buf)			\
{											\
	return sysfs_emit(buf, "%u %u\n", ASUS_ALLY_ANTI_DEADZONE_MIN,			\
			  ASUS_ALLY_ANTI_DEADZONE_MAX);					\
}

ALLY_ANTI_DEADZONE_FUNCS(left, LEFT)
ALLY_ANTI_DEADZONE_FUNCS(right, RIGHT)

static struct device_attribute dev_attr_left_joystick_anti_deadzone =
	__ATTR(anti_deadzone, 0644, left_joystick_anti_deadzone_show,
	       left_joystick_anti_deadzone_store);

static struct device_attribute dev_attr_left_joystick_anti_deadzone_range =
	__ATTR(anti_deadzone_range, 0444, left_joystick_anti_deadzone_range_show, NULL);

static struct device_attribute dev_attr_right_joystick_anti_deadzone =
	__ATTR(anti_deadzone, 0644, right_joystick_anti_deadzone_show,
	       right_joystick_anti_deadzone_store);

static struct device_attribute dev_attr_right_joystick_anti_deadzone_range =
	__ATTR(anti_deadzone_range, 0444, right_joystick_anti_deadzone_range_show, NULL);

enum ally_joystick_side {
	JOYSTICK_LEFT = 0,
	JOYSTICK_RIGHT,
};

/**
 * ally_set_joystick_resp_curve() - Set a joystick response curve
 * @hdev: HID device the command packet is sent on
 * @side: joystick to program, %JOYSTICK_LEFT or %JOYSTICK_RIGHT
 * @curve: response curve to apply
 *
 * Context: Caller holds ally_prefs.lock.
 * Return: 0 on success, negative errno on failure.
 */
static int ally_set_joystick_resp_curve(struct hid_device *hdev,
					enum ally_joystick_side side,
					struct ally_joystick_resp_curve *curve)
{
	const u8 payload[] = {
		side,
		curve->entry_1.move, curve->entry_1.resp,
		curve->entry_2.move, curve->entry_2.resp,
		curve->entry_3.move, curve->entry_3.resp,
		curve->entry_4.move, curve->entry_4.resp
	};
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_RESP_CURVE, payload,
						sizeof(payload), &buf_len);

	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(hdev, buf, buf_len);

	/*
	 * Previous function returns the number of bytes sent, or a negative error code.
	 * From this function I only need either success or the failure.
	 */
	return ret < 0 ? ret : 0;
}

static bool ally_resp_curve_is_valid(const struct ally_joystick_resp_curve *curve)
{
	return curve->entry_1.move < curve->entry_2.move &&
		curve->entry_2.move < curve->entry_3.move &&
		curve->entry_3.move < curve->entry_4.move;
}

/* Linear curve. */
static const struct ally_joystick_resp_curve ally_linear_curve = {
	.entry_1 = { .move = 0,   .resp = 0 },
	.entry_2 = { .move = 33,  .resp = 33 },
	.entry_3 = { .move = 66,  .resp = 66 },
	.entry_4 = { .move = 100, .resp = 100 },
};

static void ally_curve_defaults(void)
{
	guard(mutex)(&ally_prefs.lock);

	if (ally_prefs.initialized)
		return;

	ally_prefs.left_curve = ally_linear_curve;
	ally_prefs.right_curve = ally_linear_curve;
}

/* Indexed by enum ally_joystick_side */
static struct ally_joystick_resp_curve * const ally_resp_curves[] = {
	[JOYSTICK_LEFT]  = &ally_prefs.left_curve,
	[JOYSTICK_RIGHT] = &ally_prefs.right_curve,
};

static ssize_t response_curve_show(enum ally_joystick_side side, char *buf)
{
	const struct ally_joystick_resp_curve *curve = ally_resp_curves[side];

	guard(mutex)(&ally_prefs.lock);

	if (!ally_prefs.resp_curve_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u %u %u %u %u %u %u %u\n",
				curve->entry_1.move, curve->entry_1.resp,
				curve->entry_2.move, curve->entry_2.resp,
				curve->entry_3.move, curve->entry_3.resp,
				curve->entry_4.move, curve->entry_4.resp);
}

/**
 * ally_parse_u8_token() - Parse one decimal u8 from a sysfs write
 * @buf: write buffer
 * @count: number of bytes in @buf
 * @pos: offset in @buf to start scanning at; on success it is advanced to
 *       the first byte after the token
 * @val: where the parsed value is stored; only written on success
 *
 * Skips leading whitespace, then parses an optional '+' followed by one or
 * more decimal digits. The token, sign included, may be at most 15 characters
 * long and its value must fit in a u8. The token must be followed by
 * whitespace or by the end of the buffer: "0+0" is one malformed token,
 * not two valid ones.
 *
 * The scan is bounded by @count, not by a terminating NUL, so an embedded NUL
 * is a byte in the write, not the end of the buffer.
 *
 * Return: 0 on success, -%EINVAL if there is no number at @pos, the token is
 * too long, not properly terminated, or the value does not fit in a u8.
 * On failure @pos is left at an unspecified offset.
 */
static int ally_parse_u8_token(const char *buf, size_t count, size_t *pos, u8 *val)
{
	char token[16];
	size_t n = 0;

	while (*pos < count && isspace((unsigned char)buf[*pos]))
		(*pos)++;

	if (*pos < count && buf[*pos] == '+')
		token[n++] = buf[(*pos)++];

	if (*pos >= count || !isdigit((unsigned char)buf[*pos]))
		return -EINVAL;

	while (*pos < count && isdigit((unsigned char)buf[*pos])) {
		if (n >= sizeof(token) - 1)
			return -EINVAL;
		token[n++] = buf[(*pos)++];
	}

	/* Enforce whitespace separation between tokens. */
	if (*pos < count && !isspace((unsigned char)buf[*pos]))
		return -EINVAL;

	token[n] = '\0';

	return kstrtou8(token, 10, val) ? -EINVAL : 0;
}

static ssize_t response_curve_store(struct device *dev,
				    enum ally_joystick_side side,
					const char *group, const char *buf,
					size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct ally_joystick_resp_curve curve;
	size_t pos = 0;
	int ret, i;
	u8 v[8];

	/*
	 * Parse and validate the whole curve before taking the lock: a
	 * write is all-or-nothing and a rejected one must leave the
	 * recorded curve untouched.
	 */
	for (i = 0; i < ARRAY_SIZE(v); i++) {
		ret = ally_parse_u8_token(buf, count, &pos, &v[i]);
		if (ret || v[i] > 100)
			return -EINVAL;
	}

	for (; pos < count; pos++)
		if (!isspace((unsigned char)buf[pos]))
			return -EINVAL;

	curve = (struct ally_joystick_resp_curve) {
		.entry_1 = { .move = v[0], .resp = v[1] },
		.entry_2 = { .move = v[2], .resp = v[3] },
		.entry_3 = { .move = v[4], .resp = v[5] },
		.entry_4 = { .move = v[6], .resp = v[7] },
	};

	if (!ally_resp_curve_is_valid(&curve))
		return -EINVAL;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, &ally_prefs.lock) {
		if (!ally_prefs.resp_curve_support) {
			ret = -EOPNOTSUPP;
		} else {
			ret = ally_set_joystick_resp_curve(hdev, side, &curve);
			if (ret < 0)
				hid_err(hdev, "Failed to set joystick response curve: %d\n",
					ret);
			else
				*ally_resp_curves[side] = curve;
		}
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	sysfs_notify(&dev->kobj, group, "response_curve");

	return count;
}

/* Generates <side>_response_curve_{show,store}. */
#define ALLY_RESP_CURVE_FUNCS(side, SIDE)						\
static ssize_t side##_response_curve_show(struct device *dev,				\
						struct device_attribute *attr,		\
						char *buf)					\
{											\
	return response_curve_show(JOYSTICK_##SIDE, buf);				\
}											\
											\
static ssize_t side##_response_curve_store(struct device *dev,				\
						struct device_attribute *attr,		\
						const char *buf, size_t count)		\
{											\
	return response_curve_store(dev, JOYSTICK_##SIDE,				\
					#side "_joystick_axis", buf, count);		\
}

ALLY_RESP_CURVE_FUNCS(left, LEFT)
ALLY_RESP_CURVE_FUNCS(right, RIGHT)

static ssize_t response_curve_index_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf,
			  "move_1 resp_1 move_2 resp_2 move_3 resp_3 move_4 resp_4\n");
}

static struct device_attribute dev_attr_left_response_curve =
	__ATTR(response_curve, 0644, left_response_curve_show,
	       left_response_curve_store);
static struct device_attribute dev_attr_right_response_curve =
	__ATTR(response_curve, 0644, right_response_curve_show,
	       right_response_curve_store);
static struct device_attribute dev_attr_left_response_curve_index =
	__ATTR(response_curve_index, 0444, response_curve_index_show, NULL);
static struct device_attribute dev_attr_right_response_curve_index =
	__ATTR(response_curve_index, 0444, response_curve_index_show, NULL);

static struct attribute *left_joystick_axis_attrs[] = {
	&dev_attr_left_joystick_inner_threshold.attr,
	&dev_attr_left_joystick_outer_threshold.attr,
	&dev_attr_left_joystick_inner_threshold_range.attr,
	&dev_attr_left_joystick_outer_threshold_range.attr,
	&dev_attr_left_joystick_anti_deadzone.attr,
	&dev_attr_left_joystick_anti_deadzone_range.attr,
	&dev_attr_left_response_curve.attr,
	&dev_attr_left_response_curve_index.attr,
	NULL
};

static struct attribute *right_joystick_axis_attrs[] = {
	&dev_attr_right_joystick_inner_threshold.attr,
	&dev_attr_right_joystick_outer_threshold.attr,
	&dev_attr_right_joystick_inner_threshold_range.attr,
	&dev_attr_right_joystick_outer_threshold_range.attr,
	&dev_attr_right_joystick_anti_deadzone.attr,
	&dev_attr_right_joystick_anti_deadzone_range.attr,
	&dev_attr_right_response_curve.attr,
	&dev_attr_right_response_curve_index.attr,
	NULL
};

/*
 * Registered only when the device can configure these parameters. The
 * callbacks still reject a missing capability.
 */
static const struct attribute_group ally_left_joystick_axis_group = {
	.name = "left_joystick_axis",
	.attrs = left_joystick_axis_attrs,
};

static const struct attribute_group ally_right_joystick_axis_group = {
	.name = "right_joystick_axis",
	.attrs = right_joystick_axis_attrs,
};

static void ally_trigger_defaults(void)
{
	guard(mutex)(&ally_prefs.lock);

	if (ally_prefs.initialized)
		return;

	ally_prefs.left_trigger_min = ASUS_ALLY_TRIGGER_RANGE_LOWER_MIN;
	ally_prefs.left_trigger_max = ASUS_ALLY_TRIGGER_RANGE_UPPER_MAX;
	ally_prefs.right_trigger_min = ASUS_ALLY_TRIGGER_RANGE_LOWER_MIN;
	ally_prefs.right_trigger_max = ASUS_ALLY_TRIGGER_RANGE_UPPER_MAX;
}

/* Indices into ally_trigger_limits[], in the order the MCU packet takes them. */
enum ally_trigger_limit {
	ALLY_LEFT_MIN,
	ALLY_LEFT_MAX,
	ALLY_RIGHT_MIN,
	ALLY_RIGHT_MAX,
};

static u8 *const ally_trigger_limits[] = {
	[ALLY_LEFT_MIN]  = &ally_prefs.left_trigger_min,
	[ALLY_LEFT_MAX]  = &ally_prefs.left_trigger_max,
	[ALLY_RIGHT_MIN] = &ally_prefs.right_trigger_min,
	[ALLY_RIGHT_MAX] = &ally_prefs.right_trigger_max,
};

ALLY_CAL_FUNCS(left_trigger_range_lower_limit, ally_trigger_limits,
	       CMD_SET_TRIGGER_RANGE, "trigger ranges", ALLY_LEFT_MIN,
	       ASUS_ALLY_TRIGGER_RANGE_LOWER_MIN, ASUS_ALLY_TRIGGER_RANGE_LOWER_MAX,
	       "left_trigger", "range_lower_limit")
ALLY_CAL_FUNCS(left_trigger_range_upper_limit, ally_trigger_limits,
	       CMD_SET_TRIGGER_RANGE, "trigger ranges", ALLY_LEFT_MAX,
	       ASUS_ALLY_TRIGGER_RANGE_UPPER_MIN, ASUS_ALLY_TRIGGER_RANGE_UPPER_MAX,
	       "left_trigger", "range_upper_limit")
ALLY_CAL_FUNCS(right_trigger_range_lower_limit, ally_trigger_limits,
	       CMD_SET_TRIGGER_RANGE, "trigger ranges", ALLY_RIGHT_MIN,
	       ASUS_ALLY_TRIGGER_RANGE_LOWER_MIN, ASUS_ALLY_TRIGGER_RANGE_LOWER_MAX,
	       "right_trigger", "range_lower_limit")
ALLY_CAL_FUNCS(right_trigger_range_upper_limit, ally_trigger_limits,
	       CMD_SET_TRIGGER_RANGE, "trigger ranges", ALLY_RIGHT_MAX,
	       ASUS_ALLY_TRIGGER_RANGE_UPPER_MIN, ASUS_ALLY_TRIGGER_RANGE_UPPER_MAX,
	       "right_trigger", "range_upper_limit")

static struct device_attribute dev_attr_left_trigger_range_lower_limit =
	__ATTR(range_lower_limit, 0644, left_trigger_range_lower_limit_show,
	       left_trigger_range_lower_limit_store);

static struct device_attribute dev_attr_left_trigger_range_lower_limit_range =
	__ATTR(range_lower_limit_range, 0444,
	       left_trigger_range_lower_limit_range_show, NULL);

static struct device_attribute dev_attr_left_trigger_range_upper_limit =
	__ATTR(range_upper_limit, 0644, left_trigger_range_upper_limit_show,
	       left_trigger_range_upper_limit_store);

static struct device_attribute dev_attr_left_trigger_range_upper_limit_range =
	__ATTR(range_upper_limit_range, 0444,
	       left_trigger_range_upper_limit_range_show, NULL);

static struct device_attribute dev_attr_right_trigger_range_lower_limit =
	__ATTR(range_lower_limit, 0644, right_trigger_range_lower_limit_show,
	       right_trigger_range_lower_limit_store);

static struct device_attribute dev_attr_right_trigger_range_lower_limit_range =
	__ATTR(range_lower_limit_range, 0444,
	       right_trigger_range_lower_limit_range_show, NULL);

static struct device_attribute dev_attr_right_trigger_range_upper_limit =
	__ATTR(range_upper_limit, 0644, right_trigger_range_upper_limit_show,
	       right_trigger_range_upper_limit_store);

static struct device_attribute dev_attr_right_trigger_range_upper_limit_range =
	__ATTR(range_upper_limit_range, 0444,
	       right_trigger_range_upper_limit_range_show, NULL);

static struct attribute *left_trigger_attrs[] = {
	&dev_attr_left_trigger_range_lower_limit.attr,
	&dev_attr_left_trigger_range_upper_limit.attr,
	&dev_attr_left_trigger_range_lower_limit_range.attr,
	&dev_attr_left_trigger_range_upper_limit_range.attr,
	NULL
};

static struct attribute *right_trigger_attrs[] = {
	&dev_attr_right_trigger_range_lower_limit.attr,
	&dev_attr_right_trigger_range_upper_limit.attr,
	&dev_attr_right_trigger_range_lower_limit_range.attr,
	&dev_attr_right_trigger_range_upper_limit_range.attr,
	NULL
};

static const struct attribute_group ally_left_trigger_group = {
	.name = "left_trigger",
	.attrs = left_trigger_attrs,
};

static const struct attribute_group ally_right_trigger_group = {
	.name = "right_trigger",
	.attrs = right_trigger_attrs,
};
static const struct attribute_group *const ally_cal_attr_groups[] = {
	&ally_left_joystick_axis_group,
	&ally_right_joystick_axis_group,
	&ally_left_trigger_group,
	&ally_right_trigger_group,
};

static struct attribute *ally_config_attrs[] = {
	&dev_attr_xbox_controller.attr,
	&dev_attr_gamepad_mode.attr,
	&dev_attr_gamepad_mode_index.attr,
	NULL
};

static const struct attribute_group ally_attr_groups[] = {
	{
		.attrs = ally_config_attrs,
	},
	{
		.name = "left_vibration",
		.attrs = ally_left_vibration_attrs,
	},
	{
		.name = "right_vibration",
		.attrs = ally_right_vibration_attrs,
	},
};

static struct ally_btn_turbo_params *ally_btn_table[ALLY_BTN_MAX] = {
	[ALLY_BTN_A] = &ally_prefs.turbo.btn_a,
	[ALLY_BTN_B] = &ally_prefs.turbo.btn_b,
	[ALLY_BTN_X] = &ally_prefs.turbo.btn_x,
	[ALLY_BTN_Y] = &ally_prefs.turbo.btn_y,
	[ALLY_BTN_LB] = &ally_prefs.turbo.btn_lb,
	[ALLY_BTN_RB] = &ally_prefs.turbo.btn_rb,
	[ALLY_BTN_DU] = &ally_prefs.turbo.btn_du,
	[ALLY_BTN_DD] = &ally_prefs.turbo.btn_dd,
	[ALLY_BTN_DL] = &ally_prefs.turbo.btn_dl,
	[ALLY_BTN_DR] = &ally_prefs.turbo.btn_dr,
	[ALLY_BTN_J0B] = &ally_prefs.turbo.btn_j0b,
	[ALLY_BTN_J1B] = &ally_prefs.turbo.btn_j1b,
	[ALLY_BTN_MENU] = &ally_prefs.turbo.btn_menu,
	[ALLY_BTN_VIEW] = &ally_prefs.turbo.btn_view,
	[ALLY_BTN_M1] = &ally_prefs.turbo.btn_m1,
	[ALLY_BTN_M2] = &ally_prefs.turbo.btn_m2,
};

static struct ally_btn_turbo_params *ally_btn_param(enum ally_button_id btn)
{
	if (btn >= ALLY_BTN_MAX)
		return NULL;

	return ally_btn_table[btn];
}

/**
 * ally_set_turbo_params() - Set the turbo parameters
 * @hdev: The HID device to send the packet to.
 *
 * Context: Caller holds ally_prefs.lock.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int ally_set_turbo_params(struct hid_device *hdev)
{
	struct ally_turbo_config *turbo = &ally_prefs.turbo;
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_TURBO_PARAMS,
					       (const u8 *)turbo, sizeof(*turbo),
					       &buf_len);

	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set turbo parameters: %d\n", ret);
		return ret;
	}

	return 0;
}

/* Which per-button period a sysfs attribute operates on. */
enum ally_btn_period {
	ALLY_TURBO_PERIOD,
	ALLY_TOGGLE_PERIOD,
};

static u8 *ally_btn_period_field(struct ally_btn_turbo_params *params,
				 enum ally_btn_period which)
{
	return which == ALLY_TURBO_PERIOD ? &params->turbo : &params->toggle;
}

static ssize_t ally_btn_period_show(struct ally_btn_sysfs_entry *entry, char *buf,
				    enum ally_btn_period which)
{
	struct ally_btn_turbo_params *params;
	u8 value;

	scoped_guard(mutex, &ally_prefs.lock) {
		if (!ally_prefs.turbo_support)
			return -EOPNOTSUPP;

		params = ally_btn_param(entry->btn);
		if (!params)
			return -ENODEV;

		/*
		 * Snapshot the field while holding the lock: the store
		 * writes it in-place before the feature report transfer
		 * and rolls it back on failure, so reading it unlocked
		 * could observe a value that never took effect.
		 */
		value = *ally_btn_period_field(params, which);
	}

	return sysfs_emit(buf, "%hhu\n", value);
}

static ssize_t ally_btn_period_store(struct device *dev,
				     struct ally_btn_sysfs_entry *entry,
				     const char *buf, size_t count,
				     enum ally_btn_period which, u8 max,
				     const char *name)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct ally_btn_turbo_params *params;
	u8 old_value, value, *field;
	int ret;

	ret = kstrtou8(buf, 10, &value);
	if (ret)
		return ret;
	if (value > max)
		return -EINVAL;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, &ally_prefs.lock) {
		if (!ally_prefs.turbo_support) {
			ret = -EOPNOTSUPP;
		} else {
			params = ally_btn_param(entry->btn);
			if (!params) {
				ret = -ENODEV;
			} else {
				field = ally_btn_period_field(params, which);
				old_value = *field;
				*field = value;

				ret = ally_set_turbo_params(hdev);
				if (ret)
					*field = old_value;
			}
		}
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	sysfs_notify(&dev->kobj, entry->group.name, name);

	return count;
}

/* Generates btn_<kind>_period_{show,store,range_show}. */
#define ALLY_BTN_PERIOD_FUNCS(kind, KIND, max)						\
static ssize_t btn_##kind##_period_show(struct device *dev,				\
					struct device_attribute *attr, char *buf)	\
{											\
	struct ally_btn_sysfs_entry *entry = container_of(attr,				\
		struct ally_btn_sysfs_entry, attr_##kind##_period);			\
											\
	return ally_btn_period_show(entry, buf, ALLY_##KIND##_PERIOD);			\
}											\
											\
static ssize_t btn_##kind##_period_store(struct device *dev,				\
					 struct device_attribute *attr,			\
					 const char *buf, size_t count)			\
{											\
	struct ally_btn_sysfs_entry *entry = container_of(attr,				\
		struct ally_btn_sysfs_entry, attr_##kind##_period);			\
											\
	return ally_btn_period_store(dev, entry, buf, count, ALLY_##KIND##_PERIOD,	\
				     max, #kind "_period");				\
}											\
											\
static ssize_t btn_##kind##_period_range_show(struct device *dev,			\
					      struct device_attribute *attr,		\
					      char *buf)				\
{											\
	return sysfs_emit(buf, "%u %u\n", 0, (unsigned int)(max));			\
}

ALLY_BTN_PERIOD_FUNCS(turbo,  TURBO,  ALLY_TURBO_PERIOD_MAX)
ALLY_BTN_PERIOD_FUNCS(toggle, TOGGLE, U8_MAX)

static struct device_attribute dev_attr_btn_turbo_period_range =
	__ATTR(turbo_period_range, 0444, btn_turbo_period_range_show, NULL);

static struct device_attribute dev_attr_btn_toggle_period_range =
	__ATTR(toggle_period_range, 0444, btn_toggle_period_range_show, NULL);

static void ally_btn_turbo_init_attrs(struct ally_btn_sysfs_entry *entry)
{
	sysfs_attr_init(&entry->attr_turbo_period.attr);
	entry->attr_turbo_period.attr.name = "turbo_period";
	entry->attr_turbo_period.attr.mode = 0644;
	entry->attr_turbo_period.show = btn_turbo_period_show;
	entry->attr_turbo_period.store = btn_turbo_period_store;

	sysfs_attr_init(&entry->attr_toggle_period.attr);
	entry->attr_toggle_period.attr.name = "toggle_period";
	entry->attr_toggle_period.attr.mode = 0644;
	entry->attr_toggle_period.show = btn_toggle_period_show;
	entry->attr_toggle_period.store = btn_toggle_period_store;

	entry->attrs[0] = &entry->attr_turbo_period.attr;
	entry->attrs[1] = &entry->attr_toggle_period.attr;
	entry->attrs[2] = &dev_attr_btn_turbo_period_range.attr;
	entry->attrs[3] = &dev_attr_btn_toggle_period_range.attr;
	entry->attrs[4] = NULL;
}

static struct ally_btn_sysfs_entry *ally_create_button_attributes(struct hid_device *hdev)
{
	size_t entries_attr_index;
	bool turbo;
	int i, ret = 0;

	scoped_guard(mutex, &ally_prefs.lock) {
		turbo = ally_prefs.turbo_support;
		entries_attr_index = turbo ? 4 : 0;
	}

	struct ally_btn_sysfs_entry *entries __free(kfree) = kzalloc_objs(*entries, ALLY_BTN_MAX);
	if (!entries)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < ALLY_BTN_MAX; i++) {
		entries[i].btn = i;

		if (turbo) {
			if (!ally_btn_param(i)) {
				hid_err(hdev, "Invalid button id %d for turbo attributes\n", i);
				ret = -EINVAL;
				break;
			}

			ally_btn_turbo_init_attrs(&entries[i]);
		}

		entries[i].remap_attr = button_remap_attr_create(i, false);
		entries[i].macro_attr = button_remap_attr_create(i, true);
		if (!entries[i].remap_attr || !entries[i].macro_attr) {
			ret = -ENOMEM;
			break;
		}

		sysfs_attr_init(&entries[i].attr_remap_available.attr);
		entries[i].attr_remap_available.attr.name = "remap_available";
		entries[i].attr_remap_available.attr.mode = 0444;
		entries[i].attr_remap_available.show = btn_remap_available_show;

		entries[i].attrs[entries_attr_index + 0] = &entries[i].remap_attr->dev_attr.attr;
		entries[i].attrs[entries_attr_index + 1] = &entries[i].macro_attr->dev_attr.attr;
		entries[i].attrs[entries_attr_index + 2] = &entries[i].attr_remap_available.attr;
		entries[i].attrs[entries_attr_index + 3] = NULL;

		entries[i].group.name = ally_button_names[i];
		entries[i].group.attrs = entries[i].attrs;

		ret = sysfs_create_group(&hdev->dev.kobj, &entries[i].group);
		if (ret < 0) {
			hid_err(hdev, "Failed to create sysfs group for %s: %d\n",
				ally_button_names[i], ret);
			break;
		}
	}

	if (ret) {
		while (i--)
			sysfs_remove_group(&hdev->dev.kobj, &entries[i].group);

		for (i = 0; i < ALLY_BTN_MAX; i++) {
			kfree(entries[i].remap_attr);
			kfree(entries[i].macro_attr);
		}

		return ERR_PTR(ret);
	}

	return no_free_ptr(entries);
}

static void ally_remove_button_attributes(struct hid_device *hdev,
					  struct ally_btn_sysfs_entry *entries)
{
	int i;

	if (!entries)
		return;

	for (i = 0; i < ALLY_BTN_MAX; i++) {
		sysfs_remove_group(&hdev->dev.kobj, &entries[i].group);
		kfree(entries[i].remap_attr);
		kfree(entries[i].macro_attr);
	}

	kfree(entries);
}

static int ally_prefs_setup(struct hid_device *hdev, struct ally_intf *intf)
{
	struct ally_btn_sysfs_entry *entries = NULL;
	bool cal_live = false;
	int ret, i, cal_n = 0;

	ret = ally_detect_capabilities(hdev);
	if (ret) {
		hid_err(hdev, "Failed to detect capabilities: %d\n", ret);
		return ret;
	}

	ally_vibration_defaults();
	ally_joystick_defaults();
	ally_trigger_defaults();
	ally_curve_defaults();
	ally_mapping_defaults();

	scoped_guard(mutex, &ally_prefs.lock) {
		if (!ally_prefs.initialized) {
			ally_prefs.gamepad_mode = ALLY_GAMEPAD_MODE_GAMEPAD;
			ally_prefs.xbox_controller_enabled = true;
			ally_prefs.initialized = true;
		}

		if (intf->sysfs_live)
			return 0;
	}

	/*
	 * Create and remove sysfs groups without ally_prefs.lock. Attribute
	 * methods take that lock while holding a kernfs active reference;
	 * removing a group drains those references, so locking here would
	 * invert the order and deadlock.
	 */
	for (i = 0; i < ARRAY_SIZE(ally_attr_groups); i++) {
		ret = sysfs_create_group(&hdev->dev.kobj, &ally_attr_groups[i]);
		if (ret) {
			hid_err(hdev, "Failed to create Ally sysfs group '%s': %d\n",
				ally_attr_groups[i].name ?: "", ret);
			while (i--)
				sysfs_remove_group(&hdev->dev.kobj, &ally_attr_groups[i]);
			return ret;
		}
	}

	scoped_guard(mutex, &ally_prefs.lock)
		cal_live = ally_prefs.user_cal_support ||
			ally_prefs.anti_deadzone_support ||
			ally_prefs.resp_curve_support;

	/* Skip the calibration groups when the capability is missing. */
	if (cal_live) {
		for (; cal_n < ARRAY_SIZE(ally_cal_attr_groups); cal_n++) {
			ret = sysfs_create_group(&hdev->dev.kobj,
						 ally_cal_attr_groups[cal_n]);
			if (ret) {
				hid_err(hdev, "Failed to create Ally sysfs group '%s': %d\n",
					ally_cal_attr_groups[cal_n]->name, ret);
				while (cal_n--)
					sysfs_remove_group(&hdev->dev.kobj,
							   ally_cal_attr_groups[cal_n]);
				for (i = 0; i < ARRAY_SIZE(ally_attr_groups); i++)
					sysfs_remove_group(&hdev->dev.kobj,
							   &ally_attr_groups[i]);
				return ret;
			}
		}
	}

	entries = ally_create_button_attributes(hdev);
	if (IS_ERR(entries)) {
		ret = PTR_ERR(entries);
		hid_err(hdev, "Failed to create button attributes: %d\n", ret);
		while (cal_n--)
			sysfs_remove_group(&hdev->dev.kobj, ally_cal_attr_groups[cal_n]);
		for (i = 0; i < ARRAY_SIZE(ally_attr_groups); i++)
			sysfs_remove_group(&hdev->dev.kobj, &ally_attr_groups[i]);
		return ret;
	}

	scoped_guard(mutex, &ally_prefs.lock) {
		intf->button_entries = entries;
		intf->cal_sysfs_live = cal_live;
		intf->sysfs_live = true;
	}

	return 0;
}

static void ally_sysfs_remove(struct hid_device *hdev, struct ally_intf *intf)
{
	struct ally_btn_sysfs_entry *entries;
	bool cal_live;
	int i;

	if (!intf)
		return;

	if (ally_get_endpoint_address(hdev) != HID_ALLY_INTF_CFG_IN)
		return;

	scoped_guard(mutex, &ally_prefs.lock) {
		if (!intf->sysfs_live)
			return;

		intf->sysfs_live = false;
		entries = intf->button_entries;
		intf->button_entries = NULL;
		cal_live = intf->cal_sysfs_live;
		intf->cal_sysfs_live = false;
	}

	ally_remove_button_attributes(hdev, entries);

	for (i = 0; i < ARRAY_SIZE(ally_attr_groups); i++)
		sysfs_remove_group(&hdev->dev.kobj, &ally_attr_groups[i]);

	if (cal_live) {
		for (i = 0; i < ARRAY_SIZE(ally_cal_attr_groups); i++)
			sysfs_remove_group(&hdev->dev.kobj, ally_cal_attr_groups[i]);
	}
}

struct ally_x_input_report {
	__le16 x, y;
	__le16 rx, ry;
	__le16 z, rz;
	u8 buttons[3];
} __packed;

/* The hatswitch outputs integers, we use them to index this X|Y pair */
static const int hat_values[][2] = {
	{ 0, 0 }, { 0, -1 }, { 1, -1 }, { 1, 0 },   { 1, 1 },
	{ 0, 1 }, { -1, 1 }, { -1, 0 }, { -1, -1 },
};

/**
 * ally_x_raw_event() - Parse and report an Ally X gamepad input report
 * @input: input device to report the events on
 * @data: raw report buffer
 * @size: length of @data in bytes
 *
 * Return: true if the event was handled, otherwise false.
 */
static bool ally_x_raw_event(struct input_dev *input, u8 *data, int size)
{
	struct ally_x_input_report *in_report;
	u16 x, y, rx, ry, z, rz;
	u8 byte;

	if (!input)
		return false;

	if (size < 1)
		return false;

	if (data[0] != HID_ALLY_X_INPUT_REPORT)
		return false;

	/*
	 * hid-core only guarantees size >= 1 and does not zero-pad short
	 * reports before ->raw_event, so a truncated transfer would leave the
	 * payload below pointing at stale DMA buffer contents.
	 *
	 * Return true to avoid avoiding the stale data being processed as
	 * valid input.
	 */
	if (size < 1 + sizeof(*in_report))
		return true;

	in_report = (struct ally_x_input_report *)&data[1];

	/* USB HID payloads are little-endian: convert them explicitly. */
	x = get_unaligned_le16(&in_report->x);
	y = get_unaligned_le16(&in_report->y);
	rx = get_unaligned_le16(&in_report->rx);
	ry = get_unaligned_le16(&in_report->ry);
	z = get_unaligned_le16(&in_report->z);
	rz = get_unaligned_le16(&in_report->rz);

	input_report_abs(input, ABS_X, x - 32768);
	input_report_abs(input, ABS_Y, y - 32768);
	input_report_abs(input, ABS_RX, rx - 32768);
	input_report_abs(input, ABS_RY, ry - 32768);
	input_report_abs(input, ABS_Z, z);
	input_report_abs(input, ABS_RZ, rz);

	byte = in_report->buttons[0];
	input_report_key(input, BTN_A, byte & BIT(0));
	input_report_key(input, BTN_B, byte & BIT(1));
	input_report_key(input, BTN_X, byte & BIT(2));
	input_report_key(input, BTN_Y, byte & BIT(3));
	input_report_key(input, BTN_TL, byte & BIT(4));
	input_report_key(input, BTN_TR, byte & BIT(5));
	input_report_key(input, BTN_SELECT, byte & BIT(6));
	input_report_key(input, BTN_START, byte & BIT(7));

	byte = in_report->buttons[1];
	input_report_key(input, BTN_THUMBL, byte & BIT(0));
	input_report_key(input, BTN_THUMBR, byte & BIT(1));
	input_report_key(input, BTN_MODE, byte & BIT(2));

	/*
	 * The hatswitch byte is device-controlled; treat anything the table
	 * does not cover as centred rather than indexing out of bounds.
	 */
	byte = in_report->buttons[2];
	if (byte >= ARRAY_SIZE(hat_values))
		byte = 0;
	input_report_abs(input, ABS_HAT0X, hat_values[byte][0]);
	input_report_abs(input, ABS_HAT0Y, hat_values[byte][1]);

	input_sync(input);

	return true;
}

static int ally_x_input_open(struct input_dev *dev)
{
	struct ally_intf *intf = input_get_drvdata(dev);

	return hid_hw_open(intf->hdev);
}

static void ally_x_input_close(struct input_dev *dev)
{
	struct ally_intf *intf = input_get_drvdata(dev);

	hid_hw_close(intf->hdev);
}

static struct input_dev *ally_x_alloc_input_dev(struct hid_device *hdev,
						struct ally_intf *intf)
{
	struct input_dev *input_dev = input_allocate_device();

	if (!input_dev)
		return ERR_PTR(-ENOMEM);

	input_dev->dev.parent = &hdev->dev;
	input_dev->id.bustype = hdev->bus;
	input_dev->id.vendor = hdev->vendor;
	input_dev->id.product = hdev->product;
	input_dev->id.version = hdev->version;
	input_dev->uniq = hdev->uniq;
	input_dev->phys = hdev->phys;
	input_dev->name = "ASUS ROG Ally X Gamepad";

	input_set_drvdata(input_dev, intf);
	/*
	 * Let the input core hold the hardware open while the device node
	 * is in use: without these the interface could be runtime-suspended
	 * and drop events.
	 */
	input_dev->open = ally_x_input_open;
	input_dev->close = ally_x_input_close;

	return input_dev;
}

static int ally_ff_output(struct hid_device *hdev, const void *buf, size_t len)
{
	u8 *dmabuf __free(kfree) = kmemdup(buf, len, GFP_KERNEL);

	if (!dmabuf)
		return -ENOMEM;

	return hid_hw_output_report(hdev, dmabuf, len);
}

static int ally_ff_off(struct hid_device *hdev)
{
	return ally_ff_output(hdev, ally_force_feedback_off,
			      sizeof(ally_force_feedback_off));
}

static void ally_ff_work_fn(struct work_struct *work)
{
	struct ally_intf *intf = container_of(work, struct ally_intf, ff.work);
	struct ally_ff_report report;
	bool update = false;
	int ret;

	/* Resume first: a reset-resume ff_off must not lose to a stale packet. */
	ret = hid_hw_power(intf->hdev, PM_HINT_FULLON);
	if (ret < 0) {
		hid_err(intf->hdev, "Failed to send force-feedback: %d\n", ret);
		return;
	}

	scoped_guard(spinlock_irqsave, &intf->ff.lock) {
		if (intf->ff.update) {
			report = intf->ff.packet;
			intf->ff.update = false;
			update = true;
		}
	}

	if (update)
		ret = ally_ff_output(intf->hdev, &report, sizeof(report));

	hid_hw_power(intf->hdev, PM_HINT_NORMAL);

	if (update && ret < 0)
		hid_err(intf->hdev, "Failed to send force-feedback: %d\n", ret);
}

static int ally_ff_play(struct input_dev *idev, void *data, struct ff_effect *effect)
{
	struct ally_intf *intf = input_get_drvdata(idev);

	if (effect->type != FF_RUMBLE)
		return 0;

	guard(spinlock_irqsave)(&intf->ff.lock);

	if (!intf->ff.live)
		return 0;

	intf->ff.packet.ff.magnitude_strong =
		effect->u.rumble.strong_magnitude * ALLY_FF_MAX_INTENSITY / U16_MAX;
	intf->ff.packet.ff.magnitude_weak =
		effect->u.rumble.weak_magnitude * ALLY_FF_MAX_INTENSITY / U16_MAX;
	intf->ff.update = true;
	schedule_work(&intf->ff.work);
	return 0;
}

static void ally_ff_quiesce(struct ally_intf *intf)
{
	int ret;

	if (!intf || !intf->gamepad)
		return;

	scoped_guard(spinlock_irqsave, &intf->ff.lock)
		intf->ff.live = false;

	cancel_work_sync(&intf->ff.work);

	/*
	 * No PM reference here: callers run while the device is still
	 * powered, and in the suspend path a runtime PM get would fail
	 * with -EACCES once runtime PM is disabled for the phase.
	 */
	ret = ally_ff_off(intf->hdev);
	if (ret < 0)
		hid_warn(intf->hdev, "Failed to stop force-feedback: %d\n", ret);
}

static int ally_x_setup_input(struct hid_device *hdev, struct ally_intf *intf)
{
	struct input_dev *input = ally_x_alloc_input_dev(hdev, intf);
	int ret;

	if (IS_ERR(input))
		return PTR_ERR(input);

	input_set_abs_params(input, ABS_X, -32768, 32767, 0, 0);
	input_set_abs_params(input, ABS_Y, -32768, 32767, 0, 0);
	input_set_abs_params(input, ABS_RX, -32768, 32767, 0, 0);
	input_set_abs_params(input, ABS_RY, -32768, 32767, 0, 0);
	input_set_abs_params(input, ABS_Z, 0, 1023, 0, 0);
	input_set_abs_params(input, ABS_RZ, 0, 1023, 0, 0);
	input_set_abs_params(input, ABS_HAT0X, -1, 1, 0, 0);
	input_set_abs_params(input, ABS_HAT0Y, -1, 1, 0, 0);
	input_set_capability(input, EV_KEY, BTN_A);
	input_set_capability(input, EV_KEY, BTN_B);
	input_set_capability(input, EV_KEY, BTN_X);
	input_set_capability(input, EV_KEY, BTN_Y);
	input_set_capability(input, EV_KEY, BTN_TL);
	input_set_capability(input, EV_KEY, BTN_TR);
	input_set_capability(input, EV_KEY, BTN_SELECT);
	input_set_capability(input, EV_KEY, BTN_START);
	input_set_capability(input, EV_KEY, BTN_MODE);
	input_set_capability(input, EV_KEY, BTN_THUMBL);
	input_set_capability(input, EV_KEY, BTN_THUMBR);

	spin_lock_init(&intf->ff.lock);
	INIT_WORK(&intf->ff.work, ally_ff_work_fn);
	memcpy(&intf->ff.packet, ally_force_feedback_off, sizeof(intf->ff.packet));
	intf->ff.update = false;
	intf->ff.live = false;

	input_set_capability(input, EV_FF, FF_RUMBLE);
	ret = input_ff_create_memless(input, NULL, ally_ff_play);
	if (ret) {
		hid_err(hdev, "Failed to create force-feedback: %d\n", ret);
		input_free_device(input);
		return ret;
	}

	intf->ff.live = true;
	ret = input_register_device(input);
	if (ret) {
		intf->ff.live = false;
		hid_err(hdev, "Failed to register Ally X gamepad device: %d\n", ret);
		input_free_device(input);
		return ret;
	}

	intf->gamepad = input;
	return 0;
}

static int hid_asus_ally_init(struct hid_device *hdev)
{
	int ret;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	/*
	 * The sysfs attributes are already live when this runs: hold the
	 * lock across both feature report transfers so they cannot
	 * interleave with the set report of xbox_controller_store().
	 */
	scoped_guard(mutex, &ally_prefs.lock) {
		if (ally_prefs.initialized && ally_prefs.xbox_controller_support) {
			ret = ally_set_xbox_controller(hdev, ally_prefs.xbox_controller_enabled);
			if (ret < 0)
				hid_warn(hdev, "Failed to apply Xbox controller mode: %d\n", ret);
		}

		/*
		 * The MCU does not keep the vibration intensity across a reset:
		 * send the recorded values again.
		 */
		if (ally_prefs.initialized) {
			ret = ally_set_vibration_intensity(hdev,
							   ally_prefs.vibration_intensity_left,
							   ally_prefs.vibration_intensity_right);
			if (ret < 0)
				hid_warn(hdev, "Failed to restore vibration intensity: %d\n", ret);
		}

		if (ally_prefs.initialized && ally_prefs.user_cal_support) {
			ret = ally_send_calibration(hdev, CMD_SET_JOYSTICK_DEADZONE,
						    ally_prefs.left_deadzone,
						    ally_prefs.left_outer_threshold,
						    ally_prefs.right_deadzone,
						    ally_prefs.right_outer_threshold,
						    "joystick ranges");
			if (ret < 0)
				hid_warn(hdev, "Failed to restore joystick thresholds: %d\n", ret);
		}

		if (ally_prefs.initialized && ally_prefs.user_cal_support) {
			ret = ally_send_calibration(hdev, CMD_SET_TRIGGER_RANGE,
						    ally_prefs.left_trigger_min,
						    ally_prefs.left_trigger_max,
						    ally_prefs.right_trigger_min,
						    ally_prefs.right_trigger_max,
						    "trigger ranges");
			if (ret < 0)
				hid_warn(hdev, "Failed to restore trigger ranges: %d\n", ret);
		}

		if (ally_prefs.initialized && ally_prefs.anti_deadzone_support) {
			ret = ally_set_anti_deadzone(hdev, ally_prefs.left_anti_deadzone,
						     ally_prefs.right_anti_deadzone);
			if (ret < 0)
				hid_warn(hdev, "Failed to restore anti-deadzone: %d\n", ret);
		}

		/*
		 * The MCU does not keep the response curve across a reset.
		 * A sysfs write validates the curve before it is recorded, so the
		 * cache always holds one the controller accepted.
		 */
		if (ally_prefs.initialized && ally_prefs.resp_curve_support) {
			ret = ally_set_joystick_resp_curve(hdev, JOYSTICK_LEFT,
							   &ally_prefs.left_curve);
			if (ret < 0)
				hid_warn(hdev, "Failed to restore left response curve: %d\n", ret);

			ret = ally_set_joystick_resp_curve(hdev, JOYSTICK_RIGHT,
							   &ally_prefs.right_curve);
			if (ret < 0)
				hid_warn(hdev, "Failed to restore right response curve: %d\n", ret);
		}

		if (ally_prefs.initialized) {
			ret = ally_set_gamepad_mode(hdev, ally_prefs.gamepad_mode);
			if (ret < 0)
				hid_warn(hdev, "Failed to restore gamepad mode: %d\n", ret);
		}

		if (ally_prefs.initialized && ally_prefs.turbo_support) {
			ret = ally_set_turbo_params(hdev);
			if (ret < 0)
				hid_warn(hdev, "Failed to restore turbo parameters: %d\n", ret);
		}

		if (ally_prefs.initialized)
			ally_apply_button_mappings(hdev);
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	return 0;
}

/**
 * hid_asus_ally_raw_event() - Route raw reports from one Ally interface
 * @hdev: HID device the report arrived on
 * @intf: that interface's ally state
 * @data: raw report buffer
 * @size: length of @data in bytes
 *
 * Called from the raw_event callback, which may run in atomic context.
 * Only this interface's own input devices are used.
 *
 * Return: true if the event was handled, otherwise false.
 */
static bool hid_asus_ally_raw_event(struct hid_device *hdev, struct ally_intf *intf,
				    u8 *data, int size)
{
	if (!intf)
		return false;

	if (ally_vendor_keys(intf->input, data, size))
		return true;

	switch (ally_get_endpoint_address(hdev)) {
	case HID_ALLY_X_INTF_IN:
		return ally_x_raw_event(intf->gamepad, data, size);
	case HID_ALLY_INTF_KEYBOARD_IN:
		if (handle_ctrl_alt_del(intf, data, size))
			return false;
		break;
	default:
		break;
	}

	return false;
}

static struct input_dev *ally_interface_input(struct hid_device *hdev)
{
	struct hid_input *hidinput;

	if (list_empty(&hdev->inputs))
		return NULL;

	hidinput = list_first_entry(&hdev->inputs, struct hid_input, list);
	return hidinput->input;
}

/**
 * hid_asus_ally_probe() - Initialize the ROG Ally HID extension
 * @hdev: HID device
 *
 * The Ally code is a plugin of the Asus HID driver: one ally_intf per
 * bound interface, freed by the caller after hid_hw_stop(). Interfaces
 * do not share device pointers, so a second interface cannot evict the
 * first.
 *
 * Return: an ally_intf pointer on success, NULL when this endpoint has no
 * Ally role, or an ERR_PTR on failure. On failure the function frees
 * anything it allocated.
 */
static struct ally_intf *hid_asus_ally_probe(struct hid_device *hdev)
{
	int ret, ep = ally_get_endpoint_address(hdev);

	if (ep < 0)
		return ERR_PTR(ep);

	if (ep != HID_ALLY_INTF_CFG_IN && ep != HID_ALLY_X_INTF_IN &&
	    ep != HID_ALLY_INTF_KEYBOARD_IN)
		return NULL;

	struct ally_intf *intf __free(kfree) = kzalloc_obj(*intf);

	if (!intf)
		return ERR_PTR(-ENOMEM);

	intf->hdev = hdev;
	intf->input = ally_interface_input(hdev);
	INIT_DELAYED_WORK(&intf->resume_work, ally_resume_work_fn);

	switch (ep) {
	case HID_ALLY_INTF_CFG_IN:
		/*
		 * This function assumes the asus-specific initialization
		 * to have been performed already at this point.
		 *
		 * The sysfs group does not exist yet, so this handshake
		 * cannot race xbox_controller_store(): no lock needed.
		 */
		ret = ally_gamepad_check_ready(hdev);
		if (ret < 0) {
			hid_err(hdev, "ROG Ally device is not ready: %d\n", ret);
			return ERR_PTR(ret);
		}

		ret = ally_prefs_setup(hdev, intf);
		if (ret < 0) {
			hid_err(hdev, "Failed to create Ally cfg: %d\n", ret);
			return ERR_PTR(ret);
		}

		/*
		 * Not fatal: the device works as a plain gamepad, but the sysfs
		 * attributes are already live and would report defaults that
		 * were never applied to the hardware, so say so.
		 */
		ret = hid_asus_ally_init(hdev);
		if (ret < 0)
			hid_warn(hdev, "Failed to apply stored Ally configuration: %d\n", ret);
		break;
	case HID_ALLY_X_INTF_IN:
		/*
		 * This is the interface that owns the rumble output report.
		 * Silence it before the gamepad is registered: once the evdev
		 * node is live an early userspace rumble request could race
		 * with the initial silence report and be silently cancelled.
		 * Failure to silence it is not fatal.
		 */
		ret = ally_ff_off(hdev);
		if (ret < 0)
			hid_warn(hdev, "Failed to disable force-feedback: %d\n", ret);

		ret = ally_x_setup_input(hdev, intf);
		if (ret) {
			hid_err(hdev, "Failed to create Ally X gamepad device.\n");
			return ERR_PTR(ret);
		}
		break;
	case HID_ALLY_INTF_KEYBOARD_IN:
		break;
	default:
		return NULL;
	}

	return no_free_ptr(intf);
}

static int hid_asus_ally_reset_resume(struct hid_device *hdev,
				      struct asus_drvdata *drvdata)
{
	struct ally_intf *intf = rcu_access_pointer(drvdata->ally);
	int ep, ret;

	/*
	 * The extensions failed to probe and the device is operating as a
	 * generic HID device: do not fail the resume because of that.
	 */
	if (!intf)
		return 0;

	ep = ally_get_endpoint_address(hdev);
	if (ep == HID_ALLY_X_INTF_IN) {
		/*
		 * Drop a pending rumble update so the off report cannot race
		 * with it and leave the motors on across resume. No PM
		 * reference and no cancel_work_sync() here: reset-resume can
		 * run inside ff.work's own runtime PM get, and cancelling the
		 * work from there would deadlock. Re-read the interface under
		 * the RCU read lock: the pointer passed in may be stale if a
		 * concurrent unbind already ran.
		 */
		rcu_read_lock();
		intf = rcu_dereference(drvdata->ally);
		if (intf) {
			scoped_guard(spinlock_irqsave, &intf->ff.lock)
				intf->ff.update = false;
		}
		rcu_read_unlock();

		ret = ally_ff_off(hdev);
		if (ret < 0)
			hid_warn(hdev, "Failed to disable force-feedback: %d\n", ret);
		return 0;
	}

	if (ep != HID_ALLY_INTF_CFG_IN)
		return 0;

	/*
	 * The sysfs attributes stay live across suspend: hold the lock while
	 * running the ready handshake so xbox_controller_store() cannot
	 * interleave its set report between the check-ready set and get
	 * report, or send a command before the MCU is ready.
	 *
	 * Use the no-PM locked handshake: reset-resume runs while the parent
	 * USB device is still RPM_RESUMING, so taking a runtime PM reference
	 * here with hid_hw_power() would deadlock the resume thread.
	 */
	scoped_guard(mutex, &ally_prefs.lock)
		ret = ally_gamepad_check_ready_locked(hdev);

	if (ret < 0) {
		hid_err(hdev, "ROG Ally device is not ready: %d\n", ret);
		return ret;
	}

	/*
	 * Re-applying the stored configuration needs runtime PM, which cannot
	 * be taken here: mark it for the resume work, which asus_reset_resume()
	 * arms and which runs in process context where PM is safe. Re-read the
	 * interface under the RCU read lock: the handshake above slept, so the
	 * pointer loaded with rcu_access_pointer() may be stale by now.
	 */
	rcu_read_lock();
	intf = rcu_dereference(drvdata->ally);
	if (intf)
		intf->resume_init = true;
	rcu_read_unlock();

	return 0;
}

static struct ally_intf *hid_asus_ally_terminate(struct asus_drvdata *drvdata)
{
	/*
	 * Pairs with rcu_assign_pointer() in asus_probe(): ensures the
	 * ally_intf fields set before publication (input, gamepad,
	 * resume_work) are visible before we quiesce and free it.
	 *
	 * asus_probe() and asus_remove() are the only writers and are
	 * serialized by the device lock, so this is a plain read.
	 */
	struct ally_intf *ally = rcu_dereference_protected(drvdata->ally, true);

	if (!ally)
		return NULL;

	/*
	 * Unpublish first so no rcu_dereference() reader can pick @ally up
	 * past this point. Readers that already loaded it are given a full
	 * grace period to drop out before ally_free() frees the memory, and
	 * quiescing the work makes any schedule_delayed_work() they were
	 * about to perform a no-op.
	 */
	rcu_assign_pointer(drvdata->ally, NULL);

	ally_quiesce(ally);
	ally_ff_quiesce(ally);
	ally_unregister_gamepad(ally);
	ally_sysfs_remove(drvdata->hdev, ally);

	return ally;
}

/*
 * Send events to asus-wmi driver for handling special keys
 */
static int asus_wmi_send_event(struct asus_drvdata *drvdata, u8 code)
{
	int err;
	u32 retval;

	err = asus_wmi_evaluate_method(ASUS_WMI_METHODID_DEVS,
				       ASUS_WMI_METHODID_NOTIF, code, &retval);
	if (err) {
		pr_warn("Failed to notify asus-wmi: %d\n", err);
		return err;
	}

	if (retval != 0) {
		pr_warn("Failed to notify asus-wmi (retval): 0x%x\n", retval);
		return -EIO;
	}

	return 0;
}

static void asus_report_contact_down(struct asus_drvdata *drvdat,
		int toolType, u8 *data)
{
	struct input_dev *input = drvdat->input;
	int touch_major, pressure, x, y;

	x = (data[0] & CONTACT_X_MSB_MASK) << 4 | data[1];
	y = drvdat->tp->max_y - ((data[0] & CONTACT_Y_MSB_MASK) << 8 | data[2]);

	input_report_abs(input, ABS_MT_POSITION_X, x);
	input_report_abs(input, ABS_MT_POSITION_Y, y);

	if (drvdat->tp->contact_size < 5)
		return;

	if (toolType == MT_TOOL_PALM) {
		touch_major = MAX_TOUCH_MAJOR;
		pressure = MAX_PRESSURE;
	} else {
		touch_major = (data[3] >> 4) & CONTACT_TOUCH_MAJOR_MASK;
		pressure = data[4] & CONTACT_PRESSURE_MASK;
	}

	input_report_abs(input, ABS_MT_TOUCH_MAJOR, touch_major);
	input_report_abs(input, ABS_MT_PRESSURE, pressure);
}

/* Required for Synaptics Palm Detection */
static void asus_report_tool_width(struct asus_drvdata *drvdat)
{
	struct input_mt *mt = drvdat->input->mt;
	struct input_mt_slot *oldest;
	int oldid, i;

	if (drvdat->tp->contact_size < 5)
		return;

	oldest = NULL;
	oldid = mt->trkid;

	for (i = 0; i < mt->num_slots; ++i) {
		struct input_mt_slot *ps = &mt->slots[i];
		int id = input_mt_get_value(ps, ABS_MT_TRACKING_ID);

		if (id < 0)
			continue;
		if ((id - oldid) & TRKID_SGN) {
			oldest = ps;
			oldid = id;
		}
	}

	if (oldest) {
		input_report_abs(drvdat->input, ABS_TOOL_WIDTH,
			input_mt_get_value(oldest, ABS_MT_TOUCH_MAJOR));
	}
}

static int asus_report_input(struct asus_drvdata *drvdat, u8 *data, int size)
{
	int i, toolType = MT_TOOL_FINGER;
	u8 *contactData = data + 2;

	if (size != drvdat->tp->report_size)
		return 0;

	for (i = 0; i < drvdat->tp->max_contacts; i++) {
		bool down = !!(data[1] & BIT(i+3));

		if (drvdat->tp->contact_size >= 5)
			toolType = contactData[3] & CONTACT_TOOL_TYPE_MASK ?
						MT_TOOL_PALM : MT_TOOL_FINGER;

		input_mt_slot(drvdat->input, i);
		input_mt_report_slot_state(drvdat->input, toolType, down);

		if (down) {
			asus_report_contact_down(drvdat, toolType, contactData);
			contactData += drvdat->tp->contact_size;
		}
	}

	input_report_key(drvdat->input, BTN_LEFT, data[1] & BTN_LEFT_MASK);
	asus_report_tool_width(drvdat);

	input_mt_sync_frame(drvdat->input);
	input_sync(drvdat->input);

	return 1;
}

static int asus_e1239t_event(struct asus_drvdata *drvdat, u8 *data, int size)
{
	if (size != 3)
		return 0;

	/* Handle broken mute key which only sends press events */
	if (!drvdat->tp &&
	    data[0] == 0x02 && data[1] == 0xe2 && data[2] == 0x00) {
		input_report_key(drvdat->input, KEY_MUTE, 1);
		input_sync(drvdat->input);
		input_report_key(drvdat->input, KEY_MUTE, 0);
		input_sync(drvdat->input);
		return 1;
	}

	/* Handle custom touchpad toggle key which only sends press events */
	if (drvdat->tp_kbd_input &&
	    data[0] == 0x05 && data[1] == 0x02 && data[2] == 0x28) {
		input_report_key(drvdat->tp_kbd_input, KEY_F21, 1);
		input_sync(drvdat->tp_kbd_input);
		input_report_key(drvdat->tp_kbd_input, KEY_F21, 0);
		input_sync(drvdat->tp_kbd_input);
		return 1;
	}

	return 0;
}

/*
 * Used in atomic contexts to schedule work involving sleeps operations or
 * asus-wmi interactions.
 *
 * Caller is responsible to store relevant data in the structure to carry out
 * the required action.
 *
 * This function must be called while the spin lock protecting the workqueue
 * is already being held.
 */
static void asus_worker_schedule(struct asus_worker *worker, struct asus_work_action *action)
{
	if (worker->removed) {
		kfree(action);
		return;
	}

	list_add_tail(&action->node, &worker->actions);
	schedule_work(&worker->work);
}

static int asus_kbd_fn_lock_set(struct asus_drvdata *drvdata, bool enabled)
{
	struct asus_work_action *action;
	unsigned long flags;

	action = kzalloc_obj(struct asus_work_action, GFP_ATOMIC);
	if (!action)
		return -ENOMEM;

	drvdata->fn_lock = enabled;
	action->type = FN_LOCK_SYNC;
	action->data.fn_lock = drvdata->fn_lock;
	INIT_LIST_HEAD(&action->node);

	spin_lock_irqsave(&drvdata->worker->lock, flags);
	asus_worker_schedule(drvdata->worker, action);
	spin_unlock_irqrestore(&drvdata->worker->lock, flags);

	return 0;
}

static int asus_platform_profile_cycle(struct asus_drvdata *drvdata)
{
	struct asus_worker *worker = drvdata->worker;
	struct asus_work_action *action, *pending;

	if (!IS_REACHABLE(CONFIG_PLATFORM_PROFILE))
		return 0;

	guard(spinlock_irqsave)(&worker->lock);

	/*
	 * One pending cycle is enough: a key press cannot outrun the
	 * worker, and a device repeating the key must not grow the list.
	 */
	list_for_each_entry(pending, &worker->actions, node) {
		if (pending->type == PLATFORM_PROFILE_CYCLE)
			return 0;
	}

	action = kzalloc_obj(struct asus_work_action, GFP_ATOMIC);
	if (!action)
		return -ENOMEM;

	action->type = PLATFORM_PROFILE_CYCLE;
	INIT_LIST_HEAD(&action->node);
	asus_worker_schedule(worker, action);

	return 0;
}

static int asus_kbd_wmi_fan_send(struct asus_drvdata *drvdata, u8 *report_data,
				 size_t report_size)
{
	struct asus_work_action *action;
	unsigned long flags;

	if (report_size > FEATURE_KBD_REPORT_SIZE) {
		hid_err(drvdata->hdev, "Invalid report size for fan event: %zu\n", report_size);
		return -EINVAL;
	}

	action = kzalloc_obj(struct asus_work_action, GFP_NOWAIT);
	if (!action)
		return -ENOMEM;

	action->type = WMI_FAN;
	action->data.fan_hid_data.report_size = report_size;
	memcpy(action->data.fan_hid_data.report_data, report_data, report_size);
	INIT_LIST_HEAD(&action->node);

	spin_lock_irqsave(&drvdata->worker->lock, flags);
	asus_worker_schedule(drvdata->worker, action);
	spin_unlock_irqrestore(&drvdata->worker->lock, flags);

	return 0;
}

static int asus_event(struct hid_device *hdev, struct hid_field *field,
		      struct hid_usage *usage, __s32 value)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	int ret;

	if ((usage->hid & HID_USAGE_PAGE) == HID_UP_ASUSVENDOR &&
	    (usage->hid & HID_USAGE) != 0x00 &&
	    (usage->hid & HID_USAGE) != 0xff && !usage->type) {
		/* Zenbook Duo Fn+F: cycle the platform profile */
		if ((drvdata->quirks & QUIRK_ZENBOOK_DUO_KEYBOARD) &&
		    (usage->hid & HID_USAGE) == 0x9d) {
			if (value) {
				ret = asus_platform_profile_cycle(drvdata);
				if (ret) {
					hid_err(hdev, "Failed to cycle the platform profile: %d\n",
						ret);
					return ret;
				}
			}
			return 1;
		}

		hid_warn(hdev, "Unmapped Asus vendor usagepage code 0x%02x\n",
			 usage->hid & HID_USAGE);
	}

	if (usage->type == EV_KEY && value) {
		switch (usage->code) {
		case KEY_KBDILLUMUP:
			return !asus_hid_event(ASUS_EV_BRTUP);
		case KEY_KBDILLUMDOWN:
			return !asus_hid_event(ASUS_EV_BRTDOWN);
		case KEY_KBDILLUMTOGGLE:
			return !asus_hid_event(ASUS_EV_BRTTOGGLE);
		case KEY_FN_ESC:
			if (drvdata->quirks & QUIRK_HID_FN_LOCK) {
				ret = asus_kbd_fn_lock_set(drvdata, !drvdata->fn_lock);
				if (ret) {
					hid_err(hdev, "Error while toggling FN lock: %d\n", ret);
					return ret;
				}
			}
			break;
		}
	}

	return 0;
}

static int asus_raw_event(struct hid_device *hdev,
		struct hid_report *report, u8 *data, int size)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_intf *intf;
	int ret;

	if (size < 2) {
		hid_dbg(hdev, "Unexpected keyboard report size %d\n", size);
		return 0;
	}

	if (drvdata->battery && data[0] == BATTERY_REPORT_ID)
		return asus_report_battery(drvdata, data, size);

	if (drvdata->tp && data[0] == INPUT_REPORT_ID)
		return asus_report_input(drvdata, data, size);

	if (drvdata->quirks & QUIRK_MEDION_E1239T)
		return asus_e1239t_event(drvdata, data, size);

	if (drvdata->quirks & QUIRK_ROG_ALLY_XPAD) {
		/*
		 * Don't return -1 here: hid-core would drop the report before
		 * hidraw sees it. The generic gamepad node is suppressed in
		 * asus_input_mapping() instead. The RCU read lock keeps the
		 * interface alive if this races with asus_remove().
		 */
		rcu_read_lock();
		intf = rcu_dereference(drvdata->ally);
		hid_asus_ally_raw_event(hdev, intf, data, size);
		rcu_read_unlock();
	}

	/*
	 * Skip these report ID, the device emits a continuous stream associated
	 * with the AURA mode it is in which looks like an 'echo'.
	 */
	if (report->id == FEATURE_KBD_LED_REPORT_ID1 || report->id == FEATURE_KBD_LED_REPORT_ID2)
		return -1;
	if (drvdata->quirks & QUIRK_ROG_NKEY_KEYBOARD) {
		if (report->id == FEATURE_KBD_REPORT_ID) {
			/*
			 * Fn+F5 fan control key - try to send WMI event to toggle fan mode.
			 * If successful, block the event from reaching userspace.
			 * If asus-wmi is unavailable or the call fails, let the event
			 * pass to userspace so it can implement its own fan control.
			 */
			if (data[1] == ASUS_FAN_CTRL_KEY_CODE) {
				ret = asus_kbd_wmi_fan_send(drvdata, data, size);

				/* if execution deferred successfully block event */
				if (ret == 0)
					return -1;

				return ret;
			}

			/*
			 * ASUS ROG laptops send these codes during normal operation
			 * with no discernable reason. Filter them out to avoid
			 * unmapped warning messages.
			 */
			if (data[1] == ASUS_SPURIOUS_CODE_0XEA ||
			    data[1] == ASUS_SPURIOUS_CODE_0XEC ||
			    data[1] == ASUS_SPURIOUS_CODE_0X02 ||
			    data[1] == ASUS_SPURIOUS_CODE_0X8A ||
			    data[1] == ASUS_SPURIOUS_CODE_0X9E) {
				return -1;
			}
		}

		/*
		 * G713 and G733 send these codes on some keypresses, depending on
		 * the key pressed it can trigger a shutdown event if not caught.
		 */
		if (data[0] == 0x02 && data[1] == 0x30)
			return -1;
	}

	if (drvdata->quirks & QUIRK_ROG_CLAYMORE_II_KEYBOARD) {
		/*
		 * CLAYMORE II keyboard sends this packet when it goes to sleep
		 * this causes the whole system to go into suspend.
		 */
		if (size == 2 && data[0] == 0x02 && data[1] == 0x00)
			return -1;
	}

	/*
	 * The camera-toggle key reports its vendor usage (0x85) together with a
	 * companion state byte in the same array report, e.g. "5a 85 01" and
	 * "5a 85 10" for the two toggle positions. The 0x10 companion aliases the
	 * brightness-down vendor usage and would spuriously dim the panel, so drop
	 * the companion slots and leave only the camera usage for input mapping.
	 */
	if (drvdata->quirks & QUIRK_FILTER_CAMERA_COMPANION &&
	    report->id == FEATURE_KBD_REPORT_ID && size >= 3 && data[1] == 0x85)
		memset(&data[2], 0, size - 2);

	return 0;
}

static int asus_kbd_init(struct hid_device *hdev, u8 report_id)
{
	/*
	 * The handshake is first sent as a set_report, then retrieved
	 * from a get_report. They should be equal.
	 */
	const u8 buf[] = { report_id, 0x41, 0x53, 0x55, 0x53, 0x20, 0x54,
		     0x65, 0x63, 0x68, 0x2e, 0x49, 0x6e, 0x63, 0x2e, 0x00 };
	size_t hw_len = asus_report_len(hdev, report_id);
	size_t cmp_len;
	int ret;

	if (!hw_len)
		return -EINVAL;

	/* The handshake SET+GET must be atomic against other report writes. */
	guard(mutex)(asus_cmd_lock(hdev));

	ret = asus_kbd_set_report_locked(hdev, buf, sizeof(buf));
	if (ret < 0) {
		hid_err(hdev, "Asus handshake %02x failed to send: %d\n",
			report_id, ret);
		return ret;
	}

	u8 *readbuf __free(kfree) = kzalloc(hw_len, GFP_KERNEL);
	if (!readbuf)
		return -ENOMEM;

	ret = asus_kbd_get_report_locked(hdev, report_id, readbuf, hw_len);
	if (ret < 0) {
		hid_warn(hdev, "Asus handshake %02x failed to receive ack: %d\n",
			 report_id, ret);
	} else {
		cmp_len = min_t(size_t, sizeof(buf), hw_len);
		if (memcmp(readbuf, buf, cmp_len) != 0) {
			hid_warn(hdev, "Asus handshake %02x returned invalid response: %*ph\n",
				 report_id, (int)cmp_len, readbuf);
		}
	}

	/*
	 * Do not return error if handshake is wrong until this is
	 * verified to work for all devices.
	 */
	return 0;
}

static int asus_kbd_get_functions(struct hid_device *hdev,
				  unsigned char *kbd_func,
				  u8 report_id)
{
	const u8 buf[] = { report_id, 0x05, 0x20, 0x31, 0x00, 0x08 };
	size_t hw_len = asus_report_len(hdev, report_id);
	int ret;

	/*
	 * Function flags are at byte 6. A shorter report does not
	 * contain that byte.
	 */
	if (hw_len < 7)
		return -EINVAL;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	/* The configuration SET+GET must be atomic against other report writes. */
	scoped_guard(mutex, asus_cmd_lock(hdev)) {
		ret = asus_kbd_set_report_locked(hdev, buf, sizeof(buf));
		if (ret < 0) {
			hid_err(hdev, "Asus failed to send configuration command: %d\n", ret);
		} else {
			u8 *readbuf __free(kfree) = kzalloc(hw_len, GFP_KERNEL);
			if (!readbuf) {
				ret = -ENOMEM;
			} else {
				ret = asus_kbd_get_report_locked(hdev, report_id, readbuf, hw_len);
				if (ret < 0) {
					hid_err(hdev,
						"Asus failed to request functions: %d\n", ret);
				} else {
					*kbd_func = readbuf[6];

					/*
					 * The ROG Ally returns more capability bytes
					 * after the flags byte (e.g. 02 23 02 01 00 04
					 * 00 14 10 on a 0b05:1abe); keep the raw answer
					 * in the log for reverse-engineering.
					 */
					if (ret > 7)
						hid_dbg(hdev, "kbd functions response: %*ph\n",
							ret, readbuf);
				}
			}
		}
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	return ret;
}

static int asus_kbd_disable_oobe(struct hid_device *hdev)
{
	const u8 init[][6] = {
		{ FEATURE_KBD_REPORT_ID, 0x05, 0x20, 0x31, 0x00, 0x08 },
		{ FEATURE_KBD_REPORT_ID, 0xBA, 0xC5, 0xC4 },
		{ FEATURE_KBD_REPORT_ID, 0xD0, 0x8F, 0x01 },
		{ FEATURE_KBD_REPORT_ID, 0xD0, 0x85, 0xFF }
	};
	int ret;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, asus_cmd_lock(hdev)) {
		for (size_t i = 0; i < ARRAY_SIZE(init) && ret >= 0; i++)
			ret = asus_kbd_set_report_locked(hdev, init[i], sizeof(init[i]));
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	hid_info(hdev, "Disabled OOBE for keyboard\n");
	return 0;
}

static void asus_kbd_set_fn_lock(struct hid_device *hdev, bool enabled)
{
	const u8 buf[] = { FEATURE_KBD_REPORT_ID, 0xd0, 0x4e, !!enabled };
	int ret;

	ret = asus_kbd_set_report(hdev, buf, sizeof(buf));
	if (ret < 0)
		hid_err(hdev, "Asus failed to set fn lock: %d\n", ret);
}

static void asus_kbd_set_brightness(struct hid_device *hdev, u8 brightness)
{
	const u8 buf[] = {
		FEATURE_KBD_REPORT_ID, 0xba, 0xc5, 0xc4, brightness
	};
	int ret;

	ret = asus_kbd_set_report(hdev, buf, sizeof(buf));
	if (ret < 0)
		hid_err(hdev, "Asus failed to set keyboard backlight: %d\n", ret);
}

static void asus_kbd_wmi_fan(struct hid_device *hdev, struct hid_raw_event_data *data)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	int ret;

	ret = asus_wmi_send_event(drvdata, ASUS_FAN_CTRL_KEY_CODE);

	/*
	 * Warn if asus-wmi failed (but not if it's unavailable).
	 * Let the event reach userspace in all failure cases.
	 */
	switch (ret) {
	case -ENODEV:
		break;
	case 0:
		return;
	default:
		hid_warn(hdev, "Failed to notify asus-wmi: %d\n", ret);
		break;
	}

	/*
	 * Fallback: pass the raw event to the HID core; to avoid
	 * racing against the hid_report_raw_event() that generated
	 * this event use the same locking mechanism and wait for
	 * that function to terminate and signal the deferred execution
	 * before raising the stored event.
	 */
	down(&hdev->driver_input_lock);
	hid_report_raw_event(hdev, HID_INPUT_REPORT,
			     data->report_data, data->report_size,
			     data->report_size, 1);
	up(&hdev->driver_input_lock);
}

static void asus_kbd_backlight_set(struct asus_hid_listener *listener, int brightness)
{
	struct asus_drvdata *drvdata = container_of(listener, struct asus_drvdata, listener);
	struct asus_worker *worker = drvdata->worker;
	struct asus_work_action *action;
	unsigned long flags;

	drvdata->kbd_backlight_brightness = brightness;

	action = kzalloc_obj(struct asus_work_action, GFP_NOWAIT);
	if (!action)
		return;

	action->type = BRIGHTNESS_SET;
	action->data.brightness = brightness;
	INIT_LIST_HEAD(&action->node);

	spin_lock_irqsave(&worker->lock, flags);
	asus_worker_schedule(worker, action);
	spin_unlock_irqrestore(&worker->lock, flags);
}

static void asus_work(struct work_struct *work)
{
	struct asus_worker *worker = container_of(work, struct asus_worker, work);
	struct asus_work_action *action = NULL;
	unsigned long flags;
	int ret;

	/*
	 * Dequeue the next action, if any. Once teardown has begun .removed
	 * is set and asus_worker_stop() drains the queue: leave the queued
	 * actions alone, they are dropped instead of being executed against
	 * a device that is being removed.
	 */
	spin_lock_irqsave(&worker->lock, flags);
	if (!worker->removed && !list_empty(&worker->actions)) {
		action = list_first_entry(&worker->actions,
					  struct asus_work_action, node);
		list_del(&action->node);
	}
	spin_unlock_irqrestore(&worker->lock, flags);

	if (!action)
		return;

	/*
	 * The feature report writes below go through asus_kbd_set_report(),
	 * which takes cmd_lock per write: a write can never interleave
	 * inside a request/response exchange, and the lock is not held
	 * longer than the transfer itself.
	 */
	switch (action->type) {
	case BRIGHTNESS_SET:
		asus_kbd_set_brightness(worker->hdev, action->data.brightness);
		break;
	case FN_LOCK_SYNC:
		asus_kbd_set_fn_lock(worker->hdev, action->data.fn_lock);
		break;
	case WMI_FAN:
		asus_kbd_wmi_fan(worker->hdev, &action->data.fan_hid_data);
		break;
	case PLATFORM_PROFILE_CYCLE:
		if (!IS_REACHABLE(CONFIG_PLATFORM_PROFILE))
			break;
		ret = platform_profile_cycle();
		if (ret)
			hid_dbg(worker->hdev, "Failed to cycle the platform profile: %d\n", ret);
		break;
	default:
		hid_err(worker->hdev, "Invalid action type: %d\n", action->type);
		break;
	}

	kfree(action);

	/* Re-schedule if there are more pending actions */
	spin_lock_irqsave(&worker->lock, flags);
	if (!list_empty(&worker->actions))
		schedule_work(&worker->work);
	spin_unlock_irqrestore(&worker->lock, flags);
}

static int asus_worker_create(struct hid_device *hdev, struct asus_drvdata *drvdata)
{
	drvdata->worker = devm_kzalloc_obj(&hdev->dev, struct asus_worker);
	if (!drvdata->worker)
		return -ENOMEM;

	drvdata->worker->removed = false;
	drvdata->worker->hdev = hdev;
	INIT_LIST_HEAD(&drvdata->worker->actions);

	INIT_WORK(&drvdata->worker->work, asus_work);
	spin_lock_init(&drvdata->worker->lock);

	return 0;
}

/**
 * asus_worker_stop - quiesce the worker
 * @worker: the worker to quiesce
 *
 * Once this function returns no more actions can be queued and no instance
 * of asus_work() is running or pending.
 *
 * Callers must do this before hid_hw_stop(): actions are executed while the
 * device is fully operational, since they send raw requests to it and, in
 * the fan-key fallback path, re-inject raw reports into the HID core. After
 * hid_hw_stop() the transport is gone (usbhid_stop() frees the URBs and the
 * I/O buffers) and the input devices have been unregistered.
 *
 * The quiescing is race free because every site that queues an action holds
 * worker->lock across the .removed check, the list insertion and
 * schedule_work(): anything scheduled before .removed is set here is caught
 * by the cancel_work_sync() below, anything after it is discarded by
 * asus_worker_schedule().
 */
static void asus_worker_stop(struct asus_worker *worker)
{
	struct asus_work_action *action, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&worker->lock, flags);
	worker->removed = true;
	list_for_each_entry_safe(action, tmp, &worker->actions, node) {
		list_del(&action->node);
		kfree(action);
	}
	spin_unlock_irqrestore(&worker->lock, flags);

	cancel_work_sync(&worker->work);
}

/*
 * We don't care about any other part of the string except the version section.
 * Example strings: FGA80100.RC72LA.312_T01, FGA80100.RC71LS.318_T01
 * The bytes "5a 05 03 31 00 1a 13" and possibly more come before the version
 * string, and there may be additional bytes after the version string such as
 * "75 00 74 00 65 00" or a postfix such as "_T01"
 */
static int mcu_parse_version_string(const u8 *response, size_t response_size)
{
	const u8 *end = response + response_size;
	const u8 *p = response;
	int dots, err, version;
	char buf[4];

	dots = 0;
	while (p < end && dots < 2) {
		if (*p++ == '.')
			dots++;
	}

	if (dots != 2 || end - p < 3)
		return -EINVAL;

	memcpy(buf, p, 3);
	buf[3] = '\0';

	err = kstrtoint(buf, 10, &version);
	if (err || version < 0)
		return -EINVAL;

	return version;
}

static int mcu_request_version(struct hid_device *hdev)
{
	size_t hw_len = asus_report_len(hdev, FEATURE_KBD_REPORT_ID);
	const u8 request[] = { FEATURE_KBD_REPORT_ID, 0x05, 0x03, 0x31, 0x00, 0x20 };
	int ret;

	if (!hw_len)
		return -EINVAL;

	u8 *response __free(kfree) = kzalloc(hw_len, GFP_KERNEL);

	if (!response)
		return -ENOMEM;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	/* The version SET+GET must be atomic against other report writes. */
	scoped_guard(mutex, asus_cmd_lock(hdev)) {
		ret = asus_kbd_set_report_locked(hdev, request, sizeof(request));
		if (ret >= 0) {
			/*
			 * The ROG Ally MCU reuses the same buffer length for all
			 * feature reports, moreover attempting to read the length
			 * of FEATURE_REPORT_ID is unreliable.
			 */
			ret = hid_hw_raw_request(hdev, FEATURE_REPORT_ID, response, hw_len,
						 HID_FEATURE_REPORT, HID_REQ_GET_REPORT);
		}
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	if (ret < 0)
		return ret;

	ret = mcu_parse_version_string(response, hw_len);
	if (ret < 0) {
		pr_err("Failed to parse MCU version: %d\n", ret);
		print_hex_dump(KERN_ERR, "MCU: ", DUMP_PREFIX_NONE,
			       16, 1, response, hw_len, false);
	}

	return ret;
}

static void validate_mcu_fw_version(struct hid_device *hdev, int idProduct)
{
	int min_version, version;

	version = mcu_request_version(hdev);
	if (version < 0)
		return;

	switch (idProduct) {
	case USB_DEVICE_ID_ASUSTEK_ROG_NKEY_ALLY:
		min_version = ROG_ALLY_MIN_MCU;
		break;
	case USB_DEVICE_ID_ASUSTEK_ROG_NKEY_ALLY_X:
		min_version = ROG_ALLY_X_MIN_MCU;
		break;
	default:
		min_version = 0;
	}

	if (version < min_version) {
		hid_warn(hdev,
			"The MCU firmware version must be %d or greater to avoid issues with suspend.\n",
			min_version);
	} else {
		set_ally_mcu_hack(ASUS_WMI_ALLY_MCU_HACK_DISABLED);
		set_ally_mcu_powersave(true);
	}
}

static bool asus_has_report_id(struct hid_device *hdev, u16 report_id)
{
	if (report_id >= HID_MAX_IDS)
		return false;

	return asus_find_report(hdev, HID_INPUT_REPORT, report_id) ||
	       asus_find_report(hdev, HID_OUTPUT_REPORT, report_id) ||
	       asus_find_report(hdev, HID_FEATURE_REPORT, report_id);
}

static int asus_kbd_register_leds(struct hid_device *hdev)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct usb_interface *intf;
	struct usb_device *udev;
	unsigned char kbd_func;
	int ret;

	/* Get keyboard functions */
	ret = asus_kbd_get_functions(hdev, &kbd_func, FEATURE_KBD_REPORT_ID);
	if (ret < 0)
		return ret;

	/* Check for backlight support */
	if (!(kbd_func & SUPPORT_KBD_BACKLIGHT))
		return -ENODEV;

	if (dmi_match(DMI_PRODUCT_FAMILY, "ProArt P16")) {
		ret = asus_kbd_disable_oobe(hdev);
		if (ret < 0)
			return ret;
	}

	if ((drvdata->quirks & QUIRK_ROG_ALLY_XPAD) && hid_is_usb(hdev)) {
		intf = to_usb_interface(hdev->dev.parent);
		udev = interface_to_usbdev(intf);
		validate_mcu_fw_version(hdev,
			le16_to_cpu(udev->descriptor.idProduct));
	}

	drvdata->listener.brightness_set = asus_kbd_backlight_set;
	ret = asus_hid_register_listener(&drvdata->listener);
	if (ret < 0) {
		hid_err(hdev, "Unable to register kbd brightness listener: %d\n", ret);
		drvdata->listener.brightness_set = NULL;
	}

	return ret;
}

/*
 * [0]       REPORT_ID (same value defined in report descriptor)
 * [1]	     rest battery level. range [0..255]
 * [2]..[7]  Bluetooth hardware address (MAC address)
 * [8]       charging status
 *            = 0 : AC offline / discharging
 *            = 1 : AC online  / charging
 *            = 2 : AC online  / fully charged
 */
static int asus_parse_battery(struct asus_drvdata *drvdata, u8 *data, int size)
{
	u8 sts;
	u8 lvl;
	int val;

	lvl = data[1];
	sts = data[8];

	drvdata->battery_capacity = ((int)lvl * 100) / (int)BATTERY_LEVEL_MAX;

	switch (sts) {
	case BATTERY_STAT_CHARGING:
		val = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case BATTERY_STAT_FULL:
		val = POWER_SUPPLY_STATUS_FULL;
		break;
	case BATTERY_STAT_DISCONNECT:
	default:
		val = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	}
	drvdata->battery_stat = val;

	return 0;
}

static int asus_report_battery(struct asus_drvdata *drvdata, u8 *data, int size)
{
	/* notify only the autonomous event by device */
	if ((drvdata->battery_in_query == false) &&
			 (size == BATTERY_REPORT_SIZE))
		power_supply_changed(drvdata->battery);

	return 0;
}

static int asus_battery_query(struct asus_drvdata *drvdata)
{
	u8 *buf;
	int ret = 0;

	buf = kmalloc(BATTERY_REPORT_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	drvdata->battery_in_query = true;
	ret = hid_hw_raw_request(drvdata->hdev, BATTERY_REPORT_ID,
				buf, BATTERY_REPORT_SIZE,
				HID_INPUT_REPORT, HID_REQ_GET_REPORT);
	drvdata->battery_in_query = false;
	if (ret == BATTERY_REPORT_SIZE)
		ret = asus_parse_battery(drvdata, buf, BATTERY_REPORT_SIZE);
	else
		ret = -ENODATA;

	kfree(buf);

	return ret;
}

static enum power_supply_property asus_battery_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_MODEL_NAME,
};

#define	QUERY_MIN_INTERVAL	(60 * HZ)	/* 60[sec] */

static int asus_battery_get_property(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct asus_drvdata *drvdata = power_supply_get_drvdata(psy);
	int ret = 0;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
	case POWER_SUPPLY_PROP_CAPACITY:
		if (time_before(drvdata->battery_next_query, jiffies)) {
			drvdata->battery_next_query =
					 jiffies + QUERY_MIN_INTERVAL;
			ret = asus_battery_query(drvdata);
			if (ret)
				return ret;
		}
		if (psp == POWER_SUPPLY_PROP_STATUS)
			val->intval = drvdata->battery_stat;
		else
			val->intval = drvdata->battery_capacity;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = drvdata->hdev->name;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int asus_battery_probe(struct hid_device *hdev)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct power_supply_config pscfg = { .drv_data = drvdata };
	int ret = 0;

	drvdata->battery_capacity = 0;
	drvdata->battery_stat = POWER_SUPPLY_STATUS_UNKNOWN;
	drvdata->battery_in_query = false;

	drvdata->battery_desc.properties = asus_battery_props;
	drvdata->battery_desc.num_properties = ARRAY_SIZE(asus_battery_props);
	drvdata->battery_desc.get_property = asus_battery_get_property;
	drvdata->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	drvdata->battery_desc.use_for_apm = 0;
	drvdata->battery_desc.name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
					"asus-keyboard-%s-battery",
					strlen(hdev->uniq) ?
					hdev->uniq : dev_name(&hdev->dev));
	if (!drvdata->battery_desc.name)
		return -ENOMEM;

	drvdata->battery_next_query = jiffies;

	drvdata->battery = devm_power_supply_register(&hdev->dev,
				&(drvdata->battery_desc), &pscfg);
	if (IS_ERR(drvdata->battery)) {
		ret = PTR_ERR(drvdata->battery);
		drvdata->battery = NULL;
		hid_err(hdev, "Unable to register battery device\n");
		return ret;
	}

	power_supply_powers(drvdata->battery, &hdev->dev);

	return ret;
}

/**
 * asus_xgm_query() - Run a query command against an XG Mobile station
 * @hdev: HID device
 * @subcmd: query sub-command
 * @buf: buffer to store the answer in
 * @buf_size: size of @buf
 *
 * Windows re-sends the "ASUS Tech.Inc." unlock before every command
 * burst, so do the same.
 *
 * Return: count of data bytes received on success (a short read is still
 * a success), negative errno on failure.
 */
static int asus_xgm_query(struct hid_device *hdev, u8 subcmd,
			  u8 *buf, size_t buf_size)
{
	const u8 unlock[] = {
		FEATURE_KBD_LED_REPORT_ID2,
		'A', 'S', 'U', 'S', ' ', 'T', 'e', 'c', 'h', '.', 'I', 'n', 'c', '.'
	};
	const u8 cmd[] = { FEATURE_KBD_LED_REPORT_ID2, ASUS_XGM_CMD_QUERY, subcmd };
	int ret;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret < 0)
		return ret;

	scoped_guard(mutex, asus_cmd_lock(hdev)) {
		ret = asus_kbd_set_report_locked(hdev, unlock, sizeof(unlock));
		if (ret >= 0)
			ret = asus_kbd_set_report_locked(hdev, cmd, sizeof(cmd));
		if (ret >= 0)
			ret = asus_kbd_get_report_locked(hdev, FEATURE_KBD_LED_REPORT_ID2,
							 buf, buf_size);
	}

	hid_hw_power(hdev, PM_HINT_NORMAL);

	return ret;
}

/**
 * asus_xgm_info_assign() - Copy an identity field up to its ';'
 * terminator
 * @dst: destination buffer
 * @dst_len: size of @dst, including the trailing NUL
 * @src: start of the field inside the identity string
 * @src_len: number of bytes available at @src
 *
 * Copies up to @dst_len - 1 bytes from @src, stopping at the first ';'
 * field separator, and NUL terminates @dst. Bytes the station sent that
 * are not printable are replaced with '?': the fields end up in logs,
 * sysfs and the LED name, so control characters must not pass through.
 */
static void asus_xgm_info_assign(char *dst, size_t dst_len,
				 const char *src, size_t src_len)
{
	const char *sep = strnchr(src, src_len, ';');
	size_t n = sep ? (size_t)(sep - src) : src_len;

	if (n >= dst_len)
		n = dst_len - 1;

	for (size_t i = 0; i < n; i++)
		dst[i] = isprint((unsigned char)src[i]) ? src[i] : '?';
	dst[n] = '\0';
}

/**
 * asus_xgm_take_field() - Copy one tagged field out of the identity string
 * @dst: destination buffer
 * @dst_len: size of @dst, including the trailing NUL
 * @identity: identity string returned by the station
 * @identity_len: number of bytes available at @identity
 * @tag: field tag, including the colon
 *
 * A tag that is absent leaves @dst untouched. Tags are only recognized at
 * the start of the string or right after a ';', so a tag name occurring
 * inside an earlier field value does not match.
 */
static void asus_xgm_take_field(char *dst, size_t dst_len,
				const char *identity, size_t identity_len,
				const char *tag)
{
	size_t tag_len = strlen(tag);
	const char *p = identity;
	const char *found;

	while ((found = strnstr(p, tag, identity_len - (p - identity))) != NULL) {
		if (found == identity || found[-1] == ';') {
			size_t value_off = (found - identity) + tag_len;

			if (value_off <= identity_len)
				asus_xgm_info_assign(dst, dst_len, identity + value_off,
						     identity_len - value_off);
			return;
		}
		p = found + 1;
	}
}

/**
 * asus_xgm_get_identity() - Query the identity of an XG Mobile station
 * @hdev: HID device
 * @info: identity structure to fill in
 *
 * The identity query answers with a NUL terminated string of the form
 * "MB:<mainboard>;SN:<serial>;PRO:<model>;PNUM:<part number>;", which is
 * split into the fields of @info. The model field is mandatory: a station
 * that does not report one is treated as absent.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int asus_xgm_get_identity(struct hid_device *hdev,
				 struct asus_xgm_info *info)
{
	size_t len = asus_report_len(hdev, FEATURE_KBD_LED_REPORT_ID2);
	const char *payload;
	size_t payload_len;
	int ret;

	/* asus_xgm_init() retries with the same @info: no stale fields. */
	memset(info, 0, sizeof(*info));

	if (!len)
		return -EINVAL;

	u8 *buf __free(kfree) = kzalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = asus_xgm_query(hdev, ASUS_XGM_QUERY_IDENTITY, buf, len);
	if (ret < 0)
		return ret;

	/* Bound all parsing by the bytes actually received, not by len. */
	len = min_t(size_t, ret, len);

	if (len <= ASUS_XGM_RESP_HDR_LEN ||
	    buf[ASUS_XGM_RESP_REPORT_ID] != FEATURE_KBD_LED_REPORT_ID2 ||
	    buf[ASUS_XGM_RESP_OPCODE] != ASUS_XGM_CMD_QUERY ||
	    buf[ASUS_XGM_RESP_SUBCMD] != ASUS_XGM_QUERY_IDENTITY)
		return -ENODEV;

	payload = (const char *)buf + ASUS_XGM_RESP_PAYLOAD;
	payload_len = strnlen(payload, len - ASUS_XGM_RESP_HDR_LEN);
	if (!payload_len)
		return -ENODEV;

	asus_xgm_take_field(info->mainboard, sizeof(info->mainboard),
			    payload, payload_len, ASUS_XGM_TAG_MAINBOARD);
	asus_xgm_take_field(info->serial, sizeof(info->serial),
			    payload, payload_len, ASUS_XGM_TAG_SERIAL);
	asus_xgm_take_field(info->model, sizeof(info->model),
			    payload, payload_len, ASUS_XGM_TAG_MODEL);
	asus_xgm_take_field(info->part_number, sizeof(info->part_number),
			    payload, payload_len, ASUS_XGM_TAG_PART);

	if (!info->model[0])
		return -ENODEV;

	return 0;
}

static const char * const asus_xgm_models[] = { "GC31", "GC32", "GC33" };

/**
 * asus_xgm_is_supported_model() - Check that a station is supported
 * @info: identity of the station
 *
 * The supported families are the GC31, GC32 and GC33 stations.
 *
 * Return: true if the reported model belongs to one of the supported
 * families, false otherwise.
 */
static bool asus_xgm_is_supported_model(const struct asus_xgm_info *info)
{
	for (size_t i = 0; i < ARRAY_SIZE(asus_xgm_models); i++)
		if (strncmp(info->model, asus_xgm_models[i],
			    strlen(asus_xgm_models[i])) == 0)
			return true;

	return false;
}

/**
 * asus_xgm_tlv_str() - Extract a "tag, length, data" field
 * @dst: destination buffer
 * @dst_len: size of @dst, including the trailing NUL
 * @buf: answer of a version query
 * @len: size of @buf
 * @tag: three-character tag to look for
 *
 * Return: 0 on success, -ENOENT if @tag is missing or its data does not
 * fit in @dst.
 */
static int asus_xgm_tlv_str(char *dst, size_t dst_len, const u8 *buf,
			    size_t len, const char *tag)
{
	const u8 *p = buf + ASUS_XGM_RESP_PAYLOAD;
	const u8 *end = buf + len;
	u8 n;

	/*
	 * The payload starts with a binary prefix and then the fields.
	 * The station pads between fields with 0xff, so the tag is sought
	 * at every byte rather than walked as a packed list. A match whose
	 * length is invalid (e.g. inside the binary prefix) is skipped, not
	 * treated as the field being absent.
	 */
	while (end - p >= ASUS_XGM_TLV_HDR_LEN) {
		if (!memcmp(p, tag, ASUS_XGM_TLV_TAG_LEN)) {
			n = p[ASUS_XGM_TLV_TAG_LEN];

			if (n < dst_len && end - (p + ASUS_XGM_TLV_HDR_LEN) >= n) {
				/* Same single-line guarantee as asus_xgm_info_assign(). */
				for (u8 i = 0; i < n; i++)
					dst[i] = isprint(p[ASUS_XGM_TLV_HDR_LEN + i]) ?
						 p[ASUS_XGM_TLV_HDR_LEN + i] : '?';
				dst[n] = '\0';
				return 0;
			}
		}

		p++;
	}

	return -ENOENT;
}

/**
 * asus_xgm_get_version() - Query the firmware version of a station
 * @hdev: HID device
 * @info: identity structure whose generation and firmware_version fields
 * get filled in
 *
 * Return: 0 on success, negative errno on failure.
 */
static int asus_xgm_get_version(struct hid_device *hdev,
				struct asus_xgm_info *info)
{
	size_t len = asus_report_len(hdev, FEATURE_KBD_LED_REPORT_ID2);
	int ret;

	if (!len)
		return -EINVAL;

	u8 *buf __free(kfree) = kzalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = asus_xgm_query(hdev, ASUS_XGM_QUERY_VERSION, buf, len);
	if (ret < 0)
		return ret;

	/* Bound all parsing by the bytes actually received, not by len. */
	len = min_t(size_t, ret, len);

	if (len <= ASUS_XGM_RESP_HDR_LEN ||
	    buf[ASUS_XGM_RESP_REPORT_ID] != FEATURE_KBD_LED_REPORT_ID2 ||
	    buf[ASUS_XGM_RESP_OPCODE] != ASUS_XGM_CMD_QUERY ||
	    buf[ASUS_XGM_RESP_SUBCMD] != ASUS_XGM_QUERY_VERSION)
		return -ENODEV;

	asus_xgm_tlv_str(info->generation, sizeof(info->generation),
			 buf, len, ASUS_XGM_TAG_GENERATION);
	asus_xgm_tlv_str(info->firmware_version, sizeof(info->firmware_version),
			 buf, len, ASUS_XGM_TAG_FIRMWARE);

	/*
	 * The IDs are stored high byte first. On a captured GC33Y the
	 * payload begins 10 de 27 17 21 fb 10 43: NVIDIA 0x10de, device
	 * 0x2717, 0x21fb and ASUS 0x1043.
	 */
	if (len < ASUS_XGM_RESP_PAYLOAD + ASUS_XGM_PCI_ID_LEN)
		return -ENODATA;

	for (int i = 0; i < ASUS_XGM_PCI_ID_COUNT; i++)
		info->pci_id[i] = get_unaligned_be16(buf + ASUS_XGM_RESP_PAYLOAD +
						     i * sizeof(u16));

	return 0;
}

/**
 * asus_xgm_drvdata() - Get the drvdata behind an XG Mobile attribute
 * @dev: HID device the attribute is attached to
 *
 * Return: the asus_drvdata of @dev.
 */
static struct asus_drvdata *asus_xgm_drvdata(struct device *dev)
{
	return hid_get_drvdata(to_hid_device(dev));
}

static ssize_t xgm_model_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", asus_xgm_drvdata(dev)->xgm_info->model);
}
static DEVICE_ATTR_RO(xgm_model);

static ssize_t xgm_serial_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", asus_xgm_drvdata(dev)->xgm_info->serial);
}
static DEVICE_ATTR_RO(xgm_serial);

static ssize_t xgm_mainboard_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", asus_xgm_drvdata(dev)->xgm_info->mainboard);
}
static DEVICE_ATTR_RO(xgm_mainboard);

static ssize_t xgm_part_number_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", asus_xgm_drvdata(dev)->xgm_info->part_number);
}
static DEVICE_ATTR_RO(xgm_part_number);

static ssize_t xgm_firmware_version_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", asus_xgm_drvdata(dev)->xgm_info->firmware_version);
}
static DEVICE_ATTR_RO(xgm_firmware_version);

static ssize_t xgm_generation_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", asus_xgm_drvdata(dev)->xgm_info->generation);
}
static DEVICE_ATTR_RO(xgm_generation);

static struct attribute *asus_xgm_attrs[] = {
	&dev_attr_xgm_model.attr,
	&dev_attr_xgm_serial.attr,
	&dev_attr_xgm_mainboard.attr,
	&dev_attr_xgm_part_number.attr,
	&dev_attr_xgm_firmware_version.attr,
	&dev_attr_xgm_generation.attr,
	NULL
};

static const struct attribute_group asus_xgm_attr_group = {
	.attrs = asus_xgm_attrs,
};

static int asus_xgm_led_set(struct led_classdev *led_cdev, enum led_brightness value)
{
	const u8 buf[] = { FEATURE_KBD_LED_REPORT_ID2, 0xC5, (value) ? 0x50 : 0x00 };
	struct asus_xgm_led *xgm = container_of(led_cdev, struct asus_xgm_led, cdev);
	int ret;

	ret = asus_kbd_set_report(xgm->hdev, buf, sizeof(buf));
	if (ret < 0) {
		hid_err(xgm->hdev, "Unable to set XG mobile led state: %d\n", ret);
		return ret;
	} else if (ret != (int)asus_report_len(xgm->hdev, FEATURE_KBD_LED_REPORT_ID2)) {
		hid_err(xgm->hdev, "Unexpected partial transfer to XG mobile: %d\n", ret);
		return -EIO;
	}

	return 0;
}

static int asus_input_configured(struct hid_device *hdev, struct hid_input *hi)
{
	struct input_dev *input = hi->input;
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);

	/* T100CHI uses MULTI_INPUT, bind the touchpad to the mouse hid_input */
	if (drvdata->quirks & QUIRK_T100CHI &&
	    hi->report->id != T100CHI_MOUSE_REPORT_ID)
		return 0;

	/* Handle MULTI_INPUT on E1239T mouse/touchpad USB interface */
	if (drvdata->tp && (drvdata->quirks & QUIRK_MEDION_E1239T)) {
		switch (hi->report->id) {
		case E1239T_TP_TOGGLE_REPORT_ID:
			input_set_capability(input, EV_KEY, KEY_F21);
			input->name = "Asus Touchpad Keys";
			drvdata->tp_kbd_input = input;
			return 0;
		case INPUT_REPORT_ID:
			break; /* Touchpad report, handled below */
		default:
			return 0; /* Ignore other reports */
		}
	}

	if (drvdata->tp) {
		int ret;

		input_set_abs_params(input, ABS_MT_POSITION_X, 0,
				     drvdata->tp->max_x, 0, 0);
		input_set_abs_params(input, ABS_MT_POSITION_Y, 0,
				     drvdata->tp->max_y, 0, 0);
		input_abs_set_res(input, ABS_MT_POSITION_X, drvdata->tp->res_x);
		input_abs_set_res(input, ABS_MT_POSITION_Y, drvdata->tp->res_y);

		if (drvdata->tp->contact_size >= 5) {
			input_set_abs_params(input, ABS_TOOL_WIDTH, 0,
					     MAX_TOUCH_MAJOR, 0, 0);
			input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0,
					     MAX_TOUCH_MAJOR, 0, 0);
			input_set_abs_params(input, ABS_MT_PRESSURE, 0,
					      MAX_PRESSURE, 0, 0);
		}

		__set_bit(BTN_LEFT, input->keybit);
		__set_bit(INPUT_PROP_BUTTONPAD, input->propbit);

		ret = input_mt_init_slots(input, drvdata->tp->max_contacts,
					  INPUT_MT_POINTER);

		if (ret) {
			hid_err(hdev, "Asus input mt init slots failed: %d\n", ret);
			return ret;
		}
	}

	drvdata->input = input;

	if ((drvdata->quirks & QUIRK_HID_FN_LOCK) &&
	    (asus_kbd_fn_lock_set(drvdata, true)))
		hid_warn(hdev, "Error while setting FN lock to ON\n");

	return 0;
}

#define asus_map_key_clear(c)	hid_map_usage_clear(hi, usage, bit, \
						    max, EV_KEY, (c))

/*
 * Generate one switch arm per key. This keeps every case on its own line,
 * which is what checkpatch.pl requires (no trailing statements) and what
 * modern kernel style expects; a new key is a single ASUS_MAP_KEY() entry.
 */
#define ASUS_MAP_KEY(usage_id, key) \
	case usage_id: \
		asus_map_key_clear(key); \
		break
static int asus_input_mapping(struct hid_device *hdev,
		struct hid_input *hi, struct hid_field *field,
		struct hid_usage *usage, unsigned long **bit,
		int *max)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);

	if (drvdata->quirks & QUIRK_SKIP_INPUT_MAPPING) {
		/* Don't map anything from the HID report.
		 * We do it all manually in asus_input_configured
		 */
		return -1;
	}

	/*
	 * The Ally X gamepad is exposed through the dedicated input device
	 * registered by ally_x_setup_input() and fed from raw_event(). Don't
	 * let hid-input build a second, generic gamepad from the same report.
	 */
	if ((drvdata->quirks & QUIRK_ROG_ALLY_XPAD) &&
	    field->report->id == HID_ALLY_X_INPUT_REPORT &&
	    ally_get_endpoint_address(hdev) == HID_ALLY_X_INTF_IN)
		return -1;

	/*
	 * Ignore a bunch of bogus collections in the T100CHI descriptor.
	 * This avoids a bunch of non-functional hid_input devices getting
	 * created because of the T100CHI using HID_QUIRK_MULTI_INPUT.
	 */
	if ((drvdata->quirks & (QUIRK_T100CHI | QUIRK_T90CHI)) &&
	    (field->application == (HID_UP_GENDESK | 0x0080) ||
	     field->application == HID_GD_MOUSE ||
	     usage->hid == (HID_UP_GENDEVCTRLS | 0x0024) ||
	     usage->hid == (HID_UP_GENDEVCTRLS | 0x0025) ||
	     usage->hid == (HID_UP_GENDEVCTRLS | 0x0026)))
		return -1;

	/* ASUS-specific keyboard hotkeys and led backlight */
	if ((usage->hid & HID_USAGE_PAGE) == HID_UP_ASUSVENDOR) {
		switch (usage->hid & HID_USAGE) {
		ASUS_MAP_KEY(0x10, KEY_BRIGHTNESSDOWN);
		ASUS_MAP_KEY(0x20, KEY_BRIGHTNESSUP);
		ASUS_MAP_KEY(0x35, KEY_DISPLAY_OFF);
		ASUS_MAP_KEY(0x6c, KEY_SLEEP);
		ASUS_MAP_KEY(0x7c, KEY_MICMUTE);
		ASUS_MAP_KEY(0x82, KEY_CAMERA);
		ASUS_MAP_KEY(0x85, KEY_CAMERA);
		ASUS_MAP_KEY(0x86, KEY_PROG1); /* MyASUS key */
		ASUS_MAP_KEY(0x88, KEY_RFKILL);
		ASUS_MAP_KEY(0xb5, KEY_CALC);
		ASUS_MAP_KEY(0xc4, KEY_KBDILLUMUP);
		ASUS_MAP_KEY(0xc5, KEY_KBDILLUMDOWN);
		ASUS_MAP_KEY(0xc7, KEY_KBDILLUMTOGGLE);
		ASUS_MAP_KEY(0x4e, KEY_FN_ESC);
		ASUS_MAP_KEY(0x7e, KEY_EMOJI_PICKER);

		ASUS_MAP_KEY(0x8b, KEY_PROG1); /* ProArt Creator Hub key */
		ASUS_MAP_KEY(0x5f, KEY_PROG2); /* S-shaped programmable key */
		ASUS_MAP_KEY(0x6b, KEY_F21); /* ASUS touchpad toggle */
		ASUS_MAP_KEY(0x38, KEY_PROG1); /* ROG key */
		ASUS_MAP_KEY(0x93, KEY_PROG1); /* ROG Ally X AC button */
		ASUS_MAP_KEY(0xba, KEY_PROG2); /* Fn+C ASUS Splendid */
		ASUS_MAP_KEY(0x5c, KEY_PROG3); /* Fn+Space Power4Gear */
		ASUS_MAP_KEY(0x99, KEY_PROG4); /* Fn+F5 "fan" symbol */
		ASUS_MAP_KEY(0xae, KEY_PROG4); /* Fn+F5 "fan" symbol */
		ASUS_MAP_KEY(0x92, KEY_CALC); /* Fn+Ret "Calc" symbol */
		ASUS_MAP_KEY(0xb2, KEY_PROG2); /* Fn+Left previous aura */
		ASUS_MAP_KEY(0xb3, KEY_PROG3); /* Fn+Left next aura */
		ASUS_MAP_KEY(0x6a, KEY_F13); /* Screenpad toggle */
		ASUS_MAP_KEY(0x4b, KEY_F14); /* Arrows/Pg-Up/Dn toggle */
		/* Keep unique: the Zenbook Duo keyboard also pairs with other laptops */
		ASUS_MAP_KEY(0x9c, KEY_F19); /* Screen swap */
		ASUS_MAP_KEY(0xa5, KEY_F15); /* ROG Ally left back */
		ASUS_MAP_KEY(0xa6, KEY_F16); /* ROG Ally QAM button */
		ASUS_MAP_KEY(0xa7, KEY_F17); /* ROG Ally ROG long-press */
		ASUS_MAP_KEY(0xa8, KEY_F18); /* ROG Ally ROG long-press-release */

		default:
			/* ASUS lazily declares 256 usages, ignore the rest,
			 * as some make the keyboard appear as a pointer device. */
			return -1;
		}

		set_bit(EV_REP, hi->input->evbit);
		return 1;
	}

	if ((usage->hid & HID_USAGE_PAGE) == HID_UP_MSVENDOR) {
		switch (usage->hid & HID_USAGE) {
		ASUS_MAP_KEY(0xff01, BTN_1);
		ASUS_MAP_KEY(0xff02, BTN_2);
		ASUS_MAP_KEY(0xff03, BTN_3);
		ASUS_MAP_KEY(0xff04, BTN_4);
		ASUS_MAP_KEY(0xff05, BTN_5);
		ASUS_MAP_KEY(0xff06, BTN_6);
		ASUS_MAP_KEY(0xff07, BTN_7);
		ASUS_MAP_KEY(0xff08, BTN_8);
		ASUS_MAP_KEY(0xff09, BTN_9);
		ASUS_MAP_KEY(0xff0a, BTN_A);
		ASUS_MAP_KEY(0xff0b, BTN_B);
		ASUS_MAP_KEY(0x00f1, KEY_WLAN);
		ASUS_MAP_KEY(0x00f2, KEY_BRIGHTNESSDOWN);
		ASUS_MAP_KEY(0x00f3, KEY_BRIGHTNESSUP);
		ASUS_MAP_KEY(0x00f4, KEY_DISPLAY_OFF);
		ASUS_MAP_KEY(0x00f7, KEY_CAMERA);
		ASUS_MAP_KEY(0x00f8, KEY_PROG1);
		default:
			return 0;
		}

		set_bit(EV_REP, hi->input->evbit);
		return 1;
	}

	if (drvdata->quirks & QUIRK_NO_CONSUMER_USAGES &&
		(usage->hid & HID_USAGE_PAGE) == HID_UP_CONSUMER) {
		switch (usage->hid & HID_USAGE) {
		case 0xe2: /* Mute */
		case 0xe9: /* Volume up */
		case 0xea: /* Volume down */
		case 0x6f: /* Display brightness increment */
		case 0x70: /* Display brightness decrement */
			return 0;
		default:
			/* Ignore dummy Consumer usages which make the
			 * keyboard incorrectly appear as a pointer device.
			 */
			return -1;
		}
	}

	/*
	 * The mute button is broken and only sends press events, we
	 * deal with this in our raw_event handler, so do not map it.
	 */
	if ((drvdata->quirks & QUIRK_MEDION_E1239T) &&
	    usage->hid == (HID_UP_CONSUMER | 0xe2)) {
		input_set_capability(hi->input, EV_KEY, KEY_MUTE);
		return -1;
	}

	return 0;
}

static int asus_start_multitouch(struct hid_device *hdev)
{
	int ret;
	static const unsigned char buf[] = {
		FEATURE_REPORT_ID, 0x00, 0x03, 0x01, 0x00
	};

	u8 *dmabuf __free(kfree) = kmemdup(buf, sizeof(buf), GFP_KERNEL);
	if (!dmabuf) {
		ret = -ENOMEM;
		hid_err(hdev, "Asus failed to alloc dma buf: %d\n", ret);
		return ret;
	}

	scoped_guard(mutex, asus_cmd_lock(hdev))
		ret = hid_hw_raw_request(hdev, dmabuf[0], dmabuf, sizeof(buf),
					 HID_FEATURE_REPORT, HID_REQ_SET_REPORT);

	if (ret != sizeof(buf)) {
		hid_err(hdev, "Asus failed to start multitouch: %d\n", ret);
		return ret;
	}

	return 0;
}

/*
 * Initialize the reports of the device.
 *
 * Failures are intentionally not fatal: asus_kbd_init() tolerates a wrong
 * handshake until this is verified to work for all devices, so a failure
 * is only reported and the initialization of the remaining reports is
 * still attempted.
 */
static void asus_initialize_reports(struct hid_device *hdev)
{
	int ret;

	for (int r = 0; r < ARRAY_SIZE(asus_report_id_init); r++) {
		if (asus_has_report_id(hdev, asus_report_id_init[r])) {
			ret = asus_kbd_init(hdev, asus_report_id_init[r]);
			if (ret < 0)
				hid_warn(hdev, "Failed to initialize 0x%x: %d.\n",
					 asus_report_id_init[r], ret);
		}
	}
}

static int asus_xgm_init(struct hid_device *hdev, struct asus_drvdata *drvdata)
{
	struct asus_xgm_info *info;
	const char *name;
	int attempt, ret;

	info = devm_kzalloc(&hdev->dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	/*
	 * The station reports its identity through the query protocol: the
	 * reported model decides whether the LED interface is registered.
	 * One missed transfer used to leave that LED unregistered, so try
	 * three times and wait a second between attempts.
	 */
	for (attempt = 0; attempt < 3; attempt++) {
		ret = asus_xgm_get_identity(hdev, info);
		if (!ret)
			break;
		if (attempt < 2)
			ssleep(1);
	}
	if (ret < 0) {
		hid_warn(hdev, "Failed to query XG Mobile identity: %d\n", ret);
		return 0;
	}

	hid_info(hdev, "XG Mobile: model %s, serial %s\n",
		 info->model, info->serial);

	if (!asus_xgm_is_supported_model(info)) {
		hid_warn(hdev, "Unsupported XG Mobile model %s\n", info->model);
		return 0;
	}

	drvdata->xgm_info = info;

	ret = asus_xgm_get_version(hdev, info);
	if (ret < 0)
		hid_warn(hdev, "Failed to query XG Mobile version: %d\n", ret);
	else
		hid_info(hdev, "XG Mobile: firmware %s, generation %s\n",
			 info->firmware_version, info->generation);

	asus_wmi_egpu_set_vendor(info->pci_id[ASUS_XGM_PCI_VENDOR]);

	/*
	 * The attribute group is not devm-managed: a creation failure is
	 * fatal and unwound through asus_xgm_init_err, while on the unbind
	 * path the removal is gated on xgm_info exactly like the creation.
	 */
	ret = sysfs_create_group(&hdev->dev.kobj, &asus_xgm_attr_group);
	if (ret) {
		hid_err(hdev, "Failed to create XG Mobile attributes: %d\n", ret);
		goto asus_xgm_init_err;
	}

	drvdata->xgm_led = devm_kzalloc_obj(&hdev->dev, *drvdata->xgm_led);
	if (!drvdata->xgm_led) {
		ret = -ENOMEM;
		goto asus_xgm_init_err;
	}

	name = devm_kasprintf(&hdev->dev, GFP_KERNEL, "asus:xgm-%s:led",
			      strlen(hdev->uniq) ? hdev->uniq : dev_name(&hdev->dev));

	if (name == NULL) {
		ret = -ENOMEM;
		goto asus_xgm_init_err;
	}

	drvdata->xgm_led->hdev = hdev;
	drvdata->xgm_led->cdev.name = name;
	drvdata->xgm_led->cdev.brightness = 1;
	drvdata->xgm_led->cdev.max_brightness = 1;
	drvdata->xgm_led->cdev.brightness_set_blocking = asus_xgm_led_set;
	drvdata->xgm_led->cdev.flags = LED_CORE_SUSPENDRESUME;

	/* LED state is arbitrary on boot, set a default */
	ret = asus_xgm_led_set(&drvdata->xgm_led->cdev, drvdata->xgm_led->cdev.brightness);
	if (ret) {
		hid_err(hdev, "Asus failed to set xgm led: %d\n", ret);
		goto asus_xgm_init_err;
	}

	ret = devm_led_classdev_register(&hdev->dev, &drvdata->xgm_led->cdev);
	if (ret) {
		hid_err(hdev, "Asus failed to register xgm led: %d\n", ret);
		goto asus_xgm_init_err;
	}

	return 0;
asus_xgm_init_err:
	asus_wmi_egpu_set_vendor(0);
	/* Safe no-op when sysfs_create_group() itself failed. */
	sysfs_remove_group(&hdev->dev.kobj, &asus_xgm_attr_group);
	drvdata->xgm_info = NULL;
	drvdata->xgm_led = NULL;
	return ret;
}

static int __maybe_unused asus_resume(struct hid_device *hdev)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_intf *intf;

	/*
	 * If we have a backlight listener registered, restore the previous state,
	 * in case of error do not fail: most models restore the backlight
	 * automatically, and the error is non-fatal.
	 */
	if (drvdata->listener.brightness_set)
		asus_kbd_backlight_set(&drvdata->listener, drvdata->kbd_backlight_brightness);

	/*
	 * Published with rcu_assign_pointer() after the fields are set. The
	 * RCU read-side lock keeps @intf alive even if the resume races with
	 * the teardown in asus_remove(): a work that got quiesced in the
	 * meantime is disabled and schedule_delayed_work() just drops it.
	 */
	rcu_read_lock();
	intf = rcu_dereference(drvdata->ally);
	if (intf) {
		schedule_delayed_work(&intf->resume_work, msecs_to_jiffies(500));
		/* Suspend quiesced force feedback: accept rumble again. */
		if (ally_get_endpoint_address(hdev) == HID_ALLY_X_INTF_IN) {
			scoped_guard(spinlock_irqsave, &intf->ff.lock)
				intf->ff.live = true;
		}
	}
	rcu_read_unlock();

	return 0;
}

static int __maybe_unused asus_suspend(struct hid_device *hdev, pm_message_t msg)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_intf *intf;

	if (drvdata->quirks & QUIRK_ROG_ALLY_XPAD) {
		rcu_read_lock();
		intf = rcu_dereference(drvdata->ally);
		if (intf && ally_get_endpoint_address(hdev) == HID_ALLY_X_INTF_IN)
			ally_ff_quiesce(intf);
		rcu_read_unlock();
	}

	return 0;
}

static int __maybe_unused asus_reset_resume(struct hid_device *hdev)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_intf *intf;
	int ret;

	if (!drvdata->tp)
		asus_initialize_reports(hdev);

	if (drvdata->tp)
		return asus_start_multitouch(hdev);

	if (drvdata->quirks & QUIRK_ROG_ALLY_XPAD) {
		/*
		 * The reset resume sleeps in the raw request it sends to the
		 * device, so an RCU read-side section cannot span the call; the
		 * callee re-reads drvdata->ally under the read lock wherever it
		 * must dereference the interface. The resume work is armed here
		 * under the read lock, which keeps the interface alive for the
		 * dereference; a work quiesced in the meantime is disabled and
		 * the schedule just drops it.
		 */
		ret = hid_asus_ally_reset_resume(hdev, drvdata);
		if (ret) {
			hid_err(hdev, "Failed to resume ROG Ally HID extensions: %d\n", ret);
			return ret;
		}

		rcu_read_lock();
		intf = rcu_dereference(drvdata->ally);
		if (intf)
			schedule_delayed_work(&intf->resume_work, 0);
		rcu_read_unlock();
	}

	return 0;
}

static int asus_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct hid_report_enum *rep_enum;
	struct asus_drvdata *drvdata;
	struct ally_intf *ally;
	struct hid_report *rep;
	bool is_vendor = false;
	unsigned int connect_mask;
	int ret;

	drvdata = devm_kzalloc_obj(&hdev->dev, *drvdata);
	if (drvdata == NULL)
		return -ENOMEM;

	mutex_init(&drvdata->cmd_lock);

	hid_set_drvdata(hdev, drvdata);

	drvdata->quirks = id->driver_data;

	/*
	 * T90CHI's keyboard dock returns same ID values as T100CHI's dock.
	 * Thus, identify T90CHI dock with product name string.
	 */
	if (strstr(hdev->name, "T90CHI")) {
		drvdata->quirks &= ~QUIRK_T100CHI;
		drvdata->quirks |= QUIRK_T90CHI;
	}

	if (drvdata->quirks & QUIRK_IS_MULTITOUCH)
		drvdata->tp = &asus_i2c_tp;

	if ((drvdata->quirks & QUIRK_T100_KEYBOARD) && hid_is_usb(hdev)) {
		struct usb_interface *intf = to_usb_interface(hdev->dev.parent);

		if (intf->altsetting->desc.bInterfaceNumber == T100_TPAD_INTF) {
			drvdata->quirks = QUIRK_SKIP_INPUT_MAPPING;
			/*
			 * The T100HA uses the same USB-ids as the T100TAF and
			 * the T200TA uses the same USB-ids as the T100TA, while
			 * both have different max x/y values as the T100TA[F].
			 */
			if (dmi_match(DMI_PRODUCT_NAME, "T100HAN"))
				drvdata->tp = &asus_t100ha_tp;
			else if (dmi_match(DMI_PRODUCT_NAME, "T200TA"))
				drvdata->tp = &asus_t200ta_tp;
			else
				drvdata->tp = &asus_t100ta_tp;
		}
	}

	if (drvdata->quirks & QUIRK_T100CHI) {
		/*
		 * All functionality is on a single HID interface and for
		 * userspace the touchpad must be a separate input_dev.
		 */
		hdev->quirks |= HID_QUIRK_MULTI_INPUT;
		drvdata->tp = &asus_t100chi_tp;
	}

	if ((drvdata->quirks & QUIRK_MEDION_E1239T) && hid_is_usb(hdev)) {
		struct usb_host_interface *alt =
			to_usb_interface(hdev->dev.parent)->altsetting;

		if (alt->desc.bInterfaceNumber == MEDION_E1239T_TPAD_INTF) {
			/* For separate input-devs for tp and tp toggle key */
			hdev->quirks |= HID_QUIRK_MULTI_INPUT;
			drvdata->quirks |= QUIRK_SKIP_INPUT_MAPPING;
			drvdata->tp = &medion_e1239t_tp;
		}
	}

	if (drvdata->quirks & QUIRK_NO_INIT_REPORTS)
		hdev->quirks |= HID_QUIRK_NO_INIT_REPORTS;

	drvdata->hdev = hdev;

	if (drvdata->quirks & (QUIRK_T100CHI | QUIRK_T90CHI)) {
		ret = asus_battery_probe(hdev);
		if (ret) {
			hid_err(hdev,
			    "Asus hid battery_probe failed: %d\n", ret);
			return ret;
		}
	}

	ret = hid_parse(hdev);
	if (ret) {
		hid_err(hdev, "Asus hid parse failed: %d\n", ret);
		return ret;
	}

	/* Check for vendor for RGB init and handle generic devices properly. */
	rep_enum = &hdev->report_enum[HID_INPUT_REPORT];
	list_for_each_entry(rep, &rep_enum->report_list, list) {
		if ((rep->application & HID_USAGE_PAGE) == HID_UP_ASUSVENDOR)
			is_vendor = true;
	}

	ret = asus_worker_create(hdev, drvdata);
	if (ret) {
		hid_warn(hdev, "Failed to initialize worker: %d\n", ret);
		return ret;
	}

	/*
	 * The Zenbook Duo hotkey interface only has vendor collections, which
	 * hid-input does not bind to on its own.
	 */
	connect_mask = HID_CONNECT_DEFAULT;
	if ((drvdata->quirks & QUIRK_ZENBOOK_DUO_KEYBOARD) && is_vendor)
		connect_mask |= HID_CONNECT_HIDINPUT_FORCE;

	ret = hid_hw_start(hdev, connect_mask);
	if (ret) {
		asus_worker_stop(drvdata->worker);
		hid_err(hdev, "Asus hw start failed: %d\n", ret);
		return ret;
	}

	if (!drvdata->tp)
		asus_initialize_reports(hdev);

	if (asus_has_report_id(hdev, FEATURE_KBD_REPORT_ID) &&
	    ((hdev->product == USB_DEVICE_ID_ASUSTEK_XGM_2022) ||
	     (hdev->product == USB_DEVICE_ID_ASUSTEK_XGM_2023))) {
		ret = asus_xgm_init(hdev, drvdata);
		if (ret) {
			hid_err(hdev, "Failed to initialize xg mobile: %d\n", ret);
			goto err_stop_hw;
		}
	}

	/* Laptops keyboard backlight is always FEATURE_KBD_REPORT_ID */
	if (is_vendor && (drvdata->quirks & QUIRK_USE_KBD_BACKLIGHT) &&
	    (asus_has_report_id(hdev, FEATURE_KBD_REPORT_ID)) &&
		(asus_kbd_register_leds(hdev)))
		hid_warn(hdev, "Failed to initialize backlight.\n");

	if (drvdata->quirks & QUIRK_ROG_ALLY_XPAD) {
		ally = hid_asus_ally_probe(hdev);
		if (IS_ERR(ally))
			hid_err(hdev, "Failed to initialize ROG Ally HID extensions: %ld\n",
				PTR_ERR(ally));
		else
			/* Readers take this with rcu_dereference(). */
			rcu_assign_pointer(drvdata->ally, ally);
	}

	/*
	 * For ROG and Zenbook Duo keyboards, skip rename for consistency and
	 * ->input check as some devices do not have inputs.
	 */
	if (drvdata->quirks & (QUIRK_ROG_NKEY_KEYBOARD | QUIRK_ZENBOOK_DUO_KEYBOARD))
		return 0;

	/*
	 * Check that input registration succeeded. Checking that
	 * HID_CLAIMED_INPUT is set prevents a UAF when all input devices
	 * were freed during registration due to no usages being mapped,
	 * leaving drvdata->input pointing to freed memory.
	 */
	if (drvdata->input && (hdev->claimed & HID_CLAIMED_INPUT)) {
		if (drvdata->tp)
			drvdata->input->name = "Asus TouchPad";
		else
			drvdata->input->name = "Asus Keyboard";

		if (drvdata->tp) {
			ret = asus_start_multitouch(hdev);
			if (ret)
				goto err_stop_hw;
		}
	}

	return 0;
err_stop_hw:
	if (drvdata->listener.brightness_set)
		asus_hid_unregister_listener(&drvdata->listener);

	if (drvdata->xgm_info) {
		asus_wmi_egpu_set_vendor(0);
		sysfs_remove_group(&hdev->dev.kobj, &asus_xgm_attr_group);
	}

	if (drvdata->xgm_led)
		devm_led_classdev_unregister(&hdev->dev, &drvdata->xgm_led->cdev);

	if (drvdata->quirks & QUIRK_ROG_ALLY_XPAD) {
		ally = hid_asus_ally_terminate(drvdata);
		asus_worker_stop(drvdata->worker);
		hid_hw_stop(hdev);
		ally_free(ally);
		return ret;
	}

	asus_worker_stop(drvdata->worker);
	hid_hw_stop(hdev);
	return ret;
}

static void asus_remove(struct hid_device *hdev)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_intf *ally;

	if (drvdata->listener.brightness_set)
		asus_hid_unregister_listener(&drvdata->listener);

	if (drvdata->xgm_info) {
		asus_wmi_egpu_set_vendor(0);
		sysfs_remove_group(&hdev->dev.kobj, &asus_xgm_attr_group);
	}

	if (drvdata->xgm_led)
		devm_led_classdev_unregister(&hdev->dev, &drvdata->xgm_led->cdev);

	if (drvdata->quirks & QUIRK_ROG_ALLY_XPAD) {
		ally = hid_asus_ally_terminate(drvdata);
		asus_worker_stop(drvdata->worker);
		hid_hw_stop(hdev);
		ally_free(ally);
		return;
	}

	asus_worker_stop(drvdata->worker);
	hid_hw_stop(hdev);
}

static const __u8 asus_g752_fixed_rdesc[] = {
        0x19, 0x00,			/*   Usage Minimum (0x00)       */
        0x2A, 0xFF, 0x00,		/*   Usage Maximum (0xFF)       */
};

static const __u8 *asus_report_fixup(struct hid_device *hdev, __u8 *rdesc,
		unsigned int *rsize)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);

	if (drvdata->quirks & QUIRK_FIX_NOTEBOOK_REPORT &&
			*rsize >= 56 && rdesc[54] == 0x25 && rdesc[55] == 0x65) {
		hid_info(hdev, "Fixing up Asus notebook report descriptor\n");
		rdesc[55] = 0xdd;
	}
	/* For the T100TA/T200TA keyboard dock */
	if (drvdata->quirks & QUIRK_T100_KEYBOARD &&
		 (*rsize == 76 || *rsize == 101) &&
		 rdesc[73] == 0x81 && rdesc[74] == 0x01) {
		hid_info(hdev, "Fixing up Asus T100 keyb report descriptor\n");
		rdesc[74] &= ~HID_MAIN_ITEM_CONSTANT;
	}
	/* For the T100CHI/T90CHI keyboard dock and Zenbook Duo keyboards */
	if (drvdata->quirks & (QUIRK_T100CHI | QUIRK_T90CHI | QUIRK_ZENBOOK_DUO_KEYBOARD)) {
		u16 rsize_orig = 0, offs = 0;
		u16 new_rsize;

		if (drvdata->quirks & QUIRK_T100CHI) {
			rsize_orig = 403;
			offs = 388;
		} else if (drvdata->quirks & QUIRK_T90CHI) {
			rsize_orig = 306;
			offs = 291;
		} else if (drvdata->quirks & QUIRK_ZENBOOK_DUO_KEYBOARD) {
			if (hid_is_usb(hdev)) {
				rsize_orig = 90;
				offs = 66;
			} else { /* Bluetooth */
				rsize_orig = 257;
				offs = 176;
			}
		}

		/*
		 * Change Usage (76h) to Usage Minimum (00h), Usage Maximum
		 * (FFh) and clear the flags in the Input() byte, shifting
		 * the rest of the descriptor by the 2 bytes that adds. Drop
		 * the bogus 0 bytes some descriptors end with first, but
		 * never the Input() item that follows the usage.
		 */
		if (*rsize == rsize_orig &&
			rdesc[offs] == 0x09 && rdesc[offs + 1] == 0x76) {
			__u8 *new_rdesc;

			new_rsize = rsize_orig;
			while (new_rsize > offs + 14 && rdesc[new_rsize - 1] == 0)
				--new_rsize;

			new_rdesc = devm_kzalloc(&hdev->dev, new_rsize + 2,
						 GFP_KERNEL);
			if (!new_rdesc)
				return rdesc;

			hid_info(hdev, "Fixing up %s keyb report descriptor\n",
				drvdata->quirks & QUIRK_T100CHI ? "T100CHI" :
				drvdata->quirks & QUIRK_T90CHI ? "T90CHI" :
				"Zenbook Duo");

			memcpy(new_rdesc, rdesc, new_rsize);
			*rsize = new_rsize + 2;
			rdesc = new_rdesc;

			memmove(rdesc + offs + 4, rdesc + offs + 2,
				new_rsize - (offs + 2));
			rdesc[offs] = 0x19;
			rdesc[offs + 1] = 0x00;
			rdesc[offs + 2] = 0x29;
			rdesc[offs + 3] = 0xff;
			rdesc[offs + 14] = 0x00;
		}
	}

	if (drvdata->quirks & QUIRK_G752_KEYBOARD &&
		 *rsize == 75 && rdesc[61] == 0x15 && rdesc[62] == 0x00) {
		/* report is missing usage minimum and maximum */
		__u8 *new_rdesc;
		size_t new_size = *rsize + sizeof(asus_g752_fixed_rdesc);

		new_rdesc = devm_kzalloc(&hdev->dev, new_size, GFP_KERNEL);
		if (new_rdesc == NULL)
			return rdesc;

		hid_info(hdev, "Fixing up Asus G752 keyb report descriptor\n");
		/* copy the valid part */
		memcpy(new_rdesc, rdesc, 61);
		/* insert missing part */
		memcpy(new_rdesc + 61, asus_g752_fixed_rdesc, sizeof(asus_g752_fixed_rdesc));
		/* copy remaining data */
		memcpy(new_rdesc + 61 + sizeof(asus_g752_fixed_rdesc), rdesc + 61, *rsize - 61);

		*rsize = new_size;
		rdesc = new_rdesc;
	}

	if (drvdata->quirks & QUIRK_ROG_NKEY_KEYBOARD &&
			*rsize == 331 && rdesc[190] == 0x85 && rdesc[191] == 0x5a &&
			rdesc[204] == 0x95 && rdesc[205] == 0x05) {
		hid_info(hdev, "Fixing up Asus N-KEY keyb report descriptor\n");
		rdesc[205] = 0x01;
	}

	/* match many more n-key devices */
	if (drvdata->quirks & QUIRK_ROG_NKEY_KEYBOARD && *rsize > 15) {
		for (int i = 0; i < *rsize - 15; i++) {
			/* offset to the count from 0x5a report part always 14 */
			if (rdesc[i] == 0x85 && rdesc[i + 1] == 0x5a &&
			    rdesc[i + 14] == 0x95 && rdesc[i + 15] == 0x05) {
				hid_info(hdev, "Fixing up Asus N-Key report descriptor\n");
				rdesc[i + 15] = 0x01;
				break;
			}
		}
	}

	return rdesc;
}

static const struct hid_device_id asus_devices[] = {
	{ HID_I2C_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_I2C_KEYBOARD), I2C_KEYBOARD_QUIRKS},
	{ HID_I2C_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_I2C_ZENBOOK_KEYBOARD),
	  I2C_KEYBOARD_QUIRKS | QUIRK_FILTER_CAMERA_COMPANION },
	{ HID_I2C_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_I2C_TOUCHPAD), I2C_TOUCHPAD_QUIRKS },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_ROG_KEYBOARD1), QUIRK_USE_KBD_BACKLIGHT },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_ROG_KEYBOARD2), QUIRK_USE_KBD_BACKLIGHT },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_ROG_KEYBOARD3), QUIRK_G752_KEYBOARD },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_FX503VD_KEYBOARD),
	  QUIRK_USE_KBD_BACKLIGHT },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_GL553VW_KEYBOARD),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ROG_NKEY_KEYBOARD },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ROG_NKEY_KEYBOARD),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ROG_NKEY_KEYBOARD },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ROG_NKEY_KEYBOARD2),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ROG_NKEY_KEYBOARD | QUIRK_HID_FN_LOCK },
	{ HID_I2C_DEVICE(USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ROG_NKEY_KEYBOARD2),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ROG_NKEY_KEYBOARD | QUIRK_HID_FN_LOCK },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ROG_Z13_LIGHTBAR),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ROG_NKEY_KEYBOARD },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ROG_NKEY_ALLY),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ROG_NKEY_KEYBOARD | QUIRK_ROG_ALLY_XPAD},
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ROG_NKEY_ALLY_X),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ROG_NKEY_KEYBOARD | QUIRK_ROG_ALLY_XPAD },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_XGM_2022),
	},
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_XGM_2023),
	},
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ROG_CLAYMORE_II_KEYBOARD),
	  QUIRK_ROG_CLAYMORE_II_KEYBOARD },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_T100TA_KEYBOARD),
	  QUIRK_T100_KEYBOARD | QUIRK_NO_CONSUMER_USAGES },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_T100TAF_KEYBOARD),
	  QUIRK_T100_KEYBOARD | QUIRK_NO_CONSUMER_USAGES },
	{ HID_USB_DEVICE(USB_VENDOR_ID_CHICONY, USB_DEVICE_ID_ASUS_AK1D) },
	{ HID_USB_DEVICE(USB_VENDOR_ID_TURBOX, USB_DEVICE_ID_ASUS_MD_5110) },
	{ HID_USB_DEVICE(USB_VENDOR_ID_JESS, USB_DEVICE_ID_ASUS_MD_5112) },
	{ HID_BLUETOOTH_DEVICE(USB_VENDOR_ID_ASUSTEK,
		USB_DEVICE_ID_ASUSTEK_T100CHI_KEYBOARD), QUIRK_T100CHI },
	{ HID_USB_DEVICE(USB_VENDOR_ID_ITE, USB_DEVICE_ID_ITE_MEDION_E1239T),
		QUIRK_MEDION_E1239T },
	/*
	 * Zenbook Duo detachable keyboards. The touchpad shows up as a
	 * separate HID device with the same IDs, over USB and Bluetooth:
	 * bind to the HID_GROUP_GENERIC group only, like the ROG Z13 Folio
	 * below, so that hid-multitouch keeps handling it.
	 */
	{ HID_DEVICE(BUS_USB, HID_GROUP_GENERIC, USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ZENBOOK_DUO_UX8406MA_KEYBOARD),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ZENBOOK_DUO_KEYBOARD },
	{ HID_DEVICE(BUS_BLUETOOTH, HID_GROUP_GENERIC, USB_VENDOR_ID_ASUSTEK,
	    BT_DEVICE_ID_ASUSTEK_ZENBOOK_DUO_UX8406MA_KEYBOARD),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ZENBOOK_DUO_KEYBOARD },
	{ HID_DEVICE(BUS_USB, HID_GROUP_GENERIC, USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ZENBOOK_DUO_UX8406CA_KEYBOARD),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ZENBOOK_DUO_KEYBOARD },
	{ HID_DEVICE(BUS_BLUETOOTH, HID_GROUP_GENERIC, USB_VENDOR_ID_ASUSTEK,
	    BT_DEVICE_ID_ASUSTEK_ZENBOOK_DUO_UX8406CA_KEYBOARD),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ZENBOOK_DUO_KEYBOARD },
	{ HID_DEVICE(BUS_USB, HID_GROUP_GENERIC, USB_VENDOR_ID_ASUSTEK,
	    USB_DEVICE_ID_ASUSTEK_ZENBOOK_DUO_UX8407AA_KEYBOARD),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ZENBOOK_DUO_KEYBOARD },
	{ HID_DEVICE(BUS_BLUETOOTH, HID_GROUP_GENERIC, USB_VENDOR_ID_ASUSTEK,
	    BT_DEVICE_ID_ASUSTEK_ZENBOOK_DUO_UX8407AA_KEYBOARD),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ZENBOOK_DUO_KEYBOARD },
	/*
	 * Note bind to the HID_GROUP_GENERIC group, so that we only bind to the keyboard
	 * part, while letting hid-multitouch.c handle the touchpad.
	 */
	{ HID_DEVICE(BUS_USB, HID_GROUP_GENERIC,
		USB_VENDOR_ID_ASUSTEK, USB_DEVICE_ID_ASUSTEK_ROG_Z13_FOLIO),
	  QUIRK_USE_KBD_BACKLIGHT | QUIRK_ROG_NKEY_KEYBOARD },
	{ HID_DEVICE(BUS_USB, HID_GROUP_GENERIC,
		USB_VENDOR_ID_ASUSTEK, USB_DEVICE_ID_ASUSTEK_T101HA_KEYBOARD) },
	{ HID_DEVICE(BUS_USB, HID_GROUP_GENERIC,
		USB_VENDOR_ID_ASUSTEK, USB_DEVICE_ID_ASUSTEK_T302CHI_KEYBOARD) },
	{ }
};
MODULE_DEVICE_TABLE(hid, asus_devices);

static struct hid_driver asus_driver = {
	.name			= "asus",
	.id_table		= asus_devices,
	.report_fixup		= asus_report_fixup,
	.probe                  = asus_probe,
	.remove			= asus_remove,
	.input_mapping          = asus_input_mapping,
	.input_configured       = asus_input_configured,
	.suspend		= pm_ptr(asus_suspend),
	.reset_resume           = pm_ptr(asus_reset_resume),
	.resume			= pm_ptr(asus_resume),
	.event			= asus_event,
	.raw_event		= asus_raw_event
};
module_hid_driver(asus_driver);

MODULE_IMPORT_NS("ASUS_WMI");
MODULE_LICENSE("GPL");
