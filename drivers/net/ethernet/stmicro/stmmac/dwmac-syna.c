// SPDX-License-Identifier: GPL-2.0
/*
 * Synaptics DWMAC platform driver
 *
 * Copyright (C) 2026 Jisheng Zhang <jszhang@kernel.org>
 *
 */

#include <linux/bitfield.h>
#include <linux/module.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include "stmmac_platform.h"

#define CTL_PHY_INTF_SEL	GENMASK(4, 1)
#define CTL_PHY_INTF_RGMII	FIELD_PREP(CTL_PHY_INTF_SEL, 1)
#define CTL_PHY_INTF_RMII	FIELD_PREP(CTL_PHY_INTF_SEL, 4)

struct syna_dwmac {
	struct plat_stmmacenet_data *plat;
	struct regmap *regmap;
	u32 rgmii_ctl;
	struct device *dev;
};

static int syna_dwmac_set_phy_if(struct plat_stmmacenet_data *plat)
{
	struct syna_dwmac *dwmac = plat->bsp_priv;
	u32 phyif;

	switch (plat->phy_interface) {
	case PHY_INTERFACE_MODE_RMII:
		phyif = CTL_PHY_INTF_RMII;
		break;
	case PHY_INTERFACE_MODE_RGMII:
	case PHY_INTERFACE_MODE_RGMII_ID:
	case PHY_INTERFACE_MODE_RGMII_TXID:
	case PHY_INTERFACE_MODE_RGMII_RXID:
		phyif = CTL_PHY_INTF_RGMII;
		break;
	default:
		dev_err(dwmac->dev, "unsupported phy interface %s\n",
			phy_modes(plat->phy_interface));
		return -EINVAL;
	}

	return regmap_update_bits(dwmac->regmap, dwmac->rgmii_ctl, CTL_PHY_INTF_SEL, phyif);
}

static int syna_dwmac_init(struct device *dev, void *priv)
{
	struct syna_dwmac *dwmac = priv;

	return syna_dwmac_set_phy_if(dwmac->plat);
}

static int syna_dwmac_probe(struct platform_device *pdev)
{
	struct stmmac_resources stmmac_res;
	struct plat_stmmacenet_data *plat;
	struct syna_dwmac *dwmac;
	int ret;

	ret = stmmac_get_platform_resources(pdev, &stmmac_res);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to get resources\n");

	plat = devm_stmmac_probe_config_dt(pdev, stmmac_res.mac);
	if (IS_ERR(plat))
		return dev_err_probe(&pdev->dev, PTR_ERR(plat),
				     "dt configuration failed\n");

	dwmac = devm_kzalloc(&pdev->dev, sizeof(*dwmac), GFP_KERNEL);
	if (!dwmac)
		return -ENOMEM;

	dwmac->regmap = syscon_regmap_lookup_by_phandle_args(pdev->dev.of_node,
							     "syna,syscon", 1,
							     &dwmac->rgmii_ctl);
	if (IS_ERR(dwmac->regmap))
		return dev_err_probe(&pdev->dev, PTR_ERR(dwmac->regmap),
				     "Failed to get syscon regmap\n");

	dwmac->dev = &pdev->dev;
	dwmac->plat = plat;
	plat->bsp_priv = dwmac;
	plat->init = syna_dwmac_init;

	return devm_stmmac_pltfr_probe(pdev, plat, &stmmac_res);
}

static const struct of_device_id syna_dwmac_match[] = {
	{ .compatible = "syna,sl2610-dwmac" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, syna_dwmac_match);

static struct platform_driver syna_dwmac_driver = {
	.probe = syna_dwmac_probe,
	.driver = {
		.name = "syna-dwmac",
		.pm = &stmmac_pltfr_pm_ops,
		.of_match_table = syna_dwmac_match,
	},
};
module_platform_driver(syna_dwmac_driver);

MODULE_AUTHOR("Jisheng Zhang <jszhang@kernel.org>");
MODULE_DESCRIPTION("Synaptics DWMAC platform driver");
MODULE_LICENSE("GPL");
