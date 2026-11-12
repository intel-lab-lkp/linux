// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2021-2026 Realtek Semiconductor Corporation
 * Author: Cheng-Yu Lee <cylee12@realtek.com>
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/math64.h>
#include <linux/regmap.h>
#include "clk-regmap-pll-mmc.h"

#define RTK_PLL_EMMC1_OFFSET            0x0
#define RTK_PLL_EMMC2_OFFSET            0x4
#define RTK_PLL_EMMC3_OFFSET            0x8
#define RTK_PLL_EMMC4_OFFSET            0xc
#define RTK_PLL_SSC_DIG_EMMC0_OFFSET    0x0
#define RTK_PLL_SSC_DIG_EMMC3_OFFSET    0xc
#define RTK_PLL_SSC_DIG_EMMC4_OFFSET    0x10

#define RTK_PLL_PHRT0_MASK              BIT(0)
#define RTK_PLL_PHSEL_MASK              GENMASK(4, 0)
#define RTK_PLL_SSCPLL_RS_MASK          GENMASK(12, 10)
#define RTK_PLL_SSCPLL_ICP_MASK         GENMASK(9, 5)
#define RTK_PLL_SSC_DIV_EXT_F_MASK      GENMASK(25, 13)
#define RTK_PLL_PI_IBSELH_MASK          GENMASK(28, 27)
#define RTK_PLL_SSC_DIV_N_MASK          GENMASK(23, 16)
#define RTK_PLL_NCODE_SSC_EMMC_MASK     GENMASK(20, 13)
#define RTK_PLL_FCODE_SSC_EMMC_MASK     GENMASK(12, 0)
#define RTK_PLL_GRAN_EST_EM_MC_MASK     GENMASK(20, 0)
#define RTK_PLL_EN_SSC_EMMC_MASK        BIT(0)
#define RTK_PLL_SSC_DIG_EMMC0_EN_SSC    BIT(1)
#define RTK_PLL_FLAG_INITIAL_EMMC_MASK  BIT(8)

#define RTK_PLL_PHRT0_SHIFT             1

#define CYCLE_DEGREES                   360
#define PHASE_STEPS                     32
#define PHASE_SCALE_FACTOR              1125

static inline struct rtk_clk_regmap_pll_mmc *to_clk_pll_mmc(struct clk_hw *hw)
{
	struct rtk_clk_regmap *clkr = to_rtk_clk_regmap(hw);

	return container_of(clkr, struct rtk_clk_regmap_pll_mmc, clkr);
}

static inline struct rtk_clk_pll_mmc_phase *to_clk_pll_mmc_phase(struct clk_hw *hw)
{
	struct rtk_clk_regmap *clkr = to_rtk_clk_regmap(hw);

	return container_of(clkr, struct rtk_clk_pll_mmc_phase, clkr);
}

static inline int get_phrt0(struct rtk_clk_regmap_pll_mmc *clkm, u32 *val)
{
	u32 reg;
	int ret;

	ret = regmap_read(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC1_OFFSET, &reg);
	if (ret)
		return ret;

	*val = (reg >> RTK_PLL_PHRT0_SHIFT) & RTK_PLL_PHRT0_MASK;

	return 0;
}

static inline int set_phrt0(struct rtk_clk_regmap_pll_mmc *clkm, u32 val)
{
	return regmap_update_bits(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC1_OFFSET,
				  RTK_PLL_PHRT0_MASK << RTK_PLL_PHRT0_SHIFT,
				  val << RTK_PLL_PHRT0_SHIFT);
}

static inline int clk_pll_emmc_set_sscpll_rs(struct rtk_clk_regmap_pll_mmc *clkm, u32 val)
{
	return regmap_update_bits(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC2_OFFSET,
				  RTK_PLL_SSCPLL_RS_MASK, FIELD_PREP(RTK_PLL_SSCPLL_RS_MASK, val));
}

static inline int clk_pll_emmc_set_sscpll_icp(struct rtk_clk_regmap_pll_mmc *clkm, u32 val)
{
	return regmap_update_bits(clkm->clkr.regmap,
				  clkm->pll_ofs + RTK_PLL_EMMC2_OFFSET,
				  RTK_PLL_SSCPLL_ICP_MASK,
				  FIELD_PREP(RTK_PLL_SSCPLL_ICP_MASK, val));
}

static inline int clk_pll_emmc_set_ssc_div_ext_f(struct rtk_clk_regmap_pll_mmc *clkm, u32 val)
{
	return regmap_update_bits(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC2_OFFSET,
				  RTK_PLL_SSC_DIV_EXT_F_MASK,
				  FIELD_PREP(RTK_PLL_SSC_DIV_EXT_F_MASK, val));
}

