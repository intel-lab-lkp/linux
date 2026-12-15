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
#include <linux/clk-provider.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/device-id/of.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/gfp_types.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/overflow.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/spinlock.h>
#include <linux/string.h>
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
 * @cck_freq_actual: actual output cck clocks frequency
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
	unsigned long cck_freq_actual;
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
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_core_get_cck, "stm32-mdf-adc");

int stm32_mdf_core_get_fproc(struct stm32_mdf *mdf, unsigned long *fproc)
{
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	unsigned int val, procdiv;
	int ret;

	ret = regmap_read(priv->regmap, MDF_CKGCR_REG, &val);
	if (ret)
		return ret;

	procdiv = FIELD_GET(MDF_CKG_PROCDIV_MASK, val) + 1;
	*fproc = DIV_ROUND_CLOSEST(clk_get_rate(priv->kclk), procdiv);

	return 0;
}
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_core_get_fproc, "stm32-mdf-adc");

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
	struct device *dev = priv->dev;
	int ret;

	ret = clk_set_rate(priv->kclk, priv->kclk_rate_hz);
	if (ret) {
		dev_err(dev, "Failed to change kernel clock rate from [%lu]Hz to [%lu]Hz: [%d]\n",
			clk_get_rate(priv->kclk), priv->kclk_rate_hz, ret);
		return ret;
	}

	dev_dbg(dev, "MDF kernel clock rate changed to [%lu]Hz.\n", priv->kclk_rate_hz);

	return 0;
}
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_core_restore_cck, "stm32-mdf-adc");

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

static int stm32_mdf_core_cck_dividers(struct device *dev, unsigned long rate,
				       unsigned long parent_rate, unsigned long *procdiv,
				       unsigned int *cckdiv)
{
	unsigned long ratio, delta, delta_ppm;

	if (!rate || rate > STM32_MDF_MAX_CCK_RATE || !parent_rate)
		return -EINVAL;

	ratio = DIV_ROUND_CLOSEST(parent_rate, rate);
	if (!ratio) {
		dev_err(dev, "CCK frequency above kernel frequency\n");
		return -EINVAL;
	}

	delta = abs(parent_rate - (ratio * rate));

	delta_ppm = div64_ul(1000000ULL * delta, parent_rate);
	if (delta_ppm > 1000) {
		/* If frequency deviation is higher than 1000 ppm return error */
		dev_dbg(dev, "CCK clock deviation [%lu] ppm too large: [%lu] vs [%lu] Hz\n",
			delta_ppm, DIV_ROUND_CLOSEST(parent_rate, ratio), rate);
		return -EINVAL;
	} else if (delta_ppm) {
		dev_dbg(dev, "CCK clock frequency not accurate: [%lu] ppm deviation\n", delta_ppm);
	}

	/*
	 * The total divider ratio must be split between proc divider and cck divider. Try to
	 * maximize cck divider first, to help fulfilling frequency ratio requirements between fproc
	 * and fcck.
	 */
	*cckdiv = min_t(unsigned long, ratio, MDF_CKG_CCKDIV_MAX);
	while (ratio % *cckdiv)
		(*cckdiv)--;
	*procdiv = ratio / *cckdiv;

	if (*procdiv > MDF_PROCDIV_MAX) {
		dev_err(dev, "Proc divider out of range: %lu > %lu\n", *procdiv, MDF_PROCDIV_MAX);
		return -EINVAL;
	}

	return 0;
}

static int stm32_mdf_core_cck_divider_set_rate(struct stm32_mdf_priv *priv, unsigned long rate,
					       unsigned long parent_rate)
{
	struct device *dev = priv->dev;
	unsigned long procdiv;
	unsigned int cckdiv;
	int ret;

	ret = stm32_mdf_core_cck_dividers(dev, rate, parent_rate, &procdiv, &cckdiv);
	if (ret)
		return ret;

	/* Configure CKGCR register */
	dev_dbg(dev, "Set MDF dividers: CCKDIV [%u], PROCDIV [%lu]\n", cckdiv, procdiv);
	ret = regmap_update_bits(priv->regmap, MDF_CKGCR_REG,
				 MDF_CKG_CCKDIV_MASK | MDF_CKG_PROCDIV_MASK,
				 FIELD_PREP(MDF_CKG_CCKDIV_MASK, cckdiv - 1) |
				 FIELD_PREP(MDF_CKG_PROCDIV_MASK, procdiv - 1));
	if (!ret)
		priv->cck_freq_actual = DIV_ROUND_CLOSEST(parent_rate, procdiv * cckdiv);

	return ret;
}

static int stm32_mdf_core_cck_set_rate(struct clk_hw *hw, unsigned long rate,
				       unsigned long parent_rate)
{
	struct clk_mdf_cck *clk = to_clk_mdf_cck(hw);
	struct stm32_mdf_priv *priv = clk->priv;

	return stm32_mdf_core_cck_divider_set_rate(priv, rate, parent_rate);
}

static int stm32_mdf_core_cck_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	struct clk_mdf_cck *clk = to_clk_mdf_cck(hw);
	struct stm32_mdf_priv *priv = clk->priv;
	unsigned long procdiv;
	unsigned int cckdiv;
	int ret;

	/* CCF ignores set_rate() errors: validate the requested rate here. */
	ret = stm32_mdf_core_cck_dividers(priv->dev, req->rate, req->best_parent_rate, &procdiv,
					  &cckdiv);
	if (ret)
		return ret;

	req->rate = DIV_ROUND_CLOSEST(req->best_parent_rate, procdiv * cckdiv);
	if (req->rate > STM32_MDF_MAX_CCK_RATE)
		return -EINVAL;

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
};

#define to_clk_cckx_gate(_hw) container_of(_hw, struct clk_cckx_gate, hw)

