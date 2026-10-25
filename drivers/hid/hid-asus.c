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
#include <linux/ctype.h>
#include <linux/device.h>
#include <linux/dmi.h>
#include <linux/hid.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/x86/asus-wmi.h>
#include <linux/types.h>
#include <linux/input/mt.h>
#include <linux/usb.h> /* For to_usb_interface for T100 touchpad intf check */
#include <linux/power_supply.h>
#include <linux/stddef.h>
#include <linux/sysfs.h>
#include <linux/leds.h>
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

/* XG Mobile station protocol on report 0x5E */
#define ASUS_XGM_CMD_QUERY 0xce
#define ASUS_XGM_QUERY_IDENTITY 0x01
#define ASUS_XGM_QUERY_VERSION 0x03
#define ASUS_XGM_INFO_LEN 32

#define ROG_ALLY_X_MIN_MCU 313
#define ROG_ALLY_MIN_MCU 319

#define HID_ALLY_INTF_KEYBOARD_IN 0x81
#define HID_ALLY_INTF_CFG_IN 0x83
#define HID_ALLY_X_INTF_IN 0x87

#define HID_ALLY_GET_REPORT_ID 0x0D
#define HID_ALLY_SET_REPORT_ID 0x5A
#define HID_ALLY_FEATURE_CODE_PAGE 0xD1

#define HID_ALLY_X_INPUT_REPORT_SIZE 16
#define HID_ALLY_X_INPUT_REPORT 0x0B

#define HID_ALLY_READY_MAX_TRIES 6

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
	u8 gpu_id[4];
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

/* Button identifiers for the turbo attribute system */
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

/* Names for the button directories in sysfs */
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

/*
 * Button turbo parameters structure
 * Each button can have:
 * - turbo: Turbo press interval in multiples of 50ms (0 = disabled, 1-20 = 50ms-1000ms)
 * - toggle: Toggle interval (0 = disabled)
 */
struct ally_btn_turbo_params {
	u8 turbo;
	u8 toggle;
} __packed;

#define ALLY_TURBO_PERIOD_MIN 0
#define ALLY_TURBO_PERIOD_MAX 20
#define ALLY_TOGGLE_PERIOD_MIN 0
#define ALLY_TOGGLE_PERIOD_MAX 255

/* Collection of all button turbo settings */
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

/* Button remap attribute structure */
struct button_remap_attr {
	struct device_attribute dev_attr;
	enum ally_button_id button_id;
	bool is_macro;
	/*
	 * The attributes are created while hid_asus_ally_probe() is still
	 * running, before asus_probe() publishes drvdata->rog_ally: carry
	 * the pointer like the turbo entries do, so the callbacks work
	 * from the moment the files exist.
	 */
	struct ally_handheld *ally;
};

#define to_button_remap_attr(x) container_of(x, struct button_remap_attr, dev_attr)

struct ally_btn_sysfs_entry {
	struct attribute_group group;
	struct attribute *attrs[8]; /* turbo + ranges + remap + macro + remap_index + NULL */
	/*
	 * The entries are created while hid_asus_ally_probe() is still running,
	 * before asus_probe() publishes drvdata->rog_ally: carrying the shared
	 * state pointer here avoids dereferencing that not-yet-assigned field.
	 */
	struct ally_handheld *ally;
	struct ally_config *cfg;
	struct hid_device *hdev;
	enum ally_button_id btn;
	struct device_attribute attr_turbo_period;
	struct device_attribute attr_toggle_period;
	struct button_remap_attr *remap_attr;
	struct button_remap_attr *macro_attr;
	struct device_attribute attr_remap_index;
};

enum ally_gamepad_mode_index {
	ALLY_GAMEPAD_MODE_GAMEPAD = 0x01,
	ALLY_GAMEPAD_MODE_KEYBOARD = 0x02,
};

/* Button pair indexes for mapping commands */
enum btn_pair_index {
	BTN_PAIR_DPAD_UPDOWN    = 0x01,
	BTN_PAIR_DPAD_LEFTRIGHT = 0x02,
	BTN_PAIR_STICK_LR       = 0x03,
	BTN_PAIR_BUMPER_LR      = 0x04,
	BTN_PAIR_AB             = 0x05,
	BTN_PAIR_XY             = 0x06,
	BTN_PAIR_VIEW_MENU      = 0x07,
	BTN_PAIR_M1M2           = 0x08,
	BTN_PAIR_TRIGGER_LR     = 0x09,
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

/* Store button mapping per gamepad mode */
struct ally_button_mapping {
	struct button_pair_map button_pairs[9]; /* 9 button pairs */
};

struct ally_config {
	/* Must be locked if the data is being changed */
	struct mutex config_mutex;
	bool initialized;

	/* Device capabilities flags */
	bool is_ally_x;
	bool xbox_controller_support;
	bool user_cal_support;
	bool turbo_support;
	bool resp_curve_support;
	bool dir_to_btn_support;
	bool gyro_support;
	bool anti_deadzone_support;

	/* Current settings */
	bool xbox_controller_enabled;
	u8 gamepad_mode;
	u8 left_deadzone;
	u8 left_outer_threshold;
	u8 right_deadzone;
	u8 right_outer_threshold;
	u8 left_anti_deadzone;
	u8 right_anti_deadzone;
	u8 left_trigger_min;
	u8 left_trigger_max;
	u8 right_trigger_min;
	u8 right_trigger_max;

	/* Vibration settings */
	u8 vibration_intensity_left;
	u8 vibration_intensity_right;

	struct ally_turbo_config turbo;
	struct ally_btn_sysfs_entry *button_entries;
	/* Button mappings of the current gamepad mode */
	struct ally_button_mapping button_mappings;

	struct ally_joystick_resp_curve left_curve;
	struct ally_joystick_resp_curve right_curve;
};

/*
 * The Ally configuration is allocated when the controller first appears and
 * is released only on module removal: the embedded controller can disappear
 * and re-enumerate at any time (it powers off during suspend when powersave
 * is enabled), and on re-probe the driver must re-apply the recorded
 * configuration instead of factory defaults.
 */
static struct ally_config *ally_config;

/* XInput force-feedback report (output report 0x0d, gamepad interface) */
struct ff_data {
	u8 enable;
	u8 magnitude_left;
	u8 magnitude_right;
	u8 magnitude_strong;
	u8 magnitude_weak;
	u8 pulse_sustain_10ms;
	u8 pulse_release_10ms;
	u8 loop_count;
} __packed;

struct ff_report {
	u8 report_id;
	struct ff_data ff;
} __packed;

struct ally_handheld {
	/* All read/write to IN interfaces must lock */
	struct mutex intf_mutex;
	/*
	 * USB device of the connected controller, held with a reference:
	 * at most one ROG Ally can exist, so probes from any other USB
	 * device are rejected to protect the shared state.
	 */
	struct usb_device *udev;
	struct hid_device *cfg_hdev;

	struct input_dev *ally_x_input;
	struct hid_device *ally_x_hdev;
	/*
	 * Probe reservations: set under ally_data_lock when a probe takes
	 * a role on, cleared when that probe publishes its pointer or
	 * fails, so a concurrent second probe of the same role is rejected
	 * instead of racing the first one through its sleeping
	 * initialization (or its check-to-publication window, for the
	 * keyboard role).
	 */
	bool cfg_probe_in_progress;
	bool ally_x_probe_in_progress;
	bool keyboard_probe_in_progress;

	struct ff_report ff_packet;
	struct work_struct ff_work;
	/* Serializes ff_packet and update_ff between play_effect and ff_work */
	spinlock_t ff_lock;
	bool ff_work_initialized;
	bool update_ff;

	struct hid_device *keyboard_hdev;
	struct input_dev *keyboard_input;

	u8 cad_sequence_state;
	unsigned long cad_last_event_time;

	struct delayed_work resume_work;

