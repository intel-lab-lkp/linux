// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (c) 2025 Collabora Ltd.
 * Copyright (c) 2026 Rockchip Electronics Co., Ltd.
 *
 * Core driver for Rockchip's PWMv4 hardware block.
 *
 * This hardware exposes several functions (PWM output, capture, ...) that
 * share the same register range, clocks and interrupt. The core driver owns
 * these shared resources and registers the individual function devices, whose
 * drivers live in their respective subsystems.
 *
 * Only one function can be active on a channel at a time. The function is
 * selected statically through the device tree: the core refuses to probe if
 * more than one function child is enabled for the same channel.
 *
 * Authors:
 *     Nicolas Frattaroli <nicolas.frattaroli@collabora.com>
 *     Damon Ding <damon.ding@rock-chips.com>
 */

#include <linux/array_size.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/mfd/rockchip-pwm-v4.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/string.h>

static const struct regmap_config rockchip_pwm_v4_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = PWMV4_REG_BLOCK_SIZE - 4,
};

static void rockchip_pwm_v4_clk_unprepare(void *data)
{
	clk_unprepare(data);
}

static int rockchip_pwm_v4_set_clk_src(struct rockchip_pwm_v4 *ddata)
{
	struct device *dev = ddata->dev;
	const char *src;
	struct clk *parent;
	int ret;

	if (device_property_read_string(dev, "rockchip,clk-src", &src))
		src = "pwm";

	if (!strcmp(src, "pwm"))
		parent = ddata->pwm_clk;
	else if (!strcmp(src, "osc"))
		parent = ddata->osc_clk;
	else if (!strcmp(src, "rc"))
		parent = ddata->rc_clk;
	else
		return dev_err_probe(dev, -EINVAL, "invalid 'rockchip,clk-src' value '%s'\n", src);

	/* The mux register lives in the controller, so enable its bus clock. */
	ret = clk_enable(ddata->pclk);
	if (ret)
		return ret;

	ret = clk_set_parent(ddata->core, parent);
	clk_disable(ddata->pclk);
	if (ret)
		return dev_err_probe(dev, ret, "failed to select '%s' as clock source\n", src);

	return 0;
}

static int rockchip_pwm_v4_probe(struct platform_device *pdev)
{
	static const char * const clk_names[] = { "pclk", "pwm", "osc", "rc" };
	struct device *dev = &pdev->dev;
	struct rockchip_pwm_v4 *ddata;
	const struct clk_hw *parent_hws[3];
	struct clk **clks[ARRAY_SIZE(clk_names)];
	struct clk_hw *mux;
	char *mux_name;
	int i;
	int ret;

	ddata = devm_kzalloc(dev, sizeof(*ddata), GFP_KERNEL);
	if (!ddata)
		return -ENOMEM;

	ddata->dev = dev;

	ddata->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ddata->base))
		return PTR_ERR(ddata->base);

	ddata->map = devm_regmap_init_mmio_clk(dev, "pclk", ddata->base,
					       &rockchip_pwm_v4_regmap_config);
	if (IS_ERR(ddata->map))
		return dev_err_probe(dev, PTR_ERR(ddata->map), "failed to init regmap\n");

	clks[0] = &ddata->pclk;
	clks[1] = &ddata->pwm_clk;
	clks[2] = &ddata->osc_clk;
	clks[3] = &ddata->rc_clk;
	for (i = 0; i < ARRAY_SIZE(clk_names); i++) {
		*clks[i] = devm_clk_get_prepared(dev, clk_names[i]);
		if (IS_ERR(*clks[i]))
			return dev_err_probe(dev, PTR_ERR(*clks[i]),
					     "couldn't get and prepare '%s' clock\n", clk_names[i]);
	}

	ddata->irq = platform_get_irq(pdev, 0);
	if (ddata->irq < 0)
		return dev_err_probe(dev, ddata->irq, "couldn't get irq\n");

	mux_name = devm_kasprintf(dev, GFP_KERNEL, "%s_chosen", dev_name(dev));
	if (!mux_name)
		return -ENOMEM;

	ret = clk_enable(ddata->pclk);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable APB clock\n");

	parent_hws[0] = __clk_get_hw(ddata->pwm_clk);
	parent_hws[1] = __clk_get_hw(ddata->osc_clk);
	parent_hws[2] = __clk_get_hw(ddata->rc_clk);
	mux = devm_clk_hw_register_mux_parent_hws(dev, mux_name, parent_hws,
						  ARRAY_SIZE(parent_hws), CLK_SET_RATE_PARENT,
						  ddata->base + PWMV4_REG_CLK_CTRL,
						  PWMV4_CLK_SRC_SHIFT, PWMV4_CLK_SRC_WIDTH,
						  CLK_MUX_HIWORD_MASK, NULL);

	clk_disable(ddata->pclk);

	if (IS_ERR(mux))
		return dev_err_probe(dev, PTR_ERR(mux), "failed to register PWM clock mux\n");

	ddata->core = devm_clk_hw_get_clk(dev, mux, "core");
	if (IS_ERR(ddata->core))
		return dev_err_probe(dev, PTR_ERR(ddata->core), "failed to get PWM clock mux\n");

	ret = clk_prepare(ddata->core);
	if (ret)
		return dev_err_probe(dev, ret, "failed to prepare PWM clock mux\n");

	ret = devm_add_action_or_reset(dev, rockchip_pwm_v4_clk_unprepare, ddata->core);
	if (ret)
		return ret;

	ret = rockchip_pwm_v4_set_clk_src(ddata);
	if (ret)
		return ret;

	/*
	 * A channel can only run one function at a time. Refuse to probe if
	 * the device tree enables more than one function child.
	 */
	if (of_get_available_child_count(dev->of_node) > 1) {
		dev_err(dev, "only one function may be enabled per PWMv4 channel\n");
		return -EINVAL;
	}

	platform_set_drvdata(pdev, ddata);

	ret = of_platform_populate(dev->of_node, NULL, NULL, dev);
	if (ret) {
		dev_err_probe(dev, ret, "failed to populate function devices\n");
		of_platform_depopulate(dev);
		return ret;
	}

	return 0;
}

static void rockchip_pwm_v4_remove(struct platform_device *pdev)
{
	of_platform_depopulate(&pdev->dev);
}

static const struct of_device_id rockchip_pwm_v4_of_match[] = {
	{ .compatible = "rockchip,rk3576-pwm" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rockchip_pwm_v4_of_match);

static struct platform_driver rockchip_pwm_v4_driver = {
	.probe = rockchip_pwm_v4_probe,
	.remove = rockchip_pwm_v4_remove,
	.driver = {
		.name = "rockchip-pwm-v4",
		.of_match_table = rockchip_pwm_v4_of_match,
	},
};
module_platform_driver(rockchip_pwm_v4_driver);

MODULE_AUTHOR("Nicolas Frattaroli <nicolas.frattaroli@collabora.com>");
MODULE_AUTHOR("Damon Ding <damon.ding@rock-chips.com>");
MODULE_DESCRIPTION("Rockchip PWMv4 Core Driver");
MODULE_LICENSE("GPL");
