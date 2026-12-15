// SPDX-License-Identifier: GPL-2.0-only
/*
 * STM32 MDF core driver
 *
 * Copyright (C) 2023-2026, STMicroelectronics - All Rights Reserved
 * Author: Olivier Moysan <olivier.moysan@foss.st.com>.
 */

#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#include "stm32-mdf.h"

static bool stm32_mdf_core_readable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MDF_GCR_REG:
	case MDF_CKGCR_REG:
		return true;
	default:
		return false;
	}
}

static bool stm32_mdf_core_volatile_reg(struct device *dev, unsigned int reg)
{
	/*
	 * Keep CKGCR cached for suspend/resume. Read the volatile CKGACTIVE bit separately with a
	 * cache-bypassed access.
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
	.max_register = MDF_CKGCR_REG,
	.readable_reg = stm32_mdf_core_readable_reg,
	.volatile_reg = stm32_mdf_core_volatile_reg,
	.writeable_reg = stm32_mdf_core_writeable_reg,
	.num_reg_defaults_raw = MDF_CKGCR_REG / sizeof(u32) + 1,
	.fast_io = true,
	.cache_type = REGCACHE_FLAT,
};

/*
 * struct stm32_mdf_priv - STM32 MDF private data
 * @mdf: mdf common data
 * @dev: MDF core device
 * @regmap: regmap for register read/write
 * @kclk: mdf kernel clock handle
 * @kclk_rate_hz: kernel clock rate at probe, in Hz
 * @n_active_ch: number of active channels
 * @state_lock: serialize channel startup and shutdown
 * @lock: lock to manage common resources
 */
struct stm32_mdf_priv {
	struct stm32_mdf mdf;
	struct device *dev;
	struct regmap *regmap;
	struct clk *kclk;
	unsigned long kclk_rate_hz;
	int n_active_ch;
	struct mutex state_lock; /* Protect channel startup and shutdown */
	spinlock_t lock; /* Manage common resources race conditions */
};

#define STM32_MDF_MAX_CCK 2
#define STM32_MDF_MP23_FILTER_NB 4

static struct stm32_mdf_priv *to_stm32_mdf_priv(struct stm32_mdf *mdf)
{
	return container_of(mdf, struct stm32_mdf_priv, mdf);
}

/**
 * stm32_mdf_core_start_mdf() - Start the MDF clock generator
 * @mdf: MDF instance
 *
 * Enable the MDF clocks on first active channel. The kernel clock rate is made exclusive while
 * channels are active.
 *
 * Return: 0 on success, or a negative error code on failure.
 */
int stm32_mdf_core_start_mdf(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	struct device *dev = priv->dev;
	unsigned int val;
	int ret;

	guard(mutex)(&priv->state_lock);
	if (++priv->n_active_ch == 1) {
		ret = pm_runtime_resume_and_get(dev);
		if (ret < 0)
			goto err;

		/* Enable PROCDIV and CCKDIV clock dividers */
		ret = regmap_set_bits(priv->regmap, MDF_CKGCR_REG, MDF_CKG_CKGDEN);
		if (ret < 0)
			goto pm_put;

		/* Read the live CKGACTIVE bit without changing the cached configuration. */
		ret = regmap_read_bypassed(priv->regmap, MDF_CKGCR_REG, &val);
		if (ret)
			goto disable_ckg;
		if (!(val & MDF_CKG_ACTIVE)) {
			ret = -EINVAL;
			dev_err(dev, "MDF clock not active\n");
			goto disable_ckg;
		}

		ret = clk_rate_exclusive_get(priv->kclk);
		if (ret)
			goto disable_ckg;
	}

	return 0;

disable_ckg:
	regmap_clear_bits(priv->regmap, MDF_CKGCR_REG, MDF_CKG_CKGDEN);
pm_put:
	pm_runtime_put_sync(dev);
err:
	priv->n_active_ch--;

	return ret;
}
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_core_start_mdf, "stm32-mdf-adc");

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
	unsigned int val;
	int ret;

	guard(spinlock)(&priv->lock);

	/* Keep the self-clearing TRGO bit out of the register cache. */
	ret = regmap_read_bypassed(priv->regmap, MDF_GCR_REG, &val);
	if (ret)
		return ret;

	if (val & MDF_GCR_TRGO)
		return -EBUSY;

	return regmap_multi_reg_write_bypassed(priv->regmap,
					       &(const struct reg_sequence) {
						       .reg = MDF_GCR_REG,
						       .def = val | MDF_GCR_TRGO,
					       }, 1);
}
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_core_trigger, "stm32-mdf-adc");

