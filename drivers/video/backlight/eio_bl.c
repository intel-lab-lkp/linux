// SPDX-License-Identifier: GPL-2.0-only
/*
 * Backlight driver for Advantech EIO Embedded controller.
 *
 * Copyright (C) 2025 Advantech Corporation. All rights reserved.
 */

#include <linux/backlight.h>
#include <linux/errno.h>
#include <linux/mfd/core.h>
#include <linux/mfd/eio.h>
#include <linux/module.h>
#include <linux/uaccess.h>

#define PMC_BL_WRITE		0x20
#define PMC_BL_READ		0x21

#define BL_CTRL_STATUS		0x00
#define BL_CTRL_ENABLE		0x12
#define BL_CTRL_ENABLE_INVERT	0x13
#define BL_CTRL_DUTY		0x14
#define BL_CTRL_INVERT		0x15
#define BL_CTRL_FREQ		0x16

#define BL_MAX			2

#define BL_STATUS_AVAIL		0x01
#define BL_ENABLE_OFF		0x00
#define BL_ENABLE_ON		0x01
#define BL_ENABLE_AUTO		BIT(1)

#define THERMAL_MAX		100

struct eio_bl_dev {
	struct device *mfd;
	u32 bri_freq;
	u8 bri_invert;
	u8 bl_power_invert;
	u8 status;
	u8 enabled;
	u8 id;
};

static int pmc_write(struct device *mfd, u8 ctrl, u8 dev_id, void *data)
{
	struct pmc_op op = {
		.cmd       = PMC_BL_WRITE,
		.control   = ctrl,
		.device_id = dev_id,
		.payload   = (u8 *)data,
		.size      = (ctrl == BL_CTRL_FREQ) ? 4 : 1,
	};

	return eio_core_pmc_operation(mfd, &op);
}

static int pmc_read(struct device *mfd, u8 ctrl, u8 dev_id, void *data)
{
	struct pmc_op op = {
		.cmd       = PMC_BL_READ,
		.control   = ctrl,
		.device_id = dev_id,
		.payload   = (u8 *)data,
		.size      = (ctrl == BL_CTRL_FREQ) ? 4 : 1,
	};

	return eio_core_pmc_operation(mfd, &op);
}

static int bl_update_status(struct backlight_device *bl)
{
	struct eio_bl_dev *eio_bl = bl_get_data(bl);
	u8 duty = clamp_val(backlight_get_brightness(bl), 0, THERMAL_MAX);
	u8 sw = !(backlight_is_blank(bl));
	int ret;

	/* Setup PWM duty */
	ret = pmc_write(eio_bl->mfd, BL_CTRL_DUTY, eio_bl->id, &duty);
	if (ret)
		return ret;

	/* Setup backlight enable pin */
	return pmc_write(eio_bl->mfd, BL_CTRL_ENABLE, eio_bl->id, &sw);
}

static int bl_get_brightness(struct backlight_device *bl)
{
	struct eio_bl_dev *eio_bl = bl_get_data(bl);
	u8 duty = 0;
	int ret;

	ret = pmc_read(eio_bl->mfd, BL_CTRL_DUTY, eio_bl->id, &duty);

	if (ret)
		return ret;

	return duty;
}

static const struct backlight_ops bl_ops = {
	.get_brightness = bl_get_brightness,
	.update_status	= bl_update_status,
	.options	= BL_CORE_SUSPENDRESUME,
};

static int bl_init(struct eio_bl_dev *eio_bl, int id,
		   struct backlight_properties *props)
{
	int ret;
	struct device *dev = eio_bl->mfd;

	/* Check EC-supported backlight */
	ret = pmc_read(dev, BL_CTRL_STATUS, id, &eio_bl->status);
	if (ret)
		return ret;

	if (!(eio_bl->status & BL_STATUS_AVAIL)) {
		dev_dbg(dev, "eio_bl%d hardware report disabled.\n", id);
		return -ENODEV;
	}

	ret = pmc_read(dev, BL_CTRL_DUTY, id, &props->brightness);
	if (ret)
		return ret;

	ret = pmc_read(dev, BL_CTRL_INVERT, id, &eio_bl->bri_invert);
	if (ret)
		return ret;

	ret = pmc_read(dev, BL_CTRL_FREQ, id, &eio_bl->bri_freq);
	if (ret)
		return ret;

	ret = pmc_read(dev, BL_CTRL_ENABLE_INVERT, id, &eio_bl->bl_power_invert);
	if (ret)
		return ret;

	/* Read power state */
	ret = pmc_read(dev, BL_CTRL_ENABLE, id, &eio_bl->enabled);
	if (ret)
		return ret;

	props->power = eio_bl->enabled ? BACKLIGHT_POWER_ON : BACKLIGHT_POWER_OFF;

	return 0;
}

static int bl_probe(struct platform_device *pdev)
{
	u8 id;
	struct device *dev = &pdev->dev;
	struct eio_dev *eio_dev = dev_get_drvdata(dev->parent);

	if (!eio_dev) {
		dev_err(dev, "eio_core not present\n");
		return -ENODEV;
	}

	for (id = 0; id < BL_MAX; id++) {
		int ret;
		char name[32];
		struct backlight_properties props;
		struct eio_bl_dev *eio_bl;
		struct backlight_device *bl;

		memset(&props, 0, sizeof(props));
		props.type           = BACKLIGHT_RAW;
		props.max_brightness = THERMAL_MAX;
		props.power          = BACKLIGHT_POWER_OFF;
		props.brightness     = props.max_brightness;
		props.scale	     = BACKLIGHT_SCALE_NON_LINEAR;

		eio_bl = devm_kzalloc(dev, sizeof(*eio_bl), GFP_KERNEL);
		if (!eio_bl)
			return -ENOMEM;

		eio_bl->mfd = dev->parent;
		eio_bl->id  = id;

		ret = bl_init(eio_bl, id, &props);
		if (ret) {
			dev_dbg(dev, "%d No Backlight %u enabled!\n", ret, id);
			continue;
		}

		snprintf(name, sizeof(name), "%s%u", pdev->name, id);

		bl = devm_backlight_device_register(dev, name, dev, eio_bl, &bl_ops, &props);
		if (IS_ERR(bl)) {
			ret = PTR_ERR(bl);
			if (ret == -EPROBE_DEFER)
				return ret;

			dev_err(dev, "register %s failed: %d\n", name, ret);
			continue;
		}
	}

	return 0;
}

static struct platform_driver bl_driver = {
	.probe  = bl_probe,
	.driver = {
		.name = "eio_bl",
	},
};

module_platform_driver(bl_driver);

MODULE_AUTHOR("Wenkai Chung <wenkai.chung@advantech.com.tw>");
MODULE_AUTHOR("Ramiro Oliveira <ramiro.oliveira@advantech.com>");
MODULE_DESCRIPTION("Backlight driver for Advantech EIO embedded controller");
MODULE_LICENSE("GPL");
