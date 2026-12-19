// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for the TI CDCE6214 clock generator
 *
 * datasheet available at https://www.ti.com/lit/gpn/cdce6214
 *
 * Copyright (c) 2023 Alvin Šipraga <alsi@bang-olufsen.dk>
 * Copyright (c) 2025 Sascha Hauer <s.hauer@pengutronix.de>
 * Copyright (c) 2026 Sen Wang <sen@ti.com>
 */

#include <linux/of.h>
#include <linux/clk-provider.h>
#include <linux/gpio/consumer.h>
#include <linux/mfd/cdce6214.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/bitfield.h>
#include <linux/pinctrl/pinctrl.h>
#include <dt-bindings/clock/ti,cdce6214.h>

#define CDCE6214_VCO_MIN 2335000000
#define CDCE6214_VCO_MAX 2625000000
#define CDCE6214_PLL_NDIV_MIN 24
#define CDCE6214_DENOM_DEFAULT 0x1000000

/* Internal reference input mux and PLL reference, without a binding index */
#define CDCE6214_CLK_REF	(CDCE6214_CLK_PSB + 1)
#define CDCE6214_CLK_PFD	(CDCE6214_CLK_PSB + 2)

static const char * const clk_names[] = {
	[CDCE6214_CLK_OUT0] = "out0",
	[CDCE6214_CLK_OUT1] = "out1",
	[CDCE6214_CLK_OUT2] = "out2",
	[CDCE6214_CLK_OUT3] = "out3",
	[CDCE6214_CLK_OUT4] = "out4",
	[CDCE6214_CLK_PLL] = "pll",
	[CDCE6214_CLK_PSA] = "psa",
	[CDCE6214_CLK_PSB] = "psb",
	[CDCE6214_CLK_REF] = "ref",
	[CDCE6214_CLK_PFD] = "pfd",
};

#define CDCE6214_NUM_CLOCKS	ARRAY_SIZE(clk_names)

struct cdce6214;

struct cdce6214_clock {
	struct clk_hw hw;
	struct cdce6214 *priv;
	unsigned int index;
};

struct cdce6214 {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *reset_gpio;
	struct cdce6214_clock clk[CDCE6214_NUM_CLOCKS];
};

static inline struct cdce6214_clock *hw_to_cdce6214_clk(struct clk_hw *hw)
{
	return container_of(hw, struct cdce6214_clock, hw);
}

static struct clk_hw *cdce6214_of_clk_get(struct of_phandle_args *clkspec,
					  void *data)
{
	struct cdce6214 *priv = data;
	unsigned int idx = clkspec->args[0];

	if (idx > CDCE6214_CLK_PSB)
		return ERR_PTR(-EINVAL);

	return &priv->clk[idx].hw;
}

static int cdce6214_configure(struct cdce6214 *priv)
{
	unsigned int refsel = R2_REFSEL_SW_PRIREF;

	if (of_property_match_string(priv->dev->of_node, "clock-names", "secref") >= 0)
		refsel = R2_REFSEL_SW_SECREF;

	regmap_update_bits(priv->regmap, R2, R2_REFSEL_SW,
			   FIELD_PREP(R2_REFSEL_SW, refsel));
	regmap_clear_bits(priv->regmap, R25, R25_REF_CH_MUX);

	return 0;
}

static unsigned long cdce6214_clk_pfd_recalc_rate(struct clk_hw *hw,
						  unsigned long parent_rate)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int val, div;

	regmap_read(priv->regmap, R25, &val);

	div = FIELD_GET(R25_IP_RDIV, val);

	if (!div)
		return parent_rate * 2;

	return DIV_ROUND_UP_ULL((u64)parent_rate, div);
}

static int cdce6214_clk_pfd_determine_rate(struct clk_hw *hw,
					   struct clk_rate_request *req)
{
	unsigned long parent_rate = req->best_parent_rate;
	unsigned int div;

	if (!parent_rate)
		return -EINVAL;

	/* Use the doubler when it is closer than a divider of 1 */
	if (req->rate > parent_rate + parent_rate / 2) {
		req->rate = parent_rate * 2;
		return 0;
	}

	div = DIV_ROUND_CLOSEST(parent_rate, max(req->rate, 1UL));
	div = clamp_t(unsigned int, div, 1, R25_IP_RDIV);

	req->rate = DIV_ROUND_UP_ULL((u64)parent_rate, div);