	struct ally_config *config;
};

struct asus_drvdata {
	unsigned long quirks;
	struct hid_device *hdev;
	struct input_dev *input;
	struct input_dev *tp_kbd_input;
	struct asus_worker *worker;
	unsigned int kbd_backlight_brightness;
	struct ally_handheld *rog_ally;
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

/* XInput rumble magnitudes use the hardware's 0..100 intensity range. */
#define ALLY_FF_MAX_INTENSITY 100

static const char *const ally_gamepad_mode_text[] = {
	"gamepad", "desktop"
};

static const u8 ally_gamepad_mode[] = {
	ALLY_GAMEPAD_MODE_GAMEPAD,
	ALLY_GAMEPAD_MODE_KEYBOARD
};

static const u8 ALLY_FORCE_FEEDBACK_OFF[] = {
	0x0D, 0x0F, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0xEB
};

static_assert(sizeof(struct ff_report) == sizeof(ALLY_FORCE_FEEDBACK_OFF));

/*
 * The ROG Ally device presents multiple USB interfaces (keyboard, mouse, gamepad,
 * and custom configuration interface) that bind to the same module. Since only
 * one ROG Ally device can be connected at a time, we use a single global static
 * ally_handheld structure to share state across these separate HID interfaces.
 */
static void ally_resume_work_fn(struct work_struct *work);
static void ally_x_ff_work_fn(struct work_struct *work);

/*
 * Changes to ally_drvdata must lock: the raw_event callbacks, which may
 * run in atomic (URB completion) context, also take this lock, so it must
 * be a spinlock.
 */
static DEFINE_SPINLOCK(ally_data_lock);
static struct ally_handheld ally_drvdata = {
	.intf_mutex = __MUTEX_INITIALIZER(ally_drvdata.intf_mutex),
	/*
	 * Initialised statically so it is always safe to cancel, whichever
	 * of the interfaces probed or failed to probe.
	 */
	.resume_work = __DELAYED_WORK_INITIALIZER(ally_drvdata.resume_work,
						  ally_resume_work_fn, 0),
	/*
	 * Initialised statically for the same reason as resume_work: remove()
	 * drains the work whichever of the interfaces probed or failed to
	 * probe, so it must be safe to cancel unconditionally.
	 */
	.ff_work = __WORK_INITIALIZER(ally_drvdata.ff_work, ally_x_ff_work_fn),
	.ff_lock = __SPIN_LOCK_UNLOCKED(ally_drvdata.ff_lock),
};

/*
 * Drop the recorded USB device if no Ally interface is bound anymore and
 * none is initializing either: probe failures never run remove(), so
 * without this cleanup a failed probe would leave a stale record behind
 * and the driver would then reject the real controller when it
 * reconnects. A probe whose role is reserved still needs the record.
 */
static void ally_put_udev_if_orphaned(void)
{
	struct usb_device *udev;
	unsigned long flags;

	spin_lock_irqsave(&ally_data_lock, flags);
	if (!ally_drvdata.udev || ally_drvdata.keyboard_hdev ||
	    ally_drvdata.cfg_hdev || ally_drvdata.ally_x_hdev ||
	    ally_drvdata.cfg_probe_in_progress ||
	    ally_drvdata.ally_x_probe_in_progress ||
	    ally_drvdata.keyboard_probe_in_progress) {
		spin_unlock_irqrestore(&ally_data_lock, flags);
		return;
	}

	udev = ally_drvdata.udev;
	ally_drvdata.udev = NULL;
	spin_unlock_irqrestore(&ally_data_lock, flags);

	usb_put_dev(udev);
}

/*
 * Release the role reservation taken by hid_asus_ally_probe(): a failed
 * probe must free the role again, or every later probe of that role
 * would be rejected. A successful probe releases it when it publishes
 * its pointer.
 */
static void ally_probe_release_role(int ep)
{
	unsigned long flags;

	spin_lock_irqsave(&ally_data_lock, flags);
	if (ep == HID_ALLY_INTF_CFG_IN)
		ally_drvdata.cfg_probe_in_progress = false;
	else if (ep == HID_ALLY_X_INTF_IN)
		ally_drvdata.ally_x_probe_in_progress = false;
	else if (ep == HID_ALLY_INTF_KEYBOARD_IN)
		ally_drvdata.keyboard_probe_in_progress = false;
	spin_unlock_irqrestore(&ally_data_lock, flags);
}

/**
 * asus_find_report() - Find a report of the given type by its ID
 * @hdev: HID device
 * @type: report type (HID_INPUT_REPORT, HID_OUTPUT_REPORT or
 * HID_FEATURE_REPORT)
 * @report_id: report ID to look for
 *
 * Return: the report with the given ID, or NULL if the device does not
 * declare such a report
 */
static struct hid_report *asus_find_report(struct hid_device *hdev,
					   unsigned int type, u8 report_id)
{
	struct hid_report *report;

	list_for_each_entry(report, &hdev->report_enum[type].report_list, list) {
		if (report->id == report_id)
			return report;
	}

	return NULL;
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
 * does not declare the report
 */
static size_t asus_report_len(struct hid_device *hdev, u8 report_id)
{
	struct hid_report *report;

	report = asus_find_report(hdev, HID_FEATURE_REPORT, report_id);

	return report ? hid_report_len(report) : 0;
}

static const u8 asus_report_id_init[] = {
	FEATURE_KBD_REPORT_ID,
	FEATURE_KBD_LED_REPORT_ID1,
	FEATURE_KBD_LED_REPORT_ID2
};

static inline int ally_dev_set_report(struct hid_device *hdev, const u8 *buf, size_t len)
{
	u8 *dmabuf __free(kfree) = kmemdup(buf, len, GFP_KERNEL);
	if (!dmabuf)
		return -ENOMEM;

	return hid_hw_raw_request(hdev, buf[0], dmabuf, len,
					HID_FEATURE_REPORT, HID_REQ_SET_REPORT);
}

static inline int ally_dev_get_report(struct hid_device *hdev, u8 *out, size_t len)
{
	return hid_hw_raw_request(hdev, HID_ALLY_GET_REPORT_ID, out, len,
		HID_FEATURE_REPORT, HID_REQ_GET_REPORT);
}

static void ally_resume_work_fn(struct work_struct *work)
{
	struct ally_handheld *ally = container_of(work, struct ally_handheld,
						  resume_work.work);
	struct input_dev *keyboard_input, *x_input;
	unsigned long flags;

	/*
	 * Snapshot the very pointers that get dereferenced under the lock
	 * protecting them, and take a reference on each input_dev: probe
	 * sets keyboard_hdev even when the interface exposes no input_dev,
	 * removal clears the two fields one after the other, and the input
	 * devices are freed with their own interface.
	 */
	spin_lock_irqsave(&ally_data_lock, flags);
	keyboard_input = input_get_device(ally->keyboard_input);
	x_input = input_get_device(ally->ally_x_input);
	spin_unlock_irqrestore(&ally_data_lock, flags);

	/*
	 * Force release all vendor buttons to prevent "stuck" ghosting on
	 * resume (workaround for Ally X USB re-probing during suspend/resume).
	 */
	if (keyboard_input) {
		input_report_key(keyboard_input, KEY_F16, 0);
		input_report_key(keyboard_input, KEY_F17, 0);
		input_report_key(keyboard_input, KEY_F18, 0);
		input_report_key(keyboard_input, KEY_F19, 0);
		input_report_key(keyboard_input, KEY_F20, 0);
		input_report_key(keyboard_input, KEY_PROG1, 0);
		input_sync(keyboard_input);
		input_put_device(keyboard_input);
	}

	if (x_input) {
		input_report_key(x_input, KEY_F16, 0);
		input_report_key(x_input, KEY_F17, 0);
		input_report_key(x_input, KEY_F18, 0);
		input_report_key(x_input, KEY_PROG1, 0);
		input_sync(x_input);
		input_put_device(x_input);
	}
}

/**
 * handle_ctrl_alt_del() - detect a left button long press
 * @ally: ally handheld structure holding the sequence state
 * @data: raw report buffer, rewritten in place when the sequence matches
 * @size: length of @data in bytes
 *
 * The Ally left button emits a sequence of ctrl+alt+del events. Capture that
 * and emit only a single code for that single event.
 *
 * Return: true iff the event has been managed
 */
static bool handle_ctrl_alt_del(struct ally_handheld *ally, u8 *data, int size)
{
	bool time_is_past = time_after(jiffies, ally->cad_last_event_time + msecs_to_jiffies(100));

	if (size < 16 || data[0] != 0x01)
		return false;

	if (ally->cad_sequence_state > 0 && time_is_past)
		ally->cad_sequence_state = 0;

	ally->cad_last_event_time = jiffies;

	switch (ally->cad_sequence_state) {
	case 0:
		if (data[1] == 0x01 && data[2] == 0x00 && data[3] == 0x00) {
			ally->cad_sequence_state = 1;
			data[1] = 0x00;
			return true;
		}
		break;
	case 1:
		if (data[1] == 0x05 && data[2] == 0x00 && data[3] == 0x00) {
			ally->cad_sequence_state = 2;
			data[1] = 0x00;
			return true;
		}
		break;
	case 2:
		if (data[1] == 0x05 && data[2] == 0x00 && data[3] == 0x4c) {
			ally->cad_sequence_state = 3;
			data[1] = 0x00;
			data[3] = 0x6F; /* F20 */
			return true;
		}
		break;
	case 3:
		if (data[1] == 0x04 && data[2] == 0x00 && data[3] == 0x4c) {
			ally->cad_sequence_state = 4;
			data[1] = 0x00;
			data[3] = 0x00;
			return true;
		}
		break;
	case 4:
		if (data[1] == 0x00 && data[2] == 0x00 && data[3] == 0x4c) {
			ally->cad_sequence_state = 5;
			data[3] = 0x00;
			return true;
		}
		break;
	}
	ally->cad_sequence_state = 0;
	return false;
}

static bool handle_ally_event(struct hid_device *hdev, struct ally_handheld *ally,
			      u8 *data, int size)
{
	struct input_dev *keyboard_input;
	unsigned long flags;
	int keycode = 0;

	if (size < 2)
		return false;

	if (data[0] == 0x5A) {
		switch (data[1]) {
		case 0x38:
			keycode = KEY_F19;
			break;
		case 0xA6:
			keycode = KEY_F16;
			break;
		case 0xA7:
			keycode = KEY_F17;
			break;
		case 0xA8:
			keycode = KEY_F18;
			break;
		default:
			return false;
		}

		/*
		 * Take a reference on the input_dev before dropping the lock:
		 * the keyboard interface can be unbound concurrently, and its
		 * input_dev is freed with it.
		 */
		spin_lock_irqsave(&ally_data_lock, flags);
		keyboard_input = input_get_device(ally->keyboard_input);
		spin_unlock_irqrestore(&ally_data_lock, flags);

		if (!keyboard_input)
			return false;

		input_report_key(keyboard_input, keycode, 1);
		input_sync(keyboard_input);
		input_report_key(keyboard_input, keycode, 0);
		input_sync(keyboard_input);
		input_put_device(keyboard_input);
		return true;
	}
	return false;
}

/**
 * ally_gamepad_send_packet() - Send a raw packet to the gamepad device
 * @ally: ally handheld structure
 * @hdev: HID device
 * @buf: buffer containing the packet data
 * @len: length of data to send
 *
 * Return: count of data transferred, negative if error
 */
static int ally_gamepad_send_packet(struct ally_handheld *ally,
				    struct hid_device *hdev, const u8 *buf, size_t len)
{
	guard(mutex)(&ally->intf_mutex);
	return ally_dev_set_report(hdev, buf, len);
}

/**
 * ally_gamepad_send_receive_packet() - Send a packet and receive the response
 * @ally: ally handheld structure
 * @hdev: HID device
 * @buf: buffer containing the packet data to send and receive response in
 * @len: length of buffer
 *
 * Return: count of data transferred, negative if error
 */
static int ally_gamepad_send_receive_packet(struct ally_handheld *ally,
					    struct hid_device *hdev,
					    u8 *buf, size_t len)
{
	int ret;

	scoped_guard(mutex, &ally->intf_mutex) {
		ret = ally_dev_set_report(hdev, buf, len);
		if (ret >= 0) {
			memset(buf, 0, len);
			ret = ally_dev_get_report(hdev, buf, len);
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
 * allocation failure or if the payload would not fit in the report
 */
static u8 *ally_alloc_cmd(struct hid_device *hdev, u8 cmd, const u8 *payload,
			  u8 payload_size, size_t *size)
{
	size_t hw_len = asus_report_len(hdev, HID_ALLY_SET_REPORT_ID);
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

	hidbuf[0] = HID_ALLY_SET_REPORT_ID;
	hidbuf[1] = HID_ALLY_FEATURE_CODE_PAGE;
	hidbuf[2] = cmd;
	hidbuf[3] = payload_size;

	if (payload_size > 0 && payload)
		memcpy(&hidbuf[4], payload, payload_size);

	*size = hw_len;

	return hidbuf;
}

/**
 * ally_check_capability() - Check if a specific capability is supported
 * @hdev: HID device
 * @ally: ally handheld structure
 * @check_cmd: capability command code to query
 *
 * Return: true if the capability is supported, false otherwise
 */
static bool ally_check_capability(struct hid_device *hdev, struct ally_handheld *ally,
				  enum ally_command_codes check_cmd)
{
	u8 payload[] = { 0x00 };
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, check_cmd, payload,
					       sizeof(payload), &buf_len);
	if (!buf) {
		hid_err(hdev, "Failed to allocate buffer for capability check.\n");
		return false;
	}

	ret = ally_gamepad_send_receive_packet(ally, hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to check capability 0x%02x: %d\n", check_cmd, ret);
		return false;
	}

	return buf[1] == HID_ALLY_FEATURE_CODE_PAGE && buf[2] == check_cmd &&
	       buf[4] == 0x01;
}

static int ally_detect_capabilities(struct hid_device *hdev, struct ally_handheld *ally,
				    struct ally_config *cfg)
{
	if (!hdev || !cfg || !ally)
		return -EINVAL;

	scoped_guard(mutex, &cfg->config_mutex) {
		cfg->is_ally_x = (hdev->product == USB_DEVICE_ID_ASUSTEK_ROG_NKEY_ALLY_X);

		cfg->xbox_controller_support =
			ally_check_capability(hdev, ally, CMD_CHECK_XBOX_SUPPORT);
		cfg->user_cal_support =
			ally_check_capability(hdev, ally, CMD_CHECK_USER_CAL_SUPPORT);
		cfg->turbo_support =
			ally_check_capability(hdev, ally, CMD_CHECK_TURBO_SUPPORT);
		cfg->resp_curve_support =
			ally_check_capability(hdev, ally, CMD_CHECK_RESP_CURVE_SUPPORT);
		cfg->dir_to_btn_support =
			ally_check_capability(hdev, ally, CMD_CHECK_DIR_TO_BTN_SUPPORT);
		cfg->gyro_support =
			ally_check_capability(hdev, ally, CMD_CHECK_GYRO_TO_JOYSTICK);
		cfg->anti_deadzone_support =
			ally_check_capability(hdev, ally, CMD_CHECK_ANTI_DEADZONE);
	}

	return 0;
}

static int ally_set_xbox_controller(struct hid_device *hdev,
				    struct ally_handheld *ally,
				    struct ally_config *cfg, bool enabled)
{
	u8 payload[] = { enabled ? 0x01 : 0x00 };
	size_t buf_len;
	int ret;

	if (!cfg || !cfg->xbox_controller_support)
		return -EOPNOTSUPP;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_XBOX_CONTROLLER,
					       payload, sizeof(payload), &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(ally, hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set Xbox controller mode: %d\n", ret);
		return ret;
	}

	cfg->xbox_controller_enabled = enabled;
	return 0;
}

/**
 * ally_get_config() - Get the configuration of the Ally device
 * @ally: ally handheld structure
 *
 * Fetch the configuration published by hid_asus_ally_probe() under
 * ally_data_lock: the pointer is also cleared by hid_asus_ally_remove(),
 * so reading it without the lock would race with interface removal.
 *
 * The returned configuration outlives the sysfs callbacks using it: it is
 * allocated once on the ally probe path and released only on module
 * removal, when every sysfs attribute referencing it is gone.
 *
 * Return: the ally config, or NULL if no configuration is published
 */
static struct ally_config *ally_get_config(struct ally_handheld *ally)
{
	struct ally_config *cfg;
	unsigned long flags;

	spin_lock_irqsave(&ally_data_lock, flags);
	cfg = ally->config;
	spin_unlock_irqrestore(&ally_data_lock, flags);

	return cfg;
}

static ssize_t xbox_controller_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->xbox_controller_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%d\n", cfg->xbox_controller_enabled ? 1 : 0);
}

static ssize_t xbox_controller_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;
	bool enabled;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtobool(buf, &enabled);
	if (ret)
		return ret;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->xbox_controller_support)
		return -EOPNOTSUPP;

	ret = ally_set_xbox_controller(hdev, ally, cfg, enabled);
	if (ret < 0)
		return ret;

	sysfs_notify(&dev->kobj, NULL, "xbox_controller");

	return count;
}

static DEVICE_ATTR_RW(xbox_controller);

/**
 * ally_set_gamepad_mode() - Set the gamepad operating mode
 * @ally: ally handheld structure
 * @hdev: HID device
 * @mode: gamepad mode to set
 *
 * Return: 0 on success, negative errno on failure
 */
static int ally_set_gamepad_mode(struct ally_handheld *ally, struct hid_device *hdev, u8 mode)
{
	u8 payload[] = { mode };
	size_t buf_len;
	int ret;

	if (mode < ALLY_GAMEPAD_MODE_GAMEPAD ||
	    mode > ALLY_GAMEPAD_MODE_KEYBOARD) {
		hid_err(hdev, "Invalid gamepad mode: %u\n", mode);
		return -EINVAL;
	}

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_GAMEPAD_MODE,
					       payload, sizeof(payload), &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(ally, hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set gamepad mode: %d\n", ret);
		return ret;
	}

	return 0;
}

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
	{ BTN_TYPE_KB, 0x0E, "KEY_GRAVE" }, // backtick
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
	{ BTN_TYPE_KB, 0x4E, "KEY_MINUS" }, // hyphen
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

static const size_t keymap_len = ARRAY_SIZE(ally_btn_codes);

static const struct btn_code_map *find_button_by_name(const char *name);

static void ally_set_default_gamepad_mapping(struct ally_button_mapping *map)
{
	int i;

	/* Set all pair indexes and initialize to NONE */
	for (i = 0; i < 9; i++) {
		map->button_pairs[i].pair_index = i + 1;
		map->button_pairs[i].first.remap =
			find_button_by_name("NONE");
		map->button_pairs[i].first.macro =
			find_button_by_name("NONE");
		map->button_pairs[i].second.remap =
			find_button_by_name("NONE");
		map->button_pairs[i].second.macro =
			find_button_by_name("NONE");
	}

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
	int i;

	/* Set all pair indexes and initialize to NONE */
	for (i = 0; i < 9; i++) {
		map->button_pairs[i].pair_index = i + 1;
		map->button_pairs[i].first.remap =
			find_button_by_name("NONE");
		map->button_pairs[i].first.macro =
			find_button_by_name("NONE");
		map->button_pairs[i].second.remap =
			find_button_by_name("NONE");
		map->button_pairs[i].second.macro =
			find_button_by_name("NONE");
	}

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

static ssize_t gamepad_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 mode_byte;
	int i;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	mode_byte = cfg->gamepad_mode;

	for (i = 0; i < ARRAY_SIZE(ally_gamepad_mode); i++) {
		if (ally_gamepad_mode[i] == mode_byte)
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
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 mode_byte;
	int mode;
	int ret, i;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	mode = sysfs_match_string(ally_gamepad_mode_text, buf);
	if (mode < 0) {
		hid_err(hdev, "Unknown gamepad mode\n");
		return mode;
	}

	/* Convert the index of the text mode array to the byte
	 * that will be accepted by the ally MCU.
	 */
	mode_byte = ally_gamepad_mode[mode];

	guard(mutex)(&cfg->config_mutex);

	ret = ally_set_gamepad_mode(ally, hdev, mode_byte);
	if (ret < 0)
		return ret;

	cfg->gamepad_mode = mode_byte;

	/*
	 * When the gamepad mode changes, the hardware automatically
	 * resets all button mappings to its internal defaults for the
	 * new mode.
	 *
	 * Refresh the software cache so that subsequent
	 * reads from sysfs reflect what the firmware is actually
	 * using.
	 */
	if (mode_byte == ALLY_GAMEPAD_MODE_GAMEPAD)
		ally_set_default_gamepad_mapping(&cfg->button_mappings);
	else if (mode_byte == ALLY_GAMEPAD_MODE_KEYBOARD)
		ally_set_default_keyboard_mapping(&cfg->button_mappings);

	/*
	 * The re-defaulted mappings are what the remap and macro files
	 * report: wake anyone polling them about the new values.
	 */
	if (cfg->button_entries) {
		for (i = 0; i < ALLY_BTN_MAX; i++) {
			sysfs_notify(&dev->kobj, cfg->button_entries[i].group.name,
				     "remap");
			sysfs_notify(&dev->kobj, cfg->button_entries[i].group.name,
				     "macro");
		}
	}

	hid_dbg(hdev, "Set gamepad mode to %s\n", ally_gamepad_mode_text[mode]);

	sysfs_notify(&dev->kobj, NULL, "gamepad_mode");

	return count;
}

static ssize_t gamepad_mode_index_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	int i;
	ssize_t len = 0;

	for (i = 0; i < ARRAY_SIZE(ally_gamepad_mode_text); i++) {
		if (!ally_gamepad_mode_text[i] || ally_gamepad_mode_text[i][0] == '\0')
			continue;
		len += sysfs_emit_at(buf, len, "%s ", ally_gamepad_mode_text[i]);
	}

	/* Replace the last space with a newline */
	if (len > 0)
		buf[len - 1] = '\n';

	return len;
}

static DEVICE_ATTR_RW(gamepad_mode);
static DEVICE_ATTR_RO(gamepad_mode_index);

/**
 * ally_set_vibration_intensity() - Set vibration intensity values
 * @ally: ally handheld structure
 * @hdev: HID device
 * @left: Left motor intensity (0-100)
 * @right: Right motor intensity (0-100)
 *
 * Return: 0 on success, negative errno on failure
 */
static int ally_set_vibration_intensity(struct ally_handheld *ally,
					struct hid_device *hdev, u8 left, u8 right)
{
	const u8 data[] = { left, right };
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_VIBRATION_INTENSITY,
					       data, sizeof(data), &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(ally, hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set vibration intensity: %d\n", ret);
		return ret;
	}

	return 0;
}

static ssize_t left_vibration_intensity_show(struct device *dev, struct device_attribute *attr,
					     char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	return sysfs_emit(buf, "%u\n", cfg->vibration_intensity_left);
}

static ssize_t left_vibration_intensity_store(struct device *dev, struct device_attribute *attr,
					      const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > 100)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	ret = ally_set_vibration_intensity(ally, hdev, value,
					   cfg->vibration_intensity_right);
	if (ret < 0)
		return ret;

	cfg->vibration_intensity_left = value;

	sysfs_notify(&dev->kobj, "left_vibration", "intensity");

	return count;
}

static ssize_t left_vibration_intensity_range_show(struct device *dev,
						   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0 100\n");
}

static ssize_t right_vibration_intensity_show(struct device *dev, struct device_attribute *attr,
					      char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	return sysfs_emit(buf, "%u\n", cfg->vibration_intensity_right);
}

static ssize_t right_vibration_intensity_store(struct device *dev, struct device_attribute *attr,
					       const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > 100)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	ret = ally_set_vibration_intensity(ally, hdev,
					   cfg->vibration_intensity_left, value);
	if (ret < 0)
		return ret;

	cfg->vibration_intensity_right = value;

	sysfs_notify(&dev->kobj, "right_vibration", "intensity");

	return count;
}

static ssize_t right_vibration_intensity_range_show(struct device *dev,
						    struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0 100\n");
}

static struct device_attribute dev_attr_left_vibration_intensity =
	__ATTR(intensity, 0644, left_vibration_intensity_show, left_vibration_intensity_store);

static struct device_attribute dev_attr_left_vibration_intensity_range =
	__ATTR(intensity_range, 0444, left_vibration_intensity_range_show, NULL);

static struct device_attribute dev_attr_right_vibration_intensity =
	__ATTR(intensity, 0644, right_vibration_intensity_show, right_vibration_intensity_store);

static struct device_attribute dev_attr_right_vibration_intensity_range =
	__ATTR(intensity_range, 0444, right_vibration_intensity_range_show, NULL);

/**
 * ally_set_joystick_thresholds() - Generic function to set joystick ranges
 * @ally: ally handheld structure
 * @hdev: HID device
 * @left_it: inner threshold (deadzone) of the left stick (0-50)
 * @left_ot: outer threshold of the left stick (70-100)
 * @right_it: inner threshold (deadzone) of the right stick (0-50)
 * @right_ot: outer threshold of the right stick (70-100)
 *
 * This function sends the command to set both inner and outer threshold
 * for the left and right joysticks.
 *
 * Return: 0 on success, negative errno on failure
 */
