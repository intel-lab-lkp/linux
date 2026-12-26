// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung SoC USB 1.1/2.0 PHY driver
 *
 * Copyright (C) 2013 Samsung Electronics Co., Ltd.
 * Author: Kamil Debski <k.debski@samsung.com>
 */

#include <linux/clk.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/mutex.h>
#include "phy-samsung-usb2.h"

static int samsung_usb2_phy_check_clk_rates(struct samsung_usb2_phy_driver *drv)
{
	const struct samsung_usb2_phy_config *cfg = drv->cfg;
	unsigned int i;

	if (cfg->ref_rate) {
		unsigned long actual = clk_get_rate(drv->ref_clk);

		if (actual != cfg->ref_rate) {
			dev_err(drv->dev, "Reference clock rate %lu Hz != expected %lu Hz\n",
				actual, cfg->ref_rate);
			return -EINVAL;
		}
	}

	for (i = 0; i < cfg->num_extra_clks; i++) {
		unsigned long rate = cfg->extra_clks[i].rate;
		unsigned long actual;

		if (!rate)
			continue;

		actual = clk_get_rate(drv->extra_clks[i].clk);
		if (actual != rate) {
			dev_err(drv->dev, "Clock %s rate %lu Hz != expected %lu Hz\n",
				cfg->extra_clks[i].name, actual, rate);
			return -EINVAL;
		}
	}

	return 0;
}

/* Caller must hold drv->lock. Restore parents before child dividers. */
static void samsung_usb2_phy_restore_clk_rates(struct samsung_usb2_phy_driver *drv)
{
	const struct samsung_usb2_phy_config *cfg = drv->cfg;
	bool all_restored = true;
	unsigned int i;

	if (!drv->rates_changed)
		return;

	/*
	 * .rate == 0 entries are gate-only clocks whose rates are not managed
	 * by this driver. Skip 0 Hz pre-change snapshots rather than passing
	 * 0 to clk_set_rate().
	 */
	for (i = 0; i < cfg->num_extra_clks; i++) {
		unsigned long saved = drv->saved_rates[i];
		unsigned long actual;
		struct clk *clk;
		int ret;

		if (!cfg->extra_clks[i].rate || !saved)
			continue;

		clk = drv->extra_clks[i].clk;
		if (clk_get_rate(clk) == saved)
			continue;

		ret = clk_set_rate(clk, saved);
		actual = clk_get_rate(clk);
		if (ret || actual != saved) {
			dev_warn(drv->dev,
				 "Failed to restore clock %s rate to %lu Hz (actual %lu Hz): %d\n",
				 cfg->extra_clks[i].name, saved, actual, ret);
			all_restored = false;
		}
	}

	if (all_restored)
		drv->rates_changed = false;
}

/* Caller must hold drv->lock. */
static int samsung_usb2_phy_set_clk_rates(struct samsung_usb2_phy_driver *drv)
{
	const struct samsung_usb2_phy_config *cfg = drv->cfg;
	unsigned long old_ref_rate = drv->ref_rate;
	u32 old_ref_reg_val = drv->ref_reg_val;
	unsigned int i;
	int ret;

	if (!cfg->num_extra_clks && !cfg->ref_rate)
		return 0;

	if (drv->power_count > 0)
		return samsung_usb2_phy_check_clk_rates(drv);

	/*
	 * Snapshot every rate-configured extra clock before any change
	 * perturbs siblings. Keep the original snapshot if an earlier
	 * restore failed.
	 */
	if (!drv->rates_changed) {
		for (i = 0; i < cfg->num_extra_clks; i++) {
			if (cfg->extra_clks[i].rate)
				drv->saved_rates[i] = clk_get_rate(drv->extra_clks[i].clk);
		}
	}
	for (i = 0; i < cfg->num_extra_clks; i++) {
		unsigned long rate = cfg->extra_clks[i].rate;
		struct clk *clk = drv->extra_clks[i].clk;

		if (!rate || clk_get_rate(clk) == rate)
			continue;

		drv->rates_changed = true;
		ret = clk_set_rate(clk, rate);
		if (ret)
			goto err_restore;
	}

	/* Verify ref_clk and all branches sharing a parent after changes. */
	ret = samsung_usb2_phy_check_clk_rates(drv);
	if (ret)
		goto err_restore;

	if (cfg->rate_to_clk) {
		unsigned long ref_rate = cfg->ref_rate ?: clk_get_rate(drv->ref_clk);

		if (ref_rate != drv->ref_rate || cfg->ref_rate) {
			ret = cfg->rate_to_clk(ref_rate, &drv->ref_reg_val);
			if (ret) {
				drv->ref_rate = old_ref_rate;
				drv->ref_reg_val = old_ref_reg_val;
				goto err_restore;
			}
			drv->ref_rate = ref_rate;
		}
	}

	return 0;

err_restore:
	samsung_usb2_phy_restore_clk_rates(drv);
	return ret;
}

