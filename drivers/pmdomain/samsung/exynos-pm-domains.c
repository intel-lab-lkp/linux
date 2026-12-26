// SPDX-License-Identifier: GPL-2.0
//
// Exynos Generic power domain support.
//
// Copyright (c) 2012 Samsung Electronics Co., Ltd.
//		http://www.samsung.com
//
// Implementation of Exynos specific power domain control which is used in
// conjunction with runtime-pm. Support for both device-tree and non-device-tree
// based power domain support is included.

#include <linux/arm-smccc.h>
#include <linux/bits.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/limits.h>
#include <linux/mfd/syscon.h>
#include <linux/minmax.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#define EXYNOS_SMC_CMD_PREPARE_PD_ONOFF		0x82000410
#define EXYNOS_GET_IN_PD_DOWN			0
#define EXYNOS_WAKEUP_PD_DOWN			1
#define EXYNOS_RUNTIME_PM_TZPC_GROUP		2

#define to_exynos_pd(gpd) container_of_const(gpd, struct exynos_pm_domain, pd)

struct exynos_pm_domain_config {
	/* Value for LOCAL_PWR_CFG and STATUS fields for each domain */
	u32 local_pwr_cfg;
	u32 smc_offset;
	bool use_parent_regmap;
};

/*
 * Exynos specific wrapper around the generic power domain
 */
struct exynos_pm_domain {
	struct regmap *regmap;
	struct device *dev;
	struct regulator *supply;
	struct generic_pm_domain pd;
	struct of_phandle_args parent;
	const struct exynos_pm_domain_config *cfg;
	u32 configuration_reg;
	u32 status_reg;
	phys_addr_t ac_pa;
	bool supply_enabled;
};

static int exynos_pd_access_controller_power(struct exynos_pm_domain *pd,
					     bool power_on)
{
	struct arm_smccc_res res;
	int ret;

	if (!pd->ac_pa || !pd->cfg->smc_offset)
		return 0;

	/*
	 * DTZPC PCLK is managed by hardware auto clock gating via its
	 * Q-channel on register access, so this driver does not need to
	 * explicitly enable the clock before issuing the SMC.
	 */
	arm_smccc_smc(EXYNOS_SMC_CMD_PREPARE_PD_ONOFF,
		      power_on ? EXYNOS_WAKEUP_PD_DOWN : EXYNOS_GET_IN_PD_DOWN,
		      pd->ac_pa + pd->cfg->smc_offset,
		      EXYNOS_RUNTIME_PM_TZPC_GROUP, 0, 0, 0, 0, &res);

	/*
	 * EL3 returns 32-bit errno values zero-extended in res.a0 (for
	 * example 0xfffffffe for -ENOENT), so truncate to a 32-bit signed
	 * int before checking error codes.
	 */
	ret = res.a0;
	if (ret == SMCCC_RET_NOT_SUPPORTED)
		return -EOPNOTSUPP;
	if (ret > 0)
		return -EIO;

	return ret;
}

static int exynos_pd_set_power(struct exynos_pm_domain *pd, bool power_on)
{
	u32 timeout, pwr;
	int err;

	pwr = power_on ? pd->cfg->local_pwr_cfg : 0;
	err = regmap_write(pd->regmap, pd->configuration_reg, pwr);
	if (err) {
		dev_err(pd->dev,
			"Regmap write for power domain %s %sable failed: %d\n",
			pd->pd.name, power_on ? "en" : "dis", err);
		return err;
	}

	/*
	 * Wait up to 10 sleep retries (~1 ms). Avoid
	 * regmap_read_poll_timeout{,_atomic}() because their ktime_get()-based
	 * 1 ms timeout can expire after a single iteration during early boot
	 * when clock resolution is 10 ms. Counting retries avoids that and
	 * skips ktime_get() when the first read already matches, whereas
	 * iopoll's atomic helper busy-waits.
	 */
	timeout = 10;
	while (true) {
		unsigned int val;

		err = regmap_read(pd->regmap, pd->status_reg, &val);
		if (err || (val & pd->cfg->local_pwr_cfg) == pwr)
			break;

		if (!timeout) {
			err = -ETIMEDOUT;
			break;
		}

		timeout--;
		cpu_relax();
		usleep_range(80, 100);
	}

	if (err)
		dev_err(pd->dev, "Power domain %s %sable failed: %d\n",
			pd->pd.name, power_on ? "en" : "dis", err);

	return err;
}