static int ally_set_joystick_thresholds(struct ally_handheld *ally,
					struct hid_device *hdev,
					u8 left_it, u8 left_ot, u8 right_it, u8 right_ot)
{
	const u8 payload[] = { left_it, left_ot, right_it, right_ot };
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_JOYSTICK_DEADZONE,
					       payload, sizeof(payload), &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(ally, hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set joystick ranges: %d\n", ret);
		return ret;
	}

	return 0;
}

static ssize_t left_joystick_inner_threshold_show(struct device *dev, struct device_attribute *attr,
						  char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u\n", cfg->left_deadzone);
}

static ssize_t left_joystick_inner_threshold_store(struct device *dev,
						   struct device_attribute *attr,
						   const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > 50)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	ret = ally_set_joystick_thresholds(ally, hdev,
					   value,
					   cfg->left_outer_threshold,
					   cfg->right_deadzone,
					   cfg->right_outer_threshold);
	if (ret)
		return ret;

	cfg->left_deadzone = value;

	sysfs_notify(&dev->kobj, "left_joystick_axis", "inner_threshold");

	return count;
}

static ssize_t left_joystick_inner_threshold_range_show(struct device *dev,
							struct device_attribute *attr,
							char *buf)
{
	return sysfs_emit(buf, "0 50\n");
}

static ssize_t left_joystick_outer_threshold_show(struct device *dev, struct device_attribute *attr,
						  char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u\n", cfg->left_outer_threshold);
}

static ssize_t left_joystick_outer_threshold_store(struct device *dev,
						   struct device_attribute *attr,
						   const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value < 70 || value > 100)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	ret = ally_set_joystick_thresholds(ally, hdev,
					   cfg->left_deadzone,
					   value,
					   cfg->right_deadzone,
					   cfg->right_outer_threshold);
	if (ret)
		return ret;

	cfg->left_outer_threshold = value;

	sysfs_notify(&dev->kobj, "left_joystick_axis", "outer_threshold");

	return count;
}

static ssize_t left_joystick_outer_threshold_range_show(struct device *dev,
							struct device_attribute *attr,
							char *buf)
{
	return sysfs_emit(buf, "70 100\n");
}

static ssize_t right_joystick_inner_threshold_show(struct device *dev,
						   struct device_attribute *attr,
						   char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u\n", cfg->right_deadzone);
}

static ssize_t right_joystick_inner_threshold_store(struct device *dev,
						    struct device_attribute *attr,
						    const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > 50)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	ret = ally_set_joystick_thresholds(ally, hdev,
					   cfg->left_deadzone,
					   cfg->left_outer_threshold,
					   value,
					   cfg->right_outer_threshold);
	if (ret)
		return ret;

	cfg->right_deadzone = value;

	sysfs_notify(&dev->kobj, "right_joystick_axis", "inner_threshold");

	return count;
}

static ssize_t right_joystick_inner_threshold_range_show(struct device *dev,
							 struct device_attribute *attr,
							 char *buf)
{
	return sysfs_emit(buf, "0 50\n");
}

static ssize_t right_joystick_outer_threshold_show(struct device *dev,
						   struct device_attribute *attr,
						   char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u\n", cfg->right_outer_threshold);
}

static ssize_t right_joystick_outer_threshold_store(struct device *dev,
						    struct device_attribute *attr,
						    const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value < 70 || value > 100)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	ret = ally_set_joystick_thresholds(ally, hdev,
					   cfg->left_deadzone,
					   cfg->left_outer_threshold,
					   cfg->right_deadzone,
					   value);
	if (ret)
		return ret;

	cfg->right_outer_threshold = value;

	sysfs_notify(&dev->kobj, "right_joystick_axis", "outer_threshold");

	return count;
}

static ssize_t right_joystick_outer_threshold_range_show(struct device *dev,
							 struct device_attribute *attr,
							 char *buf)
{
	return sysfs_emit(buf, "70 100\n");
}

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
 * ally_set_anti_deadzone() - Set anti-deadzone values for joysticks
 * @ally: ally handheld structure
 * @hdev: HID device
 * @cfg: ally config
 * @left_adz: left joystick anti-deadzone value (0-100)
 * @right_adz: right joystick anti-deadzone value (0-100)
 *
 * Return: 0 on success, negative errno on failure
 */
static int ally_set_anti_deadzone(struct ally_handheld *ally,
				  struct hid_device *hdev, struct ally_config *cfg,
				  u8 left_adz, u8 right_adz)
{
	const u8 payload[] = { left_adz, right_adz };
	size_t buf_len;
	int ret;

	if (!cfg->anti_deadzone_support) {
		hid_dbg(hdev, "Anti-deadzone not supported on this device\n");
		return -EOPNOTSUPP;
	}

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_ANTI_DEADZONE,
					       payload, sizeof(payload), &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(ally, hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set anti-deadzone values: %d\n", ret);
		return ret;
	}

	return 0;
}

static ssize_t left_joystick_anti_deadzone_show(struct device *dev, struct device_attribute *attr,
						char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->anti_deadzone_support) {
		hid_dbg(hdev, "Anti-deadzone not supported on this device\n");
		return -EOPNOTSUPP;
	}

	return sysfs_emit(buf, "%u\n", cfg->left_anti_deadzone);
}

static ssize_t left_joystick_anti_deadzone_store(struct device *dev, struct device_attribute *attr,
						 const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > 100)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->anti_deadzone_support) {
		hid_dbg(hdev, "Anti-deadzone not supported on this device\n");
		return -EOPNOTSUPP;
	}

	ret = ally_set_anti_deadzone(ally, hdev, cfg, value, cfg->right_anti_deadzone);
	if (ret)
		return ret;

	cfg->left_anti_deadzone = value;

	sysfs_notify(&dev->kobj, "left_joystick_axis", "anti_deadzone");

	return count;
}

static ssize_t left_joystick_anti_deadzone_range_show(struct device *dev,
						      struct device_attribute *attr,
						      char *buf)
{
	return sysfs_emit(buf, "0 100\n");
}

static ssize_t right_joystick_anti_deadzone_show(struct device *dev, struct device_attribute *attr,
						 char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->anti_deadzone_support) {
		hid_dbg(hdev, "Anti-deadzone not supported on this device\n");
		return -EOPNOTSUPP;
	}

	return sysfs_emit(buf, "%u\n", cfg->right_anti_deadzone);
}

static ssize_t right_joystick_anti_deadzone_store(struct device *dev, struct device_attribute *attr,
						  const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > 100)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->anti_deadzone_support) {
		hid_dbg(hdev, "Anti-deadzone not supported on this device\n");
		return -EOPNOTSUPP;
	}

	ret = ally_set_anti_deadzone(ally, hdev, cfg, cfg->left_anti_deadzone, value);
	if (ret)
		return ret;

	cfg->right_anti_deadzone = value;

	sysfs_notify(&dev->kobj, "right_joystick_axis", "anti_deadzone");

	return count;
}

static ssize_t right_joystick_anti_deadzone_range_show(struct device *dev,
						       struct device_attribute *attr,
						       char *buf)
{
	return sysfs_emit(buf, "0 100\n");
}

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

/**
 * ally_set_trigger_ranges() - Generic function to set triggers ranges
 * @ally: ally handheld structure
 * @hdev: HID device
 * @left_it: lower limit of the left trigger range (0-50)
 * @left_ot: upper limit of the left trigger range (70-100)
 * @right_it: lower limit of the right trigger range (0-50)
 * @right_ot: upper limit of the right trigger range (70-100)
 *
 * This function sends the command to set both inner and outer threshold
 * for the left and right triggers.
 *
 * Return: 0 on success, negative errno on failure
 */
static int ally_set_trigger_ranges(struct ally_handheld *ally,
				   struct hid_device *hdev,
				   u8 left_it, u8 left_ot, u8 right_it, u8 right_ot)
{
	const u8 payload[] = { left_it, left_ot, right_it, right_ot };
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_TRIGGER_RANGE,
					       payload, sizeof(payload), &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(ally, hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set trigger ranges: %d\n", ret);
		return ret;
	}

	return 0;
}

static ssize_t left_trigger_range_lower_limit_show(struct device *dev,
						   struct device_attribute *attr, char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u\n", cfg->left_trigger_min);
}

static ssize_t left_trigger_range_lower_limit_store(struct device *dev,
						    struct device_attribute *attr,
						    const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > 50)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	ret = ally_set_trigger_ranges(ally, hdev,
				      value,
				      cfg->left_trigger_max,
				      cfg->right_trigger_min,
				      cfg->right_trigger_max);
	if (ret)
		return ret;

	cfg->left_trigger_min = value;

	sysfs_notify(&dev->kobj, "left_trigger", "range_lower_limit");

	return count;
}

static ssize_t left_trigger_range_lower_limit_range_show(struct device *dev,
							 struct device_attribute *attr,
							 char *buf)
{
	return sysfs_emit(buf, "0 50\n");
}

static ssize_t right_trigger_range_upper_limit_show(struct device *dev,
						    struct device_attribute *attr, char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u\n", cfg->right_trigger_max);
}

static ssize_t right_trigger_range_upper_limit_store(struct device *dev,
						     struct device_attribute *attr,
						     const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value < 70 || value > 100)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	ret = ally_set_trigger_ranges(ally, hdev,
				      cfg->left_trigger_min,
				      cfg->left_trigger_max,
				      cfg->right_trigger_min,
				      value);
	if (ret)
		return ret;

	cfg->right_trigger_max = value;

	sysfs_notify(&dev->kobj, "right_trigger", "range_upper_limit");

	return count;
}

static ssize_t right_trigger_range_upper_limit_range_show(struct device *dev,
							  struct device_attribute *attr,
							  char *buf)
{
	return sysfs_emit(buf, "70 100\n");
}

static ssize_t right_trigger_range_lower_limit_show(struct device *dev,
						    struct device_attribute *attr, char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u\n", cfg->right_trigger_min);
}

static ssize_t right_trigger_range_lower_limit_store(struct device *dev,
						     struct device_attribute *attr,
						     const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value > 50)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	ret = ally_set_trigger_ranges(ally, hdev,
				      cfg->left_trigger_min,
				      cfg->left_trigger_max,
				      value,
				      cfg->right_trigger_max);
	if (ret)
		return ret;

	cfg->right_trigger_min = value;

	sysfs_notify(&dev->kobj, "right_trigger", "range_lower_limit");

	return count;
}

static ssize_t right_trigger_range_lower_limit_range_show(struct device *dev,
							  struct device_attribute *attr,
							  char *buf)
{
	return sysfs_emit(buf, "0 50\n");
}

static ssize_t left_trigger_range_upper_limit_show(struct device *dev,
						   struct device_attribute *attr,
						   char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%u\n", cfg->left_trigger_max);
}

static ssize_t left_trigger_range_upper_limit_store(struct device *dev,
						    struct device_attribute *attr,
						    const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *const ally = drvdata->rog_ally;
	struct ally_config *cfg;
	u8 value;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret || value < 70 || value > 100)
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->user_cal_support)
		return -EOPNOTSUPP;

	ret = ally_set_trigger_ranges(ally, hdev,
				      cfg->left_trigger_min,
				      value,
				      cfg->right_trigger_min,
				      cfg->right_trigger_max);
	if (ret)
		return ret;

	cfg->left_trigger_max = value;

	sysfs_notify(&dev->kobj, "left_trigger", "range_upper_limit");

	return count;
}

static ssize_t left_trigger_range_upper_limit_range_show(struct device *dev,
							 struct device_attribute *attr,
							 char *buf)
{
	return sysfs_emit(buf, "70 100\n");
}

static struct device_attribute dev_attr_left_trigger_range_lower_limit =
	__ATTR(range_lower_limit, 0644, left_trigger_range_lower_limit_show,
	       left_trigger_range_lower_limit_store);

static struct device_attribute dev_attr_left_trigger_range_lower_limit_range =
	__ATTR(range_lower_limit_range, 0444, left_trigger_range_lower_limit_range_show, NULL);

static struct device_attribute dev_attr_left_trigger_range_upper_limit =
	__ATTR(range_upper_limit, 0644, left_trigger_range_upper_limit_show,
	       left_trigger_range_upper_limit_store);

static struct device_attribute dev_attr_left_trigger_range_upper_limit_range =
	__ATTR(range_upper_limit_range, 0444, left_trigger_range_upper_limit_range_show, NULL);

static struct device_attribute dev_attr_right_trigger_range_lower_limit =
	__ATTR(range_lower_limit, 0644, right_trigger_range_lower_limit_show,
	       right_trigger_range_lower_limit_store);

static struct device_attribute dev_attr_right_trigger_range_lower_limit_range =
	__ATTR(range_lower_limit_range, 0444, right_trigger_range_lower_limit_range_show, NULL);

static struct device_attribute dev_attr_right_trigger_range_upper_limit =
	__ATTR(range_upper_limit, 0644, right_trigger_range_upper_limit_show,
	       right_trigger_range_upper_limit_store);

static struct device_attribute dev_attr_right_trigger_range_upper_limit_range =
	__ATTR(range_upper_limit_range, 0444, right_trigger_range_upper_limit_range_show, NULL);

enum ally_joystick_side {
	JOYSTICK_LEFT = 0,
	JOYSTICK_RIGHT,
};

/**
 * ally_set_joystick_resp_curve() - Set joystick response curve parameters
 * @ally: ally handheld structure
 * @hdev: HID device
 * @side: which joystick side (0=left, 1=right)
 * @curve: response curve parameter structure
 *
 * Return: 0 on success, negative errno on failure
 */
static int ally_set_joystick_resp_curve(struct ally_handheld *ally,
					struct hid_device *hdev, enum ally_joystick_side side,
					struct ally_joystick_resp_curve *curve)
{
	const u8 payload[] = { side,
		curve->entry_1.move, curve->entry_1.resp,
		curve->entry_2.move, curve->entry_2.resp,
		curve->entry_3.move, curve->entry_3.resp,
		curve->entry_4.move, curve->entry_4.resp
	};
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_RESP_CURVE,
					       payload, sizeof(payload), &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(ally, hdev, buf, buf_len);
	if (ret < 0)
		return ret;

	return 0;
}

/**
 * ally_resp_curve_is_valid() - Check that a response curve is valid
 * @curve: response curve parameter structure
 *
 * Return: true if the curve is valid, false otherwise
 */
static bool ally_resp_curve_is_valid(const struct ally_joystick_resp_curve *curve)
{
	return curve->entry_1.move < curve->entry_2.move &&
	       curve->entry_2.move < curve->entry_3.move &&
	       curve->entry_3.move < curve->entry_4.move;
}

static ssize_t response_curve_show(struct ally_config *cfg, bool is_left, char *buf)
{
	const struct ally_joystick_resp_curve *curve;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->resp_curve_support)
		return -EOPNOTSUPP;

	curve = is_left ? &cfg->left_curve : &cfg->right_curve;

	return sysfs_emit(buf, "%u %u %u %u %u %u %u %u\n",
			  curve->entry_1.move, curve->entry_1.resp,
			  curve->entry_2.move, curve->entry_2.resp,
			  curve->entry_3.move, curve->entry_3.resp,
			  curve->entry_4.move, curve->entry_4.resp);
}

static ssize_t response_curve_store(struct device *dev, struct ally_handheld *ally,
				    struct hid_device *hdev, struct ally_config *cfg,
				    bool is_left, const char *buf, size_t count)
{
	struct ally_joystick_resp_curve curve;
	struct ally_joystick_resp_curve *cached;
	unsigned int v[8];
	int used = 0;
	int ret, i;

	/*
	 * Parse and validate the whole curve before taking the lock: a
	 * write is all-or-nothing and a rejected one must leave the
	 * recorded curve untouched.
	 */
	ret = sscanf(buf, "%u %u %u %u %u %u %u %u%n",
		     &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &used);
	if (ret != 8)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(v); i++) {
		if (v[i] > 100)
			return -EINVAL;
	}

	for (; buf[used]; used++) {
		if (!isspace(buf[used]))
			return -EINVAL;
	}

	curve.entry_1.move = v[0];
	curve.entry_1.resp = v[1];
	curve.entry_2.move = v[2];
	curve.entry_2.resp = v[3];
	curve.entry_3.move = v[4];
	curve.entry_3.resp = v[5];
	curve.entry_4.move = v[6];
	curve.entry_4.resp = v[7];

	if (!ally_resp_curve_is_valid(&curve))
		return -EINVAL;

	guard(mutex)(&cfg->config_mutex);

	if (!cfg->resp_curve_support)
		return -EOPNOTSUPP;

	ret = ally_set_joystick_resp_curve(ally, hdev,
					   is_left ? JOYSTICK_LEFT : JOYSTICK_RIGHT,
					   &curve);
	if (ret < 0) {
		hid_err(hdev, "Failed to set joystick response curve: %d\n", ret);
		return ret;
	}

	/* Only a curve the controller accepted becomes the recorded one. */
	cached = is_left ? &cfg->left_curve : &cfg->right_curve;
	*cached = curve;

	sysfs_notify(&dev->kobj,
		     is_left ? "left_joystick_axis" : "right_joystick_axis",
		     "response_curve");

	return count;
}