static int samsung_usb2_phy_power_on(struct phy *phy)
{
	struct samsung_usb2_phy_instance *inst = phy_get_drvdata(phy);
	struct samsung_usb2_phy_driver *drv = inst->drv;
	unsigned long old_ref_rate;
	u32 old_ref_reg_val;
	int ret;

	dev_dbg(drv->dev, "Request to power_on \"%s\" usb phy\n",
		inst->cfg->label);

	if (drv->vbus) {
		ret = regulator_enable(drv->vbus);
		if (ret)
			goto err_regulator;
	}

	mutex_lock(&drv->lock);
	old_ref_rate = drv->ref_rate;
	old_ref_reg_val = drv->ref_reg_val;
	ret = samsung_usb2_phy_set_clk_rates(drv);
	if (ret)
		goto err_unlock;
	ret = clk_prepare_enable(drv->clk);
	if (ret)
		goto err_main_clk;
	ret = clk_prepare_enable(drv->ref_clk);
	if (ret)
		goto err_instance_clk;
	ret = clk_bulk_prepare_enable(drv->cfg->num_extra_clks, drv->extra_clks);
	if (ret)
		goto err_extra_clks;
	if (inst->cfg->power_on) {
		ret = inst->cfg->power_on(inst);
		if (ret)
			goto err_power_on;
	}
	drv->power_count++;
	mutex_unlock(&drv->lock);

	return 0;

err_power_on:
	clk_bulk_disable_unprepare(drv->cfg->num_extra_clks, drv->extra_clks);
err_extra_clks:
	clk_disable_unprepare(drv->ref_clk);
err_instance_clk:
	clk_disable_unprepare(drv->clk);
err_main_clk:
	if (!drv->power_count) {
		drv->ref_rate = old_ref_rate;
		drv->ref_reg_val = old_ref_reg_val;
		samsung_usb2_phy_restore_clk_rates(drv);
	}
err_unlock:
	mutex_unlock(&drv->lock);
	if (drv->vbus)
		regulator_disable(drv->vbus);
err_regulator:
	return ret;
}

static int samsung_usb2_phy_power_off(struct phy *phy)
{
	struct samsung_usb2_phy_instance *inst = phy_get_drvdata(phy);
	struct samsung_usb2_phy_driver *drv = inst->drv;
	int ret = 0;

	dev_dbg(drv->dev, "Request to power_off \"%s\" usb phy\n",
		inst->cfg->label);
	mutex_lock(&drv->lock);
	if (inst->cfg->power_off) {
		ret = inst->cfg->power_off(inst);
		if (ret) {
			mutex_unlock(&drv->lock);
			return ret;
		}
	}
	clk_bulk_disable_unprepare(drv->cfg->num_extra_clks, drv->extra_clks);
	clk_disable_unprepare(drv->ref_clk);
	clk_disable_unprepare(drv->clk);
	if (drv->power_count && --drv->power_count == 0)
		samsung_usb2_phy_restore_clk_rates(drv);
	mutex_unlock(&drv->lock);
	if (drv->vbus)
		ret = regulator_disable(drv->vbus);

	return ret;
}