static int exynos_pd_regulator_enable(struct exynos_pm_domain *pd)
{
	int ret;

	if (!pd->supply || pd->supply_enabled)
		return 0;

	ret = regulator_enable(pd->supply);
	if (!ret)
		pd->supply_enabled = true;

	return ret;
}

static void exynos_pd_regulator_disable(struct exynos_pm_domain *pd)
{
	int ret;

	if (!pd->supply || !pd->supply_enabled)
		return;

	ret = regulator_disable(pd->supply);
	if (ret)
		dev_warn(pd->dev,
			 "failed to disable supply for power domain %s: %d\n",
			 pd->pd.name, ret);
	else
		pd->supply_enabled = false;
}

static int exynos_pd_power_on(struct generic_pm_domain *domain)
{
	struct exynos_pm_domain *pd = to_exynos_pd(domain);
	int err;

	err = exynos_pd_regulator_enable(pd);
	if (err) {
		dev_err(pd->dev,
			"failed to enable supply for power domain %s: %d\n",
			domain->name, err);
		return err;
	}

	err = exynos_pd_set_power(pd, true);
	if (err)
		goto err_power_off;

	err = exynos_pd_access_controller_power(pd, true);
	if (err) {
		dev_err(pd->dev,
			"SMC for power domain %s enable failed: %d\n",
			domain->name, err);
		goto err_power_off;
	}

	return 0;

err_power_off:
	if (!exynos_pd_set_power(pd, false))
		exynos_pd_regulator_disable(pd);
	else if (pd->supply_enabled)
		dev_warn(pd->dev,
			 "failed to restore power domain %s off, leaving supply enabled\n",
			 domain->name);

	return err;
}

static int exynos_pd_power_off(struct generic_pm_domain *domain)
{
	struct exynos_pm_domain *pd = to_exynos_pd(domain);
	unsigned int val;
	int err;

	err = regmap_read(pd->regmap, pd->status_reg, &val);
	if (err) {
		dev_err(pd->dev,
			"failed to read status for power domain %s: %d\n",
			domain->name, err);
		return err;
	}

	/*
	 * Skip the EL3 save SMC and power-off write if the domain is already
	 * physically off (for example after a failed noirq resume or failed
	 * rollback), as EL3 must not access an unpowered block. Still drop any
	 * active domain-supply vote below.
	 */
	if (!(val & pd->cfg->local_pwr_cfg))
		goto disable_supply;

	err = exynos_pd_access_controller_power(pd, false);
	if (err) {
		dev_err(pd->dev,
			"SMC for power domain %s disable failed: %d\n",
			domain->name, err);
		return err;
	}

	err = exynos_pd_set_power(pd, false);
	if (err) {
		if (!exynos_pd_set_power(pd, true)) {
			int smc_err;

			smc_err = exynos_pd_access_controller_power(pd, true);
			if (smc_err)
				dev_err(pd->dev,
					"SMC rollback for power domain %s failed: %d\n",
					domain->name, smc_err);
		}
		return err;
	}

disable_supply:
	/* Ignore regulator errors - the domain was disabled after all. */
	exynos_pd_regulator_disable(pd);

	return 0;
}

static const struct exynos_pm_domain_config exynos4210_cfg = {
	.local_pwr_cfg		= 0x7,
};

static const struct exynos_pm_domain_config exynos5433_cfg = {
	.local_pwr_cfg		= 0xf,
};

static const struct exynos_pm_domain_config gs101_cfg = {
	.local_pwr_cfg		= BIT(0),
	.smc_offset		= 0x0204,
	.use_parent_regmap	= true,
};

static const struct of_device_id exynos_pm_domain_of_match[] = {
	{
		.compatible = "google,gs101-pd",
		.data = &gs101_cfg,
	}, {
		.compatible = "samsung,exynos4210-pd",
		.data = &exynos4210_cfg,
	}, {
		.compatible = "samsung,exynos5433-pd",
		.data = &exynos5433_cfg,
	},
	{ },
};

static const char *exynos_get_domain_name(struct device *dev,
					  struct device_node *node)
{
	const char *name;

	if (of_property_read_string(node, "label", &name) < 0)
		name = kbasename(node->full_name);
	return devm_kstrdup_const(dev, name, GFP_KERNEL);
}