	return 0;
}

static int cdce6214_clk_pfd_set_rate(struct clk_hw *hw, unsigned long rate,
				     unsigned long parent_rate)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int div;

	if (rate > parent_rate) {
		regmap_update_bits(priv->regmap, R25, R25_IP_RDIV, FIELD_PREP(R25_IP_RDIV, 0));
		return 0;
	}

	div = DIV_ROUND_CLOSEST(parent_rate, rate);
	if (div > R25_IP_RDIV)
		div = R25_IP_RDIV;

	regmap_update_bits(priv->regmap, R25, R25_IP_RDIV, FIELD_PREP(R25_IP_RDIV, div));

	return 0;
}

static u8 cdce6214_clk_ref_get_parent(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int val;

	regmap_read(priv->regmap, R2, &val);

	/*
	 * REFSEL_SW values 0 and 1 leave the selection to the REFSEL pin, which
	 * we cannot read back. cdce6214_configure() switches to register
	 * control, so this is not expected here.
	 */
	if (FIELD_GET(R2_REFSEL_SW, val) == R2_REFSEL_SW_SECREF)
		return 1;

	return 0;
}

static int cdce6214_clk_ref_set_parent(struct clk_hw *hw, u8 index)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int sel = index ? R2_REFSEL_SW_SECREF : R2_REFSEL_SW_PRIREF;

	return regmap_update_bits(priv->regmap, R2, R2_REFSEL_SW,
				  FIELD_PREP(R2_REFSEL_SW, sel));
}

static const struct clk_ops cdce6214_clk_ref_ops = {
	.determine_rate = clk_hw_determine_rate_no_reparent,
	.get_parent = cdce6214_clk_ref_get_parent,
	.set_parent = cdce6214_clk_ref_set_parent,
};

static const struct clk_ops cdce6214_clk_pfd_ops = {
	.recalc_rate = cdce6214_clk_pfd_recalc_rate,
	.determine_rate = cdce6214_clk_pfd_determine_rate,
	.set_rate = cdce6214_clk_pfd_set_rate,
};

static const struct clk_ops cdce6214_clk_out0_ops = {};

struct cdce6214_clk_data {
	unsigned int reg;
	u32 mux_mask;
	u32 div_mask;
	u32 pd_mask;
	u32 ref_en_mask;
};

#define CDCE6214_CH_MUX_INPUT_CLK	3

static const struct cdce6214_clk_data cdce6214_clk_data[CDCE6214_NUM_CLOCKS] = {
	[CDCE6214_CLK_OUT1] = {
		.reg = R56,
		.mux_mask = R56_CH1_MUX,
		.div_mask = R56_CH1_DIV,
		.pd_mask = R4_CH1_PD,
		.ref_en_mask = R25_IP_REF_TO_OUT1_EN,
	},
	[CDCE6214_CLK_OUT2] = {
		.reg = R62,
		.mux_mask = R62_CH2_MUX,
		.div_mask = R62_CH2_DIV,
		.pd_mask = R4_CH2_PD,
		.ref_en_mask = R25_IP_REF_TO_OUT2_EN,
	},
	[CDCE6214_CLK_OUT3] = {
		.reg = R67,
		.mux_mask = R67_CH3_MUX,
		.div_mask = R67_CH3_DIV,
		.pd_mask = R4_CH3_PD,
		.ref_en_mask = R25_IP_REF_TO_OUT3_EN,
	},
	[CDCE6214_CLK_OUT4] = {
		.reg = R72,
		.mux_mask = R72_CH4_MUX,
		.div_mask = R72_CH4_DIV,
		.pd_mask = R4_CH4_PD,
		.ref_en_mask = R25_IP_REF_TO_OUT4_EN,
	},
	[CDCE6214_CLK_PSA] = {
		.reg = R47,
		.div_mask = R47_PLL_PSA,
		.pd_mask = R5_PLL_PSA_PD,
	},
	[CDCE6214_CLK_PSB] = {
		.reg = R47,
		.div_mask = R47_PLL_PSB,
		.pd_mask = R5_PLL_PSB_PD,
	},
};

static unsigned int cdce6214_clk_out_mask(unsigned int index)
{
	return cdce6214_clk_data[index].pd_mask;
}

static int cdce6214_clk_out_prepare(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int mask = cdce6214_clk_out_mask(clock->index);

	if (!mask)
		return -EINVAL;

	return regmap_clear_bits(priv->regmap, R4, mask);
}

