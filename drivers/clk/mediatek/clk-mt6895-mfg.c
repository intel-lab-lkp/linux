// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Ren-Ting Wang <ren-ting.wang@mediatek.com>
 * Copyright (c) 2026 Alexander Letuchiy <asalde.le1@gmail.com>
 */

#include <dt-bindings/clock/mediatek,mt6895-clock.h>

#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-mtk.h"
#include "clk-pll.h"

#define MT6895_PLL_FMAX		(3800UL * MHZ)
#define MT6895_PLL_FMIN		(1500UL * MHZ)
#define MT6895_INTEGER_BITS	8

#define MFG_PLL(_id, _name) {					\
		.id = _id,					\
		.name = _name,					\
		.reg = 0x008,					\
		.pwr_reg = 0x014,				\
		.fmax = MT6895_PLL_FMAX,			\
		.fmin = MT6895_PLL_FMIN,			\
		.pcwbits = 22,					\
		.pcwibits = MT6895_INTEGER_BITS,		\
		.pd_reg = 0x00c,				\
		.pd_shift = 24,					\
		.pcw_reg = 0x00c,				\
		.pcw_shift = 0,					\
	}

static const struct mtk_pll_data mfgpll_plls[] = {
	MFG_PLL(CLK_MFG_AO_MFGPLL, "mfgpll"),
};

static const struct mtk_pll_data mfgscpll_plls[] = {
	MFG_PLL(CLK_MFGSC_AO_MFGSCPLL, "mfgscpll"),
};

static const struct mtk_clk_desc mfgpll_desc = {
	.plls = mfgpll_plls,
	.num_plls = ARRAY_SIZE(mfgpll_plls),
};

static const struct mtk_clk_desc mfgscpll_desc = {
	.plls = mfgscpll_plls,
	.num_plls = ARRAY_SIZE(mfgscpll_plls),
};

static const struct of_device_id of_match_clk_mt6895_mfg[] = {
	{ .compatible = "mediatek,mt6895-mfgpll-pll-ctrl",
	  .data = &mfgpll_desc },
	{ .compatible = "mediatek,mt6895-mfgscpll-pll-ctrl",
	  .data = &mfgscpll_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_mfg);

static struct platform_driver clk_mt6895_mfg_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-mfg",
		.of_match_table = of_match_clk_mt6895_mfg,
	},
};
module_platform_driver(clk_mt6895_mfg_drv);

MODULE_DESCRIPTION("MediaTek MT6895 GPU PLL clocks driver");
MODULE_LICENSE("GPL");
