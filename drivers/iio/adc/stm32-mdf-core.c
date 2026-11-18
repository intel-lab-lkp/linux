// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * This file is part of STM32 MDF driver
 *
 * Copyright (C) 2023-2026, STMicroelectronics - All Rights Reserved
 * Author: Olivier Moysan <olivier.moysan@foss.st.com>.
 */

#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_runtime.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>

#include "stm32-mdf.h"

static bool stm32_mdf_core_readable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MDF_GCR_REG:
	case MDF_CKGCR_REG:
	case MDF_HWCFGR_REG:
	case MDF_VERR_REG:
	case MDF_IPIDR_REG:
	case MDF_SIDR_REG:
		return true;
	default:
		return false;
	}
}

static bool stm32_mdf_core_volatile_reg(struct device *dev, unsigned int reg)
{
	/*
	 * In MDF_CKGCR_REG register only CKGACTIVE bit is volatile. MDF_CKGCR_REG is not marked
	 * as volatible to ease the suspend/resume case, and benefit from the regcache API.
	 * Access to CKGACTIVE bit is managed specifically instead.
	 */
	return false;
}

static bool stm32_mdf_core_writeable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MDF_GCR_REG:
	case MDF_CKGCR_REG:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config stm32_mdf_regmap_cfg = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = sizeof(u32),
	.max_register = MDF_SIDR_REG,
	.readable_reg = stm32_mdf_core_readable_reg,
	.volatile_reg = stm32_mdf_core_volatile_reg,
	.writeable_reg = stm32_mdf_core_writeable_reg,
	.num_reg_defaults_raw = MDF_SIDR_REG / sizeof(u32) + 1,
	.fast_io = true,
	.cache_type = REGCACHE_FLAT,
};

/*
 * struct stm32_mdf_priv - STM32 MDF private data
 * @mdf: mdf common data
 * @pdev: platform device pointer
 * @regmap: regmap for register read/write
 * @kclk: mdf kernel clock handle
 * @base: mdf registers base cpu address
 * @phys_base: mdf registers base physical address
 * @n_active_ch: number of active channels
 * @lock: lock to manage common resources
 * @kclk_rate: save kclk rate at probe
 * @exclusive_flg: exclusive rate request flag
 */
struct stm32_mdf_priv {
	struct stm32_mdf mdf;
	struct platform_device *pdev;
	struct regmap *regmap;
	struct clk *kclk;
	void __iomem *base;
	phys_addr_t phys_base;
	atomic_t n_active_ch;
	spinlock_t lock; /* Manage common resources race conditions */
	unsigned long kclk_rate;
	bool exclusive_flg;
};

#define STM32_MDF_MP23_FILTER_NB 4

static inline struct stm32_mdf_priv *to_stm32_mdf_priv(struct stm32_mdf *mdf)
{
	return container_of(mdf, struct stm32_mdf_priv, mdf);
}

/**
 * stm32_mdf_core_start_mdf() - Start the MDF clock generator
 * @mdf: MDF instance
 *
 * Enable the MDF clocks on first active channel. The kernel clock
 * rate is made exclusive while channels are active.
 *
 * Return: 0 on success, or a negative error code on failure.
 */
int stm32_mdf_core_start_mdf(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	struct device *dev = &priv->pdev->dev;
	int ret;
	u32 val;

	if (atomic_inc_return(&priv->n_active_ch) == 1) {
		ret = pm_runtime_resume_and_get(dev);
		if (ret < 0)
			goto err;

		/* Enable PROCDIV and CCKDIV clock dividers */
		ret = regmap_set_bits(priv->regmap, MDF_CKGCR_REG, MDF_CKG_CKGDEN);
		if (ret < 0)
			goto pm_put;

		/* Check clock status. Bypass cache to access volatile CKGACTIVE active bit */
		regcache_cache_bypass(priv->regmap, true);
		regmap_read(priv->regmap, MDF_CKGCR_REG, &val);
		regcache_cache_bypass(priv->regmap, false);
		if (!(val & MDF_CKG_ACTIVE)) {
			ret = -EINVAL;
			dev_err(dev, "MDF clock not active\n");
			goto pm_put;
		}

		if (!priv->exclusive_flg) {
			clk_rate_exclusive_get(priv->kclk);
			priv->exclusive_flg = true;
		}
	}

	return 0;

pm_put:
	pm_runtime_put_sync(dev);
err:
	atomic_dec(&priv->n_active_ch);

	return ret;
}
EXPORT_SYMBOL_GPL(stm32_mdf_core_start_mdf);

/**
 * stm32_mdf_core_trigger() - Trigger MDF filters
 * @mdf: MDF instance
 *
 * Trigger MDF filters via TRGO trigger.
 *
 * Return: 0 on success, or a negative error code on failure.
 */
