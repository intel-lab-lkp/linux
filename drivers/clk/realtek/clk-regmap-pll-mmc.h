/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Realtek Semiconductor Corporation
 */

#ifndef __CLK_REALTEK_CLK_PLL_MMC_H
#define __CLK_REALTEK_CLK_PLL_MMC_H

#include "clk-rtk-common.h"

/* SSCPLL charge-pump settings per divider range */
struct rtk_clk_pll_mmc_div_cfg {
	u16 div_min;
	u16 div_max;
	u8 ibselh;
	u8 rs;
	u8 icp;
};

/* Register settings for a specific eMMC PLL rate */
struct rtk_clk_pll_mmc_rate {
	unsigned long rate;
	u32 ssc_div_n;
	u32 ssc_div_ext_f;
	u32 ncode;
	u32 fcode;
	u32 gran_est;

	/*
	 * Enable SSC and program its modulation parameters. When clear,
	 * set_rate() leaves NCODE/FCODE/GRAN_EST unchanged and disables SSC.
	 */
	u32 ssc: 1;
};

struct rtk_clk_regmap_pll_mmc {
	struct rtk_clk_regmap clkr;
	unsigned int pll_ofs;
	unsigned int ssc_dig_ofs;

	/*
	 * Optional per-SoC tuning table. When NULL, the driver's default table
	 * is used and num_div_cfg is ignored.
	 */
	const struct rtk_clk_pll_mmc_div_cfg *div_cfg;
	u32 num_div_cfg;

	/*
	 * Optional per-SoC operating points. When NULL, the driver's default
	 * table is used. A table is terminated by an entry with .rate == 0.
	 */
	const struct rtk_clk_pll_mmc_rate *rate_tbl;
};

#define __rtk_clk_regmap_pll_mmc_hw(_ptr)  __rtk_clk_regmap_hw(&(_ptr)->clkr)

extern const struct clk_ops rtk_clk_pll_mmc_ops;

struct rtk_clk_pll_mmc_phase {
	struct rtk_clk_regmap clkr;
	struct rtk_clk_regmap_pll_mmc *pll_mmc;
	u32 phsel_mask;
};

#define __rtk_clk_regmap_pll_mmc_phase_hw(_ptr) __rtk_clk_regmap_hw(&(_ptr)->clkr)

extern const struct clk_ops rtk_clk_pll_mmc_phase_ops;

#endif /* __CLK_REALTEK_CLK_PLL_MMC_H */
