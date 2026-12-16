// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024-2026 Realtek Semiconductor Corporation
 * Author: Cheng-Yu Lee <cylee12@realtek.com>
 */

#include <linux/delay.h>
#include <linux/export.h>
#include <linux/regmap.h>
#include "clk-regmap-pll.h"

#define FREQ_READY_POLL_US	10
#define FREQ_READY_TIMEOUT_US	500

static inline struct rtk_clk_regmap_pll *to_rtk_clk_regmap_pll(struct clk_hw *hw)
{
	struct rtk_clk_regmap *clkr = to_rtk_clk_regmap(hw);

	return container_of(clkr, struct rtk_clk_regmap_pll, clkr);
}

static int wait_freq_ready(struct rtk_clk_regmap_pll *clkp)
{
	u32 pollval;

	/*
	 * Optional register: return success if not provided.
	 */
	if (!clkp->freq_ready_reg)
		return 0;

	return regmap_read_poll_timeout(clkp->clkr.regmap, clkp->freq_ready_reg, pollval,
					(pollval & clkp->freq_ready_mask) == clkp->freq_ready_val,
					FREQ_READY_POLL_US, FREQ_READY_TIMEOUT_US);
}

static bool is_power_on(struct rtk_clk_regmap_pll *clkp)
{
	u32 val;

	/*
	 * If the PLL does not provide a power register, it is considered
	 * to be always powered.
	 */
	if (!clkp->power_reg)
		return true;

	if (regmap_read(clkp->clkr.regmap, clkp->power_reg, &val))
		return false;

	return (val & clkp->power_mask) == clkp->power_val_on;
}

static void rtk_clk_regmap_pll_power_off(struct rtk_clk_regmap_pll *clkp)
{
	if (!clkp->seq_power_off)
		return;

	regmap_multi_reg_write(clkp->clkr.regmap, clkp->seq_power_off,
			       clkp->num_seq_power_off);
}

static int rtk_clk_regmap_pll_is_prepared(struct clk_hw *hw)
{
	struct rtk_clk_regmap_pll *clkp = to_rtk_clk_regmap_pll(hw);

	return is_power_on(clkp);
}

static int rtk_clk_regmap_pll_prepare(struct clk_hw *hw)
{
	struct rtk_clk_regmap_pll *clkp = to_rtk_clk_regmap_pll(hw);
	int ret;

	if (!clkp->seq_power_on)
		return 0;

	if (is_power_on(clkp))
		return 0;

	ret = regmap_multi_reg_write(clkp->clkr.regmap, clkp->seq_power_on,
				     clkp->num_seq_power_on);
	if (ret)
		return ret;

	if (clkp->power_on_delay_us)
		usleep_range(clkp->power_on_delay_us, clkp->power_on_delay_us * 2);

	if (clkp->seq_post_power_on) {
		ret = regmap_multi_reg_write(clkp->clkr.regmap, clkp->seq_post_power_on,
					     clkp->num_seq_post_power_on);
		if (ret)
			return ret;
	}

	ret = wait_freq_ready(clkp);
	if (ret) {
		rtk_clk_regmap_pll_power_off(clkp);
		return ret;
	}

	return 0;
}

static void rtk_clk_regmap_pll_unprepare(struct clk_hw *hw)
{
	struct rtk_clk_regmap_pll *clkp = to_rtk_clk_regmap_pll(hw);

	rtk_clk_regmap_pll_power_off(clkp);
}

static int rtk_clk_regmap_pll_determine_rate(struct clk_hw *hw,
					     struct clk_rate_request *req)
{
	struct rtk_clk_regmap_pll *clkp = to_rtk_clk_regmap_pll(hw);
	const struct rtk_freq_table *ftblv = NULL;

	if (clkp->expected_parent_rate &&
	    req->best_parent_rate != clkp->expected_parent_rate)
		return -EINVAL;

	ftblv = ftbl_find_closest_by_rate(clkp->freq_tbl, req->rate,
					  req->min_rate, req->max_rate);
	if (!ftblv)
		return -EINVAL;

	req->rate = ftblv->rate;

	return 0;
}

static unsigned long rtk_clk_regmap_pll_recalc_rate(struct clk_hw *hw,
						    unsigned long parent_rate)
{
	struct rtk_clk_regmap_pll *clkp = to_rtk_clk_regmap_pll(hw);
	const struct rtk_freq_table *fv;
	u32 freq_val;

	if (regmap_read(clkp->clkr.regmap, clkp->freq_reg, &freq_val))
		return 0;

	fv = ftbl_find_by_val_with_mask(clkp->freq_tbl, clkp->freq_mask,
					freq_val);

	return fv ? fv->rate : 0;
}

static int rtk_clk_regmap_pll_set_rate(struct clk_hw *hw, unsigned long rate,
				       unsigned long parent_rate)
{
	struct rtk_clk_regmap_pll *clkp = to_rtk_clk_regmap_pll(hw);
	const struct rtk_freq_table *fv;
	int ret;

	if (clkp->expected_parent_rate && parent_rate != clkp->expected_parent_rate)
		return -EINVAL;

	fv = ftbl_find_by_rate(clkp->freq_tbl, rate);
	if (!fv || fv->rate != rate)
		return -EINVAL;

	if (clkp->seq_pre_set_freq) {
		ret = regmap_multi_reg_write(clkp->clkr.regmap, clkp->seq_pre_set_freq,
					     clkp->num_seq_pre_set_freq);
		if (ret)
			return ret;
	}

	ret = regmap_update_bits(clkp->clkr.regmap, clkp->freq_reg,
				 clkp->freq_mask, fv->val);
	if (ret)
		return ret;

	if (clkp->seq_post_set_freq) {
		ret = regmap_multi_reg_write(clkp->clkr.regmap, clkp->seq_post_set_freq,
					     clkp->num_seq_post_set_freq);
		if (ret)
			return ret;
	}

	if (is_power_on(clkp))
		return wait_freq_ready(clkp);

	return 0;
}

const struct clk_ops rtk_clk_pll_ops = {
	.prepare        = rtk_clk_regmap_pll_prepare,
	.unprepare      = rtk_clk_regmap_pll_unprepare,
	.is_prepared    = rtk_clk_regmap_pll_is_prepared,
	.recalc_rate    = rtk_clk_regmap_pll_recalc_rate,
	.determine_rate = rtk_clk_regmap_pll_determine_rate,
	.set_rate       = rtk_clk_regmap_pll_set_rate,
};
EXPORT_SYMBOL_NS_GPL(rtk_clk_pll_ops, "CLK_REALTEK");

const struct clk_ops rtk_clk_pll_ro_ops = {
	.is_prepared = rtk_clk_regmap_pll_is_prepared,
	.recalc_rate = rtk_clk_regmap_pll_recalc_rate,
};
EXPORT_SYMBOL_NS_GPL(rtk_clk_pll_ro_ops, "CLK_REALTEK");
