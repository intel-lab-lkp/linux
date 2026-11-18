// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * This file is part of STM32 MDF driver
 *
 * Copyright (C) 2023-2026, STMicroelectronics - All Rights Reserved
 * Author: Olivier Moysan <olivier.moysan@foss.st.com>.
 */

#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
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
 * @cck_freq_actual: actual output cck clocks frequency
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
	unsigned long cck_freq_actual;
	bool exclusive_flg;
};

#define STM32_MDF_MAX_CCK 2
#define STM32_MDF_MP23_FILTER_NB 4
#define STM32_MDF_MAX_CCK_RATE 25000000

struct clk_mdf_cck {
	struct clk_hw	hw;
	struct stm32_mdf_priv *priv;
};

static const struct clk_parent_data clk_cck_parent_data[] = {
	{ .index = 0 },
};

#define to_clk_mdf_cck(_hw) container_of(_hw, struct clk_mdf_cck, hw)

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
 * stm32_mdf_core_get_cck() - Get the configured CCK frequency
 * @mdf: MDF instance
 *
 * Return: The actual CCK frequency, in Hz.
 */
unsigned long stm32_mdf_core_get_cck(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);

	return priv->cck_freq_actual;
}
EXPORT_SYMBOL_GPL(stm32_mdf_core_get_cck);

/**
 * stm32_mdf_core_lock_kclk_rate() - Prevent changes to the MDF kernel clock rate
 * @mdf: MDF instance
 *
 * Request an exclusive rate on the kernel clock when no MDF channels are
 * active. While channels are active, the rate is already held exclusive by
 * the start operation.
 *
 * Return: 0 on success, or a negative error code on failure.
 */
int stm32_mdf_core_lock_kclk_rate(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	struct device *dev = &priv->pdev->dev;
	int ret;

	if (!atomic_read(&priv->n_active_ch)) {
		/* Request rate exclusivity on kernel clock right now */
		ret = clk_rate_exclusive_get(priv->kclk);
		if (ret < 0) {
			dev_err(dev, "Failed to get exclusive rate on kernel clock: [%d]\n", ret);
			return ret;
		}

		priv->exclusive_flg = true;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(stm32_mdf_core_lock_kclk_rate);

/**
 * stm32_mdf_core_unlock_kclk_rate() - Release the MDF kernel clock rate lock
 * @mdf: MDF instance
 *
 * Release an exclusive rate acquired by stm32_mdf_core_lock_kclk_rate() when
 * no MDF channels are active. The lock is retained while channels are active.
 */
void stm32_mdf_core_unlock_kclk_rate(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);

	if (!atomic_read(&priv->n_active_ch)) {
		clk_rate_exclusive_put(priv->kclk);
		priv->exclusive_flg = false;
	}
}
EXPORT_SYMBOL_GPL(stm32_mdf_core_unlock_kclk_rate);

/**
 * stm32_mdf_core_restore_cck() - Restore the MDF kernel clock rate
 * @mdf: MDF instance
 *
 * Set the kernel clock to the rate recorded when the MDF core was probed.
 *
 * Return: 0 on success, or a negative error code on failure.
 */
int stm32_mdf_core_restore_cck(struct stm32_mdf *mdf)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	struct device *dev = &priv->pdev->dev;
	int ret;

	ret = clk_set_rate(priv->kclk, priv->kclk_rate);
	if (ret) {
		dev_err(dev, "Failed to change kernel clock rate from [%lu]Hz to [%lu]Hz: [%d]\n",
			clk_get_rate(priv->kclk), priv->kclk_rate, ret);
		return ret;
	}

	dev_dbg(dev, "MDF kernel clock rate changed to [%lu]Hz.\n", priv->kclk_rate);

	return 0;
}
EXPORT_SYMBOL_GPL(stm32_mdf_core_restore_cck);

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

