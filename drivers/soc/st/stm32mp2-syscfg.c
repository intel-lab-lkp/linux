// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright 2026 Marek Vasut
 */

#include <linux/auxiliary_bus.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

static const struct regmap_config stm32mp2_syscfg_regmap_config = {
	.name = "stm32mp2-syscfg",
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
};

static int __init stm32mp2_syscfg_register_regmap(struct device_node *np)
{
	struct regmap_config config = stm32mp2_syscfg_regmap_config;
	struct regmap *regmap;
	struct resource res;
	void __iomem *base;
	int ret;

	ret = of_address_to_resource(np, 0, &res);
	if (ret)
		return ret;

	base = of_iomap(np, 0);
	if (!base)
		return -ENOMEM;

	config.max_register = resource_size(&res) - config.reg_stride;
	regmap = regmap_init_mmio(NULL, base, &config);
	if (IS_ERR(regmap)) {
		ret = PTR_ERR(regmap);
		goto err_unmap;
	}

	ret = of_syscon_register_regmap(np, regmap);
	if (ret)
		goto err_exit;

	return 0;

err_exit:
	regmap_exit(regmap);
err_unmap:
	iounmap(base);
	return ret;
}

static int stm32mp2_syscfg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int ret;

	ret = devm_of_platform_populate(dev);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to populate child devices\n");

	/* The LTDC pixel clock mux needs the SYSCFG clock inputs */
	if (!of_property_present(dev->of_node, "clocks"))
		return 0;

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
	},
	.probe = stm32mp2_syscfg_probe,
};
module_platform_driver(stm32mp2_syscfg_driver);

/*
 * The "clocks" of the SYSCFG are the inputs of the LTDC pixel clock mux, not
 * the clock of its registers, but the syscon core would take the first one
 * for them, keeping it prepared and enabled around each register access.
 * Register a clock-less regmap before any syscon user, which can't probe
 * before the devices are created, nor be deferred by the SYSCFG probe.
 */
static int __init stm32mp2_syscfg_init(void)
{
	struct device_node *np;
	int ret;

	for_each_matching_node(np, stm32mp2_syscfg_ids) {
		if (!of_device_is_available(np))
			continue;

		ret = stm32mp2_syscfg_register_regmap(np);
		if (ret)
			pr_err("%pOF: failed to register the regmap: %pe\n", np,
			       ERR_PTR(ret));
	}

	return 0;
}
postcore_initcall(stm32mp2_syscfg_init);

MODULE_AUTHOR("Marek Vasut <marex@nabladev.com>");
MODULE_DESCRIPTION("ST STM32MP2 SYSCFG driver");
MODULE_LICENSE("GPL");