static inline int clk_pll_emmc_set_pi_ibselh(struct rtk_clk_regmap_pll_mmc *clkm, u32 val)
{
	return regmap_update_bits(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC2_OFFSET,
				  RTK_PLL_PI_IBSELH_MASK, FIELD_PREP(RTK_PLL_PI_IBSELH_MASK, val));
}

static inline int clk_pll_emmc_set_ssc_div_n(struct rtk_clk_regmap_pll_mmc *clkm, u32 val)
{
	return regmap_update_bits(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC3_OFFSET,
				  RTK_PLL_SSC_DIV_N_MASK, FIELD_PREP(RTK_PLL_SSC_DIV_N_MASK, val));
}

static inline int set_pow_ctl(struct rtk_clk_regmap_pll_mmc *clkm, u32 val)
{
	return regmap_write(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC4_OFFSET, val);
}

static inline int get_pow_ctl(struct rtk_clk_regmap_pll_mmc *clkm, u32 *val)
{
	u32 raw_val;
	int ret;

	ret = regmap_read(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC4_OFFSET, &raw_val);
	if (ret)
		return ret;

	*val = raw_val;

	return 0;
}

static int rtk_clk_regmap_pll_mmc_phase_set_phase(struct clk_hw *hw, int degrees)
{
	struct rtk_clk_pll_mmc_phase *clkm = to_clk_pll_mmc_phase(hw);
	int ret;
	u32 val;

	val = DIV_ROUND_CLOSEST(degrees * 100, PHASE_SCALE_FACTOR);
	ret = regmap_update_bits(clkm->clkr.regmap,
				 clkm->pll_mmc->pll_ofs + RTK_PLL_EMMC1_OFFSET,
				 RTK_PLL_PHSEL_MASK << clkm->shift, val << clkm->shift);
	if (ret)
		return ret;

	usleep_range(10, 20);

	return 0;
}

static int rtk_clk_regmap_pll_mmc_phase_get_phase(struct clk_hw *hw)
{
	struct rtk_clk_pll_mmc_phase *clkm = to_clk_pll_mmc_phase(hw);
	unsigned int raw_val;
	int ret;
	u32 val;

	ret = regmap_read(clkm->clkr.regmap, clkm->pll_mmc->pll_ofs + RTK_PLL_EMMC1_OFFSET,
			  &raw_val);
	if (ret)
		return ret;

	val = (raw_val >> clkm->shift) & RTK_PLL_PHSEL_MASK;

	return DIV_ROUND_CLOSEST(val * CYCLE_DEGREES, PHASE_STEPS);
}

const struct clk_ops rtk_clk_pll_mmc_phase_ops = {
	.set_phase = rtk_clk_regmap_pll_mmc_phase_set_phase,
	.get_phase = rtk_clk_regmap_pll_mmc_phase_get_phase,
};
EXPORT_SYMBOL_NS_GPL(rtk_clk_pll_mmc_phase_ops, "CLK_REALTEK");

static int rtk_clk_regmap_pll_mmc_enable(struct clk_hw *hw)
{
	struct rtk_clk_regmap_pll_mmc *clkm = to_clk_pll_mmc(hw);
	int ret;

	ret = set_pow_ctl(clkm, 7);
	if (ret)
		return ret;

	ret = set_phrt0(clkm, 1);
	if (ret)
		return ret;

	udelay(10);

	return 0;
}

static void rtk_clk_regmap_pll_mmc_disable(struct clk_hw *hw)
{
	struct rtk_clk_regmap_pll_mmc *clkm = to_clk_pll_mmc(hw);

	set_phrt0(clkm, 0);
	udelay(10);
	set_pow_ctl(clkm, 0);
}

static int rtk_clk_regmap_pll_mmc_is_enabled(struct clk_hw *hw)
{
	struct rtk_clk_regmap_pll_mmc *clkm = to_clk_pll_mmc(hw);
	u32 pow_val, phrt_val;
	int ret;

	ret = get_pow_ctl(clkm, &pow_val);
	if (ret)
		return 1;

	ret = get_phrt0(clkm, &phrt_val);
	if (ret)
		return 1;

	return (pow_val != 0x0) && (phrt_val == 0x1);
}

static unsigned long clk_pll_mmc_calc_rate(unsigned long parent_rate,
					   u32 div_n, u32 div_ext_f)
{
	u64 rate = (u64)parent_rate * (div_n + 2);

	rate += (u64)parent_rate * div_ext_f / 8192;

	return div64_u64(rate, 4);
}

