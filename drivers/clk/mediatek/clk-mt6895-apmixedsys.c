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

/* PLL voting registers in the hardware voter */
static const struct mtk_pll_hwv_regs pll_hwv_regs = {
	.set_ofs = 0x190,
	.clr_ofs = 0x194,
	.done_ofs = 0x140c,
	.set_sta_ofs = 0x1464,
	.clr_sta_ofs = 0x1468,
};

#define PLL_FULL(_id, _name, _reg, _pwr_reg, _en_mask, _flags,		\
		 _rst_bar_mask, _pcwbits, _pd_reg, _pd_shift,		\
		 _tuner_reg, _tuner_en_reg, _tuner_en_bit,		\
		 _pcw_reg, _pcw_shift, _ops, _hwv_regs, _hwv_bit) {	\
		.id = _id,						\
		.name = _name,						\
		.reg = _reg,						\
		.pwr_reg = _pwr_reg,					\
		.en_mask = _en_mask,					\
		.flags = _flags,					\
		.rst_bar_mask = _rst_bar_mask,				\
		.fmax = MT6895_PLL_FMAX,				\
		.fmin = MT6895_PLL_FMIN,				\
		.pcwbits = _pcwbits,					\
		.pcwibits = MT6895_INTEGER_BITS,			\
		.pd_reg = _pd_reg,					\
		.pd_shift = _pd_shift,					\
		.tuner_reg = _tuner_reg,				\
		.tuner_en_reg = _tuner_en_reg,				\
		.tuner_en_bit = _tuner_en_bit,				\
		.pcw_reg = _pcw_reg,					\
		.pcw_shift = _pcw_shift,				\
		.ops = _ops,						\
		.hwv_regs = _hwv_regs,					\
		.hwv_bit = _hwv_bit,					\
	}

#define PLL(_id, _name, _reg, _pwr_reg, _en_mask, _flags,		\
	    _rst_bar_mask, _pcwbits, _pd_reg, _pd_shift,		\
	    _tuner_reg, _tuner_en_reg, _tuner_en_bit,			\
	    _pcw_reg, _pcw_shift)					\
		PLL_FULL(_id, _name, _reg, _pwr_reg, _en_mask, _flags,	\
			 _rst_bar_mask, _pcwbits, _pd_reg, _pd_shift,	\
			 _tuner_reg, _tuner_en_reg, _tuner_en_bit,	\
			 _pcw_reg, _pcw_shift, NULL, NULL, 0)

#define PLL_HWV(_id, _name, _reg, _pwr_reg, _en_mask, _flags,		\
		_rst_bar_mask, _pcwbits, _pd_reg, _pd_shift,		\
		_tuner_reg, _tuner_en_reg, _tuner_en_bit,		\
		_pcw_reg, _pcw_shift, _hwv_bit)				\
		PLL_FULL(_id, _name, _reg, _pwr_reg, _en_mask, _flags,	\
			 _rst_bar_mask, _pcwbits, _pd_reg, _pd_shift,	\
			 _tuner_reg, _tuner_en_reg, _tuner_en_bit,	\
			 _pcw_reg, _pcw_shift, &mtk_pll_hwv_ops,	\
			 &pll_hwv_regs, _hwv_bit)

static const struct mtk_pll_data plls[] = {
	PLL(CLK_APMIXED_ARMPLL_LL, "armpll_ll", 0x208, 0x214, 0, PLL_AO, BIT(0),
	    22, 0x20c, 24, 0, 0, 0, 0x20c, 0),
	PLL(CLK_APMIXED_ARMPLL_BL, "armpll_bl", 0x218, 0x224, 0, PLL_AO, BIT(0),
	    22, 0x21c, 24, 0, 0, 0, 0x21c, 0),
	PLL(CLK_APMIXED_ARMPLL_B, "armpll_b", 0x228, 0x234, 0, PLL_AO, BIT(0),
	    22, 0x22c, 24, 0, 0, 0, 0x22c, 0),
	PLL(CLK_APMIXED_CCIPLL, "ccipll", 0x238, 0x244, 0, PLL_AO, BIT(0),
	    22, 0x23c, 24, 0, 0, 0, 0x23c, 0),
	PLL(CLK_APMIXED_MAINPLL, "mainpll", 0x350, 0x35c, 0xff000000,
	    HAVE_RST_BAR | PLL_AO, BIT(23), 22, 0x354, 24, 0, 0, 0, 0x354, 0),
	PLL_HWV(CLK_APMIXED_UNIVPLL, "univpll", 0x308, 0x314, 0xff000000,
		HAVE_RST_BAR, BIT(23), 22, 0x30c, 24, 0, 0, 0, 0x30c, 0, 5),
	PLL(CLK_APMIXED_MSDCPLL, "msdcpll", 0x360, 0x36c, 0, 0, BIT(0),
	    22, 0x364, 24, 0, 0, 0, 0x364, 0),
	PLL_HWV(CLK_APMIXED_MMPLL, "mmpll", 0x3a0, 0x3ac, 0xff000000,
		HAVE_RST_BAR, BIT(23), 22, 0x3a4, 24, 0, 0, 0, 0x3a4, 0, 7),
	PLL(CLK_APMIXED_ADSPPLL, "adsppll", 0x380, 0x38c, 0, 0, BIT(0),
	    22, 0x384, 24, 0, 0, 0, 0x384, 0),
	PLL_HWV(CLK_APMIXED_TVDPLL, "tvdpll", 0x248, 0x254, 0, 0, BIT(0),
		22, 0x24c, 24, 0, 0, 0, 0x24c, 0, 9),
	PLL(CLK_APMIXED_APLL1, "apll1", 0x328, 0x338, 0, 0, BIT(0), 32,
	    0x32c, 24, 0x40, 0xc, 0, 0x330, 0),
	PLL(CLK_APMIXED_APLL2, "apll2", 0x33c, 0x34c, 0, 0, BIT(0), 32,
	    0x340, 24, 0x44, 0xc, 5, 0x344, 0),
	PLL(CLK_APMIXED_MPLL, "mpll", 0x390, 0x39c, 0, PLL_AO, BIT(0),
	    22, 0x394, 24, 0, 0, 0, 0x394, 0),
	PLL_HWV(CLK_APMIXED_IMGPLL, "imgpll", 0x370, 0x37c, 0, 0, BIT(0),
		22, 0x374, 24, 0, 0, 0, 0x374, 0, 13),
};

static const struct mtk_clk_desc apmixed_desc = {
	.plls = plls,
	.num_plls = ARRAY_SIZE(plls),
};

static const struct of_device_id of_match_clk_mt6895_apmixed[] = {
	{ .compatible = "mediatek,mt6895-apmixedsys", .data = &apmixed_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_apmixed);

static struct platform_driver clk_mt6895_apmixed_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-apmixed",
		.of_match_table = of_match_clk_mt6895_apmixed,
	},
};
module_platform_driver(clk_mt6895_apmixed_drv);

MODULE_DESCRIPTION("MediaTek MT6895 apmixedsys clocks driver");
MODULE_LICENSE("GPL");