static ssize_t left_response_curve_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	return response_curve_show(cfg, true, buf);
}

static ssize_t left_response_curve_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	return response_curve_store(dev, ally, hdev, cfg, true, buf, count);
}

static ssize_t right_response_curve_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	return response_curve_show(cfg, false, buf);
}

static ssize_t right_response_curve_store(struct device *dev,
					  struct device_attribute *attr,
					  const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_config *cfg;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	return response_curve_store(dev, ally, hdev, cfg, false, buf, count);
}

static ssize_t response_curve_index_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf,
			  "move_1 resp_1 move_2 resp_2 move_3 resp_3 move_4 resp_4\n"
			  "\n"
			  "move_N: joystick deflection percentage at which curve point N\n"
			  "is placed (0-100, each move_N must be greater than the\n"
			  "previous one). resp_N: response percentage applied from\n"
			  "point N on (0-100).\n");
}

static struct device_attribute dev_attr_left_response_curve =
	__ATTR(response_curve, 0644, left_response_curve_show, left_response_curve_store);
static struct device_attribute dev_attr_right_response_curve =
	__ATTR(response_curve, 0644, right_response_curve_show, right_response_curve_store);
static struct device_attribute dev_attr_left_response_curve_index =
	__ATTR(response_curve_index, 0444, response_curve_index_show, NULL);
static struct device_attribute dev_attr_right_response_curve_index =
	__ATTR(response_curve_index, 0444, response_curve_index_show, NULL);

static struct attribute *ally_config_attrs[] = {
	&dev_attr_xbox_controller.attr,
	&dev_attr_gamepad_mode.attr,
	&dev_attr_gamepad_mode_index.attr,
	NULL
};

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

/*
 * The joystick and trigger range calibration attributes are tied to the
 * user-calibration capability: their sysfs groups are registered only
 * when the device supports configuring those parameters, and the show
 * and store callbacks reject accesses with -EOPNOTSUPP regardless, in
 * case the groups are registered for another supported feature.
 */
static const struct attribute_group ally_left_joystick_axis_group = {
	.name = "left_joystick_axis",
	.attrs = left_joystick_axis_attrs,
};

static const struct attribute_group ally_right_joystick_axis_group = {
	.name = "right_joystick_axis",
	.attrs = right_joystick_axis_attrs,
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

/**
 * ally_set_turbo_params() - Set turbo parameters for all buttons
 * @ally: ally handheld structure
 * @hdev: HID device
 * @cfg: ally config structure
 *
 * The payload mirrors the whole per-button turbo configuration, so the
 * caller must hold cfg->config_mutex: building it locklessly could send a
 * mix of parameters from concurrent sysfs writes to the hardware.
 *
 * Return: 0 on success, negative errno on failure
 */
static int ally_set_turbo_params(struct ally_handheld *ally,
				 struct hid_device *hdev,
				 struct ally_config *cfg)
{
	struct ally_turbo_config *turbo = &cfg->turbo;
	const u8 payload[] = {
		turbo->btn_du.turbo,
		turbo->btn_du.toggle,
		turbo->btn_dd.turbo,
		turbo->btn_dd.toggle,
		turbo->btn_dl.turbo,
		turbo->btn_dl.toggle,
		turbo->btn_dr.turbo,
		turbo->btn_dr.toggle,
		turbo->btn_j0b.turbo,
		turbo->btn_j0b.toggle,
		turbo->btn_j1b.turbo,
		turbo->btn_j1b.toggle,
		turbo->btn_lb.turbo,
		turbo->btn_lb.toggle,
		turbo->btn_rb.turbo,
		turbo->btn_rb.toggle,
		turbo->btn_a.turbo,
		turbo->btn_a.toggle,
		turbo->btn_b.turbo,
		turbo->btn_b.toggle,
		turbo->btn_x.turbo,
		turbo->btn_x.toggle,
		turbo->btn_y.turbo,
		turbo->btn_y.toggle,
		turbo->btn_view.turbo,
		turbo->btn_view.toggle,
		turbo->btn_menu.turbo,
		turbo->btn_menu.toggle,
		turbo->btn_m2.turbo,
		turbo->btn_m2.toggle,
		turbo->btn_m1.turbo,
		turbo->btn_m1.toggle,
	};
	size_t buf_len;
	int ret;

	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_TURBO_PARAMS,
					       payload, sizeof(payload), &buf_len);
	if (!buf)
		return -ENOMEM;

	ret = ally_gamepad_send_packet(ally, hdev, buf, buf_len);
	if (ret < 0) {
		hid_err(hdev, "Failed to set turbo parameters: %d\n", ret);
		return ret;
	}

	return 0;
}

static struct ally_btn_turbo_params *ally_btn_get_turbo_params(struct ally_config *cfg,
							       enum ally_button_id btn)
{
	switch (btn) {
	case ALLY_BTN_DU: return &cfg->turbo.btn_du;
	case ALLY_BTN_DD: return &cfg->turbo.btn_dd;
	case ALLY_BTN_DL: return &cfg->turbo.btn_dl;
	case ALLY_BTN_DR: return &cfg->turbo.btn_dr;
	case ALLY_BTN_J0B: return &cfg->turbo.btn_j0b;
	case ALLY_BTN_J1B: return &cfg->turbo.btn_j1b;
	case ALLY_BTN_LB: return &cfg->turbo.btn_lb;
	case ALLY_BTN_RB: return &cfg->turbo.btn_rb;
	case ALLY_BTN_A: return &cfg->turbo.btn_a;
	case ALLY_BTN_B: return &cfg->turbo.btn_b;
	case ALLY_BTN_X: return &cfg->turbo.btn_x;
	case ALLY_BTN_Y: return &cfg->turbo.btn_y;
	case ALLY_BTN_VIEW: return &cfg->turbo.btn_view;
	case ALLY_BTN_MENU: return &cfg->turbo.btn_menu;
	case ALLY_BTN_M2: return &cfg->turbo.btn_m2;
	case ALLY_BTN_M1: return &cfg->turbo.btn_m1;
	default: return NULL;
	}
}

static ssize_t btn_turbo_period_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct ally_btn_sysfs_entry *entry = container_of(attr, struct ally_btn_sysfs_entry,
							  attr_turbo_period);
	struct ally_btn_turbo_params *params;

	if (!entry->cfg->turbo_support)
		return -EOPNOTSUPP;

	params = ally_btn_get_turbo_params(entry->cfg, entry->btn);
	if (!params)
		return -ENODEV;

	guard(mutex)(&entry->cfg->config_mutex);

	return sysfs_emit(buf, "%hhu\n", params->turbo);
}

static ssize_t btn_turbo_period_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct ally_btn_sysfs_entry *entry = container_of(attr, struct ally_btn_sysfs_entry,
							  attr_turbo_period);
	struct ally_btn_turbo_params *params;
	u8 old_value, value;
	int ret;

	if (!entry->cfg->turbo_support)
		return -EOPNOTSUPP;

	params = ally_btn_get_turbo_params(entry->cfg, entry->btn);
	if (!params)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret)
		return ret;

	if (value < ALLY_TURBO_PERIOD_MIN || value > ALLY_TURBO_PERIOD_MAX)
		return -EINVAL;

	guard(mutex)(&entry->cfg->config_mutex);

	old_value = params->turbo;
	params->turbo = value;
	ret = ally_set_turbo_params(entry->ally, entry->hdev, entry->cfg);
	if (ret) {
		/*
		 * The hardware rejected the update: restore the old
		 * value or a later write to another button would
		 * flush this stale one to the device.
		 */
		params->turbo = old_value;
		return ret;
	}

		sysfs_notify(&entry->hdev->dev.kobj, entry->group.name, "turbo_period");

	return count;
}

static ssize_t btn_toggle_period_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct ally_btn_sysfs_entry *entry = container_of(attr, struct ally_btn_sysfs_entry,
							  attr_toggle_period);
	struct ally_btn_turbo_params *params;

	if (!entry->cfg->turbo_support)
		return -EOPNOTSUPP;

	params = ally_btn_get_turbo_params(entry->cfg, entry->btn);
	if (!params)
		return -ENODEV;

	guard(mutex)(&entry->cfg->config_mutex);

	return sysfs_emit(buf, "%hhu\n", params->toggle);
}

static ssize_t btn_toggle_period_store(struct device *dev, struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct ally_btn_sysfs_entry *entry = container_of(attr, struct ally_btn_sysfs_entry,
							  attr_toggle_period);
	struct ally_btn_turbo_params *params;
	u8 old_value, value;
	int ret;

	if (!entry->cfg->turbo_support)
		return -EOPNOTSUPP;

	params = ally_btn_get_turbo_params(entry->cfg, entry->btn);
	if (!params)
		return -ENODEV;

	ret = kstrtou8(buf, 10, &value);
	if (ret)
		return ret;

	if (value < ALLY_TOGGLE_PERIOD_MIN || value > ALLY_TOGGLE_PERIOD_MAX)
		return -EINVAL;

	guard(mutex)(&entry->cfg->config_mutex);

	old_value = params->toggle;
	params->toggle = value;
	ret = ally_set_turbo_params(entry->ally, entry->hdev, entry->cfg);
	if (ret) {
		/*
		 * The hardware rejected the update: restore the old
		 * value or a later write to another button would
		 * flush this stale one to the device.
		 */
		params->toggle = old_value;
		return ret;
	}

		sysfs_notify(&entry->hdev->dev.kobj, entry->group.name, "toggle_period");

	return count;
}

static ssize_t btn_turbo_period_range_show(struct device *dev,
					   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0 20\n");
}

static ssize_t btn_toggle_period_range_show(struct device *dev,
					    struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0 255\n");
}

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

/**
 * find_button_by_name() - Find a button code map by its name
 * @name: name of the button code to look up
 *
 * Return: the matching button code map, or NULL if not found
 */
static const struct btn_code_map *find_button_by_name(const char *name)
{
	int i;

	for (i = 0; i < keymap_len; i++) {
		if (strcmp(ally_btn_codes[i].name, name) == 0)
			return &ally_btn_codes[i];
	}

	return NULL;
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
 * Return: true if the remap is valid, false otherwise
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
 * ally_set_button_mapping() - Set the button mapping for a button pair
 * @hdev: HID device
 * @ally: ally handheld structure
 * @mapping: button pair mapping to send to the device
 *
 * Return: count of data transferred, negative if error
 */
static int ally_set_button_mapping(struct hid_device *hdev, struct ally_handheld *ally,
				   struct button_pair_map *mapping)
{
	/* The MCU mapping block is four consecutive 11-byte entries starting at
	 * buf[5]: first remap 5-15, first macro 16-26, second remap 27-37,
	 * second macro 38-48 (see hid-asus-ally __btn_pair_to_pkt, BTN_CODE_LEN).
	 */
	u8 macro_bytes[11] = {0};
	u8 btn_bytes[11] = {0};
	size_t buf_len;

	if (!mapping || !mapping->first.remap || !mapping->first.macro ||
	    !mapping->second.remap || !mapping->second.macro)
		return -EINVAL;

	/*
	 * The mapping block spans buf[4]..buf[48]: give ally_alloc_cmd() its
	 * size so the fit check protects the fixed-offset writes below.
	 */
	u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_SET_MAPPING, NULL,
					       1 + 0x2C, &buf_len);
	if (!buf)
		return -ENOMEM;

	/* This packet is slightly different from the other
	 * as before the packet length there is an extra byte
	 * which is the pair index.
	 */
	buf[3] = mapping->pair_index;
	buf[4] = 0x2C; /* Length */

	/* First button mapping */
	buf[5] = mapping->first.remap->type;
	/* Fill in bytes 6-14 with button code */
	if (mapping->first.remap->type) {
		memset(btn_bytes, 0, sizeof(btn_bytes));
		btn_bytes[0] = mapping->first.remap->type;

		/* Value byte position depends on type: pad=1, kb=2, media=3,
		 * mouse=4 (see hid-asus-ally BTN_CODE definitions).
		 */
		switch (mapping->first.remap->type) {
		case BTN_TYPE_NONE:
			break;
		case BTN_TYPE_PAD:
			btn_bytes[1] = mapping->first.remap->value;
			break;
		case BTN_TYPE_KB:
			btn_bytes[2] = mapping->first.remap->value;
			break;
		case BTN_TYPE_MEDIA:
			btn_bytes[3] = mapping->first.remap->value;
			break;
		case BTN_TYPE_MOUSE:
			btn_bytes[4] = mapping->first.remap->value;
			break;
		}
		memcpy(&buf[5], btn_bytes, 11);
	}

	/* Macro mapping for first button if any */
	buf[16] = mapping->first.macro->type;
	if (mapping->first.macro->type) {
		memset(macro_bytes, 0, sizeof(macro_bytes));
		macro_bytes[0] = mapping->first.macro->type;

		switch (mapping->first.macro->type) {
		case BTN_TYPE_NONE:
			break;
		case BTN_TYPE_PAD:
			macro_bytes[1] = mapping->first.macro->value;
			break;
		case BTN_TYPE_KB:
			macro_bytes[2] = mapping->first.macro->value;
			break;
		case BTN_TYPE_MEDIA:
			macro_bytes[3] = mapping->first.macro->value;
			break;
		case BTN_TYPE_MOUSE:
			macro_bytes[4] = mapping->first.macro->value;
			break;
		}
		memcpy(&buf[16], macro_bytes, 11);
	}

	/* Second button mapping */
	buf[27] = mapping->second.remap->type;
	/* Fill in bytes 28-36 with button code */
	if (mapping->second.remap->type) {
		memset(btn_bytes, 0, sizeof(btn_bytes));
		btn_bytes[0] = mapping->second.remap->type;

		switch (mapping->second.remap->type) {
		case BTN_TYPE_NONE:
			break;
		case BTN_TYPE_PAD:
			btn_bytes[1] = mapping->second.remap->value;
			break;
		case BTN_TYPE_KB:
			btn_bytes[2] = mapping->second.remap->value;
			break;
		case BTN_TYPE_MEDIA:
			btn_bytes[3] = mapping->second.remap->value;
			break;
		case BTN_TYPE_MOUSE:
			btn_bytes[4] = mapping->second.remap->value;
			break;
		}
		memcpy(&buf[27], btn_bytes, 11);
	}

	/* Macro mapping for second button if any */
	buf[38] = mapping->second.macro->type;
	if (mapping->second.macro->type) {
		memset(macro_bytes, 0, sizeof(macro_bytes));
		macro_bytes[0] = mapping->second.macro->type;

		switch (mapping->second.macro->type) {
		case BTN_TYPE_NONE:
			break;
		case BTN_TYPE_PAD:
			macro_bytes[1] = mapping->second.macro->value;
			break;
		case BTN_TYPE_KB:
			macro_bytes[2] = mapping->second.macro->value;
			break;
		case BTN_TYPE_MEDIA:
			macro_bytes[3] = mapping->second.macro->value;
			break;
		case BTN_TYPE_MOUSE:
			macro_bytes[4] = mapping->second.macro->value;
			break;
		}
		memcpy(&buf[38], macro_bytes, 11);
	}

	return ally_gamepad_send_packet(ally, hdev, buf, buf_len);
}

/**
 * ally_apply_button_mappings() - Push the recorded mappings of the current
 * gamepad mode to the controller
 * @hdev: HID device
 * @ally: ally handheld structure
 * @cfg: ally config structure
 *
 * An MCU reset restores the firmware default mappings: push the recorded
 * ones again so that the hardware keeps matching what userspace
 * configured. The caller must hold cfg->config_mutex, exactly like the
 * sysfs store callbacks that update single pairs.
 */