static int stm32_mdf_core_cck_divider_set_rate(struct platform_device *pdev,
					       struct stm32_mdf_priv *priv,
					       unsigned long rate,
					       unsigned long parent_rate)
{
	struct device *dev = &pdev->dev;
	unsigned long ratio, delta, delta_ppm, procdiv;
	unsigned int cckdiv;
	int ret;

	if (!rate || rate > STM32_MDF_MAX_CCK_RATE || !parent_rate)
		return -EINVAL;

	ratio = DIV_ROUND_CLOSEST(parent_rate, rate);
	if (!ratio) {
		dev_err(dev, "CCK frequency above kernel frequency\n");
		return -EINVAL;
	}

	delta = abs(parent_rate - (ratio * rate));

	delta_ppm = (1000000 * delta) / parent_rate;
	if (delta_ppm > 1000) {
		/* If frequency deviation is higher than 1000 ppm return error */
		dev_dbg(dev, "CCK clock deviation [%lu] ppm too large: [%lu] vs [%lu] Hz\n",
			delta_ppm, DIV_ROUND_CLOSEST(parent_rate, ratio), rate);
		return -EINVAL;
	} else if (delta_ppm) {
		dev_dbg(dev, "CCK clock frequency not accurate: [%lu] ppm deviation\n", delta_ppm);
	}

	/*
	 * The total divider ratio must be split between proc divider and
	 * cck divider. Try to maximize cck divider first, to help fulfilling
	 * frequency ratio requirements between fproc and fcck.
	 */
	cckdiv = min_t(unsigned long, ratio, MDF_CKG_CCKDIV_MAX);
	while (ratio % cckdiv)
		cckdiv--;
	procdiv = ratio / cckdiv;

	if (procdiv > MDF_PROCDIV_MAX) {
		dev_err(dev, "Proc divider out of range: %lu > %lu\n", procdiv,
			MDF_PROCDIV_MAX);
		return -EINVAL;
	}

	priv->mdf.fproc = DIV_ROUND_CLOSEST(parent_rate, procdiv);

	/* Configure CKGCR register */
	dev_dbg(dev, "Set MDF dividers: CCKDIV [%u], PROCDIV [%lu]\n", cckdiv, procdiv);
	ret = regmap_update_bits(priv->regmap, MDF_CKGCR_REG,
				 MDF_CKG_CCKDIV_MASK | MDF_CKG_PROCDIV_MASK,
				 FIELD_PREP(MDF_CKG_CCKDIV_MASK, cckdiv - 1) |
				 FIELD_PREP(MDF_CKG_PROCDIV_MASK, procdiv - 1));
	if (!ret)
		priv->cck_freq_actual = DIV_ROUND_CLOSEST(parent_rate, ratio);

	return ret;
}

static int stm32_mdf_core_cck_set_rate(struct clk_hw *hw, unsigned long rate,
				       unsigned long parent_rate)
{
	struct clk_mdf_cck *clk = to_clk_mdf_cck(hw);
	struct stm32_mdf_priv *priv = clk->priv;

	return stm32_mdf_core_cck_divider_set_rate(priv->pdev, priv, rate, parent_rate);
}

static int stm32_mdf_core_cck_determine_rate(struct clk_hw *hw,
					     struct clk_rate_request *req)
{
	struct clk_mdf_cck *clk = to_clk_mdf_cck(hw);
	struct stm32_mdf_priv *priv = clk->priv;
	struct platform_device *pdev = priv->pdev;
	unsigned long ratio;

	if (!req->rate || req->rate > STM32_MDF_MAX_CCK_RATE || !req->best_parent_rate)
		return -EINVAL;

	ratio = DIV_ROUND_CLOSEST(req->best_parent_rate, req->rate);
	if (!ratio) {
		dev_err(&pdev->dev, "CCK frequency above kernel frequency\n");
		return -EINVAL;
	}

	req->rate = DIV_ROUND_CLOSEST(req->best_parent_rate, ratio);

	return 0;
}

static unsigned long stm32_mdf_core_cck_divider_recalc_rate(struct clk_hw *hw,
							    unsigned long parent_rate)
{
	struct clk_mdf_cck *clk = to_clk_mdf_cck(hw);
	struct stm32_mdf_priv *priv = clk->priv;
	unsigned int val;
	unsigned int ratio;
	int ret;

	ret = regmap_read(priv->regmap, MDF_CKGCR_REG, &val);
	if (ret)
		/* Gives a hint that something is wrong */
		return 0;

	ratio = (FIELD_GET(MDF_CKG_PROCDIV_MASK, val) + 1) *
		(FIELD_GET(MDF_CKG_CCKDIV_MASK, val) + 1);

	return DIV_ROUND_CLOSEST_ULL((u64)parent_rate, ratio);
};

