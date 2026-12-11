// SPDX-License-Identifier: GPL-2.0-only
/*
 * Airoha EN7581 GPIO system controller
 *
 * Copyright (C) 2026 ShanShanZhang <shanshanzhang711@gmail.com>
 */

#include <linux/init.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

static int airoha_en7581_gpio_sysctl_probe(struct platform_device *pdev)
{
	const struct resource *res;
	struct regmap *regmap;
	void __iomem *base;
	resource_size_t size;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;

	size = resource_size(res);
	if (size < sizeof(u32))
		return -EINVAL;

	base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(base))
		return PTR_ERR(base);

	const struct regmap_config config = {
		.name = "airoha-gpio-sysctl",
		.reg_bits = 32,
		.reg_stride = 4,
		.val_bits = 32,
		.max_register = size - sizeof(u32),
		.max_register_is_0 = size == sizeof(u32),
		.fast_io = true,
		.use_raw_spinlock = true,
	};

	regmap = devm_regmap_init_mmio(&pdev->dev, base, &config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	/*
	 * The pinctrl and PWM children fetch the parent regmap. Registering
	 * it here makes the lock type independent of child probe order and
	 * lets the GPIO interrupt callbacks run on PREEMPT_RT.
	 */
	return of_syscon_register_regmap(pdev->dev.of_node, regmap);
}

static const struct of_device_id airoha_en7581_gpio_sysctl_of_match[] = {
	{ .compatible = "airoha,en7581-gpio-sysctl" },
	{ }
};
MODULE_DEVICE_TABLE(of, airoha_en7581_gpio_sysctl_of_match);

static struct platform_driver airoha_en7581_gpio_sysctl_driver = {
	.probe = airoha_en7581_gpio_sysctl_probe,
	.driver = {
		.name = "airoha-en7581-gpio-sysctl",
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
		.of_match_table = airoha_en7581_gpio_sysctl_of_match,
		.suppress_bind_attrs = true,
	},
};

/*
 * Register before the pinctrl and PWM platform drivers probe. The forced
 * synchronous probe type keeps the provider ahead of any child that can
 * create a generic regmap for the same node.
 */
static int __init airoha_en7581_gpio_sysctl_init(void)
{
	return platform_driver_register(&airoha_en7581_gpio_sysctl_driver);
}
subsys_initcall(airoha_en7581_gpio_sysctl_init);

MODULE_DESCRIPTION("Airoha EN7581 GPIO system controller");
MODULE_AUTHOR("ShanShanZhang <shanshanzhang711@gmail.com>");
MODULE_LICENSE("GPL");
