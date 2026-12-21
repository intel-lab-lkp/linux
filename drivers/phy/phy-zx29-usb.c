// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE zx29 USB2 PHY driver
 *
 * Copyright (C) 2026 Stefan Dösinger <stefandoesinger@gmail.com>
 */

#include <dt-bindings/phy/zte,zx297520v3-topcrm.h>
#include <linux/err.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

/* This driver controls the PHY reset bits found in zx297520v3-topcrm register 0x80 and waits for
 * the ready bits in 0x84.
 *
 * More USB related controls can be found in zx297520v3-socsys+0x20 and 0x24:
 *
 * Bit 0: Limits the PHY to USB 1
 * Bit 1: Unknown
 * Bit 2: DWC2 controller endianness
 * Bit 3: DWC2 DMA endianness
 * Bits 7:4: PHY clock adjustments. Adjusting these is necessary if mpll is changed from its default
 *           624 MHz.
 * Bits 9:8: PHY electrical configuration. Setting them both to 1 allows operating in host mode.
 *
 * They are a fairly useless curiosity though. So far no zx297520v3 based device has a working 5v
 * VBUS supply, so host mode only works when injecting power externally. The clock bits are too
 * coarse to be of much use. The default value is 2 (0b0010). Setting it to 1 allows lowering mpll
 * from 624 to about 530 MHz. The next higher setting might be around mpll=718 MHz, but the SoC is
 * not able to operate stably at that frequency anyway.
 */

struct phy_zx29_drv_priv;

struct phy_zx29_phy_priv {
	struct phy_zx29_drv_priv	*drv;
	struct phy			*phy;
	u32				resetflag;
	u32				waitflag;
};

struct phy_zx29_drv_priv {
	struct regmap			*regmap;
	struct phy_zx29_phy_priv	phy[2];
};

static const struct {
	const char			*name;
	u32				resetflag;
	u32				waitflag;
} phy_data[] = {
	{"usb",		0x8, 0x2},
	{"hsic",	0x1, 0x1},
};

#define PHY_ADDR_ZX297520V3		0x80

static int phy_zx29_init(struct phy *phy)
{
	struct phy_zx29_phy_priv *phypriv = phy_get_drvdata(phy);
	struct phy_zx29_drv_priv *priv = phypriv->drv;
	int res;
	u32 val;

	dev_dbg(&phy->dev, "Initializing, reset 0x%x, wait 0x%x\n",
		phypriv->resetflag, phypriv->waitflag);

	/* If the bootloader used the USB device it sometimes fails to re-initialize without a
	 * reset.
	 */
	res = regmap_clear_bits(priv->regmap, PHY_ADDR_ZX297520V3, phypriv->resetflag);
	if (res)
		return res;

	fsleep(10);

	res = regmap_set_bits(priv->regmap, PHY_ADDR_ZX297520V3, phypriv->resetflag);
	if (res)
		return res;

	/* The wait time is usually in the single digit microsecond range, but it can be
	 * considerably longer in some situations. The upper ceiling isn't clear though - 50 us is
	 * not reliably enough, but every time I add timing, the usb wakeup time goes back below 10
	 * us.
	 */
	res = regmap_read_poll_timeout(priv->regmap, PHY_ADDR_ZX297520V3 + 0x4, val,
				       val & phypriv->waitflag, 10, 500);
	if (res) {
		dev_err(&phy->dev, "PHY reset failed: %d\n", res);
		regmap_clear_bits(priv->regmap, PHY_ADDR_ZX297520V3, phypriv->resetflag);
	}

	return res;
}

static int phy_zx29_exit(struct phy *phy)
{
	struct phy_zx29_phy_priv *phypriv = phy_get_drvdata(phy);
	struct phy_zx29_drv_priv *priv = phypriv->drv;

	return regmap_clear_bits(priv->regmap, PHY_ADDR_ZX297520V3, phypriv->resetflag);
}

static const struct phy_ops phy_zx29_ops = {
	.init		= phy_zx29_init,
	.exit		= phy_zx29_exit,
	.owner		= THIS_MODULE,
};

static struct phy *phy_zx29_xlate(struct device *dev,
				const struct of_phandle_args *args)
{
	struct phy_zx29_drv_priv *priv = dev_get_drvdata(dev);

	if (args->args_count != 1)
		return ERR_PTR(-EINVAL);
	if (args->args[0] >= ARRAY_SIZE(priv->phy))
		return ERR_PTR(-EINVAL);

	return priv->phy[args->args[0]].phy;
}

static int phy_zx29_probe(struct platform_device *pdev)
{
	struct phy_provider *phy_provider;
	struct device *dev = &pdev->dev;
	struct phy_zx29_drv_priv *priv;
	unsigned int i;

	platform_device_set_of_node_from_dev(pdev, dev->parent);
	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	platform_set_drvdata(pdev, priv);

	priv->regmap = syscon_node_to_regmap(dev->of_node);
	if (IS_ERR(priv->regmap)) {
		return dev_err_probe(dev, PTR_ERR(priv->regmap),
				     "Failed to get regmap\n");
	}

	for (i = 0; i < ARRAY_SIZE(phy_data); ++i) {
		priv->phy[i].drv = priv;
		priv->phy[i].waitflag = phy_data[i].waitflag;
		priv->phy[i].resetflag = phy_data[i].resetflag;

		priv->phy[i].phy = devm_phy_create(dev, NULL, &phy_zx29_ops);
		if (IS_ERR(priv->phy[i].phy))
			return dev_err_probe(dev, PTR_ERR(priv->phy[i].phy),
					"failed to create %s PHY\n", phy_data[i].name);

		phy_set_drvdata(priv->phy[i].phy, &priv->phy[i]);
	}

	phy_provider = devm_of_phy_provider_register(dev, phy_zx29_xlate);
	return PTR_ERR_OR_ZERO(phy_provider);
}

static const struct platform_device_id phy_zx29_ids[] = {
	{
		.name = "zx297520v3-usb-phy",
	},
	{ }
};
MODULE_DEVICE_TABLE(platform, phy_zx29_ids);

static struct platform_driver phy_zx29_driver = {
	.probe	= phy_zx29_probe,
	.driver	= {
		.name		= "zx297520v3-usb-phy",
		.suppress_bind_attrs = true,
	},
	.id_table = phy_zx29_ids,
};
module_platform_driver(phy_zx29_driver);

MODULE_AUTHOR("Stefan Dösinger <stefandoesinger@gmail.com>");
MODULE_DESCRIPTION("ZTE zx29 USB2 PHY driver");
MODULE_LICENSE("GPL");