static const struct clk_ops clk_cck_ops = {
	.recalc_rate = stm32_mdf_core_cck_divider_recalc_rate,
	.set_rate = stm32_mdf_core_cck_set_rate,
	.determine_rate = stm32_mdf_core_cck_determine_rate,
};

static struct clk_mdf_cck clk_cck;

struct clk_cckx_gate {
	struct clk_hw hw;
	struct regmap	*map;
	u32		map_offset;
	u8		bit_idx;
	u8		flags;
	spinlock_t	*lock; /* Protect cckx gating */
};

#define to_clk_cckx_gate(_hw) container_of(_hw, struct clk_cckx_gate, hw)

static inline u32 clk_cckx_gate_readl(struct clk_cckx_gate *gate)
{
	u32 val;

	regmap_read(gate->map, gate->map_offset, &val);

	return val;
}

static inline void clk_cckx_gate_writel(struct clk_cckx_gate *gate, u32 val)
{
	regmap_write(gate->map, gate->map_offset, val);
}

static void clk_cckx_gate_endisable(struct clk_hw *hw, int enable)
{
	struct clk_cckx_gate *gate = to_clk_cckx_gate(hw);
	unsigned long flags = 0;
	u32 reg;

	if (gate->lock)
		spin_lock_irqsave(gate->lock, flags);
	else
		__acquire(gate->lock);

	reg = clk_cckx_gate_readl(gate);

	if (enable)
		reg |= BIT(gate->bit_idx);
	else
		reg &= ~BIT(gate->bit_idx);

	clk_cckx_gate_writel(gate, reg);

	if (gate->lock)
		spin_unlock_irqrestore(gate->lock, flags);
	else
		__release(gate->lock);
}

static int clk_cckx_gate_enable(struct clk_hw *hw)
{
	clk_cckx_gate_endisable(hw, 1);

	return 0;
}

static void clk_cckx_gate_disable(struct clk_hw *hw)
{
	clk_cckx_gate_endisable(hw, 0);
}

static int clk_cckx_gate_is_enabled(struct clk_hw *hw)
{
	struct clk_cckx_gate *gate = to_clk_cckx_gate(hw);
	u32 reg;

	reg = clk_cckx_gate_readl(gate);

	reg &= BIT(gate->bit_idx);

	return reg ? 1 : 0;
}

static const struct clk_ops clk_cckx_gate_ops = {
	.enable = clk_cckx_gate_enable,
	.disable = clk_cckx_gate_disable,
	.is_enabled = clk_cckx_gate_is_enabled,
};

static struct clk_cckx_gate clk_cck0 = {
	.map_offset = MDF_CKGCR_REG,
	.bit_idx = 1,
};

static struct clk_cckx_gate clk_cck1 = {
	.map_offset = MDF_CKGCR_REG,
	.bit_idx = 2,
};

static int stm32_mdf_core_register_clock_provider(struct platform_device *pdev,
						  struct stm32_mdf_priv *priv)
{
	struct device_node *node = pdev->dev.of_node;
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *clk_data;
	struct property *prop;
	const char *clk_name;
	u32 ckgcr = 0;
	int index = 0, ret, clk_id;
	struct clk_hw *mdf_hw[] = { &clk_cck0.hw, &clk_cck1.hw };
	struct clk_cckx_gate *gate;

	clk_cck.hw.init = CLK_HW_INIT_PARENTS_DATA("clk_cck", clk_cck_parent_data,
						   &clk_cck_ops, 0);
	clk_cck0.hw.init = CLK_HW_INIT_HW(STM32_MDF_CCK0, &clk_cck.hw, &clk_cckx_gate_ops,
					  CLK_SET_RATE_PARENT | CLK_IGNORE_UNUSED);
	clk_cck1.hw.init = CLK_HW_INIT_HW(STM32_MDF_CCK1, &clk_cck.hw, &clk_cckx_gate_ops,
					  CLK_SET_RATE_PARENT | CLK_IGNORE_UNUSED);