static void cdce6214_clk_out_unprepare(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int mask = cdce6214_clk_out_mask(clock->index);

	if (!mask)
		return;

	regmap_set_bits(priv->regmap, R4, mask);
}

static int cdce6214_clk_out_is_prepared(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int mask = cdce6214_clk_out_mask(clock->index);
	unsigned int val;

	if (!mask)
		return -EINVAL;

	regmap_read(priv->regmap, R4, &val);

	return !(val & mask);
}

static unsigned long cdce6214_clk_out_recalc_rate(struct clk_hw *hw,
						  unsigned long parent_rate)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	const struct cdce6214_clk_data *data = &cdce6214_clk_data[clock->index];
	struct cdce6214 *priv = clock->priv;
	unsigned int val, div;
	unsigned long r;

	regmap_read(priv->regmap, data->reg, &val);
	div = field_get(data->div_mask, val);

	if (!div)
		div = 1;

	r = DIV_ROUND_UP_ULL((u64)parent_rate, div);

	return r;
}

static unsigned int cdce6214_get_out_div(unsigned long rate, unsigned long parent_rate)
{
	unsigned int div;

	div = divider_get_val(max(rate, 1UL), parent_rate, NULL, 14, CLK_DIVIDER_ONE_BASED);

	if (div < 1)
		div = 1;

	return div;
}

static int cdce6214_clk_out_determine_rate(struct clk_hw *hw,
					   struct clk_rate_request *req)
{
	unsigned int div = cdce6214_get_out_div(req->rate, req->best_parent_rate);

	req->rate = DIV_ROUND_UP_ULL((u64)req->best_parent_rate, div);

	return 0;
}

static int cdce6214_clk_out_set_rate(struct clk_hw *hw, unsigned long rate,
				     unsigned long parent_rate)
{
	unsigned int div = cdce6214_get_out_div(rate, parent_rate);
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	const struct cdce6214_clk_data *data = &cdce6214_clk_data[clock->index];
	struct cdce6214 *priv = clock->priv;

	regmap_update_bits(priv->regmap, data->reg, data->div_mask,
			   field_prep(data->div_mask, div));

	return 0;
}

static u8 cdce6214_clk_out_get_parent(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	const struct cdce6214_clk_data *data = &cdce6214_clk_data[clock->index];
	struct cdce6214 *priv = clock->priv;
	unsigned int val, idx;

	regmap_read(priv->regmap, data->reg, &val);
	idx = field_get(data->mux_mask, val);

	return idx;
}

static int cdce6214_clk_out_set_parent(struct clk_hw *hw, u8 index)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	const struct cdce6214_clk_data *data = &cdce6214_clk_data[clock->index];
	struct cdce6214 *priv = clock->priv;

	regmap_update_bits(priv->regmap, R25, data->ref_en_mask,
			   index == CDCE6214_CH_MUX_INPUT_CLK ? data->ref_en_mask : 0);
	regmap_update_bits(priv->regmap, data->reg, data->mux_mask,
			   field_prep(data->mux_mask, index));

	return 0;
}

static const struct clk_ops cdce6214_clk_out_ops = {
	.prepare = cdce6214_clk_out_prepare,
	.unprepare = cdce6214_clk_out_unprepare,
	.is_prepared = cdce6214_clk_out_is_prepared,
	.recalc_rate = cdce6214_clk_out_recalc_rate,
	.determine_rate = cdce6214_clk_out_determine_rate,
	.set_rate = cdce6214_clk_out_set_rate,
	.get_parent = cdce6214_clk_out_get_parent,
	.set_parent = cdce6214_clk_out_set_parent,
};

static int pll_calc_values(unsigned long parent_rate, unsigned long out,
			   unsigned long *ndiv, unsigned long *num, unsigned long *den)
{
	u64 a;

	if (!parent_rate || out < CDCE6214_VCO_MIN || out > CDCE6214_VCO_MAX)
		return -EINVAL;

	*den = 10000000;
	*ndiv = out / parent_rate;
	a = out % parent_rate;
	a *= *den;
	do_div(a, parent_rate);
	*num = a;

	return 0;
}

