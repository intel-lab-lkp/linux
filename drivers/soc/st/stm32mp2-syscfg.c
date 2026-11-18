// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright 2026 Marek Vasut
 */

#include <linux/auxiliary_bus.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

static const struct regmap_config stm32mp2_syscfg_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
};

static int stm32mp2_syscfg_probe(struct platform_device *pdev)
{
	struct regmap_config config = stm32mp2_syscfg_regmap_config;
	struct device *dev = &pdev->dev;
	struct regmap *regmap;
	struct resource *res;
	void __iomem *base;
	int ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;

	/* Not requested: the SDMMC delay blocks lie in the SYSCFG range */
	base = devm_ioremap(dev, res->start, resource_size(res));
	if (!base)
		return -ENOMEM;

	config.max_register = resource_size(res) - config.reg_stride;

	regmap = devm_regmap_init_mmio(dev, base, &config);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap),
				     "failed to init the regmap\n");

	/*
	 * The SYSCFG registers need no clock, but the generic syscon regmap
	 * would enable the first clock of the node, the LTDC kernel clock
	 * which is only a parent of the pixel clock mux, around each access.
	 */
	ret = of_syscon_register_regmap(dev->of_node, regmap);
	if (ret == -EEXIST)
		dev_warn(dev, "syscon regmap already created, its clock stays attached\n");
	else if (ret)
		return dev_err_probe(dev, ret, "failed to register the regmap\n");

	ret = devm_of_platform_populate(dev);
	if (ret)
		return ret;

	if (!devm_auxiliary_device_create(dev, "clk", NULL))
		return dev_err_probe(dev, -ENODEV,
				     "failed to register the clock device\n");

	return 0;
}

static const struct of_device_id stm32mp2_syscfg_ids[] = {
	{ .compatible = "st,stm32mp23-syscfg" },
	{ .compatible = "st,stm32mp25-syscfg" },
	{ }
};
MODULE_DEVICE_TABLE(of, stm32mp2_syscfg_ids);

static struct platform_driver stm32mp2_syscfg_driver = {
	.driver = {
		.name	= "stm32mp2_syscfg",
		.of_match_table = stm32mp2_syscfg_ids,
		/* The consumers keep using the regmap */
		.suppress_bind_attrs = true,
	},
	.probe = stm32mp2_syscfg_probe,
};
builtin_platform_driver(stm32mp2_syscfg_driver);

MODULE_AUTHOR("Marek Vasut <marex@nabladev.com>");
MODULE_DESCRIPTION("ST STM32MP2 SYSCFG driver");
MODULE_LICENSE("GPL");