	clk_cck.priv = priv;

	ret = devm_clk_hw_register(dev, &clk_cck.hw);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register clk_cck");

	clk_data = devm_kzalloc(dev, struct_size(clk_data, hws, STM32_MDF_MAX_CCK), GFP_KERNEL);
	if (!clk_data)
		return -ENOMEM;

	of_property_for_each_string(node, "clock-output-names", prop, clk_name) {
		if (index >= STM32_MDF_MAX_CCK) {
			dev_err(dev, "Too many cck providers defined\n");
			return -EINVAL;
		}

		if (!strncmp(clk_name, "cck0", 4)) {
			clk_id = 0;
		} else if (!strncmp(clk_name, "cck1", 4)) {
			clk_id = 1;
		} else {
			dev_err(dev, "Unexpected cck clock provider name [%s]\n", clk_name);
			return -EINVAL;
		}

		gate = to_clk_cckx_gate(mdf_hw[clk_id]);
		gate->map = priv->regmap;

		ret = devm_clk_hw_register(dev, mdf_hw[clk_id]);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to register %s clock provider",
					     clk_name);

		clk_data->hws[index] = mdf_hw[clk_id];

		/* Configure the CCKx clock as output */
		ckgcr |= clk_id ? MDF_CKG_CCK1DIR : MDF_CKG_CCK0DIR;

		index++;
	}

	/*
	 * Set num to max number of clock. This allows any clocks indice below maximum
	 * in of_clk_hw_onecell_get, whatever the actual number of providers.
	 */
	clk_data->num = STM32_MDF_MAX_CCK;
	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, clk_data);
	if (ret) {
		dev_err(dev, "Failed to add %s clock provider: %d\n",
			clk_name ? clk_name : "", ret);
		return ret;
	}

	/* Configure CKGCR register */
	return regmap_update_bits(priv->regmap, MDF_CKGCR_REG,
				  MDF_CKG_CCK1DIR | MDF_CKG_CCK0DIR, ckgcr);
}

static int stm32_mdf_core_parse_clocks(struct platform_device *pdev, struct stm32_mdf_priv *priv)
{
	priv->kclk_rate = clk_get_rate(priv->kclk);

	/* The consumer assigns the CCK rate after the provider is registered. */
	return stm32_mdf_core_register_clock_provider(pdev, priv);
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

	INIT_LIST_HEAD(&priv->mdf.sitf_list);
	INIT_LIST_HEAD(&priv->mdf.filter_list);

	ret = stm32_mdf_sitf_init(&pdev->dev, &priv->mdf);
	if (ret)
		return ret;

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
	struct stm32_mdf_sitf *sitf;
	int ret;

	list_for_each_entry(sitf, &mdf->sitf_list, entry) {
		ret = regmap_read(sitf->regmap, MDF_SITFCR_REG, &sitf->sitfcr);
		if (ret)
			return ret;
	}

	ret = pm_runtime_force_suspend(dev);
	if (ret)
		return ret;

	regcache_cache_only(priv->regmap, true);
	regcache_mark_dirty(priv->regmap);

	/* Balance regmap_mmio_attach_clk() for the SITFs and the core. */
	list_for_each_entry(sitf, &mdf->sitf_list, entry)
		clk_unprepare(priv->kclk);
	clk_unprepare(priv->kclk);

	return pinctrl_pm_select_sleep_state(dev);
}

static int stm32_mdf_core_resume(struct device *dev)
{
	struct stm32_mdf *mdf = dev_get_drvdata(dev);
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	struct stm32_mdf_sitf *sitf;
	unsigned int prepared = 0;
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

	list_for_each_entry(sitf, &mdf->sitf_list, entry) {
		ret = clk_prepare(priv->kclk);
		if (ret)
			goto err_sitf;
		prepared++;

		ret = regmap_write(sitf->regmap, MDF_SITFCR_REG, sitf->sitfcr);
		if (ret)
			goto err_sitf;
	}

	return pm_runtime_force_resume(dev);

err_sitf:
	while (prepared) {
		clk_unprepare(priv->kclk);
		prepared--;
	}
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
