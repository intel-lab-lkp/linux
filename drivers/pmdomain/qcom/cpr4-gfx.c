// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/mfd/syscon.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>

#define GFX_MEM_ACC_SEL_LOW_VOLTAGE	BIT(0)

/**
 * struct gfx_mem_acc_desc - SoC specific memory accelerator settings
 * @reg:         offset of the selector in the TCSR
 * @low_voltage: per performance state, starting from 1: whether the GFX
 *               memories need the low voltage setting
 * @num_levels:  number of entries in @low_voltage
 */
struct gfx_mem_acc_desc {
	unsigned int reg;
	const bool *low_voltage;
	unsigned int num_levels;
};

struct gfx_mem_acc {
	struct generic_pm_domain pd;
	struct regmap *tcsr;
	const struct gfx_mem_acc_desc *desc;
};

static int gfx_mem_acc_set_performance_state(struct generic_pm_domain *pd,
					     unsigned int state)
{
	struct gfx_mem_acc *acc = container_of(pd, struct gfx_mem_acc, pd);

	/* Nothing runs from the rail without a vote, keep the last setting */
	if (!state)
		return 0;

	if (state > acc->desc->num_levels)
		return -EINVAL;

	return regmap_assign_bits(acc->tcsr, acc->desc->reg,
				  GFX_MEM_ACC_SEL_LOW_VOLTAGE,
				  acc->desc->low_voltage[state - 1]);
}

static int gfx_mem_acc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gfx_mem_acc *acc;
	int ret;

	/* The rail is the parent domain, the levels are voted on it */
	if (!dev->pm_domain)
		return dev_err_probe(dev, -ENODEV, "no parent power domain\n");

	acc = devm_kzalloc(dev, sizeof(*acc), GFP_KERNEL);
	if (!acc)
		return -ENOMEM;

	acc->desc = of_device_get_match_data(dev);
	if (!acc->desc)
		return -EINVAL;

	acc->tcsr = syscon_regmap_lookup_by_phandle(dev->of_node, "acc-syscon");
	if (IS_ERR(acc->tcsr))
		return dev_err_probe(dev, PTR_ERR(acc->tcsr),
				     "failed to get the TCSR regmap\n");

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	acc->pd.name = dev_name(dev);
	acc->pd.set_performance_state = gfx_mem_acc_set_performance_state;

	ret = pm_genpd_init(&acc->pd, NULL, true);
	if (ret)
		return ret;

	ret = pm_genpd_add_subdomain(pd_to_genpd(dev->pm_domain), &acc->pd);
	if (ret)
		goto err_remove_genpd;

	ret = of_genpd_add_provider_simple(dev->of_node, &acc->pd);
	if (ret)
		goto err_remove_subdomain;

	return 0;

err_remove_subdomain:
	pm_genpd_remove_subdomain(pd_to_genpd(dev->pm_domain), &acc->pd);
err_remove_genpd:
	pm_genpd_remove(&acc->pd);

	return ret;
}

static const bool sdm630_gfx_mem_acc_low_voltage[] = {
	true, true, true, false, false, false, false,
};

static const struct gfx_mem_acc_desc sdm630_gfx_mem_acc = {
	.reg = 0xf004,
	.low_voltage = sdm630_gfx_mem_acc_low_voltage,
	.num_levels = ARRAY_SIZE(sdm630_gfx_mem_acc_low_voltage),
};

static const struct of_device_id gfx_mem_acc_match[] = {
	{ .compatible = "qcom,sdm630-cpr4-gfx", .data = &sdm630_gfx_mem_acc },
	{ }
};
MODULE_DEVICE_TABLE(of, gfx_mem_acc_match);

static struct platform_driver gfx_mem_acc_driver = {
	.probe = gfx_mem_acc_probe,
	.driver = {
		.name = "qcom-cpr4-gfx",
		.of_match_table = gfx_mem_acc_match,
		.suppress_bind_attrs = true,
	},
};

static int __init gfx_mem_acc_init(void)
{
	return platform_driver_register(&gfx_mem_acc_driver);
}
module_init(gfx_mem_acc_init);

MODULE_DESCRIPTION("SDM630/SDM660 GFX Core Power Reduction (CPR4) driver");
MODULE_LICENSE("GPL");
