// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright 2026 Marek Vasut
 */

#include <linux/auxiliary_bus.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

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

MODULE_AUTHOR("Marek Vasut <marex@nabladev.com>");
MODULE_DESCRIPTION("ST STM32MP2 SYSCFG driver");
MODULE_LICENSE("GPL");