static const struct phy_ops samsung_usb2_phy_ops = {
	.power_on	= samsung_usb2_phy_power_on,
	.power_off	= samsung_usb2_phy_power_off,
	.owner		= THIS_MODULE,
};

static struct phy *samsung_usb2_phy_xlate(struct device *dev,
					const struct of_phandle_args *args)
{
	struct samsung_usb2_phy_driver *drv;

	drv = dev_get_drvdata(dev);
	if (!drv)
		return ERR_PTR(-EINVAL);

	if (WARN_ON(args->args[0] >= drv->cfg->num_phys))
		return ERR_PTR(-ENODEV);

	return drv->instances[args->args[0]].phy;
}

static const struct of_device_id samsung_usb2_phy_of_match[] = {
#ifdef CONFIG_PHY_EXYNOS4X12_USB2
	{
		.compatible = "samsung,exynos3250-usb2-phy",
		.data = &exynos3250_usb2_phy_config,
	},
#endif
#ifdef CONFIG_PHY_EXYNOS4210_USB2
	{
		.compatible = "samsung,exynos4210-usb2-phy",
		.data = &exynos4210_usb2_phy_config,
	},
#endif
#ifdef CONFIG_PHY_EXYNOS4X12_USB2
	{
		.compatible = "samsung,exynos4x12-usb2-phy",
		.data = &exynos4x12_usb2_phy_config,
	},
#endif
#ifdef CONFIG_PHY_EXYNOS5250_USB2
	{
		.compatible = "samsung,exynos5250-usb2-phy",
		.data = &exynos5250_usb2_phy_config,
	},
	{
		.compatible = "samsung,exynos5420-usb2-phy",
		.data = &exynos5420_usb2_phy_config,
	},
#endif
#ifdef CONFIG_PHY_EXYNOS7420_USB2
	{
		.compatible = "samsung,exynos7420-usb2-phy",
		.data = &exynos7420_usb2_phy_config,
	},
#endif
#ifdef CONFIG_PHY_S5PV210_USB2
	{
		.compatible = "samsung,s5pv210-usb2-phy",
		.data = &s5pv210_usb2_phy_config,
	},
#endif
	{ },
};
MODULE_DEVICE_TABLE(of, samsung_usb2_phy_of_match);