/*
 * Regmap accesses enable kclk under the regmap lock. Gate from prepare, as the enable callbacks run
 * under the CCF enable lock and could deadlock.
 */
static int clk_cckx_gate_endisable(struct clk_hw *hw, int enable)
{
	struct clk_cckx_gate *gate = to_clk_cckx_gate(hw);

	return regmap_assign_bits(gate->map, gate->map_offset, BIT(gate->bit_idx), enable);
}

static int clk_cckx_gate_prepare(struct clk_hw *hw)
{
	return clk_cckx_gate_endisable(hw, 1);
}

static void clk_cckx_gate_unprepare(struct clk_hw *hw)
{
	clk_cckx_gate_endisable(hw, 0);
}

static int clk_cckx_gate_is_prepared(struct clk_hw *hw)
{
	struct clk_cckx_gate *gate = to_clk_cckx_gate(hw);

	return regmap_test_bits(gate->map, gate->map_offset, BIT(gate->bit_idx)) > 0;
}

static const struct clk_ops clk_cckx_gate_ops = {
	.prepare = clk_cckx_gate_prepare,
	.unprepare = clk_cckx_gate_unprepare,
	.is_prepared = clk_cckx_gate_is_prepared,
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
	struct device *dev = &pdev->dev;
	struct device_node *node = dev_of_node(dev);
	struct clk_hw_onecell_data *clk_data;
	struct property *prop;
	const char *clk_name;
	u32 ckgcr = 0;
	int index = 0, ret, clk_id;
	struct clk_hw *mdf_hw[] = { &clk_cck0.hw, &clk_cck1.hw };
	struct clk_cckx_gate *gate;
	struct stm32_mdf_sitf *sitf;

	clk_cck.hw.init = CLK_HW_INIT_PARENTS_DATA("clk_cck", clk_cck_parent_data, &clk_cck_ops, 0);
	clk_cck0.hw.init = CLK_HW_INIT_HW(STM32_MDF_CCK0, &clk_cck.hw, &clk_cckx_gate_ops,
					  CLK_SET_RATE_PARENT | CLK_IGNORE_UNUSED);
	clk_cck1.hw.init = CLK_HW_INIT_HW(STM32_MDF_CCK1, &clk_cck.hw, &clk_cckx_gate_ops,
					  CLK_SET_RATE_PARENT | CLK_IGNORE_UNUSED);

	clk_cck.priv = priv;

	ret = devm_clk_hw_register(dev, &clk_cck.hw);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register clk_cck");

	clk_data = devm_kzalloc(dev, struct_size(clk_data, hws, STM32_MDF_MAX_CCK + priv->mdf.nbf),
				GFP_KERNEL);
	if (!clk_data)
		return -ENOMEM;

	/*
	 * CCKx use fixed IDs 0 and 1, followed by one mux per SITF. IDs of unregistered clocks are
	 * allowed in of_clk_hw_onecell_get.
	 */
	clk_data->num = STM32_MDF_MAX_CCK + priv->mdf.nbf;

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

		clk_data->hws[clk_id] = mdf_hw[clk_id];

		/* Configure the CCKx clock as output */
		ckgcr |= clk_id ? MDF_CKG_CCK1DIR : MDF_CKG_CCK0DIR;

		index++;
	}

	list_for_each_entry(sitf, &priv->mdf.sitf_list, entry)
		clk_data->hws[STM32_MDF_MAX_CCK + sitf->id] = &sitf->mux;
	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, clk_data);
	if (ret) {
		dev_err(dev, "Failed to add %s clock provider: %d\n",
			clk_name ? clk_name : "", ret);
		return ret;
	}

	/* The SITF mux parents are selected by the provider assigned clocks. */
	list_for_each_entry(sitf, &priv->mdf.sitf_list, entry)
		if (!clk_hw_get_parent(&sitf->mux))
			return dev_err_probe(dev, -EINVAL, "Missing CCKx clock for SITF%u\n",
					     sitf->id);

	/* Configure CKGCR register */
	return regmap_update_bits(priv->regmap, MDF_CKGCR_REG,
				  MDF_CKG_CCK1DIR | MDF_CKG_CCK0DIR, ckgcr);
}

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

	ret = stm32_mdf_core_configure_interleave(priv);
	if (ret)
		return ret;

	INIT_LIST_HEAD(&priv->mdf.sitf_list);
	INIT_LIST_HEAD(&priv->mdf.filter_list);

	ret = stm32_mdf_sitf_init(dev, &priv->mdf);
	if (ret)
		return ret;

	ret = stm32_mdf_core_register_clock_provider(pdev, priv);
	if (ret)
		return ret;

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
	struct stm32_mdf_sitf *sitf;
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

	list_for_each_entry(sitf, &mdf->sitf_list, entry) {
		regcache_cache_only(sitf->regmap, true);
		regcache_mark_dirty(sitf->regmap);
	}

	/* Leave the clock prepared for the lifetime of the core and SITF regmaps. */
	return 0;
}

static int stm32_mdf_core_resume(struct device *dev)
{
	struct stm32_mdf *mdf = dev_get_drvdata(dev);
	struct stm32_mdf_priv *priv = to_stm32_mdf_priv(mdf);
	struct stm32_mdf_sitf *sitf;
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

	list_for_each_entry(sitf, &mdf->sitf_list, entry) {
		regcache_cache_only(sitf->regmap, false);
		ret = regcache_sync(sitf->regmap);
		if (ret)
			goto err_cache;
	}

	return pm_runtime_force_resume(dev);

err_cache:
	list_for_each_entry(sitf, &mdf->sitf_list, entry) {
		regcache_cache_only(sitf->regmap, true);
		regcache_mark_dirty(sitf->regmap);
	}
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