static struct regmap *exynos_pd_init_regmap(struct device *dev,
					    const struct resource *res)
{
	const struct regmap_config reg_config = {
		.reg_bits = 32,
		.val_bits = 32,
		.reg_stride = sizeof(u32),
		.use_relaxed_mmio = true,
		.max_register = min(resource_size(res) - sizeof(u32), UINT_MAX),
	};
	struct regmap *regmap;
	void __iomem *base;

	base = devm_ioremap(dev, res->start, resource_size(res));
	if (!base)
		return ERR_PTR(-ENOMEM);

	regmap = devm_regmap_init_mmio(dev, base, &reg_config);
	if (IS_ERR(regmap))
		return dev_err_cast_probe(dev, regmap,
					  "failed to init regmap\n");

	return regmap;
}

static int exynos_pd_get_access_controller(struct exynos_pm_domain *pd)
{
	struct device_node *ac_np;
	struct resource ac_res;
	int ret;

	if (!pd->cfg->smc_offset)
		return 0;

	ac_np = of_parse_phandle(pd->dev->of_node, "samsung,dtzpc", 0);
	if (!ac_np)
		return 0;

	ret = of_address_to_resource(ac_np, 0, &ac_res);
	of_node_put(ac_np);
	if (ret)
		return dev_err_probe(pd->dev, ret,
				     "failed to get access controller\n");

	if (resource_size(&ac_res) < pd->cfg->smc_offset ||
	    resource_size(&ac_res) - pd->cfg->smc_offset < sizeof(u32))
		return dev_err_probe(pd->dev, -EINVAL,
				     "access controller resource too small\n");

	pd->ac_pa = ac_res.start;

	return 0;
}

static void exynos_pd_probe_access_controller(struct exynos_pm_domain *pd)
{
	int ret;

	if (!pd->ac_pa)
		return;

	/*
	 * For some domains, TZ save/restore might not be implemented. Only
	 * probe while the domain is physically powered on to avoid EL3
	 * accessing an unpowered block (SError) and because ALWAYS_ON domains
	 * must be powered on when registered with pm_genpd_init(). If the SMC
	 * is unsupported, mark the domain always-on so a power cycle cannot
	 * lose the bootloader's TZ configuration.
	 */
	ret = exynos_pd_access_controller_power(pd, false);
	if (ret == -ENOENT || ret == -EOPNOTSUPP) {
		pd->ac_pa = 0;
		pd->pd.flags |= GENPD_FLAG_ALWAYS_ON;
	} else if (ret) {
		dev_warn(pd->dev,
			 "unexpected SMC error probing access controller: %d\n",
			 ret);
	}
}