static unsigned long rtk_clk_regmap_pll_mmc_recalc_rate(struct clk_hw *hw,
							unsigned long parent_rate)
{
	struct rtk_clk_regmap_pll_mmc *clkm = to_clk_pll_mmc(hw);
	u32 emmc2, emmc3, ssc3, ssc4, val, ext_f, ncode, fcode, gran_est;

	if (regmap_read(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC2_OFFSET, &emmc2))
		return 0;

	if (regmap_read(clkm->clkr.regmap, clkm->pll_ofs + RTK_PLL_EMMC3_OFFSET, &emmc3))
		return 0;

	if (regmap_read(clkm->clkr.regmap, clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC3_OFFSET, &ssc3))
		return 0;

	if (regmap_read(clkm->clkr.regmap, clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC4_OFFSET, &ssc4))
		return 0;

	val = FIELD_GET(RTK_PLL_SSC_DIV_N_MASK, emmc3);
	ext_f = FIELD_GET(RTK_PLL_SSC_DIV_EXT_F_MASK, emmc2);
	ncode = FIELD_GET(RTK_PLL_NCODE_SSC_EMMC_MASK, ssc3);
	fcode = FIELD_GET(RTK_PLL_FCODE_SSC_EMMC_MASK, ssc3);
	gran_est = FIELD_GET(RTK_PLL_GRAN_EST_EM_MC_MASK, ssc4);

	for (unsigned int i = 0; clkm->rate_tbl && i < clkm->num_rate_tbl; i++) {
		const struct rtk_clk_pll_mmc_rate *entry = &clkm->rate_tbl[i];

		if (entry->ssc_div_n == val && entry->ssc_div_ext_f == ext_f &&
		    entry->ncode == ncode && entry->fcode == fcode &&
		    entry->gran_est == gran_est)
			return entry->rate;
	}

	return clk_pll_mmc_calc_rate(parent_rate, val, ext_f);
}

static const struct rtk_clk_pll_mmc_rate *
rtk_clk_pll_mmc_find_rate(const struct rtk_clk_regmap_pll_mmc *clkm, unsigned long rate)
{
	if (!clkm->rate_tbl || !clkm->num_rate_tbl)
		return NULL;

	for (unsigned int i = 0; i < clkm->num_rate_tbl; i++) {
		if (clkm->rate_tbl[i].rate == rate)
			return &clkm->rate_tbl[i];
	}

	return NULL;
}

static const struct rtk_clk_pll_mmc_rate *
rtk_clk_pll_mmc_find_closest_rate(const struct rtk_clk_pll_mmc_rate *tbl, u32 num,
				  unsigned long rate, unsigned long min_rate,
				  unsigned long max_rate)
{
	const struct rtk_clk_pll_mmc_rate *best = NULL;
	unsigned long best_delta = ~0UL;

	for (unsigned int i = 0; i < num; i++) {
		const struct rtk_clk_pll_mmc_rate *entry = &tbl[i];
		unsigned long delta;

		if (entry->rate < min_rate || entry->rate > max_rate)
			continue;

		delta = entry->rate >= rate ? entry->rate - rate : rate - entry->rate;
		if (delta < best_delta) {
			best = entry;
			best_delta = delta;
		}
	}

	return best;
}

static int rtk_clk_regmap_pll_mmc_determine_rate(struct clk_hw *hw,
						 struct clk_rate_request *req)
{
	struct rtk_clk_regmap_pll_mmc *clkm = to_clk_pll_mmc(hw);
	const struct rtk_clk_pll_mmc_rate *entry;

	if (!clkm->rate_tbl || !clkm->num_rate_tbl ||
	    req->min_rate > req->max_rate)
		return -EINVAL;

	entry = rtk_clk_pll_mmc_find_closest_rate(clkm->rate_tbl,
						  clkm->num_rate_tbl, req->rate,
						  req->min_rate, req->max_rate);
	if (!entry)
		return -EINVAL;

	req->rate = entry->rate;

	return 0;
}

static const struct rtk_clk_pll_mmc_div_cfg clk_pll_emmc_default_div_cfg[] = {
	{ 31, 46, 3, 3, 2 },
	{ 20, 30, 2, 3, 1 },
	{ 10, 19, 1, 2, 1 },
	{  5,  9, 0, 2, 0 },
};

static const struct rtk_clk_pll_mmc_div_cfg *
clk_pll_emmc_find_div_cfg(struct rtk_clk_regmap_pll_mmc *clkm, u32 div)
{
	const struct rtk_clk_pll_mmc_div_cfg *tbl = clkm->div_cfg;
	u8 num = clkm->num_div_cfg;

	if (!tbl) {
		tbl = clk_pll_emmc_default_div_cfg;
		num = ARRAY_SIZE(clk_pll_emmc_default_div_cfg);
	}

	for (unsigned int i = 0; i < num; i++) {
		if (div >= tbl[i].div_min && div <= tbl[i].div_max)
			return &tbl[i];
	}

	return NULL;
}