static int samsung_usb2_phy_probe(struct platform_device *pdev)
{
	const struct samsung_usb2_phy_config *cfg;
	struct device *dev = &pdev->dev;
	struct phy_provider *phy_provider;
	struct samsung_usb2_phy_driver *drv;
	int i, ret;

	if (!pdev->dev.of_node) {
		dev_err(dev, "This driver is required to be instantiated from device tree\n");
		return -EINVAL;
	}

	cfg = of_device_get_match_data(dev);
	if (!cfg)
		return -EINVAL;

	drv = devm_kzalloc_flex(dev, *drv, instances, cfg->num_phys);
	if (!drv)
		return -ENOMEM;

	dev_set_drvdata(dev, drv);
	mutex_init(&drv->lock);

	drv->cfg = cfg;
	drv->dev = dev;

	drv->reg_phy = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(drv->reg_phy)) {
		dev_err(dev, "Failed to map register memory (phy)\n");
		return PTR_ERR(drv->reg_phy);
	}

	drv->reg_pmu = syscon_regmap_lookup_by_phandle(pdev->dev.of_node,
		"samsung,pmureg-phandle");
	if (IS_ERR(drv->reg_pmu)) {
		dev_err(dev, "Failed to map PMU registers (via syscon)\n");
		return PTR_ERR(drv->reg_pmu);
	}

	if (drv->cfg->has_mode_switch) {
		drv->reg_sys = syscon_regmap_lookup_by_phandle(
				pdev->dev.of_node, "samsung,sysreg-phandle");
		if (IS_ERR(drv->reg_sys)) {
			dev_err(dev, "Failed to map system registers (via syscon)\n");
			return PTR_ERR(drv->reg_sys);
		}
	}

	drv->clk = devm_clk_get(dev, "phy");
	if (IS_ERR(drv->clk)) {
		dev_err(dev, "Failed to get clock of phy controller\n");
		return PTR_ERR(drv->clk);
	}

	drv->ref_clk = devm_clk_get(dev, "ref");
	if (IS_ERR(drv->ref_clk)) {
		dev_err(dev, "Failed to get reference clock for the phy controller\n");
		return PTR_ERR(drv->ref_clk);
	}

	if (cfg->num_extra_clks) {
		drv->extra_clks = devm_kcalloc(dev, cfg->num_extra_clks,
					       sizeof(*drv->extra_clks), GFP_KERNEL);
		drv->saved_rates = devm_kcalloc(dev, cfg->num_extra_clks,
						sizeof(*drv->saved_rates), GFP_KERNEL);
		if (!drv->extra_clks || !drv->saved_rates)
			return -ENOMEM;

		for (i = 0; i < cfg->num_extra_clks; i++)
			drv->extra_clks[i].id = cfg->extra_clks[i].name;

		ret = devm_clk_bulk_get(dev, cfg->num_extra_clks, drv->extra_clks);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to get PHY clocks\n");
	}

	drv->ref_rate = clk_get_rate(drv->ref_clk);
	if (drv->cfg->rate_to_clk && !drv->cfg->ref_rate) {
		ret = drv->cfg->rate_to_clk(drv->ref_rate, &drv->ref_reg_val);
		if (ret)
			return ret;
	}

	if (!cfg->no_vbus) {
		drv->vbus = devm_regulator_get_optional(dev, "vbus");
		if (IS_ERR(drv->vbus)) {
			ret = PTR_ERR(drv->vbus);
			if (ret != -ENODEV)
				return dev_err_probe(dev, ret,
						     "Failed to get vbus regulator\n");
			drv->vbus = NULL;
		}
	}

	for (i = 0; i < drv->cfg->num_phys; i++) {
		char *label = drv->cfg->phys[i].label;
		struct samsung_usb2_phy_instance *p = &drv->instances[i];

		dev_dbg(dev, "Creating phy \"%s\"\n", label);
		p->phy = devm_phy_create(dev, NULL, &samsung_usb2_phy_ops);
		if (IS_ERR(p->phy)) {
			dev_err(drv->dev, "Failed to create usb2_phy \"%s\"\n",
				label);
			return PTR_ERR(p->phy);
		}

		p->cfg = &drv->cfg->phys[i];
		p->drv = drv;
		phy_set_bus_width(p->phy, 8);
		phy_set_drvdata(p->phy, p);
	}

	phy_provider = devm_of_phy_provider_register(dev,
							samsung_usb2_phy_xlate);
	if (IS_ERR(phy_provider)) {
		dev_err(drv->dev, "Failed to register phy provider\n");
		return PTR_ERR(phy_provider);
	}

	return 0;
}

static struct platform_driver samsung_usb2_phy_driver = {
	.probe	= samsung_usb2_phy_probe,
	.driver = {
		.of_match_table	= samsung_usb2_phy_of_match,
		.name		= "samsung-usb2-phy",
		.suppress_bind_attrs = true,
	}
};

module_platform_driver(samsung_usb2_phy_driver);
MODULE_DESCRIPTION("Samsung S5P/Exynos SoC USB PHY driver");
MODULE_AUTHOR("Kamil Debski <k.debski@samsung.com>");
MODULE_LICENSE("GPL v2");
