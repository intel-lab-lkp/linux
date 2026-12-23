// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for the Cirrus EP93xx lcd backlight
 *
 * Copyright (c) 2010 H Hartley Sweeten <hsweeten@visionengravers.com>
 *
 * This driver controls the pulse width modulated brightness control output,
 * BRIGHT, on the Cirrus EP9307, EP9312, and EP9315 processors.
 */

#include <linux/backlight.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define EP93XX_BRIGHTNESS_REG		0x28
#define EP93XX_MAX_COUNT		255
#define EP93XX_MAX_BRIGHT		255
#define EP93XX_DEF_BRIGHT		128

struct ep93xxbl {
	struct regmap *regmap;
	int brightness;
};

static int ep93xxbl_set(struct backlight_device *bl, int brightness)
{
	struct ep93xxbl *ep93xxbl = bl_get_data(bl);
	int ret;

	ret = regmap_write(ep93xxbl->regmap, EP93XX_BRIGHTNESS_REG,
			   (brightness << 8) | EP93XX_MAX_COUNT);
	if (ret)
		return ret;

	ep93xxbl->brightness = brightness;

	return 0;
}

static int ep93xxbl_update_status(struct backlight_device *bl)
{
	return ep93xxbl_set(bl, backlight_get_brightness(bl));
}

static int ep93xxbl_get_brightness(struct backlight_device *bl)
{
	struct ep93xxbl *ep93xxbl = bl_get_data(bl);

	return ep93xxbl->brightness;
}

static const struct backlight_ops ep93xxbl_ops = {
	.update_status	= ep93xxbl_update_status,
	.get_brightness	= ep93xxbl_get_brightness,
};

static int ep93xxbl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ep93xxbl *ep93xxbl;
	struct backlight_device *bl;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = EP93XX_MAX_BRIGHT,
	};

	ep93xxbl = devm_kzalloc(dev, sizeof(*ep93xxbl), GFP_KERNEL);
	if (!ep93xxbl)
		return -ENOMEM;

	ep93xxbl->regmap = dev_get_regmap(dev->parent, NULL);
	if (!ep93xxbl->regmap)
		return -ENODEV;

	bl = devm_backlight_device_register(dev, pdev->name, dev, ep93xxbl,
					    &ep93xxbl_ops, &props);
	if (IS_ERR(bl))
		return PTR_ERR(bl);

	bl->props.brightness = EP93XX_DEF_BRIGHT;

	platform_set_drvdata(pdev, bl);

	ep93xxbl_update_status(bl);

	return 0;
}

static int ep93xxbl_suspend(struct device *dev)
{
	struct backlight_device *bl = dev_get_drvdata(dev);

	return ep93xxbl_set(bl, 0);
}

static int ep93xxbl_resume(struct device *dev)
{
	struct backlight_device *bl = dev_get_drvdata(dev);

	backlight_update_status(bl);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(ep93xxbl_pm_ops, ep93xxbl_suspend,
				ep93xxbl_resume);

static struct platform_driver ep93xxbl_driver = {
	.driver		= {
		.name	= "ep93xx-bl",
		.pm	= pm_sleep_ptr(&ep93xxbl_pm_ops),
	},
	.probe		= ep93xxbl_probe,
};

module_platform_driver(ep93xxbl_driver);

MODULE_DESCRIPTION("EP93xx Backlight Driver");
MODULE_AUTHOR("H Hartley Sweeten <hsweeten@visionengravers.com>");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:ep93xx-bl");