static int clk_pll_emmc_program_div_cfg(struct rtk_clk_regmap_pll_mmc *clkm, u32 div)
{
	const struct rtk_clk_pll_mmc_div_cfg *t = clk_pll_emmc_find_div_cfg(clkm, div);
	int ret;

	if (!t)
		return -EINVAL;

	ret = clk_pll_emmc_set_pi_ibselh(clkm, t->ibselh);
	if (ret)
		return ret;

	ret = clk_pll_emmc_set_sscpll_rs(clkm, t->rs);
	if (ret)
		return ret;

	return clk_pll_emmc_set_sscpll_icp(clkm, t->icp);
}

static int rtk_clk_regmap_pll_mmc_set_rate(struct clk_hw *hw, unsigned long rate,
					   unsigned long parent_rate)
{
	struct rtk_clk_regmap_pll_mmc *clkm = to_clk_pll_mmc(hw);
	const struct rtk_clk_pll_mmc_rate *entry = rtk_clk_pll_mmc_find_rate(clkm, rate);
	int ret;

	if (!entry)
		return -EINVAL;

	ret = regmap_update_bits(clkm->clkr.regmap,
				 clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC0_OFFSET,
				 RTK_PLL_FLAG_INITIAL_EMMC_MASK,
				 FIELD_PREP(RTK_PLL_FLAG_INITIAL_EMMC_MASK, 0));
	if (ret)
		return ret;

	ret = clk_pll_emmc_set_ssc_div_n(clkm, entry->ssc_div_n);
	if (ret)
		return ret;

	ret = clk_pll_emmc_set_ssc_div_ext_f(clkm, entry->ssc_div_ext_f);
	if (ret)
		return ret;

	ret = clk_pll_emmc_program_div_cfg(clkm, entry->ssc_div_n);
	if (ret)
		return ret;

	ret = regmap_update_bits(clkm->clkr.regmap,
				 clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC3_OFFSET,
				 RTK_PLL_NCODE_SSC_EMMC_MASK,
				 FIELD_PREP(RTK_PLL_NCODE_SSC_EMMC_MASK, entry->ncode));
	if (ret)
		return ret;

	ret = regmap_update_bits(clkm->clkr.regmap,
				 clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC3_OFFSET,
				 RTK_PLL_FCODE_SSC_EMMC_MASK,
				 FIELD_PREP(RTK_PLL_FCODE_SSC_EMMC_MASK, entry->fcode));
	if (ret)
		return ret;

	ret = regmap_update_bits(clkm->clkr.regmap,
				 clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC4_OFFSET,
				 RTK_PLL_GRAN_EST_EM_MC_MASK,
				 FIELD_PREP(RTK_PLL_GRAN_EST_EM_MC_MASK, entry->gran_est));
	if (ret)
		return ret;

	ret = regmap_update_bits(clkm->clkr.regmap,
				 clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC0_OFFSET,
				 RTK_PLL_SSC_DIG_EMMC0_EN_SSC,
				 FIELD_PREP(RTK_PLL_SSC_DIG_EMMC0_EN_SSC, 1));
	if (ret)
		return ret;

	ret = regmap_update_bits(clkm->clkr.regmap,
				 clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC0_OFFSET,
				 RTK_PLL_EN_SSC_EMMC_MASK,
				 FIELD_PREP(RTK_PLL_EN_SSC_EMMC_MASK, 1));
	if (ret)
		return ret;

	ret = regmap_update_bits(clkm->clkr.regmap,
				 clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC0_OFFSET,
				 RTK_PLL_EN_SSC_EMMC_MASK,
				 FIELD_PREP(RTK_PLL_EN_SSC_EMMC_MASK, 0));
	if (ret)
		return ret;

	ret = regmap_update_bits(clkm->clkr.regmap,
				 clkm->ssc_dig_ofs + RTK_PLL_SSC_DIG_EMMC0_OFFSET,
				 RTK_PLL_FLAG_INITIAL_EMMC_MASK,
				 FIELD_PREP(RTK_PLL_FLAG_INITIAL_EMMC_MASK, 1));
	if (ret)
		return ret;

	usleep_range(10, 20);

	return 0;
}

const struct clk_ops rtk_clk_pll_mmc_ops = {
	.enable           = rtk_clk_regmap_pll_mmc_enable,
	.disable          = rtk_clk_regmap_pll_mmc_disable,
	.is_enabled       = rtk_clk_regmap_pll_mmc_is_enabled,
	.recalc_rate      = rtk_clk_regmap_pll_mmc_recalc_rate,
	.determine_rate   = rtk_clk_regmap_pll_mmc_determine_rate,
	.set_rate         = rtk_clk_regmap_pll_mmc_set_rate,
};
EXPORT_SYMBOL_NS_GPL(rtk_clk_pll_mmc_ops, "CLK_REALTEK");