int stm32_mdf_core_trigger(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	int ret;
	u32 val;

	guard(spinlock)(&priv->lock);

	/* Bypass cache to access TRGO volatile bit */
	regcache_cache_bypass(priv->regmap, true);

	ret = regmap_read(priv->regmap, MDF_GCR_REG, &val);
	if (ret < 0)
		goto err;

	if (val & MDF_GCR_TRGO) {
		ret = -EBUSY;
		goto err;
	}

	ret = regmap_set_bits(priv->regmap, MDF_GCR_REG, MDF_GCR_TRGO);

err:
	regcache_cache_bypass(priv->regmap, false);

	return ret;
}
EXPORT_SYMBOL_GPL(stm32_mdf_core_trigger);

/**
 * stm32_mdf_core_stop_mdf() - Stop an MDF channel
 * @mdf: MDF instance
 *
 * Drop one active-channel reference. When the last channel stops, release the
 * exclusive kernel clock rate and disable the MDF clock.
 *
 * Return: 0 on success, or a negative error code on failure.
 */
int stm32_mdf_core_stop_mdf(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	int ret = 0;

	if (atomic_dec_and_test(&priv->n_active_ch)) {
		if (priv->exclusive_flg) {
			clk_rate_exclusive_put(priv->kclk);
			priv->exclusive_flg = false;
		}

		ret = regmap_clear_bits(priv->regmap, MDF_CKGCR_REG, MDF_CKG_CKGDEN);

		pm_runtime_put_sync(&priv->pdev->dev);
	}

	return ret;
}
EXPORT_SYMBOL_GPL(stm32_mdf_core_stop_mdf);

static int stm32_mdf_core_parse_clocks(struct platform_device *pdev, struct stm32_mdf_priv *priv)
{
	priv->kclk_rate = clk_get_rate(priv->kclk);

	return 0;
}

static int stm32_mdf_core_parse_of(struct platform_device *pdev, struct stm32_mdf_priv *priv)
{
	struct device_node *node = pdev->dev.of_node;
	struct reset_control *rst;
	struct device *dev = &pdev->dev;
	u32 count;
	int ret;

	if (!node)
		return -EINVAL;

	rst = devm_reset_control_get_optional_exclusive(&pdev->dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "Failed to get reset controller\n");

	ret = reset_control_reset(rst);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to reset MDF\n");

	ret = stm32_mdf_core_parse_clocks(pdev, priv);
	if (ret < 0)
		return ret;

	if (device_property_present(&pdev->dev, "st,interleave")) {
		ret = device_property_read_u32(dev, "st,interleave", &count);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to read interleaved filter count\n");

		if (count < 2 || count > 8 || count > priv->mdf.nbf)
			return dev_err_probe(dev, -EINVAL,
					     "Invalid interleaved filter count [%u]\n", count);

		priv->mdf.nb_interleave = count;

		/* Configure GCR */
		ret = regmap_update_bits(priv->regmap, MDF_GCR_REG,
					 MDF_GCR_ILVNB_MASK,
					 FIELD_PREP(MDF_GCR_ILVNB_MASK, count - 1));
	}

	return ret;
}

static const struct of_device_id stm32_mdf_of_match[] = {
	{ .compatible = "st,stm32mp23-mdf", .data = (void *)STM32_MDF_MP23_FILTER_NB },
	{ .compatible = "st,stm32mp25-mdf" },
	{}
};
MODULE_DEVICE_TABLE(of, stm32_mdf_of_match);

static int stm32_mdf_core_identification(struct platform_device *pdev, struct stm32_mdf_priv *priv)
{
	struct stm32_mdf *mdf = &priv->mdf;
	u32 val;
	int ret;

	/* If filter number is explicitly defined, don't check identification registers */
	mdf->nbf = ((unsigned long)device_get_match_data(&pdev->dev));
	if (mdf->nbf)
		return 0;

	ret = regmap_read(priv->regmap, MDF_IPIDR_REG, &val);
	if (ret)
		return ret;

	if (val == STM32MP25_MDF_IPIDR_NUMBER) {
		ret = regmap_read(priv->regmap, MDF_HWCFGR_REG, &val);
		if (ret)
			return ret;

		mdf->nbf = FIELD_GET(MDF_HWCFGR_NBF_MASK, val);

		ret = regmap_read(priv->regmap, MDF_VERR_REG, &val);

		dev_dbg(&pdev->dev, "MDF version: %lu.%lu\n", FIELD_GET(MDF_VERR_MAJREV_MASK, val),
			FIELD_GET(MDF_VERR_MINREV_MASK, val));
	} else {
		dev_err(&pdev->dev, "Unexpected ID number: 0x%x\n", val);
		return -EINVAL;
	}

	return 0;
}