static unsigned long cdce6214_clk_pll_recalc_rate(struct clk_hw *hw,
						  unsigned long parent_rate)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned long ndiv, num, den;
	unsigned int val;

	regmap_read(priv->regmap, R30, &val);
	ndiv = FIELD_GET(R30_PLL_NDIV, val);

	regmap_read(priv->regmap, R31, &val);
	num = FIELD_GET(R31_PLL_NUM_15_0, val);

	regmap_read(priv->regmap, R32, &val);
	num |= FIELD_GET(R32_PLL_NUM_23_16, val) << 16;

	regmap_read(priv->regmap, R33, &val);
	den = FIELD_GET(R33_PLL_DEN_15_0, val);

	regmap_read(priv->regmap, R34, &val);
	den |= FIELD_GET(R34_PLL_DEN_23_16, val) << 16;

	if (!den)
		den = CDCE6214_DENOM_DEFAULT;

	return parent_rate * ndiv + DIV_ROUND_CLOSEST_ULL((u64)parent_rate * num, den);
}

static int cdce6214_clk_pll_determine_rate(struct clk_hw *hw,
					   struct clk_rate_request *req)
{
	if (!req->best_parent_rate)
		return -EINVAL;

	req->rate = clamp(req->rate, CDCE6214_VCO_MIN, CDCE6214_VCO_MAX);

	if (req->rate < req->best_parent_rate * CDCE6214_PLL_NDIV_MIN)
		return -EINVAL;

	req->min_rate = CDCE6214_VCO_MIN;
	req->max_rate = CDCE6214_VCO_MAX;

	return 0;
}

static bool cdce6214_pll_locked(struct cdce6214 *priv)
{
	unsigned int val;

	regmap_read(priv->regmap, R7, &val);

	return val & R7_LOCK_DET;
}

static int cdce6214_wait_pll_lock(struct cdce6214 *priv)
{
	unsigned int val;
	int ret;

	ret = regmap_read_poll_timeout(priv->regmap, R7, val,
				       val & R7_LOCK_DET, 1000, 20000);
	if (ret)
		dev_err(priv->dev, "Timeout waiting for PLL lock\n");

	return ret;
}

#define R5_PLL_POWER_BITS (R5_PLL_VCOBUFF_LDO_PD | \
			   R5_PLL_VCO_LDO_PD | \
			   R5_PLL_VCO_BUFF_PD)

static int cdce6214_clk_pll_prepare(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;

	regmap_clear_bits(priv->regmap, R5, R5_PLL_POWER_BITS);

	regmap_set_bits(priv->regmap, R0, RO_RECAL);

	return cdce6214_wait_pll_lock(priv);
}

static void cdce6214_clk_pll_unprepare(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;

	regmap_set_bits(priv->regmap, R5, R5_PLL_POWER_BITS);
}

static bool cdce6214_clk_pll_powered(struct cdce6214 *priv)
{
	unsigned int val;

	regmap_read(priv->regmap, R5, &val);

	return (val & R5_PLL_POWER_BITS) == 0;
}

static int cdce6214_clk_pll_is_prepared(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;

	return cdce6214_pll_locked(priv);
}

static int cdce6214_clk_pll_set_rate(struct clk_hw *hw, unsigned long rate,
				     unsigned long parent_rate)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned long ndiv, num, den;
	int ret;

	ret = pll_calc_values(parent_rate, rate, &ndiv, &num, &den);
	if (ret < 0)
		return ret;

	regmap_update_bits(priv->regmap, R34, R34_PLL_DEN_23_16,
			   FIELD_PREP(R34_PLL_DEN_23_16, den >> 16));
	regmap_update_bits(priv->regmap, R33, R33_PLL_DEN_15_0,
			   FIELD_PREP(R33_PLL_DEN_15_0, den & 0xffff));
	regmap_update_bits(priv->regmap, R32, R32_PLL_NUM_23_16,
			   FIELD_PREP(R32_PLL_NUM_23_16, num >> 16));
	regmap_update_bits(priv->regmap, R31, R31_PLL_NUM_15_0,
			   FIELD_PREP(R31_PLL_NUM_15_0, num & 0xffff));
	regmap_update_bits(priv->regmap, R30, R30_PLL_NDIV,
			   FIELD_PREP(R30_PLL_NDIV, ndiv));

	regmap_update_bits(priv->regmap, R3, R3_FREQ_INC_DEC_REG_MODE | R3_FREQ_INC_DEC_EN,
			   R3_FREQ_INC_DEC_REG_MODE | R3_FREQ_INC_DEC_EN);

	if (cdce6214_clk_pll_powered(priv)) {
		regmap_set_bits(priv->regmap, R0, RO_RECAL);
		ret = cdce6214_wait_pll_lock(priv);
	}

	return ret;
}

