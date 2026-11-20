// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 Pengutronix
 *
 * Author: Steffen Trumtrar <kernel@pengutronix.de>
 */

#include <linux/led-class-multicolor.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_platform.h>
#include <linux/property.h>
#include <linux/regmap.h>

#include "leds-lp5860.h"

static struct lp5860_led *mcled_cdev_to_led(struct led_classdev_mc *mc_cdev)
{
	return container_of(mc_cdev, struct lp5860_led, mc_cdev);
}

// Per the datasheet for the TI LP5860 the DOT_ONOFFn registers group the 18
// current sink lines across 3 registers, starting at offset 0x43.
// From https://www.ti.com/lit/ds/symlink/lp5860.pdf:
//
// |  Register   | Address |    D7   |    D6   |    D5   |    D4   |    D3   |    D2   |    D1   |    D0   |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// | DOT_ONOFF0  |  043h   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |
// |             |         |  L0-CS7 |  L0-CS6 |  L0-CS5 |  L0-CS4 |  L0-CS3 |  L0-CS2 |  L0-CS1 |  L0-CS0 |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// | DOT_ONOFF1  |  044h   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |
// |             |         | L0-CS15 | L0-CS14 | L0-CS13 | L0-CS12 | L0-CS11 | L0-CS10 |  L0-CS9 |  L0-CS8 |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// | DOT_ONOFF2  |  045h   | Reserved                                                  |   Dot   |   Dot   |
// |             |         |                                                           | L0-CS17 | L0-CS16 |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// | DOT_ONOFF3  |  046h   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |
// |             |         |  L1-CS7 |  L1-CS6 |  L1-CS5 |  L1-CS4 |  L1-CS3 |  L1-CS2 |  L1-CS1 |  L1-CS0 |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// | DOT_ONOFF4  |  047h   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |
// |             |         | L1-CS15 | L1-CS14 | L1-CS13 | L1-CS12 | L1-CS11 | L1-CS10 |  L1-CS9 |  L1-CS8 |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// | DOT_ONOFF5  |  048h   | Reserved                                                  |   Dot   |   Dot   |
// |             |         |                                                           | L1-CS17 | L1-CS16 |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// ... (049h ... 060h)
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// | DOT_ONOFF30 |  061h   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |
// |             |         | L10-CS7 | L10-CS6 | L10-CS5 | L10-CS4 | L10-CS3 | L10-CS2 | L10-CS1 | L10-CS0 |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// | DOT_ONOFF31 |  062h   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |   Dot   |
// |             |         |L10-CS15 |L10-CS14 |L10-CS13 |L10-CS12 |L10-CS11 |L10-CS10 | L10-CS9 | L10-CS8 |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
// | DOT_ONOFF32 |  063h   | Reserved                                                  |   Dot   |   Dot   |
// |             |         |                                                           |L10-CS17 |L10-CS16 |
// +-------------+---------+---------+---------+---------+---------+---------+---------+---------+---------+
//
// LP5860_MAX_LED_CONSTANT is the number of LEDs per line.
// LP5860_MAX_DOT_ONOFF_GROUP_NUM is the number of LEDs per register.
// These are 18 and 8, respectively, for the LP5860.
//
// So to calculate which register to write, we do the following:
//
//   Which line? (NOTE: integer division, rounding to 0)
//     line = dot / LP5860_MAX_LED_CONSTANT
//
//   Which current sink channel on the line?
//     channel = dot % LP5860_MAX_LED_CONSTANT
//
//   Number of registers per line:
//     ceil(LP5860_MAX_LED_CONSTANT / LP5860_MAX_DOT_ONOFF_GROUP_NUM)
//
//   Starting register for the line:
//     line * DIV_ROUND_UP(LP5860_MAX_LED_CONSTANT, LP5860_MAX_DOT_ONOFF_GROUP_NUM)
//
//   Offset within the line:
//     channel / LP5860_MAX_DOT_ONOFF_GROUP_NUM
static int lp5860_set_dot_onoff(struct lp5860_led *led, unsigned int dot, bool enable)
{
	unsigned int line = dot / LP5860_MAX_LED_CONSTANT;
	unsigned int channel = dot % LP5860_MAX_LED_CONSTANT;

	// Calculate the register offset.
	unsigned int offset = line * DIV_ROUND_UP(LP5860_MAX_LED_CONSTANT, LP5860_MAX_DOT_ONOFF_GROUP_NUM) +
		channel / LP5860_MAX_DOT_ONOFF_GROUP_NUM;

	// The bit within the register.
	unsigned int mask = BIT(channel % LP5860_MAX_DOT_ONOFF_GROUP_NUM);

	if (dot > LP5860_MAX_LED)
		return -EINVAL;

	return regmap_update_bits(led->chip->regmap,
				  LP5860_REG_DOT_ONOFF_START + offset, mask,
				  enable ? LP5860_DOT_ALL_ON : LP5860_DOT_ALL_OFF);
}

static int lp5860_set_mc_brightness(struct led_classdev *cdev,
				    enum led_brightness brightness)
{
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(cdev);
	struct lp5860_led *led = mcled_cdev_to_led(mc_cdev);

	led_mc_calc_color_components(mc_cdev, brightness);

	guard(mutex)(&led->chip->lock);
	for (int i = 0; i < led->mc_cdev.num_colors; i++) {
		unsigned int channel = mc_cdev->subled_info[i].channel;
		unsigned int led_brightness = mc_cdev->subled_info[i].brightness;
		int ret;

		ret = lp5860_set_dot_onoff(led, channel, !!led_brightness);
		if (ret)
			return ret;

		ret = regmap_write(led->chip->regmap,
				   LP5860_REG_PWM_BRI_START + channel, led_brightness);
		if (ret)
			return ret;
	}