/**
 * stm32_mdf_core_lock_kclk_rate() - Prevent changes to the MDF kernel clock rate
 * @mdf: MDF instance
 *
 * Request an exclusive rate on the kernel clock. Each successful call must be balanced by
 * stm32_mdf_core_unlock_kclk_rate().
 *
 * Return: 0 on success, or a negative error code on failure.
 */
int stm32_mdf_core_lock_kclk_rate(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	struct device *dev = priv->dev;
	int ret;

	ret = clk_rate_exclusive_get(priv->kclk);
	if (ret < 0) {
		dev_err(dev, "Failed to get exclusive rate on kernel clock: [%d]\n", ret);
		return ret;
	}

	return 0;
}
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_core_lock_kclk_rate, "stm32-mdf-adc");

/**
 * stm32_mdf_core_unlock_kclk_rate() - Release the MDF kernel clock rate lock
 * @mdf: MDF instance
 *
 * Release an exclusive rate acquired by stm32_mdf_core_lock_kclk_rate().
 */
void stm32_mdf_core_unlock_kclk_rate(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);

	clk_rate_exclusive_put(priv->kclk);
}
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_core_unlock_kclk_rate, "stm32-mdf-adc");

/**
 * stm32_mdf_core_stop_mdf() - Stop an MDF channel
 * @mdf: MDF instance
 *
 * Drop one active-channel reference. When the last channel stops, release the exclusive kernel
 * clock rate and disable the MDF clock.
 *
 * Return: 0 on success, or a negative error code on failure.
 */
int stm32_mdf_core_stop_mdf(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	int ret;

	guard(mutex)(&priv->state_lock);
	if (--priv->n_active_ch)
		return 0;

	clk_rate_exclusive_put(priv->kclk);

	ret = regmap_clear_bits(priv->regmap, MDF_CKGCR_REG, MDF_CKG_CKGDEN);
	pm_runtime_put_sync(priv->dev);

	return ret;
}
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_core_stop_mdf, "stm32-mdf-adc");

static int stm32_mdf_core_reset(struct device *dev)
{
	struct reset_control *rst;
	int ret;

	rst = devm_reset_control_get_optional_exclusive(dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "Failed to get reset controller\n");

	ret = reset_control_assert(rst);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to assert MDF reset\n");

	udelay(2);

	ret = reset_control_deassert(rst);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to deassert MDF reset\n");

	return 0;
}

static int stm32_mdf_core_configure_interleave(struct stm32_mdf_priv *priv)
{
	struct device *dev = priv->dev;
	u32 count;
	int ret;

	if (!device_property_present(dev, "st,interleave"))
		return 0;

	ret = device_property_read_u32(dev, "st,interleave", &count);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read interleaved filter count\n");

	if (count < 2 || count > 8 || count > priv->mdf.nbf)
		return dev_err_probe(dev, -EINVAL, "Invalid interleaved filter count [%u]\n",
				     count);

	ret = regmap_update_bits(priv->regmap, MDF_GCR_REG, MDF_GCR_ILVNB_MASK,
				 FIELD_PREP(MDF_GCR_ILVNB_MASK, count - 1));
	if (ret)
		return ret;

	priv->mdf.nb_interleave = count;

	return 0;
}

struct stm32_mdf_chip_info {
	unsigned int num_filters;
	u32 ipid;
};

static const struct stm32_mdf_chip_info stm32mp23_mdf_info = {
	.num_filters = STM32_MDF_MP23_FILTER_NB,
};

static const struct stm32_mdf_chip_info stm32mp25_mdf_info = {
	.ipid = STM32MP25_MDF_IPIDR_NUMBER,
};

static const struct of_device_id stm32_mdf_of_match[] = {
	{ .compatible = "st,stm32mp23-mdf", .data = &stm32mp23_mdf_info },
	{ .compatible = "st,stm32mp25-mdf", .data = &stm32mp25_mdf_info },
	{ }
};
MODULE_DEVICE_TABLE(of, stm32_mdf_of_match);