static void ally_apply_button_mappings(struct hid_device *hdev,
				       struct ally_handheld *ally,
				       struct ally_config *cfg)
{
	struct ally_button_mapping *mode_map;
	int i, ret;

	mode_map = &cfg->button_mappings;

	for (i = 0; i < ARRAY_SIZE(mode_map->button_pairs); i++) {
		mode_map->button_pairs[i].pair_index = i + 1;

		ret = ally_set_button_mapping(hdev, ally,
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
 * Return: 0 on success, negative errno on failure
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
	struct ally_handheld *ally = btn_attr->ally;
	const struct btn_code_map *code;
	struct ally_config *cfg;
	enum ally_button_id button_id = btn_attr->button_id;
	enum btn_pair_index pair_idx;
	struct button_pair_map *pair;
	struct button_map *btn_map;
	bool is_first;
	int ret;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	ret = get_button_pair_info(button_id, &pair_idx, &is_first);
	if (ret < 0)
		return ret;

	guard(mutex)(&cfg->config_mutex);

	pair = &cfg->button_mappings.button_pairs[pair_idx - 1];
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

	if (code->type == BTN_TYPE_NONE)
		return sysfs_emit(buf, "NONE\n");

	return sysfs_emit(buf, "%s\n", code->name);
}

static ssize_t button_remap_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct button_remap_attr *btn_attr = to_button_remap_attr(attr);
	struct ally_handheld *ally = btn_attr->ally;
	enum ally_button_id button_id = btn_attr->button_id;
	struct ally_button_mapping *mode_map;
	const struct btn_code_map *code;
	const struct btn_code_map *old_code;
	enum btn_pair_index pair_idx;
	struct button_pair_map *pair;
	struct button_map *btn_map;
	struct ally_config *cfg;
	char btn_name[32];
	bool is_first;
	bool undo_hw;
	int ret, i;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	if (sscanf(buf, "%31s", btn_name) != 1)
		return -EINVAL;

	/* Handle "NONE" specially */
	if (strcmp(btn_name, "NONE") == 0) {
		code = &ally_btn_codes[0]; /* NONE entry */
	} else {
		code = find_button_by_name(btn_name);
		if (!code)
			return -EINVAL;
	}

	ret = get_button_pair_info(button_id, &pair_idx, &is_first);
	if (ret < 0)
		return ret;

	guard(mutex)(&cfg->config_mutex);

	/*
	 * Validate the remap target while holding the lock: the
	 * gamepad mode can change concurrently, and the check must
	 * be done against the very mode the mapping is written to.
	 */
	if (!ally_remap_code_valid(button_id, cfg->gamepad_mode, code,
				   btn_attr->is_macro))
		return -EINVAL;

	/* Access the mapping for current gamepad mode */
	pair = &cfg->button_mappings.button_pairs[pair_idx - 1];
	btn_map = is_first ? &pair->first : &pair->second;

	if (btn_attr->is_macro) {
		old_code = btn_map->macro;
		btn_map->macro = code;
	} else {
		old_code = btn_map->remap;
		btn_map->remap = code;
	}

	/* Update pair index */
	pair->pair_index = pair_idx;

	/*
	 * Send mapping to device with the caveat that first
	 * generation devices require individual button pair updates.
	 */
	if (cfg->is_ally_x) {
		ret = ally_set_button_mapping(hdev, ally, pair);
		undo_hw = false;
	} else {
		mode_map = &cfg->button_mappings;
		ret = 0;
		for (i = 0; i < 9; i++) {
			mode_map->button_pairs[i].pair_index = i + 1;
			ret = ally_set_button_mapping(hdev, ally,
						      &mode_map->button_pairs[i]);
			if (ret < 0)
				break;
		}

		/*
		 * Pairs are pushed one at a time: remember whether
		 * the target pair reached the hardware before a
		 * later pair failed, so the rollback below can undo
		 * it on the device too.
		 */
		undo_hw = ret < 0 && i > pair_idx - 1;
	}

	/*
	 * The hardware rejected the update: restore the previous
	 * mapping so that the software cache keeps describing the
	 * state the device is actually in.
	 */
	if (ret < 0) {
		if (btn_attr->is_macro)
			btn_map->macro = old_code;
		else
			btn_map->remap = old_code;

		/*
		 * The target pair was already committed before a
		 * later pair failed: push the restored mapping once
		 * more so the hardware matches the cache again. Best
		 * effort only: the device is misbehaving already.
		 */
		if (undo_hw)
			ally_set_button_mapping(hdev, ally, pair);

		hid_err(hdev, "Failed to set button mapping: %d\n", ret);
		return ret;
	}

	sysfs_notify(&dev->kobj, ally_button_names[btn_attr->button_id],
		     btn_attr->is_macro ? "macro" : "remap");

	return count;
}

/**
 * button_remap_attr_create() - Create a button remap attribute
 * @ally: ally handheld structure
 * @button_id: button the attribute is for
 * @is_macro: whether the attribute controls the macro mapping
 *
 * Return: the newly created attribute, or NULL on allocation failure
 */
static struct button_remap_attr *button_remap_attr_create(struct ally_handheld *ally,
							  enum ally_button_id button_id,
							  bool is_macro)
{
	struct button_remap_attr *attr __free(kfree) = kzalloc_obj(*attr);
	if (!attr)
		return NULL;

	attr->ally = ally;
	attr->button_id = button_id;
	attr->is_macro = is_macro;
	sysfs_attr_init(&attr->dev_attr.attr);
	attr->dev_attr.attr.name = is_macro ? "macro" : "remap";
	attr->dev_attr.attr.mode = 0644;
	attr->dev_attr.show = button_remap_show;
	attr->dev_attr.store = button_remap_store;

	return no_free_ptr(attr);
}

/**
 * btn_remap_index_show() - Show the list of valid remap targets for a button
 * @dev: device the attribute belongs to
 * @attr: attribute being read
 * @buf: buffer to write the list into
 *
 * M1/M2 list everything; other buttons list only the codes valid for the
 * active mode (gamepad buttons in gamepad mode, keyboard / mouse / media
 * in desktop mode).
 *
 * Return: number of characters written
 */
static ssize_t btn_remap_index_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct hid_device *hdev = to_hid_device(dev);
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	struct ally_btn_sysfs_entry *entry = container_of(attr,
		struct ally_btn_sysfs_entry, attr_remap_index);
	struct ally_config *cfg;
	enum ally_button_id btn = entry->btn;
	u8 mode;
	ssize_t len = 0;
	int i;

	if (!ally)
		return -ENODEV;

	cfg = ally_get_config(ally);
	if (!cfg)
		return -ENODEV;

	scoped_guard(mutex, &cfg->config_mutex)
		mode = cfg->gamepad_mode;

	for (i = 0; i < keymap_len; i++) {
		if (!ally_remap_code_valid(btn, mode, &ally_btn_codes[i], false))
			continue;
		len += sysfs_emit_at(buf, len, "%s ", ally_btn_codes[i].name);
	}

	if (len > 0)
		buf[len - 1] = '\n';

	return len;
}

/**
 * ally_create_button_attributes() - Create turbo button attributes
 * @hdev: HID device
 * @ally: ally handheld structure
 * @cfg: ally config structure
 *
 * Return: 0 on success, negative errno on failure
 */
static int ally_create_button_attributes(struct hid_device *hdev,
					  struct ally_handheld *ally,
					  struct ally_config *cfg)
{
	struct ally_btn_sysfs_entry *entries;
	int i, ret;

	entries = kcalloc(ALLY_BTN_MAX, sizeof(*entries), GFP_KERNEL);
	if (!entries)
		return -ENOMEM;

	cfg->button_entries = entries;

	for (i = 0; i < ALLY_BTN_MAX; i++) {
		entries[i].ally = ally;
		entries[i].cfg = cfg;
		entries[i].hdev = hdev;
		entries[i].btn = i;

		if (cfg->turbo_support) {
			if (!ally_btn_get_turbo_params(cfg, i)) {
				hid_err(hdev, "Invalid button id %d for turbo attributes\n", i);
				ret = -EINVAL;
				goto err_cleanup;
			}

			ally_btn_turbo_init_attrs(&entries[i]);
		}

		entries[i].remap_attr = button_remap_attr_create(ally, i, false);
		if (!entries[i].remap_attr) {
			ret = -ENOMEM;
			goto err_cleanup;
		}

		entries[i].macro_attr = button_remap_attr_create(ally, i, true);
		if (!entries[i].macro_attr) {
			ret = -ENOMEM;
			goto err_cleanup;
		}

		/* Initialize the remap_index attribute */
		sysfs_attr_init(&entries[i].attr_remap_index.attr);
		entries[i].attr_remap_index.attr.name = "remap_index";
		entries[i].attr_remap_index.attr.mode = 0444;
		entries[i].attr_remap_index.show = btn_remap_index_show;
		entries[i].attr_remap_index.store = NULL;

		/* Set up attributes array based on what's supported */
		if (cfg->turbo_support) {
			entries[i].attrs[4] =
				&entries[i].remap_attr->dev_attr.attr;
			entries[i].attrs[5] =
				&entries[i].macro_attr->dev_attr.attr;
			entries[i].attrs[6] =
				&entries[i].attr_remap_index.attr;
			entries[i].attrs[7] = NULL;
		} else {
			entries[i].attrs[0] =
				&entries[i].remap_attr->dev_attr.attr;
			entries[i].attrs[1] =
				&entries[i].macro_attr->dev_attr.attr;
			entries[i].attrs[2] =
				&entries[i].attr_remap_index.attr;
			entries[i].attrs[3] = NULL;
		}

		entries[i].group.name = ally_button_names[i];
		entries[i].group.attrs = entries[i].attrs;

		ret = sysfs_create_group(&hdev->dev.kobj, &entries[i].group);
		if (ret < 0) {
			hid_err(hdev, "Failed to create sysfs group for %s: %d\n",
				ally_button_names[i], ret);
			goto err_cleanup;
		}
	}

	return 0;

err_cleanup:
	/*
	 * Unpublish first: the readers of button_entries (like the
	 * gamepad_mode_store() cross-notification) hold config_mutex and
	 * must observe either the live array or NULL, never a freed one.
	 * The lock is released again before the removals, so a straggler
	 * callback waiting on it can drain against the not yet freed
	 * entries.
	 */
	scoped_guard(mutex, &cfg->config_mutex) {
		cfg->button_entries = NULL;
	}

	while (--i >= 0)
		sysfs_remove_group(&hdev->dev.kobj, &entries[i].group);

	for (i = 0; i < ALLY_BTN_MAX; i++) {
		kfree(entries[i].remap_attr);
		kfree(entries[i].macro_attr);
	}

	kfree(entries);

	return ret;
}

/**
 * ally_remove_button_attributes() - Remove turbo button attributes
 * @hdev: HID device
 * @cfg: ally config structure
 */
static void ally_remove_button_attributes(struct hid_device *hdev, struct ally_config *cfg)
{
	struct ally_btn_sysfs_entry *entries;
	int i;

	if (!cfg || !cfg->button_entries)
		return;

	entries = cfg->button_entries;

	/*
	 * Unpublish first: the readers of button_entries (like the
	 * gamepad_mode_store() cross-notification) hold config_mutex and
	 * must observe either the live array or NULL, never a freed one.
	 * The lock is released again before the removals, so a straggler
	 * callback waiting on it can drain against the not yet freed
	 * entries, and sysfs_remove_group() waits for the last ones to
	 * finish before the memory goes away.
	 */
	scoped_guard(mutex, &cfg->config_mutex) {
		cfg->button_entries = NULL;
	}

	for (i = 0; i < ALLY_BTN_MAX; i++) {
		sysfs_remove_group(&hdev->dev.kobj, &entries[i].group);
		kfree(entries[i].remap_attr);
		kfree(entries[i].macro_attr);
	}

	kfree(entries);
}

/**
 * ally_config_create() - Initialize configuration and create sysfs entries
 * @hdev: HID device
 * @ally: non-NULL ally device data with uninitialized config pointer
 *
 * Return: valid pointer on success, error pointer on failure
 */
static struct ally_config *ally_config_create(struct hid_device *hdev, struct ally_handheld *ally)
{
	struct ally_config *cfg;
	unsigned long flags;
	int cal_created = 0;
	int ret, sysfs_i;

	/*
	 * Allocate the configuration only once and keep it until module
	 * removal: the controller can disappear and re-enumerate while
	 * suspended, and the recorded settings must survive that to be
	 * re-applied when the controller comes back.
	 */
	if (!ally_config) {
		ally_config = kzalloc_obj(*ally_config, GFP_KERNEL);
		if (!ally_config)
			return ERR_PTR(-ENOMEM);

		mutex_init(&ally_config->config_mutex);
	}

	cfg = ally_config;

	ret = ally_detect_capabilities(hdev, ally, cfg);
	if (ret < 0) {
		hid_err(hdev, "Failed to detect Ally capabilities: %d\n", ret);
		goto ally_config_create_err;
	}

	if (!cfg->initialized) {
		cfg->gamepad_mode = ALLY_GAMEPAD_MODE_GAMEPAD;
		/*
		 * Populate the button mappings for the default mode: a mode
		 * switch re-defaults them, while on a later probe they hold
		 * the values the user configured, which are what the restore
		 * path re-applies to the controller.
		 */
		ally_set_default_gamepad_mapping(&cfg->button_mappings);
		cfg->xbox_controller_enabled = true;
		cfg->left_deadzone = 10;
		cfg->left_outer_threshold = 90;
		cfg->right_deadzone = 10;
		cfg->right_outer_threshold = 90;
		cfg->left_trigger_min = 0;
		cfg->left_trigger_max = 100;
		cfg->right_trigger_min = 0;
		cfg->right_trigger_max = 100;
		cfg->vibration_intensity_left = 100;
		cfg->vibration_intensity_right = 100;

		/* Initialize default response curve values (linear) */
		cfg->left_curve.entry_1.move = 0;
		cfg->left_curve.entry_1.resp = 0;
		cfg->left_curve.entry_2.move = 33;
		cfg->left_curve.entry_2.resp = 33;
		cfg->left_curve.entry_3.move = 66;
		cfg->left_curve.entry_3.resp = 66;
		cfg->left_curve.entry_4.move = 100;
		cfg->left_curve.entry_4.resp = 100;

		cfg->right_curve.entry_1.move = 0;
		cfg->right_curve.entry_1.resp = 0;
		cfg->right_curve.entry_2.move = 33;
		cfg->right_curve.entry_2.resp = 33;
		cfg->right_curve.entry_3.move = 66;
		cfg->right_curve.entry_3.resp = 66;
		cfg->right_curve.entry_4.move = 100;
		cfg->right_curve.entry_4.resp = 100;
	}

	spin_lock_irqsave(&ally_data_lock, flags);
	ally->config = cfg;
	spin_unlock_irqrestore(&ally_data_lock, flags);

	for (sysfs_i = 0; sysfs_i < ARRAY_SIZE(ally_attr_groups); sysfs_i++) {
		ret = sysfs_create_group(&hdev->dev.kobj,
					 &ally_attr_groups[sysfs_i]);
		if (ret < 0) {
			hid_err(hdev, "Failed to create sysfs group '%s': %d\n",
				ally_attr_groups[sysfs_i].name ?: "", ret);
			goto ally_config_create_sysfs_err;
		}
	}

	/*
	 * Skip the calibration, anti-deadzone and response curve groups when
	 * none of the features they expose is supported.
	 */
	if (cfg->user_cal_support || cfg->anti_deadzone_support ||
	    cfg->resp_curve_support) {
		int cal_i;

		for (cal_i = 0; cal_i < ARRAY_SIZE(ally_cal_attr_groups);
		     cal_i++) {
			ret = sysfs_create_group(&hdev->dev.kobj,
						 ally_cal_attr_groups[cal_i]);
			if (ret < 0) {
				hid_err(hdev, "Failed to create sysfs group '%s': %d\n",
					ally_cal_attr_groups[cal_i]->name, ret);
				while (cal_i-- > 0)
					sysfs_remove_group(&hdev->dev.kobj,
							   ally_cal_attr_groups[cal_i]);
				goto ally_config_create_sysfs_err;
			}
		}

		/* All the groups exist now: the error path must remove them. */
		cal_created = ARRAY_SIZE(ally_cal_attr_groups);
	}