static int exynos_pd_probe(struct platform_device *pdev)
{
	const struct exynos_pm_domain_config *pm_domain_cfg;
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct of_phandle_args child, parent;
	struct exynos_pm_domain *pd;
	struct resource *res;
	unsigned int val;
	int on, ret;

	pm_domain_cfg = of_device_get_match_data(dev);
	pd = devm_kzalloc_obj(dev, *pd);
	if (!pd)
		return -ENOMEM;

	pd->dev = dev;

	pd->pd.name = exynos_get_domain_name(dev, np);
	if (!pd->pd.name)
		return -ENOMEM;

	/*
	 * The resource typically points into the address space of the PMU and
	 * we have to consider two cases:
	 *   1) some implementations require a custom regmap (from PMU parent)
	 *   2) this driver might map the same addresses as the PMU driver
	 * Therefore, avoid using devm_platform_get_and_ioremap_resource() and
	 * instead use platform_get_resource() here, and below for case 1) use
	 * syscon_node_to_regmap() while for case 2) use devm_ioremap() to avoid
	 * conflicts due to address space overlap.
	 */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return dev_err_probe(dev, -ENXIO, "missing IO resources\n");
	if (resource_size(res) < 8)
		return dev_err_probe(dev, -EINVAL, "IO resource too small\n");

	if (pm_domain_cfg->use_parent_regmap) {
		const struct resource *pres;

		if (!dev->parent || !dev_is_platform(dev->parent) ||
		    !dev->parent->of_node)
			return dev_err_probe(dev, -ENODEV,
					     "missing parent device\n");

		pres = platform_get_resource(to_platform_device(dev->parent),
					     IORESOURCE_MEM, 0);
		if (!pres)
			return dev_err_probe(dev, -ENXIO,
					     "missing parent IO resources\n");
		if (!resource_contains(pres, res))
			return dev_err_probe(dev, -EINVAL,
					     "resource not within parent\n");
		if (res->start - pres->start > U32_MAX - 4)
			return dev_err_probe(dev, -EINVAL,
					     "resource offset out of range\n");

		pd->regmap = syscon_node_to_regmap(dev->parent->of_node);
		if (IS_ERR(pd->regmap))
			return dev_err_probe(dev, PTR_ERR(pd->regmap),
					     "failed to acquire PMU regmap\n");

		pd->configuration_reg = res->start - pres->start;
		pd->status_reg = res->start - pres->start;
	} else {
		pd->regmap = exynos_pd_init_regmap(dev, res);
		if (IS_ERR(pd->regmap))
			return PTR_ERR(pd->regmap);
	}

	pd->pd.power_off = exynos_pd_power_off;
	pd->pd.power_on = exynos_pd_power_on;
	pd->cfg = pm_domain_cfg;
	pd->configuration_reg += 0;
	pd->status_reg += 4;

	ret = exynos_pd_get_access_controller(pd);
	if (ret)
		return ret;

	/* get the domain power supply if required */
	pd->supply = devm_regulator_get_optional(dev, "domain");
	if (IS_ERR(pd->supply)) {
		if (PTR_ERR(pd->supply) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(pd->supply),
					     "failed to get domain supply\n");

		pd->supply = NULL;
	}

	/*
	 * Some Samsung platforms with bootloaders turning on the splash-screen
	 * and handing it over to the kernel, requires the power-domains to be
	 * reset during boot.
	 */
	if (IS_ENABLED(CONFIG_ARM) &&
	    of_device_is_compatible(np, "samsung,exynos4210-pd"))
		exynos_pd_set_power(pd, false);

	ret = regmap_read(pd->regmap, pd->status_reg, &val);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read status\n");

	on = val & pd->cfg->local_pwr_cfg;
	if (on) {
		ret = exynos_pd_regulator_enable(pd);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to enable domain supply\n");

		exynos_pd_probe_access_controller(pd);
	}

	ret = pm_genpd_init(&pd->pd, NULL, !on);
	if (ret)
		goto disable_supply;

	ret = of_genpd_add_provider_simple(np, &pd->pd);
	if (ret) {
		pm_genpd_remove(&pd->pd);
		goto disable_supply;
	}

	if (of_parse_phandle_with_args(np, "power-domains",
				       "#power-domain-cells", 0, &parent) == 0) {
		child.np = np;
		child.args_count = 0;

		if (of_genpd_add_subdomain(&parent, &child)) {
			pr_warn("%pOF failed to add subdomain: %pOF\n",
				parent.np, child.np);
			of_node_put(parent.np);
		} else {
			pr_info("%pOF has as child subdomain: %pOF.\n",
				parent.np, child.np);
			pd->parent = parent;
		}
	}

	platform_set_drvdata(pdev, pd);
	pm_runtime_enable(dev);
	return 0;

disable_supply:
	exynos_pd_regulator_disable(pd);
	return ret;
}

static void exynos_pd_remove(struct platform_device *pdev)
{
	struct exynos_pm_domain *pd = platform_get_drvdata(pdev);
	struct device_node *np = pdev->dev.of_node;
	struct device *dev = &pdev->dev;
	int ret;

	pm_runtime_disable(dev);

	if (pd->parent.np) {
		struct of_phandle_args child = {
			.np = np,
			.args_count = 0,
		};

		ret = of_genpd_remove_subdomain(&pd->parent, &child);
		if (ret)
			dev_warn(dev, "failed to remove subdomain %s: %d\n",
				 pd->pd.name, ret);
		of_node_put(pd->parent.np);
	}

	of_genpd_del_provider(np);

	ret = pm_genpd_remove(&pd->pd);
	if (ret) {
		dev_err(dev, "failed to remove power domain %s: %d\n",
			pd->pd.name, ret);
		return;
	}

	/*
	 * pm_genpd_remove() cancels power_off_work without powering the domain
	 * off. Power off a non-always-on domain before dropping its supply so
	 * the rail is not cut under a live block.
	 */
	if (pd->supply_enabled && !(pd->pd.flags & GENPD_FLAG_ALWAYS_ON))
		exynos_pd_power_off(&pd->pd);
}

static struct platform_driver exynos_pd_driver = {
	.probe	= exynos_pd_probe,
	.remove	= exynos_pd_remove,
	.driver	= {
		.name		= "exynos-pd",
		.of_match_table	= exynos_pm_domain_of_match,
		.suppress_bind_attrs = true,
	}
};

static __init int exynos4_pm_init_power_domain(void)
{
	return platform_driver_register(&exynos_pd_driver);
}
core_initcall(exynos4_pm_init_power_domain);