static int stm32_mdf_core_probe(struct platform_device *pdev)
{
	struct stm32_mdf_priv *priv;
	struct resource *res;
	int ret;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->pdev = pdev;
	spin_lock_init(&priv->lock);

	priv->base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);
	priv->phys_base = res->start;

	priv->kclk = devm_clk_get(&pdev->dev, NULL);
	if (IS_ERR(priv->kclk))
		return dev_err_probe(&pdev->dev, PTR_ERR(priv->kclk),
				     "Failed to get kernel clock\n");
	priv->mdf.kclk = priv->kclk;

	priv->regmap = stm32_mdf_regmap_init(&pdev->dev, priv->kclk, priv->base,
					     &stm32_mdf_regmap_cfg);
	if (IS_ERR(priv->regmap))
		return dev_err_probe(&pdev->dev, PTR_ERR(priv->regmap),
				     "Regmap init error\n");

	ret = stm32_mdf_core_identification(pdev, priv);
	if (ret < 0)
		return ret;

	ret = stm32_mdf_core_parse_of(pdev, priv);
	if (ret < 0)
		return ret;

	INIT_LIST_HEAD(&priv->mdf.filter_list);

	platform_set_drvdata(pdev, priv);

	pm_runtime_get_noresume(&pdev->dev);
	pm_runtime_set_active(&pdev->dev);
	pm_runtime_enable(&pdev->dev);

	ret = of_platform_populate(pdev->dev.of_node, NULL, NULL, &pdev->dev);
	if (ret)
		goto pm_put;

	pm_runtime_put(&pdev->dev);

	return 0;

pm_put:
	pm_runtime_disable(&pdev->dev);
	pm_runtime_set_suspended(&pdev->dev);
	pm_runtime_put_noidle(&pdev->dev);

	return ret;
}

static void stm32_mdf_core_remove(struct platform_device *pdev)
{
	pm_runtime_get_sync(&pdev->dev);
	of_platform_depopulate(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	pm_runtime_set_suspended(&pdev->dev);
	pm_runtime_put_noidle(&pdev->dev);
}

static int stm32_mdf_core_suspend(struct device *dev)
{
	struct stm32_mdf *mdf = dev_get_drvdata(dev);
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	int ret;

	ret = pm_runtime_force_suspend(dev);
	if (ret)
		return ret;

	regcache_cache_only(priv->regmap, true);
	regcache_mark_dirty(priv->regmap);

	/* Balance regmap_mmio_attach_clk() clk_prepare() */
	clk_unprepare(priv->kclk);

	return pinctrl_pm_select_sleep_state(dev);
}

static int stm32_mdf_core_resume(struct device *dev)
{
	struct stm32_mdf *mdf = dev_get_drvdata(dev);
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	int ret;

	ret = pinctrl_pm_select_default_state(dev);
	if (ret) {
		dev_err(dev, "Failed to set pins default state: %d\n", ret);
		return ret;
	}

	ret = clk_prepare(priv->kclk);
	if (ret) {
		dev_err(dev, "Failed to prepare kernel clock: %d\n", ret);
		goto err_clk;
	}

	regcache_cache_only(priv->regmap, false);
	ret = regcache_sync(priv->regmap);
	if (ret) {
		dev_err(dev, "Failed to sync cache: %d\n", ret);
		goto err_cache;
	}

	return pm_runtime_force_resume(dev);

err_cache:
	clk_unprepare(priv->kclk);
err_clk:
	pinctrl_pm_select_sleep_state(dev);

	return ret;
}

static int stm32_mdf_core_runtime_suspend(struct device *dev)
{
	return 0;
}

static int stm32_mdf_core_runtime_resume(struct device *dev)
{
	return 0;
}

static const struct dev_pm_ops stm32_mdf_core_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(stm32_mdf_core_suspend, stm32_mdf_core_resume)
	SET_RUNTIME_PM_OPS(stm32_mdf_core_runtime_suspend, stm32_mdf_core_runtime_resume, NULL)
};

static struct platform_driver stm32_mdf_driver = {
	.probe = stm32_mdf_core_probe,
	.remove = stm32_mdf_core_remove,
	.driver = {
		.name = "stm32-mdf",
		.of_match_table = stm32_mdf_of_match,
		.pm = &stm32_mdf_core_pm_ops,
	},
};

module_platform_driver(stm32_mdf_driver);

MODULE_AUTHOR("Olivier Moysan <olivier.moysan@foss.st.com>");
MODULE_DESCRIPTION("STMicroelectronics STM32 MDF driver");
MODULE_LICENSE("GPL");
