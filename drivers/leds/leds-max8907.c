// SPDX-License-Identifier: GPL-2.0-only

#include <linux/err.h>
#include <linux/leds.h>
#include <linux/mfd/max8907.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

struct max8907_led_data {
	struct max8907 *max8907;
	struct regmap *regmap;
	struct led_classdev cdev;
};

static enum led_brightness max8907_led_get_brightness(struct led_classdev *cdev)
{
	struct max8907_led_data *ddata = container_of(cdev, struct max8907_led_data, cdev);
	unsigned int brightness_lvl;
	int ret;

	ret = regmap_read(ddata->regmap, MAX8907_REG_WLED_CNTL, &brightness_lvl);
	if (ret)
		return LED_OFF;

	return brightness_lvl;
}

static int max8907_led_set_brightness(struct led_classdev *cdev,
				      enum led_brightness brightness)
{
	struct max8907_led_data *ddata = container_of(cdev, struct max8907_led_data, cdev);
	int brightness_lvl, ret;

	brightness_lvl = clamp(brightness, LED_OFF, LED_FULL);

	if (brightness_lvl) {
		ret = regmap_write(ddata->regmap, MAX8907_REG_WLED_CNTL, brightness_lvl);
		if (ret)
			return ret;
	}

	return regmap_update_bits(ddata->regmap, MAX8907_REG_WLED_MODE_CNTL,
				  LED_ON, brightness_lvl ? LED_ON : LED_OFF);
}

static int max8907_led_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct max8907 *max8907 = dev_get_drvdata(dev->parent);
	struct max8907_led_data *ddata;

	ddata = devm_kzalloc(dev, sizeof(*ddata), GFP_KERNEL);
	if (!ddata)
		return -ENOMEM;

	ddata->max8907 = max8907;
	ddata->regmap = max8907->regmap_gen;

	platform_set_drvdata(pdev, ddata);

	ddata->cdev.brightness = LED_OFF;
	ddata->cdev.flags = LED_CORE_SUSPENDRESUME;
	ddata->cdev.max_brightness = LED_FULL;
	ddata->cdev.name = dev_name(dev);

	ddata->cdev.brightness_get = max8907_led_get_brightness;
	ddata->cdev.brightness_set_blocking = max8907_led_set_brightness;

	return devm_led_classdev_register(dev->parent, &ddata->cdev);
}

static struct platform_driver max8907_led_driver = {
	.driver.name = "max8907-leds",
	.probe = max8907_led_probe,
};
module_platform_driver(max8907_led_driver);

MODULE_AUTHOR("Svyatolsav Ryhel <clamor95@gmail.com>");
MODULE_DESCRIPTION("MAX8907 LED driver");
MODULE_LICENSE("GPL");