static int stm32_mdf_core_identification(struct platform_device *pdev, struct stm32_mdf_priv *priv)
{
	struct device *dev = priv->dev;
	const struct stm32_mdf_chip_info *info;
	u32 ipidr, hwcfgr, verr;
	void __iomem *base;
	int ret;

	info = device_get_match_data(dev);
	if (!info)
		return -ENODATA;

	/* If filter number is explicitly defined, don't check identification registers */
	if (info->num_filters) {
		priv->mdf.nbf = info->num_filters;
		return 0;
	}

	/* The second resource starts at HWCFGR. */
	base = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(base))
		return PTR_ERR(base);

	ret = clk_prepare_enable(priv->kclk);
	if (ret)
		return ret;

	ipidr = readl_relaxed(base + MDF_IPIDR_REG - MDF_HWCFGR_REG);
	hwcfgr = readl_relaxed(base);
	verr = readl_relaxed(base + MDF_VERR_REG - MDF_HWCFGR_REG);

	clk_disable_unprepare(priv->kclk);

	if (ipidr != info->ipid) {
		dev_err(dev, "Unexpected ID number: 0x%x\n", ipidr);
		return -EINVAL;
	}

	priv->mdf.nbf = FIELD_GET(MDF_HWCFGR_NBF_MASK, hwcfgr);

	dev_dbg(dev, "MDF version: %lu.%lu\n", FIELD_GET(MDF_VERR_MAJREV_MASK, verr),
		FIELD_GET(MDF_VERR_MINREV_MASK, verr));

	return 0;
}

static int stm32_mdf_core_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct stm32_mdf_priv *priv;
	void __iomem *base;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->dev = dev;
	mutex_init(&priv->state_lock);
	spin_lock_init(&priv->lock);

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	priv->kclk = devm_clk_get(dev, NULL);
	if (IS_ERR(priv->kclk))
		return dev_err_probe(dev, PTR_ERR(priv->kclk), "Failed to get kernel clock\n");
	priv->mdf.kclk = priv->kclk;

	ret = stm32_mdf_core_reset(dev);
	if (ret)
		return ret;

	priv->regmap = stm32_mdf_regmap_init(dev, priv->kclk, base, &stm32_mdf_regmap_cfg);
	if (IS_ERR(priv->regmap))
		return dev_err_probe(dev, PTR_ERR(priv->regmap), "Regmap init error\n");

	ret = stm32_mdf_core_identification(pdev, priv);
	if (ret)
		return ret;

	priv->kclk_rate_hz = clk_get_rate(priv->kclk);

	INIT_LIST_HEAD(&priv->mdf.filter_list);

	platform_set_drvdata(pdev, &priv->mdf);

	pm_runtime_get_noresume(dev);
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	ret = of_platform_populate(dev_of_node(dev), NULL, NULL, dev);
	if (ret)
		goto pm_put;

	pm_runtime_put(dev);

	return 0;

pm_put:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	pm_runtime_put_noidle(dev);

	return ret;
}

static void stm32_mdf_core_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;

	pm_runtime_get_sync(dev);
	of_platform_depopulate(dev);
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	pm_runtime_put_noidle(dev);
}

static int stm32_mdf_core_suspend(struct device *dev)
{
	struct stm32_mdf *mdf = dev_get_drvdata(dev);
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	int ret;

	ret = pm_runtime_force_suspend(dev);
	if (ret)
		return ret;

	ret = pinctrl_pm_select_sleep_state(dev);
	if (ret) {
		pm_runtime_force_resume(dev);
		return ret;
	}

	regcache_cache_only(priv->regmap, true);
	regcache_mark_dirty(priv->regmap);

	/* Leave the clock prepared for the lifetime of the core regmap. */
	return 0;
}

static int stm32_mdf_core_resume(struct device *dev)
{
	struct stm32_mdf *mdf = dev_get_drvdata(dev);
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	int ret;

	ret = pinctrl_pm_select_default_state(dev);
	if (ret) {
		dev_err(dev, "Failed to set pins default state: %d\n", ret);
		goto out_runtime;
	}

	regcache_cache_only(priv->regmap, false);
	ret = regcache_sync(priv->regmap);
	if (ret) {
		dev_err(dev, "Failed to sync cache: %d\n", ret);
		goto err_cache;
	}

	return pm_runtime_force_resume(dev);

err_cache:
	regcache_cache_only(priv->regmap, true);
	regcache_mark_dirty(priv->regmap);
	pinctrl_pm_select_sleep_state(dev);
out_runtime:
	pm_runtime_force_resume(dev);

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
	SYSTEM_SLEEP_PM_OPS(stm32_mdf_core_suspend, stm32_mdf_core_resume)
	RUNTIME_PM_OPS(stm32_mdf_core_runtime_suspend, stm32_mdf_core_runtime_resume, NULL)
};

static struct platform_driver stm32_mdf_driver = {
	.probe = stm32_mdf_core_probe,
	.remove = stm32_mdf_core_remove,
	.driver = {
		.name = "stm32-mdf",
		.of_match_table = stm32_mdf_of_match,
		.pm = pm_ptr(&stm32_mdf_core_pm_ops),
	},
};
module_platform_driver(stm32_mdf_driver);

MODULE_AUTHOR("Olivier Moysan <olivier.moysan@foss.st.com>");
MODULE_DESCRIPTION("STMicroelectronics STM32 MDF driver");
MODULE_LICENSE("GPL");
