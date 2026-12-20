// SPDX-License-Identifier: GPL-2.0-only
/*
 * Allwinner A733 MSI-Lite MBUS bridge power domain driver
 *
 * Copyright (C) 2026 Alastair D'Silva <alastair@d-silva.org>
 */

#include <linux/array_size.h>
#include <linux/clk.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/mod_devicetable.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/reset.h>

struct sun60i_msi_lite {
	struct generic_pm_domain genpd;
	struct clk_bulk_data clks[2];
};

#define to_sun60i_msi_lite(gpd) \
	container_of(gpd, struct sun60i_msi_lite, genpd)

static int sun60i_msi_lite_power_on(struct generic_pm_domain *domain)
{
	struct sun60i_msi_lite *pd = to_sun60i_msi_lite(domain);

	return clk_bulk_prepare_enable(ARRAY_SIZE(pd->clks), pd->clks);
}

static int sun60i_msi_lite_power_off(struct generic_pm_domain *domain)
{
	struct sun60i_msi_lite *pd = to_sun60i_msi_lite(domain);

	clk_bulk_disable_unprepare(ARRAY_SIZE(pd->clks), pd->clks);

	return 0;
}

static int sun60i_msi_lite_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sun60i_msi_lite *pd;
	struct reset_control *rst;
	int ret;

	pd = devm_kzalloc_obj(dev, *pd);
	if (!pd)
		return -ENOMEM;

	pd->clks[0].id = "ahb";
	pd->clks[1].id = "mbus";
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(pd->clks), pd->clks);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get clocks\n");

	rst = devm_reset_control_get_exclusive_deasserted(dev, "ahb");
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst),
				     "failed to get ahb reset\n");

	rst = devm_reset_control_get_exclusive_deasserted(dev, "mbus");
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst),
				     "failed to get mbus reset\n");

	pd->genpd.name = dev_name(dev);
	pd->genpd.power_on = sun60i_msi_lite_power_on;
	pd->genpd.power_off = sun60i_msi_lite_power_off;

	/* Clocks start unprepared; clk_disable_unused() gates unused bridges. */
	ret = pm_genpd_init(&pd->genpd, NULL, true);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to initialize power domain\n");

	ret = of_genpd_add_provider_simple(dev_of_node(dev), &pd->genpd);
	if (ret) {
		pm_genpd_remove(&pd->genpd);
		return dev_err_probe(dev, ret,
				     "failed to add power domain provider\n");
	}

	return 0;
}

static const struct of_device_id sun60i_msi_lite_of_match[] = {
	{ .compatible = "allwinner,sun60i-a733-msi-lite" },
	{}
};

static struct platform_driver sun60i_msi_lite_driver = {
	.probe = sun60i_msi_lite_probe,
	.driver = {
		.name = "sun60i-msi-lite",
		.of_match_table = sun60i_msi_lite_of_match,
		/* Power domains cannot be removed if in use. */
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(sun60i_msi_lite_driver);