	return 0;
}

static int lp5860_chip_enable(struct lp5860 *lp, bool enable)
{
	guard(mutex)(&lp->lock);
	return regmap_write(lp->regmap, LP5860_REG_CHIP_EN, enable);
}

static int lp5860_led_init(struct lp5860_led *led, struct fwnode_handle *fwnode,
			   unsigned int channel)
{
	enum led_default_state default_state;
	unsigned int brightness;
	int ret;

	guard(mutex)(&led->chip->lock);
	ret = regmap_read(led->chip->regmap, LP5860_REG_PWM_BRI_START + channel, &brightness);
	if (ret)
		return ret;

	default_state = led_init_default_state_get(fwnode);

	switch (default_state) {
	case LEDS_DEFSTATE_ON:
		led->brightness = LP5860_MAX_BRIGHTNESS;
		break;
	case LEDS_DEFSTATE_KEEP:
		led->brightness = min(brightness, LP5860_MAX_BRIGHTNESS);
		break;
	default:
		led->brightness = 0;
		break;
	}

	return 0;
}

static int lp5860_iterate_subleds(struct lp5860_led *led, struct led_init_data *init_data)
{
	struct fwnode_handle *led_node = NULL;
	struct fwnode_handle *multi_led = init_data->fwnode;
	int subled = 0;

	fwnode_for_each_child_node(multi_led, led_node) {
		u32 channel;
		u32 color_index;
		int ret;

		ret = fwnode_property_read_u32(led_node, "color", &color_index);
		if (ret) {
			dev_err_probe(led->chip->dev, ret,
				      "%pfwP: Cannot read 'color' property. Skipping.\n", led_node);
			fwnode_handle_put(led_node);
			return ret;
		}

		ret = fwnode_property_read_u32(led_node, "reg", &channel);
		if (ret < 0 || channel > LP5860_MAX_LED) {
			dev_err_probe(led->chip->dev, ret,
				      "%pfwP: 'reg' property is missing. Skipping.\n", led_node);
			fwnode_handle_put(led_node);
			return ret;
		}

		led->mc_cdev.subled_info[subled].color_index = color_index;
		led->mc_cdev.subled_info[subled].channel = channel;
		ret = lp5860_led_init(led, init_data->fwnode, channel);
		if (ret) {
			dev_err_probe(led->chip->dev, ret,
				      "%pfwP: Failed to init LED\n", led_node);
			fwnode_handle_put(led_node);
			return ret;
		}

		subled++;
	}

	return 0;
}

static int lp5860_init_dt(struct lp5860 *lp)
{
	struct led_init_data init_data = {};
	struct led_classdev *led_cdev;
	struct mc_subled *mc_led_info;
	struct lp5860_led *led;
	int led_index = 0;
	int chan;
	int ret;

	device_for_each_child_node_scoped(lp->dev, multi_led) {
		led = &lp->leds[led_index];

		init_data.fwnode = multi_led;

		/* Count the number of channels in this multi_led */
		chan = fwnode_get_child_node_count(multi_led);
		if (!chan || chan > LP5860_MAX_LED_CHANNELS)
			return -EINVAL;

		led->mc_cdev.num_colors = chan;

		mc_led_info = devm_kcalloc(lp->dev, chan, sizeof(*mc_led_info), GFP_KERNEL);
		if (!mc_led_info)
			return -ENOMEM;

		led->chip = lp;
		led->mc_cdev.subled_info = mc_led_info;
		led_cdev = &led->mc_cdev.led_cdev;
		led_cdev->max_brightness = LP5860_MAX_BRIGHTNESS;
		led_cdev->brightness_set_blocking = lp5860_set_mc_brightness;

		ret = lp5860_iterate_subleds(led, &init_data);
		if (ret)
			continue;

		ret = lp5860_set_mc_brightness(&led->mc_cdev.led_cdev, led->brightness);
		if (ret)
			return dev_err_probe(lp->dev, ret, "%pfwP: Failed to set Multi-Color brightness\n",
					     multi_led);

		ret = devm_led_classdev_multicolor_register_ext(lp->dev, &led->mc_cdev, &init_data);
		if (ret)
			return dev_err_probe(lp->dev, ret, "%pfwP: Failed to register Multi-Color LEDs\n",
					     multi_led);
		led_index++;
	}

	return 0;
}

int lp5860_device_init(struct device *dev)
{
	struct lp5860 *lp = dev_get_drvdata(dev);
	int ret;

	ret = lp5860_chip_enable(lp, LP5860_CHIP_ENABLE);
	if (ret)
		return ret;

	/*
	 * Set to 8-bit PWM data without VSYNC.
	 * Data is sent out for display instantly after received.
	 */
	mutex_lock(&lp->lock);
	ret = regmap_update_bits(lp->regmap, LP5860_REG_DEV_INITIAL, LP5860_MODE_MASK,
				 LP5860_MODE_1 << LP5860_MODE_SHIFT);
	mutex_unlock(&lp->lock);
	if (ret)
		goto err_disable;

	ret = lp5860_init_dt(lp);
	if (ret)
		goto err_disable;

	return 0;

err_disable:
	lp5860_chip_enable(lp, LP5860_CHIP_DISABLE);
	return ret;
}
EXPORT_SYMBOL_GPL(lp5860_device_init);

void lp5860_device_remove(struct device *dev)
{
	struct lp5860 *lp = dev_get_drvdata(dev);

	lp5860_chip_enable(lp, LP5860_CHIP_DISABLE);
}
EXPORT_SYMBOL_GPL(lp5860_device_remove);

MODULE_AUTHOR("Steffen Trumtrar <kernel@pengutronix.de>");
MODULE_DESCRIPTION("TI LP5860 RGB LED core driver");
MODULE_LICENSE("GPL");
