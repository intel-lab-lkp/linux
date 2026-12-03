// SPDX-License-Identifier: GPL-2.0-only
/*
 * Implements PM domain using the generic PM domain for STM32MP SoC.
 *
 * Copyright (C) STMicroelectronics 2026
 * Author(s): Patrick Delaunay <patrick.delaunay@foss.st.com>
 */

#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>

struct stm32mp_pm_subdomain_link {
	struct of_phandle_args domain;
	struct of_phandle_args subdomain;
};

static void stm32mp_pm_domain_genpd_remove(void *data)
{
	struct generic_pm_domain *genpd = data;

	pm_genpd_remove(genpd);
}

static void stm32mp_pm_domain_genpd_remove_subdomain(void *data)
{
	struct stm32mp_pm_subdomain_link *link = data;

	of_genpd_remove_subdomain(&link->domain, &link->subdomain);
}

static void stm32mp_pm_domain_genpd_del_provider(void *data)
{
	struct device_node *np = data;

	of_genpd_del_provider(np);
}

static int stm32mp_pm_domain_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct generic_pm_domain *pd;
	struct stm32mp_pm_subdomain_link *link;
	int ret;

	if (!np)
		return -ENODEV;

	pd = devm_kzalloc(dev, sizeof(*pd), GFP_KERNEL);
	if (!pd)
		return -ENOMEM;

	link = devm_kzalloc(dev, sizeof(*link), GFP_KERNEL);
	if (!link)
		return -ENOMEM;

	/* The OF node must specify us as a power-domain provider. */
	if (!of_property_present(np, "#power-domain-cells"))
		return dev_err_probe(dev, -EINVAL, "%pOF lacks #power-domain-cells\n", np);

	if (of_parse_phandle_with_args(np, "power-domains", "#power-domain-cells", 0,
				       &link->domain))
		return dev_err_probe(dev, -EINVAL, "%pOF lacks power-domain\n", np);

	link->subdomain.np = np;
	link->subdomain.args_count = 0;

	pd->name = "power-domain-d1";

	/*
	 * Domain based only on GENPD framework, without GENPD_FLAG_ACTIVE_WAKEUP
	 * support, the wake-up path is handled by interrupt driver with its
	 * power domain. Use GENPD_FLAG_NO_STAY_ON as domain no required sync state,
	 * domain allow low power modes even if devices are not probed
	 */
	pd->flags = GENPD_FLAG_IRQ_SAFE | GENPD_FLAG_NO_STAY_ON;

	ret = pm_genpd_init(pd, NULL, false);
	if (ret)
		return dev_err_probe(dev, ret, "failed to init power domain\n");

	ret = devm_add_action_or_reset(dev, stm32mp_pm_domain_genpd_remove, pd);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add action\n");

	ret = of_genpd_add_provider_simple(np, pd);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add power domain provider\n");

	ret = devm_add_action_or_reset(dev, stm32mp_pm_domain_genpd_del_provider, np);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add action\n");

	ret = of_genpd_add_subdomain(&link->domain, &link->subdomain);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add subdomain\n");

	ret = devm_add_action_or_reset(dev, stm32mp_pm_domain_genpd_remove_subdomain, link);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add action\n");

	/*
	 * Do not participate in regular PM.
	 * parent power domain is handled via the genpd hierarchy.
	 */
	pm_genpd_remove_device(dev);

	return 0;
}

static const struct of_device_id stm32mp_pm_domain_matches[] = {
	{ .compatible = "st,stm32mp-pm-domain", },
	{ }
};
MODULE_DEVICE_TABLE(of, stm32mp_pm_domain_matches);

static struct platform_driver stm32mp_pm_domain_driver = {
	.driver = {
		.name = "stm32mp_pm_domain",
		.of_match_table = stm32mp_pm_domain_matches,
	},
	.probe  = stm32mp_pm_domain_probe,
};

module_platform_driver(stm32mp_pm_domain_driver);

MODULE_AUTHOR("Patrick Delaunay <patrick.delaunay@foss.st.com>");
MODULE_DESCRIPTION("ST STM32MP power domain driver");
MODULE_LICENSE("GPL");