	/*
	 * The button attributes carry the remap/macro attributes too, so
	 * they are created for every device with button directories, not
	 * only the ones with turbo support.
	 */
	ret = ally_create_button_attributes(hdev, ally, cfg);
	if (ret < 0) {
		hid_err(hdev, "Failed to create button attributes: %d\n", ret);
		goto ally_config_create_sysfs_err;
	}

	cfg->initialized = true;

	return cfg;
ally_config_create_sysfs_err:
	if (cfg->button_entries)
		ally_remove_button_attributes(hdev, cfg);

	while (cal_created-- > 0)
		sysfs_remove_group(&hdev->dev.kobj,
				   ally_cal_attr_groups[cal_created]);

	spin_lock_irqsave(&ally_data_lock, flags);
	ally->config = NULL;
	spin_unlock_irqrestore(&ally_data_lock, flags);

	/* The sysfs groups are not devm-managed: undo the created ones. */
	while (sysfs_i-- > 0)
		sysfs_remove_group(&hdev->dev.kobj, &ally_attr_groups[sysfs_i]);

ally_config_create_err:
	return ERR_PTR(ret);
}

/**
 * ally_config_remove() - Clean up configuration resources
 * @hdev: HID device
 * @cfg: ally config to clean up, may be NULL
 */
static void ally_config_remove(struct hid_device *hdev, struct ally_config *cfg)
{
	int i;

	if (!cfg || !cfg->initialized)
		return;

	if (cfg->button_entries)
		ally_remove_button_attributes(hdev, cfg);

	for (i = 0; i < ARRAY_SIZE(ally_attr_groups); i++)
		sysfs_remove_group(&hdev->dev.kobj, &ally_attr_groups[i]);

	/*
	 * The calibration groups are removed with the same gating used to
	 * create them, so a device without those capabilities does not
	 * trigger a "not found" warning.
	 */
	if (cfg->user_cal_support || cfg->anti_deadzone_support ||
	    cfg->resp_curve_support) {
		for (i = 0; i < ARRAY_SIZE(ally_cal_attr_groups); i++)
			sysfs_remove_group(&hdev->dev.kobj,
					   ally_cal_attr_groups[i]);
	}
}

/**
 * ally_gamepad_check_ready() - Wait for the gamepad MCU to report ready
 * @ally: ally handheld structure
 * @hdev: HID device
 *
 * This should be called before any remapping attempts, and on driver
 * init/resume, after the asus handshake has been performed on the
 * configuration endpoint.
 *
 * Return: 0 on success, negative errno on failure
 */
static int ally_gamepad_check_ready(struct ally_handheld *ally, struct hid_device *hdev)
{
	u8 payload[] = { 0x00 };
	size_t buf_len;
	int ret;

	for (int i = 0; i < HID_ALLY_READY_MAX_TRIES; i++) {
		u8 *buf __free(kfree) = ally_alloc_cmd(hdev, CMD_CHECK_READY,
						       payload, sizeof(payload), &buf_len);
		if (!buf)
			return -ENOMEM;

		ret = ally_gamepad_send_receive_packet(ally, hdev, buf, buf_len);
		if (ret < 0) {
			hid_dbg(hdev, "ROG Ally check %d/%d failed: %d\n", i,
				HID_ALLY_READY_MAX_TRIES, ret);
			continue;
		}

		if (buf[2] == CMD_CHECK_READY)
			return 0;

		usleep_range(1000, 2000);
	}

	hid_err(hdev, "ROG Ally never responded with a ready\n");
	return -ENODEV;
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
 * Return: true if the event was handled, otherwise false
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

	/*
	 * The size check above only guarantees one valid byte: do not
	 * read the code of a truncated report.
	 */
	if (data[0] == 0x5A) {
		if (size < 2)
			return false;

		input_report_key(input, KEY_PROG1, data[1] == 0x38);
		input_report_key(input, KEY_F16, data[1] == 0xA6);
		input_report_key(input, KEY_F17, data[1] == 0xA7);
		input_report_key(input, KEY_F18, data[1] == 0xA8);
		input_sync(input);

		return data[1] == 0xA6 || data[1] == 0xA7 || data[1] == 0xA8 || data[1] == 0x38;
	}

	if (data[0] != HID_ALLY_X_INPUT_REPORT)
		return false;

	/*
	 * hid-core only guarantees size >= 1 and does not zero-pad short
	 * reports before ->raw_event, so a truncated transfer would leave the
	 * payload below pointing at stale DMA buffer contents.
	 */
	if (size < 1 + sizeof(*in_report))
		return false;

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

	/* The hatswitch byte is device-controlled; treat anything the table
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
	struct hid_device *hdev = input_get_drvdata(dev);

	return hid_hw_open(hdev);
}

static void ally_x_input_close(struct input_dev *dev)
{
	hid_hw_close(input_get_drvdata(dev));
}

/**
 * ally_x_send_ff_report() - Send a force-feedback report to the gamepad
 * @hdev: HID device
 * @buf: buffer containing the report to send
 * @len: length of the report
 *
 * The gamepad interface consumes force-feedback packets as output reports,
 * unlike the config interface which expects feature reports: a rumble packet
 * sent as HID_REQ_SET_REPORT would be rejected by the hardware.
 *
 * The caller must hold ally->intf_mutex, so that a send cannot race with
 * the gamepad interface being unbound and its transport being stopped.
 *
 * Return: count of data transferred, negative if error
 */
static int ally_x_send_ff_report(struct hid_device *hdev,
				 const u8 *buf, size_t len)
{
	u8 *dmabuf __free(kfree) = kmemdup(buf, len, GFP_KERNEL);
	if (!dmabuf)
		return -ENOMEM;

	return hid_hw_output_report(hdev, dmabuf, len);
}

static int ally_x_send_ff_off(struct hid_device *hdev)
{
	return ally_x_send_ff_report(hdev, ALLY_FORCE_FEEDBACK_OFF,
				     sizeof(ALLY_FORCE_FEEDBACK_OFF));
}

static void ally_x_ff_work_fn(struct work_struct *work)
{
	struct ally_handheld *ally =
		container_of(work, struct ally_handheld, ff_work);
	struct hid_device *hdev = NULL;
	struct ff_report report;
	unsigned long flags;
	bool update = false;
	int ret;

	scoped_guard(spinlock_irqsave, &ally->ff_lock) {
		if (ally->update_ff) {
			report = ally->ff_packet;
			ally->update_ff = false;
			update = true;
		}
	}

	if (!update)
		return;

	/*
	 * The hdev pointer is published and cleared under ally_data_lock:
	 * take a reference on it so the gamepad interface cannot be freed
	 * under us while the report is being sent.
	 */
	spin_lock_irqsave(&ally_data_lock, flags);
	hdev = ally->ally_x_hdev;
	if (hdev)
		get_device(&hdev->dev);
	spin_unlock_irqrestore(&ally_data_lock, flags);

	if (!hdev)
		return;

	/* Serialize with the interface removal paths and other senders. */
	scoped_guard(mutex, &ally->intf_mutex) {
		ret = ally_x_send_ff_report(hdev, (u8 *)&report,
					    sizeof(report));
		if (ret < 0)
			hid_err(hdev, "Failed to send force-feedback: %d\n",
				ret);
	}

	put_device(&hdev->dev);
}

static int ally_x_play_effect(struct input_dev *idev, void *data,
			      struct ff_effect *effect)
{
	struct ally_handheld *ally = &ally_drvdata;

	if (effect->type != FF_RUMBLE)
		return 0;

	scoped_guard(spinlock_irqsave, &ally->ff_lock) {
		ally->ff_packet.ff.magnitude_strong =
			effect->u.rumble.strong_magnitude * ALLY_FF_MAX_INTENSITY / 65535;
		ally->ff_packet.ff.magnitude_weak =
			effect->u.rumble.weak_magnitude * ALLY_FF_MAX_INTENSITY / 65535;
		ally->update_ff = true;

		if (ally->ff_work_initialized)
			schedule_work(&ally->ff_work);
	}

	return 0;
}

static struct input_dev *ally_x_alloc_input_dev(struct hid_device *hdev)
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
	input_dev->name = "ASUS ROG Ally X Gamepad";

	input_set_drvdata(input_dev, hdev);
	/*
	 * Let the input core hold the hardware open while the device node
	 * is in use: without these the interface could be runtime-suspended
	 * and drop events.
	 */
	input_dev->open = ally_x_input_open;
	input_dev->close = ally_x_input_close;

	return input_dev;
}

static int ally_x_setup_input(struct hid_device *hdev, struct ally_handheld *ally)
{
	struct input_dev *input = ally_x_alloc_input_dev(hdev);
	unsigned long flags;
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

	input_set_capability(input, EV_KEY, KEY_PROG1);
	input_set_capability(input, EV_KEY, KEY_F16);
	input_set_capability(input, EV_KEY, KEY_F17);
	input_set_capability(input, EV_KEY, KEY_F18);
	input_set_capability(input, EV_KEY, BTN_TRIGGER_HAPPY);
	input_set_capability(input, EV_KEY, BTN_TRIGGER_HAPPY1);

	memcpy(&ally->ff_packet, ALLY_FORCE_FEEDBACK_OFF, sizeof(ally->ff_packet));
	/*
	 * A play_effect() racing the previous teardown can have left the
	 * update latch set: a fresh interface must not inherit it, or the
	 * first rumble work would send a packet nobody asked for.
	 */
	ally->update_ff = false;
	ally->ff_work_initialized = true;

	input_set_capability(input, EV_FF, FF_RUMBLE);

	/*
	 * A registered device advertising FF_RUMBLE without the memless core
	 * behind it would crash input_ff_upload(): fail the whole setup instead.
	 */
	ret = input_ff_create_memless(input, NULL, ally_x_play_effect);
	if (ret) {
		hid_err(hdev, "Failed to create force-feedback: %d\n", ret);
		goto ally_x_setup_input_err;
	}

	/*
	 * Publish the interface before the input device becomes visible to
	 * userspace: an effect uploaded right after registration would
	 * otherwise find a NULL hdev and get dropped.
	 */
	spin_lock_irqsave(&ally_data_lock, flags);
	ally->ally_x_hdev = hdev;
	spin_unlock_irqrestore(&ally_data_lock, flags);

	ret = input_register_device(input);
	if (ret) {
		hid_err(hdev, "Failed to register Ally X gamepad device: %d\n", ret);
		goto ally_x_setup_input_err;
	}

	/* Publish the input_dev only when it is fully set up. */
	spin_lock_irqsave(&ally_data_lock, flags);
	ally->ally_x_input = input;
	spin_unlock_irqrestore(&ally_data_lock, flags);

	return 0;
ally_x_setup_input_err:
	/*
	 * Unpublish like hid_asus_ally_remove() does, intf_mutex held: the
	 * cross-interface senders snapshot ally_x_hdev under ally_data_lock
	 * and send under intf_mutex, so the unpublish must take both in the
	 * same order to keep the handshake meaningful.
	 */
	scoped_guard(mutex, &ally->intf_mutex) {
		spin_lock_irqsave(&ally_data_lock, flags);
		if (ally->ally_x_hdev == hdev)
			ally->ally_x_hdev = NULL;
		spin_unlock_irqrestore(&ally_data_lock, flags);
	}

	input_free_device(input);
	return ret;
}

static int hid_asus_ally_init(struct hid_device *hdev, struct ally_handheld *ally)
{
	struct hid_device *x_hdev;
	struct ally_config *cfg;
	unsigned long flags;
	int ret;

	/*
	 * Snapshot the gamepad interface and send the force-feedback "off"
	 * packet through it. usbhid_stop() frees urbout before NULLing it
	 * while usbhid_output_report() dereferences it unlocked, so a send
	 * overlapping the transport teardown would be a use-after-free: the
	 * device lock is taken around the send because the HID core holds
	 * it across remove() and the hid_hw_stop() that follows, making the
	 * two mutually exclusive. It is taken before intf_mutex, the same
	 * order the core's remove path uses, so no lock inversion exists.
	 */
	spin_lock_irqsave(&ally_data_lock, flags);
	x_hdev = ally->ally_x_hdev;
	if (x_hdev)
		get_device(&x_hdev->dev);
	spin_unlock_irqrestore(&ally_data_lock, flags);

	if (x_hdev) {
		/* Failure at this point is non-critical */
		scoped_guard(mutex, &x_hdev->dev.mutex) {
			scoped_guard(mutex, &ally->intf_mutex) {
				ret = ally_x_send_ff_off(x_hdev);

				if (ret < 0)
					hid_err(hdev,
						"Ally failed to init force-feedback off: %d\n",
						ret);
			}
		}

		put_device(&x_hdev->dev);
	}

	cfg = ally_get_config(ally);
	if (!cfg)
		return 0;

	/* The MCU may have just been reset: restore the cached state. */
	guard(mutex)(&cfg->config_mutex);

	if (cfg->xbox_controller_support) {
		ret = ally_set_xbox_controller(hdev, ally, cfg,
					       cfg->xbox_controller_enabled);
		if (ret < 0)
			hid_warn(hdev, "Failed to apply Xbox controller mode: %d\n",
				 ret);
	}

	/*
	 * An MCU reset switches the gamepad mode back to its default:
	 * send the recorded one first, so that every other setting
	 * restored below is applied on top of the expected mode.
	 */
	ret = ally_set_gamepad_mode(ally, hdev, cfg->gamepad_mode);
	if (ret < 0)
		hid_warn(hdev, "Failed to restore gamepad mode: %d\n", ret);

	/*
	 * The MCU does not keep the vibration intensity across a reset:
	 * send the recorded values again, whichever interface probed.
	 */
	ret = ally_set_vibration_intensity(ally, hdev,
					   cfg->vibration_intensity_left,
					   cfg->vibration_intensity_right);
	if (ret < 0)
		hid_warn(hdev, "Failed to restore vibration intensity: %d\n",
			 ret);

	if (cfg->user_cal_support) {
		ret = ally_set_joystick_thresholds(ally, hdev,
						   cfg->left_deadzone,
						   cfg->left_outer_threshold,
						   cfg->right_deadzone,
						   cfg->right_outer_threshold);
		if (ret < 0)
			hid_warn(hdev,
				 "Failed to restore joystick thresholds: %d\n",
				 ret);

		ret = ally_set_trigger_ranges(ally, hdev,
					      cfg->left_trigger_min,
					      cfg->left_trigger_max,
					      cfg->right_trigger_min,
					      cfg->right_trigger_max);
		if (ret < 0)
			hid_warn(hdev,
				 "Failed to restore trigger ranges: %d\n",
				 ret);
	}

	if (cfg->anti_deadzone_support) {
		ret = ally_set_anti_deadzone(ally, hdev, cfg,
					     cfg->left_anti_deadzone,
					     cfg->right_anti_deadzone);
		if (ret < 0)
			hid_warn(hdev,
				 "Failed to restore anti-deadzone: %d\n",
				 ret);
	}

	if (cfg->resp_curve_support) {
		/*
		 * The MCU does not keep the response curve across a reset:
		 * send the recorded curves again. A write to the sysfs
		 * attribute validates and applies the curve atomically, so
		 * the cache always holds one the controller accepted.
		 */
		ret = ally_set_joystick_resp_curve(ally, hdev, JOYSTICK_LEFT,
						   &cfg->left_curve);
		if (ret < 0)
			hid_warn(hdev,
				 "Failed to restore left response curve: %d\n",
				 ret);

		ret = ally_set_joystick_resp_curve(ally, hdev, JOYSTICK_RIGHT,
						   &cfg->right_curve);
		if (ret < 0)
			hid_warn(hdev,
				 "Failed to restore right response curve: %d\n",
				 ret);
	}

	if (cfg->turbo_support) {
		ret = ally_set_turbo_params(ally, hdev, cfg);
		if (ret < 0)
			hid_warn(hdev,
				 "Failed to restore turbo parameters: %d\n",
				 ret);
	}

	/* The mappings exist only if the button attributes were created. */
	if (cfg->button_entries)
		ally_apply_button_mappings(hdev, ally, cfg);

	return 0;
}

/**
 * hid_asus_ally_raw_event() - Route raw reports from the Ally interfaces
 * @hdev: HID device
 * @ally: ally handheld structure
 * @report: HID report the raw data arrived in
 * @data: raw report buffer
 * @size: length of @data in bytes
 *
 * Called from the raw_event callback, which may run in atomic (URB
 * completion) context: only spinlock-protected accesses to the shared
 * state are allowed here.
 *
 * Return: true if the event was handled, otherwise false
 */
static bool hid_asus_ally_raw_event(struct hid_device *hdev, struct ally_handheld *ally,
				    struct hid_report *report, u8 *data, int size)
{
	struct input_dev *x_input;
	unsigned long flags;
	bool handled;