static const struct clk_ops cdce6214_clk_pll_ops = {
	.prepare = cdce6214_clk_pll_prepare,
	.unprepare = cdce6214_clk_pll_unprepare,
	.is_prepared = cdce6214_clk_pll_is_prepared,
	.recalc_rate = cdce6214_clk_pll_recalc_rate,
	.determine_rate = cdce6214_clk_pll_determine_rate,
	.set_rate = cdce6214_clk_pll_set_rate,
};

static const struct clk_div_table cdce6214_psx_div_table[] = {
	{ .val = 0, .div = 4 },
	{ .val = 1, .div = 5 },
	{ .val = 2, .div = 6 },
	{ .val = 3, .div = 6 },
	{ /* sentinel */ }
};

static int cdce6214_clk_psx_prepare(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int mask = cdce6214_clk_data[clock->index].pd_mask;

	return regmap_clear_bits(priv->regmap, R5, mask);
}

static void cdce6214_clk_psx_unprepare(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int mask = cdce6214_clk_data[clock->index].pd_mask;

	regmap_set_bits(priv->regmap, R5, mask);
}

static int cdce6214_clk_psx_is_prepared(struct clk_hw *hw)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	struct cdce6214 *priv = clock->priv;
	unsigned int mask = cdce6214_clk_data[clock->index].pd_mask;
	unsigned int val;

	regmap_read(priv->regmap, R5, &val);

	return !(val & mask);
}

static unsigned long cdce6214_clk_psx_recalc_rate(struct clk_hw *hw,
						  unsigned long parent_rate)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	const struct cdce6214_clk_data *data = &cdce6214_clk_data[clock->index];
	struct cdce6214 *priv = clock->priv;
	unsigned int val;

	regmap_read(priv->regmap, data->reg, &val);

	return divider_recalc_rate(hw, parent_rate, field_get(data->div_mask, val),
				   cdce6214_psx_div_table, 0, hweight32(data->div_mask));
}

static int cdce6214_clk_psx_determine_rate(struct clk_hw *hw,
					   struct clk_rate_request *req)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	const struct cdce6214_clk_data *data = &cdce6214_clk_data[clock->index];

	return divider_determine_rate(hw, req, cdce6214_psx_div_table,
				      hweight32(data->div_mask), CLK_DIVIDER_ROUND_CLOSEST);
}

static int cdce6214_clk_psx_set_rate(struct clk_hw *hw, unsigned long rate,
				     unsigned long parent_rate)
{
	struct cdce6214_clock *clock = hw_to_cdce6214_clk(hw);
	const struct cdce6214_clk_data *data = &cdce6214_clk_data[clock->index];
	struct cdce6214 *priv = clock->priv;
	int div;

	div = divider_get_val(rate, parent_rate, cdce6214_psx_div_table,
			      hweight32(data->div_mask), CLK_DIVIDER_ROUND_CLOSEST);
	if (div < 0)
		return div;

	return regmap_update_bits(priv->regmap, data->reg, data->div_mask,
				  field_prep(data->div_mask, div));
}

static const struct clk_ops cdce6214_clk_psx_ops = {
	.prepare = cdce6214_clk_psx_prepare,
	.unprepare = cdce6214_clk_psx_unprepare,
	.is_prepared = cdce6214_clk_psx_is_prepared,
	.recalc_rate = cdce6214_clk_psx_recalc_rate,
	.determine_rate = cdce6214_clk_psx_determine_rate,
	.set_rate = cdce6214_clk_psx_set_rate,
};

