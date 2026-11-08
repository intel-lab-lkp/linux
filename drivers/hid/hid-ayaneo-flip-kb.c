// SPDX-License-Identifier: GPL-2.0
/*
 * HID driver for the AYANEO Flip KB's built-in keyboard backlight
 *
 * The keyboard enumerates as a SiGma Micro USB HID device with two
 * interfaces: a plain boot keyboard and a vendor-defined one carrying a
 * Feature Report (ID 0x41) that controls the RGB backlight. The layout
 * of that report was determined by testing on real hardware:
 *
 *   byte 0: report ID (0x41)
 *   byte 1: blue
 *   byte 2: red
 *   byte 3: green
 *   byte 4: firmware effect select (0 = keep previous report, 1 = static
 *           color, 2 = rainbow cycle, 3 = breathing, other tested values
 *           behave like 1); this driver only ever asks for static color
 *   byte 5: mode, 0 = off, 1 = on (other tested values behave like 1)
 *   byte 6: fixed 0x41
 *   byte 7: fixed 0x5a
 *
 * Copyright (c) 2026 Hijae Song
 */

#include <linux/cleanup.h>
#include <linux/hid.h>
#include <linux/led-class-multicolor.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/slab.h>

#include "hid-ids.h"

#define FLIP_KB_REPORT_ID	0x41
#define FLIP_KB_REPORT_SIZE	8
#define FLIP_KB_MODE_OFF	0
#define FLIP_KB_MODE_STATIC	1
#define FLIP_KB_EFFECT_STATIC	1

struct flip_kb {
	struct hid_device *hdev;
	struct led_classdev_mc mc_led;
	struct mc_subled subled[3];
};

static int flip_kb_send(struct hid_device *hdev, u8 r, u8 g, u8 b, u8 mode)
{
	u8 *buf __free(kfree) = kzalloc(FLIP_KB_REPORT_SIZE, GFP_KERNEL);
	int ret;

	if (!buf)
		return -ENOMEM;

	buf[0] = FLIP_KB_REPORT_ID;
	buf[1] = b;
	buf[2] = r;
	buf[3] = g;
	buf[4] = FLIP_KB_EFFECT_STATIC;
	buf[5] = mode;
	buf[6] = 0x41;
	buf[7] = 0x5a;

	ret = hid_hw_raw_request(hdev, FLIP_KB_REPORT_ID, buf,
				 FLIP_KB_REPORT_SIZE, HID_FEATURE_REPORT,
				 HID_REQ_SET_REPORT);
	return ret < 0 ? ret : 0;
}

static int flip_kb_brightness_set(struct led_classdev *led_cdev,
				  enum led_brightness brightness)
{
	struct led_classdev_mc *mc_led = lcdev_to_mccdev(led_cdev);
	struct flip_kb *kb = container_of(mc_led, struct flip_kb, mc_led);

	if (brightness) {
		led_mc_calc_color_components(mc_led, brightness);
		return flip_kb_send(kb->hdev, kb->subled[0].brightness,
				    kb->subled[1].brightness, kb->subled[2].brightness,
				    FLIP_KB_MODE_STATIC);
	}

	/*
	 * An all-zero color combined with mode=off makes the keyboard's
	 * own Fn+Space toggle stop responding until a non-zero report is
	 * sent again. mode=off already blanks the backlight regardless of
	 * the color bytes, so send the configured intensities unscaled
	 * instead of collapsing them to zero.
	 */
	return flip_kb_send(kb->hdev, kb->subled[0].intensity,
			    kb->subled[1].intensity, kb->subled[2].intensity,
			    FLIP_KB_MODE_OFF);
}

static int flip_kb_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct flip_kb *kb;
	int ret, i;

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	/*
	 * Both interfaces match this driver, which keeps hid-generic from
	 * binding to them, so the boot keyboard interface must be started
	 * normally and left alone.
	 */
	if (!hid_validate_values(hdev, HID_FEATURE_REPORT, FLIP_KB_REPORT_ID,
				 0, 1))
		return hid_hw_start(hdev, HID_CONNECT_DEFAULT);

	kb = devm_kzalloc(&hdev->dev, sizeof(*kb), GFP_KERNEL);
	if (!kb)
		return -ENOMEM;

	kb->hdev = hdev;
	hid_set_drvdata(hdev, kb);

	kb->subled[0].color_index = LED_COLOR_ID_RED;
	kb->subled[1].color_index = LED_COLOR_ID_GREEN;
	kb->subled[2].color_index = LED_COLOR_ID_BLUE;
	for (i = 0; i < 3; i++)
		kb->subled[i].intensity = 255;

	kb->mc_led.subled_info = kb->subled;
	kb->mc_led.num_colors = 3;
	kb->mc_led.led_cdev.name = "ayaneo:rgb:" LED_FUNCTION_KBD_BACKLIGHT;
	kb->mc_led.led_cdev.max_brightness = 255;
	/* Keep the backlight lit across driver unbind instead of blanking it. */
	kb->mc_led.led_cdev.flags = LED_RETAIN_AT_SHUTDOWN;
	kb->mc_led.led_cdev.brightness_set_blocking = flip_kb_brightness_set;

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret)
		return ret;

	ret = led_classdev_multicolor_register(&hdev->dev, &kb->mc_led);
	if (ret)
		hid_hw_stop(hdev);

	return ret;
}

static void flip_kb_remove(struct hid_device *hdev)
{
	struct flip_kb *kb = hid_get_drvdata(hdev);

	/* Unregister the LED before the transport goes away. */
	if (kb)
		led_classdev_multicolor_unregister(&kb->mc_led);

	hid_hw_stop(hdev);
}

static const struct hid_device_id flip_kb_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_SIGMA_MICRO,
			 USB_DEVICE_ID_SIGMA_MICRO_AYANEO_FLIP_KB) },
	{ }
};
MODULE_DEVICE_TABLE(hid, flip_kb_devices);

static struct hid_driver flip_kb_driver = {
	.name = "ayaneo-flip-kb",
	.id_table = flip_kb_devices,
	.probe = flip_kb_probe,
	.remove = flip_kb_remove,
};
module_hid_driver(flip_kb_driver);

MODULE_AUTHOR("Hijae Song <hijae99@gmail.com>");
MODULE_DESCRIPTION("HID driver for the AYANEO Flip KB keyboard backlight");
MODULE_LICENSE("GPL");