	if (!ally)
		return false;

	switch (ally_get_endpoint_address(hdev)) {
	case HID_ALLY_X_INTF_IN:
		/*
		 * Take a reference on the input_dev while using it: the
		 * gamepad interface can be unbound concurrently, and its
		 * input_dev is freed with it.
		 */
		spin_lock_irqsave(&ally_data_lock, flags);
		x_input = input_get_device(ally->ally_x_input);
		spin_unlock_irqrestore(&ally_data_lock, flags);

		handled = ally_x_raw_event(x_input, data, size);
		input_put_device(x_input);
		if (handled)
			return true;
		break;
	case HID_ALLY_INTF_CFG_IN:
		if (handle_ally_event(hdev, ally, data, size))
			return true;
		break;
	case HID_ALLY_INTF_KEYBOARD_IN:
		if (handle_ctrl_alt_del(ally, data, size))
			return false;
		break;
	default:
		break;
	}

	return false;
}

/**
 * hid_asus_ally_probe() - Initialize the ROG Ally HID extension
 * @hdev: HID device
 *
 * This module works alongside the main Asus HID driver to handle
 * Ally-specific features and quirks.
 *
 * Return: an ally_handheld struct pointer on success, an ERR_PTR on
 * failure. The caller is not expected to use the returned pointer, but it
 * should check for errors by using IS_ERR and PTR_ERR and pass NULL to
 * other functions if there was an error.
 */
static struct ally_handheld *hid_asus_ally_probe(struct hid_device *hdev)
{
	unsigned long flags;
	int ret, ep = ally_get_endpoint_address(hdev);
	struct usb_device *udev;
	struct asus_drvdata *drvdata;
	struct ally_config *ally_cfg;
	struct hid_input *hidinput;

	if (ep < 0)
		return ERR_PTR(ep);

	if (!hid_is_usb(hdev))
		return ERR_PTR(-ENODEV);

	/*
	 * The ROG Ally controller is integrated into a handheld PC, so at
	 * most one device can exist and the shared global state relies on
	 * that: reject a probe from a different USB device, or a spoofed
	 * peripheral could overwrite the state of the real controller. The
	 * recorded device is dropped when the last interface of the
	 * controller is unbound, so the re-enumeration the embedded
	 * controller performs after a suspend cycle (it cuts the controller
	 * power when powersave is enabled) is still accepted.
	 */
	udev = interface_to_usbdev(to_usb_interface(hdev->dev.parent));
	drvdata = hid_get_drvdata(hdev);

	spin_lock_irqsave(&ally_data_lock, flags);
	if (ally_drvdata.udev && ally_drvdata.udev != udev) {
		spin_unlock_irqrestore(&ally_data_lock, flags);
		hid_err(hdev, "A ROG Ally controller is already connected\n");
		return ERR_PTR(-ENODEV);
	}

	/*
	 * Interfaces of an already connected controller are equally
	 * untrusted: a crafted descriptor could present the same
	 * endpoint twice, and a second probe of one role would evict
	 * the state recorded by the first one, whose input_dev would
	 * then never be unregistered. The probe reservations make the
	 * check hold across the sleeping initialization below, which
	 * runs before the role pointer is published.
	 */
	if ((ep == HID_ALLY_INTF_CFG_IN &&
	     (ally_drvdata.cfg_hdev || ally_drvdata.cfg_probe_in_progress)) ||
	    (ep == HID_ALLY_X_INTF_IN &&
	     (ally_drvdata.ally_x_hdev || ally_drvdata.ally_x_probe_in_progress)) ||
	    (ep == HID_ALLY_INTF_KEYBOARD_IN &&
	     (ally_drvdata.keyboard_hdev || ally_drvdata.keyboard_probe_in_progress))) {
		spin_unlock_irqrestore(&ally_data_lock, flags);
		hid_err(hdev,
			"An interface of a ROG Ally controller is already connected\n");
		return ERR_PTR(-ENODEV);
	}

	/* Reserve the role for as long as the initialization below runs. */
	if (ep == HID_ALLY_INTF_CFG_IN)
		ally_drvdata.cfg_probe_in_progress = true;
	else if (ep == HID_ALLY_X_INTF_IN)
		ally_drvdata.ally_x_probe_in_progress = true;
	else if (ep == HID_ALLY_INTF_KEYBOARD_IN)
		ally_drvdata.keyboard_probe_in_progress = true;

	if (!ally_drvdata.udev) {
		usb_get_dev(udev);
		ally_drvdata.udev = udev;
	}
	spin_unlock_irqrestore(&ally_data_lock, flags);

	/*
	 * The interface initialization sleeps (it performs USB transfers),
	 * so it must not run under ally_data_lock: the role stays reserved
	 * while it runs, and the pointers are published only once it
	 * succeeded.
	 */
	switch (ep) {
	case HID_ALLY_INTF_CFG_IN:
		/*
		 * This function assumes the asus-specific initialization
		 * to have been performed already at this point.
		 */
		ret = ally_gamepad_check_ready(&ally_drvdata, hdev);
		if (ret < 0) {
			hid_err(hdev, "ROG Ally device is not ready: %d\n", ret);
			ally_probe_release_role(ep);
			ally_put_udev_if_orphaned();
			return ERR_PTR(ret);
		}

		/*
		 * Publish the shared state before the configuration creates
		 * its attributes: their callbacks fetch drvdata->rog_ally
		 * first, and the files must work from the moment they exist.
		 * Cleared again on the failure paths below.
		 */
		drvdata->rog_ally = &ally_drvdata;

		ally_cfg = ally_config_create(hdev, &ally_drvdata);
		if (IS_ERR(ally_cfg)) {
			hid_err(hdev, "Failed to create Ally cfg: %ld\n",
				PTR_ERR(ally_cfg));
			drvdata->rog_ally = NULL;
			ally_probe_release_role(ep);
			ally_put_udev_if_orphaned();
			return ERR_PTR(PTR_ERR(ally_cfg));
		}

		ret = hid_asus_ally_init(hdev, &ally_drvdata);
		if (ret < 0) {
			/*
			 * Roll the configuration back like
			 * hid_asus_ally_remove() does: unpublish it under
			 * the lock first, so no sysfs callback can find it
			 * while ally_config_remove() removes the groups that
			 * were created.
			 */
			spin_lock_irqsave(&ally_data_lock, flags);
			ally_drvdata.config = NULL;
			spin_unlock_irqrestore(&ally_data_lock, flags);

			ally_config_remove(hdev, ally_cfg);

			drvdata->rog_ally = NULL;
			ally_probe_release_role(ep);
			ally_put_udev_if_orphaned();
			return ERR_PTR(ret);
		}

		spin_lock_irqsave(&ally_data_lock, flags);
		ally_drvdata.cfg_hdev = hdev;
		ally_drvdata.cfg_probe_in_progress = false;
		spin_unlock_irqrestore(&ally_data_lock, flags);
		break;
	case HID_ALLY_X_INTF_IN:
		/* This will create and populate ally_x_input */
		ret = ally_x_setup_input(hdev, &ally_drvdata);
		if (ret) {
			hid_err(hdev, "Failed to create Ally X gamepad device.\n");
			ally_probe_release_role(ep);
			ally_put_udev_if_orphaned();
			return ERR_PTR(ret);
		}

		/*
		 * Make sure rumble starts disabled: this is the interface that
		 * owns the force-feedback output report. Failure is non-critical.
		 */
		scoped_guard(mutex, &ally_drvdata.intf_mutex) {
			ret = ally_x_send_ff_off(hdev);
			if (ret < 0)
				hid_warn(hdev, "Failed to disable force-feedback: %d\n",
					 ret);
		}

		spin_lock_irqsave(&ally_data_lock, flags);
		ally_drvdata.ally_x_hdev = hdev;
		ally_drvdata.ally_x_probe_in_progress = false;
		spin_unlock_irqrestore(&ally_data_lock, flags);
		break;
	case HID_ALLY_INTF_KEYBOARD_IN:
		spin_lock_irqsave(&ally_data_lock, flags);
		ally_drvdata.keyboard_hdev = hdev;
		ally_drvdata.keyboard_probe_in_progress = false;
		if (!list_empty(&hdev->inputs)) {
			hidinput = list_first_entry(&hdev->inputs, struct hid_input, list);
			ally_drvdata.keyboard_input = hidinput->input;
		}
		spin_unlock_irqrestore(&ally_data_lock, flags);
		break;
	default:
		/* This is normally supposed to happen */
		break;
	}

	return &ally_drvdata;
}

static void hid_asus_ally_remove(struct hid_device *hdev, struct ally_handheld *ally)
{
	struct input_dev *x_input = NULL;
	struct ally_config *cfg = NULL;
	unsigned long flags;
	bool owns_xpad;
	bool owns_cfg;

	if (!ally)
		return;

	/*
	 * Any of the three interfaces can own an input_dev the resume work
	 * reports through, and they are torn down in an arbitrary order, so
	 * drain it before clearing anything. Cancel outside ally_data_lock so
	 * a handler that wants the lock cannot deadlock against us.
	 */
	cancel_delayed_work_sync(&ally->resume_work);

	spin_lock_irqsave(&ally_data_lock, flags);
	owns_xpad = ally->ally_x_hdev == hdev;
	spin_unlock_irqrestore(&ally_data_lock, flags);

	if (owns_xpad) {
		/*
		 * Stop queueing force-feedback work before the gamepad
		 * pointers are cleared: play_effect() tests the flag under the
		 * same lock, so no work can be queued past the cancel below.
		 */
		scoped_guard(spinlock_irqsave, &ally->ff_lock)
			ally->ff_work_initialized = false;

		/*
		 * cancel_work_sync() may sleep: keep it out of ally_data_lock,
		 * but run it before the pointers are cleared so in-flight work
		 * cannot outlive the interface it sends through.
		 */
		cancel_work_sync(&ally->ff_work);

		/*
		 * The input core can no longer stop effects through the
		 * disabled work: quiesce any rumble still playing ourselves,
		 * or the device would keep vibrating after being unbound.
		 *
		 * Serialize the packet with the other force-feedback senders:
		 * intf_mutex is taken again below for the pointer
		 * unpublishing, but the two critical sections never nest.
		 */
		scoped_guard(mutex, &ally->intf_mutex) {
			if (ally_x_send_ff_off(hdev) < 0)
				hid_warn(hdev,
					 "Failed to stop force-feedback\n");
		}
	}

	/*
	 * Serialize with hid_asus_ally_init(): it sends the force-feedback
	 * "off" packet through the gamepad interface recorded here, whose
	 * transport is stopped by hid_hw_stop() as soon as this function
	 * returns. Holding intf_mutex while the gamepad pointers are
	 * unpublished makes init's snapshot-and-send atomic with the
	 * removal: the packet either reaches a transport that is still
	 * running, or is not sent at all. The lock must be released before
	 * the sysfs teardown below, or an in-flight sysfs store blocked on
	 * it would deadlock against kernfs waiting for the callback.
	 */
	scoped_guard(mutex, &ally->intf_mutex) {
		spin_lock_irqsave(&ally_data_lock, flags);
		if (owns_xpad) {
			x_input = ally->ally_x_input;
			ally->ally_x_input = NULL;
			ally->ally_x_hdev = NULL;
		}

		/*
		 * The keyboard interface is torn down before the
		 * config one, and its input_dev is freed with it.
		 * handle_ally_event() and ally_resume_work_fn() both
		 * report keys through it from the config endpoint, so
		 * drop the references here or they dangle.
		 */
		if (ally->keyboard_hdev == hdev) {
			ally->keyboard_input = NULL;
			ally->keyboard_hdev = NULL;
		}

		owns_cfg = ally->cfg_hdev == hdev;
		if (owns_cfg) {
			cfg = ally->config;
			ally->cfg_hdev = NULL;
			ally->config = NULL;
		}

		spin_unlock_irqrestore(&ally_data_lock, flags);
	}

	/*
	 * The config teardown removes sysfs groups and takes sleeping locks:
	 * it must not run under ally_data_lock. The config pointer has been
	 * unpublished above, so no new sysfs callback can find it while the
	 * groups are being removed.
	 */
	if (owns_cfg)
		ally_config_remove(hdev, cfg);

	if (x_input)
		input_unregister_device(x_input);

	/*
	 * Drop the recorded USB device when the last interface of the
	 * controller has been unbound: the driver is then ready to accept
	 * the controller again when it reconnects.
	 */
	ally_put_udev_if_orphaned();
}