static int cdce6214_clk_register(struct cdce6214 *priv)
{
	struct clk_init_data init[CDCE6214_NUM_CLOCKS] = { 0 };
	struct clk_parent_data pdata_ref[2] = {};
	struct clk_parent_data pdata_pfd = {};
	struct clk_parent_data pdata_out0 = {};
	struct clk_parent_data pdata_out[4] = {};
	struct clk_parent_data pdata_pll = {};
	struct clk_parent_data pdata_psx = {};
	int i, ret;

	pdata_ref[0].fw_name = "priref";
	pdata_ref[1].fw_name = "secref";

	init[CDCE6214_CLK_REF].ops = &cdce6214_clk_ref_ops;
	init[CDCE6214_CLK_REF].num_parents = ARRAY_SIZE(pdata_ref);
	init[CDCE6214_CLK_REF].parent_data = pdata_ref;

	pdata_pfd.hw = &priv->clk[CDCE6214_CLK_REF].hw;
	init[CDCE6214_CLK_PFD].ops = &cdce6214_clk_pfd_ops;
	init[CDCE6214_CLK_PFD].num_parents = 1;
	init[CDCE6214_CLK_PFD].parent_data = &pdata_pfd;

	pdata_out0.hw = &priv->clk[CDCE6214_CLK_REF].hw;
	init[CDCE6214_CLK_OUT0].ops = &cdce6214_clk_out0_ops;
	init[CDCE6214_CLK_OUT0].num_parents = 1;
	init[CDCE6214_CLK_OUT0].parent_data = &pdata_out0;
	init[CDCE6214_CLK_OUT0].flags = CLK_SET_RATE_NO_REPARENT;

	pdata_out[0].hw = &priv->clk[CDCE6214_CLK_PSA].hw;
	pdata_out[1].hw = &priv->clk[CDCE6214_CLK_PSB].hw;
	pdata_out[2].index = -1;
	pdata_out[3].hw = &priv->clk[CDCE6214_CLK_REF].hw;

	for (i = CDCE6214_CLK_OUT1; i <= CDCE6214_CLK_OUT4; i++) {
		init[i].ops = &cdce6214_clk_out_ops;
		init[i].num_parents = ARRAY_SIZE(pdata_out);
		init[i].parent_data = pdata_out;
		init[i].flags = CLK_SET_RATE_NO_REPARENT;
	}

	init[CDCE6214_CLK_PLL].ops = &cdce6214_clk_pll_ops;
	init[CDCE6214_CLK_PLL].num_parents = 1;
	pdata_pll.hw = &priv->clk[CDCE6214_CLK_PFD].hw;
	init[CDCE6214_CLK_PLL].parent_data = &pdata_pll;

	pdata_psx.hw = &priv->clk[CDCE6214_CLK_PLL].hw;
	for (i = CDCE6214_CLK_PSA; i <= CDCE6214_CLK_PSB; i++) {
		init[i].ops = &cdce6214_clk_psx_ops;
		init[i].num_parents = 1;
		init[i].parent_data = &pdata_psx;
	}

	for (i = 0; i < CDCE6214_NUM_CLOCKS; i++) {
		struct cdce6214_clock *clk = &priv->clk[i];
		char name[128];

		if (!init[i].ops)
			continue;

		snprintf(name, sizeof(name), "%s_%s", dev_name(priv->dev), clk_names[i]);
		init[i].name = name;
		clk->hw.init = &init[i];
		clk->priv = priv;
		clk->index = i;
		ret = devm_clk_hw_register(priv->dev, &clk->hw);
		if (ret)
			return ret;
	}

	return 0;
}

static int cdce6214_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cdce6214 *priv;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	dev_set_drvdata(dev, priv);

	if (IS_ENABLED(CONFIG_PINCTRL_CDCE6214) && !of_pinctrl_get(dev->parent->of_node))
		return dev_err_probe(dev, -EPROBE_DEFER, "pin controller not ready\n");

	device_set_of_node_from_dev(dev, dev->parent);

	priv->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(priv->reset_gpio)) {
		return dev_err_probe(dev, PTR_ERR(priv->reset_gpio),
				     "failed to get reset gpio\n");
	}

	priv->regmap = dev_get_regmap(dev->parent, NULL);
	if (!priv->regmap)
		return dev_err_probe(dev, -ENODEV, "failed to get regmap\n");

	ret = cdce6214_configure(priv);
	if (ret)
		return ret;

	ret = cdce6214_clk_register(priv);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register clocks\n");

	return devm_of_clk_add_hw_provider(dev, cdce6214_of_clk_get, priv);
}

static struct platform_driver cdce6214_driver = {
	.driver = {
		.name = "cdce6214-clk",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = cdce6214_probe,
};
module_platform_driver(cdce6214_driver);

MODULE_AUTHOR("Alvin Šipraga <alsi@bang-olufsen.dk>");
MODULE_AUTHOR("Sascha Hauer <s.hauer@pengutronix.de>");
MODULE_AUTHOR("Sen Wang <sen@ti.com>");
MODULE_DESCRIPTION("TI CDCE6214 driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:cdce6214-clk");
