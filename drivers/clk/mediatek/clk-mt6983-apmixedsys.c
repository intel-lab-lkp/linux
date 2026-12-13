// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 *
 * Register layout from the MediaTek MT6983 vendor clock driver.
 */

#include <dt-bindings/clock/mediatek,mt6983-clk.h>
#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-mtk.h"
#include "clk-pll.h"

#define AP_PLL_CON3			0x000c
#define APLL1_TUNER_CON0		0x0040
#define APLL2_TUNER_CON0		0x0044
#define TVDPLL_CON0			0x0248
#define TVDPLL_CON1			0x024c
#define TVDPLL_CON3			0x0254
#define UNIVPLL_CON0			0x0308
#define UNIVPLL_CON1			0x030c
#define UNIVPLL_CON3			0x0314
#define APLL1_CON0			0x0328
#define APLL1_CON1			0x032c
#define APLL1_CON2			0x0330
#define APLL1_CON4			0x0338
#define APLL2_CON0			0x033c
#define APLL2_CON1			0x0340
#define APLL2_CON2			0x0344
#define APLL2_CON4			0x034c
#define MAINPLL_CON0			0x0350
#define MAINPLL_CON1			0x0354
#define MAINPLL_CON3			0x035c
#define MSDCPLL_CON0			0x0360
#define MSDCPLL_CON1			0x0364
#define MSDCPLL_CON3			0x036c
#define IMGPLL_CON0			0x0370
#define IMGPLL_CON1			0x0374
#define IMGPLL_CON3			0x037c
#define ADSPPLL_CON0			0x0380
#define ADSPPLL_CON1			0x0384
#define ADSPPLL_CON3			0x038c
#define MPLL_CON0			0x0390
#define MPLL_CON1			0x0394
#define MPLL_CON3			0x039c
#define MMPLL_CON0			0x03a0
#define MMPLL_CON1			0x03a4
#define MMPLL_CON3			0x03ac

#define MT6983_PLL_FMAX		(3800UL * MHZ)
#define MT6983_PLL_FMIN		(1500UL * MHZ)
#define MT6983_INTEGER_BITS	8

#define PLL(_id, _name, _reg, _pwr_reg, _en_mask, _flags,		\
	    _rst_bar_mask, _pcwbits, _pd_reg, _pd_shift,		\
	    _tuner_reg, _tuner_en_reg, _tuner_en_bit,			\
	    _pcw_reg, _pcw_shift) {					\
		.id = _id,						\
		.name = _name,						\
		.reg = _reg,						\
		.pwr_reg = _pwr_reg,					\
		.en_mask = _en_mask,					\
		.flags = _flags,					\
		.rst_bar_mask = _rst_bar_mask,				\
		.fmax = MT6983_PLL_FMAX,				\
		.fmin = MT6983_PLL_FMIN,				\
		.pcwbits = _pcwbits,					\
		.pcwibits = MT6983_INTEGER_BITS,			\
		.pd_reg = _pd_reg,					\
		.pd_shift = _pd_shift,					\
		.tuner_reg = _tuner_reg,				\
		.tuner_en_reg = _tuner_en_reg,				\
		.tuner_en_bit = _tuner_en_bit,				\
		.pcw_reg = _pcw_reg,					\
		.pcw_shift = _pcw_shift,				\
		.en_reg = _reg,						\
	}

static const struct mtk_pll_data apmixed_plls[] = {
	PLL(CLK_APMIXED_MAINPLL, "mainpll", MAINPLL_CON0, MAINPLL_CON3,
	    0xff000000, HAVE_RST_BAR | PLL_AO, BIT(23), 22, MAINPLL_CON1, 24, 0,
	    0, 0, MAINPLL_CON1, 0),
	PLL(CLK_APMIXED_UNIVPLL, "univpll", UNIVPLL_CON0, UNIVPLL_CON3,
	    0xff000000, HAVE_RST_BAR | PLL_AO, BIT(23), 22, UNIVPLL_CON1, 24, 0,
	    0, 0, UNIVPLL_CON1, 0),
	PLL(CLK_APMIXED_MSDCPLL, "msdcpll", MSDCPLL_CON0, MSDCPLL_CON3, 0, 0, 0,
	    22, MSDCPLL_CON1, 24, 0, 0, 0, MSDCPLL_CON1, 0),
	PLL(CLK_APMIXED_MMPLL, "mmpll", MMPLL_CON0, MMPLL_CON3, 0xff000000,
	    HAVE_RST_BAR | PLL_AO, BIT(23), 22, MMPLL_CON1, 24, 0, 0, 0,
	    MMPLL_CON1, 0),
	PLL(CLK_APMIXED_ADSPPLL, "adsppll", ADSPPLL_CON0, ADSPPLL_CON3, 0, 0, 0,
	    22, ADSPPLL_CON1, 24, 0, 0, 0, ADSPPLL_CON1, 0),
	PLL(CLK_APMIXED_TVDPLL, "tvdpll", TVDPLL_CON0, TVDPLL_CON3, 0, 0, 0, 22,
	    TVDPLL_CON1, 24, 0, 0, 0, TVDPLL_CON1, 0),
	PLL(CLK_APMIXED_APLL1, "apll1", APLL1_CON0, APLL1_CON4, 0, 0, 0, 32,
	    APLL1_CON1, 24, APLL1_TUNER_CON0, AP_PLL_CON3, 0, APLL1_CON2, 0),
	PLL(CLK_APMIXED_APLL2, "apll2", APLL2_CON0, APLL2_CON4, 0, 0, 0, 32,
	    APLL2_CON1, 24, APLL2_TUNER_CON0, AP_PLL_CON3, 5, APLL2_CON2, 0),
	PLL(CLK_APMIXED_MPLL, "mpll", MPLL_CON0, MPLL_CON3, 0, PLL_AO, 0, 22,
	    MPLL_CON1, 24, 0, 0, 0, MPLL_CON1, 0),
	PLL(CLK_APMIXED_IMGPLL, "imgpll", IMGPLL_CON0, IMGPLL_CON3, 0, PLL_AO,
	    0, 22, IMGPLL_CON1, 24, 0, 0, 0, IMGPLL_CON1, 0),
};

static const struct mtk_clk_desc apmixed_desc = {
	.plls = apmixed_plls,
	.num_plls = ARRAY_SIZE(apmixed_plls),
};

static const struct of_device_id of_match_clk_mt6983_apmixed[] = {
	{ .compatible = "mediatek,mt6983-apmixedsys", .data = &apmixed_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_apmixed);

static struct platform_driver clk_mt6983_apmixed_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-apmixed",
		.of_match_table = of_match_clk_mt6983_apmixed,
	},
};
module_platform_driver(clk_mt6983_apmixed_drv);

MODULE_DESCRIPTION("MediaTek MT6983 apmixedsys clocks driver");
MODULE_LICENSE("GPL");