static int hid_asus_ally_reset_resume(struct hid_device *hdev, struct ally_handheld *ally)
{
	int ep, ret;

	/*
	 * The extensions failed to probe and the device is operating as a
	 * generic HID device: do not fail the resume because of that.
	 */
	if (!ally)
		return 0;

	ep = ally_get_endpoint_address(hdev);
	if (ep != HID_ALLY_INTF_CFG_IN)
		return 0;

	/*
	 * This function assumes the asus-specific initialization
	 * to have been performed already at this point.
	 */
	ret = ally_gamepad_check_ready(ally, hdev);
	if (ret < 0) {
		hid_err(hdev, "ROG Ally device is not ready: %d\n", ret);
		return ret;
	}

	ret = hid_asus_ally_init(hdev, ally);
	if (ret < 0)
		return ret;

	return 0;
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
		 * Return -1 to suppress further processing by the generic HID
		 * input parser for reports we fully handle for the Gamepad (0x0B):
		 * letting 0x0B reach the default parser creates a generic gamepad
		 * causing Steam Input overlaps (i.e. L1 stuck on screenshot).
		 */
		if (hid_asus_ally_raw_event(hdev, drvdata->rog_ally, report, data, size))
			return -1;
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

static int asus_kbd_set_report(struct hid_device *hdev, const u8 *buf, size_t buf_size)
{
	size_t hw_len = asus_report_len(hdev, buf[0]);

	/* The payload (including the report ID) must fit the device report. */
	if (!hw_len || buf_size > hw_len)
		return -EINVAL;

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

/**
 * asus_kbd_get_report() - Read a report sized from the descriptor
 * @hdev: HID device
 * @report_id: report ID to read
 * @buf: buffer to store the report in
 * @buf_size: size of @buf
 *
 * The transfer is performed at the exact report size the device declares
 * for @report_id. The device may answer with a short read, and only the
 * bytes that fit in @buf are copied into it.
 *
 * Return: 0 on success, negative errno on failure
 */
static int asus_kbd_get_report(struct hid_device *hdev, u8 report_id,
			       u8 *buf, size_t buf_size)
{
	size_t hw_len = asus_report_len(hdev, report_id);
	int ret;

	if (!hw_len)
		return -EINVAL;

	u8 *dmabuf __free(kfree) = kzalloc(hw_len, GFP_KERNEL);
	if (!dmabuf)
		return -ENOMEM;

	ret = hid_hw_raw_request(hdev, report_id, dmabuf, hw_len,
				 HID_FEATURE_REPORT, HID_REQ_GET_REPORT);
	if (ret < 0)
		return ret;

	/* The device may return less than requested (short read). */
	memcpy(buf, dmabuf, min(buf_size, hw_len));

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

	ret = asus_kbd_set_report(hdev, buf, sizeof(buf));
	if (ret < 0) {
		hid_err(hdev, "Asus handshake %02x failed to send: %d\n",
			report_id, ret);
		return ret;
	}

	u8 *readbuf __free(kfree) = kzalloc(hw_len, GFP_KERNEL);
	if (!readbuf)
		return -ENOMEM;

	ret = asus_kbd_get_report(hdev, report_id, readbuf, hw_len);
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

	ret = asus_kbd_set_report(hdev, buf, sizeof(buf));
	if (ret < 0) {
		hid_err(hdev, "Asus failed to send configuration command: %d\n", ret);
		return ret;
	}

	if (!hw_len)
		return -EINVAL;

	u8 *readbuf __free(kfree) = kzalloc(hw_len, GFP_KERNEL);
	if (!readbuf)
		return -ENOMEM;

	ret = asus_kbd_get_report(hdev, report_id, readbuf, hw_len);
	if (ret < 0) {
		hid_err(hdev, "Asus failed to request functions: %d\n", ret);
		return ret;
	}

	*kbd_func = readbuf[6];

	return 0;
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

	for (size_t i = 0; i < ARRAY_SIZE(init); i++) {
		ret = asus_kbd_set_report(hdev, init[i], sizeof(init[i]));
		if (ret < 0)
			return ret;
	}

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
	drvdata->worker = devm_kzalloc(&hdev->dev, sizeof(struct asus_worker), GFP_KERNEL);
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
	size_t hw_len = asus_report_len(hdev, FEATURE_REPORT_ID);
	const u8 request[] = { 0x5a, 0x05, 0x03, 0x31, 0x00, 0x20 };
	int ret;

	if (!hw_len)
		return -EINVAL;

	u8 *response __free(kfree) = kzalloc(hw_len, GFP_KERNEL);
	if (!response)
		return -ENOMEM;

	ret = asus_kbd_set_report(hdev, request, sizeof(request));
	if (ret < 0)
		return ret;

	ret = hid_hw_raw_request(hdev, FEATURE_REPORT_ID, response, hw_len,
				 HID_FEATURE_REPORT, HID_REQ_GET_REPORT);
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
	struct hid_report *report;
	int t;

	for (t = HID_INPUT_REPORT; t <= HID_FEATURE_REPORT; t++) {
		list_for_each_entry(report, &hdev->report_enum[t].report_list, list) {
			if (report->id == report_id)
				return true;
		}
	}

	return false;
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
 * Return: 0 on success, negative errno on failure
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

	ret = asus_kbd_set_report(hdev, unlock, sizeof(unlock));
	if (ret < 0)
		return ret;

	ret = asus_kbd_set_report(hdev, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;

	return asus_kbd_get_report(hdev, FEATURE_KBD_LED_REPORT_ID2, buf, buf_size);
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
 * field separator, and NUL terminates @dst.
 */
static void asus_xgm_info_assign(char *dst, size_t dst_len,
				 const char *src, size_t src_len)
{
	const char *sep = strnchr(src, src_len, ';');
	size_t n = sep ? (size_t)(sep - src) : src_len;

	if (n >= dst_len)
		n = dst_len - 1;

	memcpy(dst, src, n);
	dst[n] = '\0';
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
 * Return: 0 on success, negative errno on failure
 */
static int asus_xgm_get_identity(struct hid_device *hdev,
				 struct asus_xgm_info *info)
{
	size_t len = asus_report_len(hdev, FEATURE_KBD_LED_REPORT_ID2);
	const char *start, *p;
	size_t rem;
	int ret;

	if (!len)
		return -EINVAL;

	u8 *buf __free(kfree) = kzalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = asus_xgm_query(hdev, ASUS_XGM_QUERY_IDENTITY, buf, len);
	if (ret < 0)
		return ret;

	if (len < 4 || buf[1] != ASUS_XGM_CMD_QUERY ||
	    buf[2] != ASUS_XGM_QUERY_IDENTITY)
		return -ENODEV;

	start = (char *)&buf[3];
	rem = strnlen(start, len - 3);
	if (!rem)
		return -ENODEV;

	p = strnstr(start, "MB:", rem);
	if (p)
		asus_xgm_info_assign(info->mainboard, sizeof(info->mainboard),
				     p + 3, rem - (p + 3 - start));
	p = strnstr(start, "SN:", rem);
	if (p)
		asus_xgm_info_assign(info->serial, sizeof(info->serial),
				     p + 3, rem - (p + 3 - start));
	p = strnstr(start, "PRO:", rem);
	if (p)
		asus_xgm_info_assign(info->model, sizeof(info->model),
				     p + 4, rem - (p + 4 - start));
	p = strnstr(start, "PNUM:", rem);
	if (p)
		asus_xgm_info_assign(info->part_number, sizeof(info->part_number),
				     p + 5, rem - (p + 5 - start));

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
 * families, false otherwise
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
 * @tag: three characters tag to look for
 *
 * The version query answers with an 8-byte binary blob followed by
 * "tag, length, data" fields, where GEN holds the station generation and
 * VER the firmware version.
 *
 * Return: 0 on success, -ENOENT if @tag is missing or its data does not
 * fit @dst
 */
static int asus_xgm_tlv_str(char *dst, size_t dst_len, const u8 *buf,
			    size_t len, const char *tag)
{
	size_t i;
	u8 n;

	for (i = 3; i + 4 <= len; i++) {
		if (memcmp(buf + i, tag, 3))
			continue;

		n = buf[i + 3];
		if (i + 4 + n > len || n >= dst_len)
			return -ENOENT;

		memcpy(dst, buf + i + 4, n);
		dst[n] = '\0';

		return 0;
	}

	return -ENOENT;
}

/**
 * asus_xgm_get_version() - Query the firmware version of a station
 * @hdev: HID device
 * @info: identity structure whose generation and firmware_version fields
 * get filled in
 *
 * Return: 0 on success, negative errno on failure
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

	if (len < 4 || buf[1] != ASUS_XGM_CMD_QUERY ||
	    buf[2] != ASUS_XGM_QUERY_VERSION)
		return -ENODEV;

	asus_xgm_tlv_str(info->generation, sizeof(info->generation),
			 buf, len, "GEN");
	asus_xgm_tlv_str(info->firmware_version, sizeof(info->firmware_version),
			 buf, len, "VER");

	/* the 4-part PCI ID of the GPU installed in the station: buf[3..10] */
	if (len < 11)
		return -ENODATA;

	memcpy(info->gpu_id, buf + 3, sizeof(info->gpu_id));

	return 0;
}

/**
 * asus_xgm_drvdata() - Get the drvdata behind an XG Mobile attribute
 * @dev: HID device the attribute is attached to
 *
 * Return: the asus_drvdata of @dev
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
		case 0x10: asus_map_key_clear(KEY_BRIGHTNESSDOWN);	break;
		case 0x20: asus_map_key_clear(KEY_BRIGHTNESSUP);		break;
		case 0x35: asus_map_key_clear(KEY_DISPLAY_OFF);		break;
		case 0x6c: asus_map_key_clear(KEY_SLEEP);		break;
		case 0x7c: asus_map_key_clear(KEY_MICMUTE);		break;
		case 0x82: asus_map_key_clear(KEY_CAMERA);		break;
		case 0x85: asus_map_key_clear(KEY_CAMERA);		break;
		case 0x86: asus_map_key_clear(KEY_PROG1);	break; /* MyASUS key */
		case 0x88: asus_map_key_clear(KEY_RFKILL);			break;
		case 0xb5: asus_map_key_clear(KEY_CALC);			break;
		case 0xc4: asus_map_key_clear(KEY_KBDILLUMUP);		break;
		case 0xc5: asus_map_key_clear(KEY_KBDILLUMDOWN);		break;
		case 0xc7: asus_map_key_clear(KEY_KBDILLUMTOGGLE);	break;
		case 0x4e: asus_map_key_clear(KEY_FN_ESC);		break;
		case 0x7e: asus_map_key_clear(KEY_EMOJI_PICKER);	break;

		case 0x8b: asus_map_key_clear(KEY_PROG1);	break; /* ProArt Creator Hub key */
		case 0x5f: asus_map_key_clear(KEY_PROG2);	break; /* S-shaped programmable key */
		case 0x6b: asus_map_key_clear(KEY_F21);		break; /* ASUS touchpad toggle */
		case 0x38: asus_map_key_clear(KEY_PROG1);	break; /* ROG key */
		case 0x93: asus_map_key_clear(KEY_PROG1);	break; /* ROG Ally X AC button */
		case 0xba: asus_map_key_clear(KEY_PROG2);	break; /* Fn+C ASUS Splendid */
		case 0x5c: asus_map_key_clear(KEY_PROG3);	break; /* Fn+Space Power4Gear */
		case 0x99: asus_map_key_clear(KEY_PROG4);	break; /* Fn+F5 "fan" symbol */
		case 0xae: asus_map_key_clear(KEY_PROG4);	break; /* Fn+F5 "fan" symbol */
		case 0x92: asus_map_key_clear(KEY_CALC);	break; /* Fn+Ret "Calc" symbol */
		case 0xb2: asus_map_key_clear(KEY_PROG2);	break; /* Fn+Left previous aura */
		case 0xb3: asus_map_key_clear(KEY_PROG3);	break; /* Fn+Left next aura */
		case 0x6a: asus_map_key_clear(KEY_F13);		break; /* Screenpad toggle */
		case 0x4b: asus_map_key_clear(KEY_F14);		break; /* Arrows/Pg-Up/Dn toggle */
		case 0xa5: asus_map_key_clear(KEY_F15);		break; /* ROG Ally left back */
		case 0xa6: asus_map_key_clear(KEY_F16);		break; /* ROG Ally QAM button */
		case 0xa7: asus_map_key_clear(KEY_F17);		break; /* ROG Ally ROG long-press */
		case 0xa8: asus_map_key_clear(KEY_F18);		break; /* ROG Ally ROG long-press-release */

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
		case 0xff01: asus_map_key_clear(BTN_1);	break;
		case 0xff02: asus_map_key_clear(BTN_2);	break;
		case 0xff03: asus_map_key_clear(BTN_3);	break;
		case 0xff04: asus_map_key_clear(BTN_4);	break;
		case 0xff05: asus_map_key_clear(BTN_5);	break;
		case 0xff06: asus_map_key_clear(BTN_6);	break;
		case 0xff07: asus_map_key_clear(BTN_7);	break;
		case 0xff08: asus_map_key_clear(BTN_8);	break;
		case 0xff09: asus_map_key_clear(BTN_9);	break;
		case 0xff0a: asus_map_key_clear(BTN_A);	break;
		case 0xff0b: asus_map_key_clear(BTN_B);	break;
		case 0x00f1: asus_map_key_clear(KEY_WLAN);	break;
		case 0x00f2: asus_map_key_clear(KEY_BRIGHTNESSDOWN);	break;
		case 0x00f3: asus_map_key_clear(KEY_BRIGHTNESSUP);	break;
		case 0x00f4: asus_map_key_clear(KEY_DISPLAY_OFF);	break;
		case 0x00f7: asus_map_key_clear(KEY_CAMERA);	break;
		case 0x00f8: asus_map_key_clear(KEY_PROG1);	break;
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
	unsigned char *dmabuf = kmemdup(buf, sizeof(buf), GFP_KERNEL);

	if (!dmabuf) {
		ret = -ENOMEM;
		hid_err(hdev, "Asus failed to alloc dma buf: %d\n", ret);
		return ret;
	}

	ret = hid_hw_raw_request(hdev, dmabuf[0], dmabuf, sizeof(buf),
					HID_FEATURE_REPORT, HID_REQ_SET_REPORT);

	kfree(dmabuf);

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
	int ret;

	info = devm_kzalloc(&hdev->dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	/*
	 * The station reports its identity through the query protocol: the
	 * reported model decides whether the LED interface is registered
	 * and what name it gets.
	 */
	ret = asus_xgm_get_identity(hdev, info);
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

	asus_wmi_egpu_set_vendor(info->gpu_id[0]);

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

	drvdata->xgm_led = devm_kzalloc(&hdev->dev, sizeof(*drvdata->xgm_led), GFP_KERNEL);
	if (!drvdata->xgm_led) {
		ret = -ENOMEM;
		goto asus_xgm_init_err;
	}

	name = devm_kasprintf(&hdev->dev, GFP_KERNEL, "asus:xgm-%s:led",
			      info->model);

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
	sysfs_remove_group(&hdev->dev.kobj, &asus_xgm_attr_group);
	drvdata->xgm_info = NULL;
	drvdata->xgm_led = NULL;
	return ret;
}

static int __maybe_unused asus_resume(struct hid_device *hdev)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	struct ally_handheld *ally = drvdata->rog_ally;
	int ep;

	/*
	 * If we have a backlight listener registered, restore the previous state,
	 * in case of error do not fail: most models restore the backlight
	 * automatically, and the error is non-fatal.
	 */
	if (drvdata->listener.brightness_set)
		asus_kbd_backlight_set(&drvdata->listener, drvdata->kbd_backlight_brightness);

	if (ally && (drvdata->quirks & QUIRK_ROG_ALLY_XPAD)) {
		ep = ally_get_endpoint_address(hdev);
		if (ep == HID_ALLY_INTF_CFG_IN)
			schedule_delayed_work(&ally->resume_work, msecs_to_jiffies(500));
	}

	return 0;
}

static int __maybe_unused asus_reset_resume(struct hid_device *hdev)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);
	int ret;

	if (!drvdata->tp)
		asus_initialize_reports(hdev);

	if (drvdata->tp)
		return asus_start_multitouch(hdev);

	if (drvdata->quirks & QUIRK_ROG_ALLY_XPAD) {
		ret = hid_asus_ally_reset_resume(hdev, drvdata->rog_ally);
		if (ret) {
			hid_err(hdev, "Failed to resume ROG Ally HID extensions: %d\n", ret);
			return ret;
		}
	}

	return 0;
}

static int asus_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct hid_report_enum *rep_enum;
	struct asus_drvdata *drvdata;
	struct ally_handheld *ally;
	struct hid_report *rep;
	bool is_vendor = false;
	int ret;

	drvdata = devm_kzalloc(&hdev->dev, sizeof(*drvdata), GFP_KERNEL);
	if (drvdata == NULL)
		return -ENOMEM;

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

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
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

	/* Laptops keyboard backlight is always at 0x5a */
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
			drvdata->rog_ally = ally;
	}

	/*
	 * For ROG keyboards, skip rename for consistency and ->input check as
	 * some devices do not have inputs.
	 */
	if (drvdata->quirks & QUIRK_ROG_NKEY_KEYBOARD)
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

	if (drvdata->quirks & QUIRK_ROG_ALLY_XPAD)
		hid_asus_ally_remove(hdev, drvdata->rog_ally);

	asus_worker_stop(drvdata->worker);
	hid_hw_stop(hdev);
	return ret;
}

static void asus_remove(struct hid_device *hdev)
{
	struct asus_drvdata *drvdata = hid_get_drvdata(hdev);

	if (drvdata->listener.brightness_set)
		asus_hid_unregister_listener(&drvdata->listener);

	if (drvdata->xgm_info) {
		asus_wmi_egpu_set_vendor(0);
		sysfs_remove_group(&hdev->dev.kobj, &asus_xgm_attr_group);
	}

	if (drvdata->xgm_led)
		devm_led_classdev_unregister(&hdev->dev, &drvdata->xgm_led->cdev);

	if (drvdata->quirks & QUIRK_ROG_ALLY_XPAD)
		hid_asus_ally_remove(hdev, drvdata->rog_ally);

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
	/* For the T100CHI/T90CHI keyboard dock */
	if (drvdata->quirks & (QUIRK_T100CHI | QUIRK_T90CHI)) {
		int rsize_orig;
		int offs;

		if (drvdata->quirks & QUIRK_T100CHI) {
			rsize_orig = 403;
			offs = 388;
		} else {
			rsize_orig = 306;
			offs = 291;
		}

		/*
		 * Change Usage (76h) to Usage Minimum (00h), Usage Maximum
		 * (FFh) and clear the flags in the Input() byte.
		 * Note the descriptor has a bogus 0 byte at the end so we
		 * only need 1 extra byte.
		 */
		if (*rsize == rsize_orig &&
			rdesc[offs] == 0x09 && rdesc[offs + 1] == 0x76) {
			__u8 *new_rdesc;

			new_rdesc = devm_kzalloc(&hdev->dev, rsize_orig + 1,
						 GFP_KERNEL);
			if (!new_rdesc)
				return rdesc;

			hid_info(hdev, "Fixing up %s keyb report descriptor\n",
				drvdata->quirks & QUIRK_T100CHI ?
				"T100CHI" : "T90CHI");

			memcpy(new_rdesc, rdesc, rsize_orig);
			*rsize = rsize_orig + 1;
			rdesc = new_rdesc;

			memmove(rdesc + offs + 4, rdesc + offs + 2, 12);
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
	.reset_resume           = pm_ptr(asus_reset_resume),
	.resume			= pm_ptr(asus_resume),
	.event			= asus_event,
	.raw_event		= asus_raw_event
};

static int __init asus_init(void)
{
	return hid_register_driver(&asus_driver);
}

/*
 * The Ally configuration is not tied to any device lifetime: interface
 * removal keeps it so that it can be re-applied on re-probe. Release it
 * only when the module itself is removed, once no sysfs attribute can
 * reach it anymore.
 */
static void __exit asus_exit(void)
{
	hid_unregister_driver(&asus_driver);

	kfree(ally_config);
	ally_config = NULL;
}

module_init(asus_init);
module_exit(asus_exit);

MODULE_IMPORT_NS("ASUS_WMI");
MODULE_LICENSE("GPL");
