// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic Meson GX HHI System Controller
 *
 * Copyright (C) 2026 Ronald Claveau <linux-kernel-dev@aliel.fr>
 */

#include <linux/auxiliary_bus.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>

static int meson_gx_hhi_sysctrl_probe(struct platform_device *pdev)
{
	struct phy_provider *phy_provider;
	struct auxiliary_device *auxdev;
	const char *phy_aux_name;
	struct device *dev = &pdev->dev;

	phy_aux_name = device_get_match_data(dev);
	if (!phy_aux_name)
		return dev_err_probe(dev, -ENODEV, "missing PHY match data\n");

	phy_provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	if (IS_ERR(phy_provider))
		return dev_err_probe(dev, PTR_ERR(phy_provider),
				     "failed to register PHY provider\n");

	auxdev = devm_auxiliary_device_create(dev, phy_aux_name, NULL);
	if (!auxdev)
		return dev_err_probe(dev, -ENOMEM,
				     "failed to create %s auxiliary device\n",
				     phy_aux_name);

	return 0;
}

static const struct of_device_id meson_gx_hhi_sysctrl_of_match[] = {
	{ .compatible = "amlogic,meson-gxbb-hhi-sysctrl", .data = "gxbb-hdmi-phy" },
	{ .compatible = "amlogic,meson-gxl-hhi-sysctrl",  .data = "gxl-hdmi-phy" },
	{ .compatible = "amlogic,meson-g12a-hhi-sysctrl", .data = "g12a-hdmi-phy" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, meson_gx_hhi_sysctrl_of_match);

static struct platform_driver meson_gx_hhi_sysctrl_driver = {
	.probe = meson_gx_hhi_sysctrl_probe,
	.driver = {
		.name = "meson-gx-hhi-sysctrl",
		.of_match_table = meson_gx_hhi_sysctrl_of_match,
	},
};
module_platform_driver(meson_gx_hhi_sysctrl_driver);

MODULE_AUTHOR("Ronald Claveau <linux-kernel-dev@aliel.fr>");
MODULE_DESCRIPTION("Amlogic Meson GX HHI System Controller driver");
MODULE_LICENSE("GPL");
