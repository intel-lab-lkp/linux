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
#include "clk-mux.h"

#define CLK_CFG_UPDATE_0		0x0004
#define CLK_CFG_UPDATE_1		0x0008
#define CLK_CFG_UPDATE_2		0x000c
#define CLK_CFG_0			0x0010
#define CLK_CFG_0_SET			0x0014
#define CLK_CFG_0_CLR			0x0018
#define CLK_CFG_1			0x0020
#define CLK_CFG_1_SET			0x0024
#define CLK_CFG_1_CLR			0x0028
#define CLK_CFG_2			0x0030
#define CLK_CFG_2_SET			0x0034
#define CLK_CFG_2_CLR			0x0038
#define CLK_CFG_3			0x0040
#define CLK_CFG_3_SET			0x0044
#define CLK_CFG_3_CLR			0x0048
#define CLK_CFG_4			0x0050
#define CLK_CFG_4_SET			0x0054
#define CLK_CFG_4_CLR			0x0058
#define CLK_CFG_5			0x0060
#define CLK_CFG_5_SET			0x0064
#define CLK_CFG_5_CLR			0x0068
#define CLK_CFG_6			0x0070
#define CLK_CFG_6_SET			0x0074
#define CLK_CFG_6_CLR			0x0078
#define CLK_CFG_7			0x0080
#define CLK_CFG_7_SET			0x0084
#define CLK_CFG_7_CLR			0x0088
#define CLK_CFG_8			0x0090
#define CLK_CFG_8_SET			0x0094
#define CLK_CFG_8_CLR			0x0098
#define CLK_CFG_9			0x00a0
#define CLK_CFG_9_SET			0x00a4
#define CLK_CFG_9_CLR			0x00a8
#define CLK_CFG_10			0x00b0
#define CLK_CFG_10_SET			0x00b4
#define CLK_CFG_10_CLR			0x00b8
#define CLK_CFG_11			0x00c0
#define CLK_CFG_11_SET			0x00c4
#define CLK_CFG_11_CLR			0x00c8
#define CLK_CFG_12			0x00d0
#define CLK_CFG_12_SET			0x00d4
#define CLK_CFG_12_CLR			0x00d8
#define CLK_CFG_13			0x00e0
#define CLK_CFG_13_SET			0x00e4
#define CLK_CFG_13_CLR			0x00e8
#define CLK_CFG_14			0x00f0
#define CLK_CFG_14_SET			0x00f4
#define CLK_CFG_14_CLR			0x00f8
#define CLK_CFG_15			0x0100
#define CLK_CFG_15_SET			0x0104
#define CLK_CFG_15_CLR			0x0108
#define CLK_CFG_16			0x0110
#define CLK_CFG_16_SET			0x0114
#define CLK_CFG_16_CLR			0x0118
#define CLK_CFG_17			0x0120
#define CLK_CFG_17_SET			0x0124
#define CLK_CFG_17_CLR			0x0128
#define CLK_CFG_18			0x0130
#define CLK_CFG_18_SET			0x0134
#define CLK_CFG_18_CLR			0x0138
#define CLK_CFG_19			0x0140
#define CLK_CFG_19_SET			0x0144
#define CLK_CFG_19_CLR			0x0148
#define CLK_CFG_20			0x0150
#define CLK_CFG_20_SET			0x0154
#define CLK_CFG_20_CLR			0x0158
#define CLK_CFG_21			0x0160
#define CLK_CFG_21_SET			0x0164
#define CLK_CFG_21_CLR			0x0168
#define CLK_CFG_22			0x0170
#define CLK_CFG_22_SET			0x0174
#define CLK_CFG_22_CLR			0x0178
#define CLK_CFG_30			0x01f0
#define CLK_CFG_30_SET			0x01f4
#define CLK_CFG_30_CLR			0x01f8
#define CLK_AUDDIV_0			0x0320
#define CLK_AUDDIV_2			0x0328
#define CLK_AUDDIV_3			0x0334
#define CLK_AUDDIV_4			0x0338

static DEFINE_SPINLOCK(mt6983_top_lock);

static const struct mtk_fixed_factor top_divs[] = {
	FACTOR(CLK_TOP_APLL1_D2, "apll1_d2", "apll1", 1, 2),
	FACTOR(CLK_TOP_APLL1_D4, "apll1_d4", "apll1", 1, 4),
	FACTOR(CLK_TOP_APLL1_D8, "apll1_d8", "apll1", 1, 8),
	FACTOR(CLK_TOP_APLL2_D2, "apll2_d2", "apll2", 1, 2),
	FACTOR(CLK_TOP_APLL2_D4, "apll2_d4", "apll2", 1, 4),
	FACTOR(CLK_TOP_APLL2_D8, "apll2_d8", "apll2", 1, 8),
	FACTOR(CLK_TOP_IMGPLL_D2, "imgpll_d2", "imgpll", 1, 2),
	FACTOR(CLK_TOP_IMGPLL_D5, "imgpll_d5", "imgpll", 1, 5),
	FACTOR(CLK_TOP_MAINPLL_D3, "mainpll_d3", "mainpll", 1, 3),
	FACTOR(CLK_TOP_MAINPLL_D4, "mainpll_d4", "mainpll", 1, 4),
	FACTOR(CLK_TOP_MAINPLL_D4_D16, "mainpll_d4_d16", "mainpll", 1, 64),
	FACTOR(CLK_TOP_MAINPLL_D4_D2, "mainpll_d4_d2", "mainpll", 1, 8),
	FACTOR(CLK_TOP_MAINPLL_D4_D4, "mainpll_d4_d4", "mainpll", 1, 16),
	FACTOR(CLK_TOP_MAINPLL_D4_D8, "mainpll_d4_d8", "mainpll", 1, 32),
	FACTOR(CLK_TOP_MAINPLL_D5, "mainpll_d5", "mainpll", 1, 5),
	FACTOR(CLK_TOP_MAINPLL_D5_D2, "mainpll_d5_d2", "mainpll", 1, 10),
	FACTOR(CLK_TOP_MAINPLL_D5_D4, "mainpll_d5_d4", "mainpll", 1, 20),
	FACTOR(CLK_TOP_MAINPLL_D5_D8, "mainpll_d5_d8", "mainpll", 1, 40),
	FACTOR(CLK_TOP_MAINPLL_D6, "mainpll_d6", "mainpll", 1, 6),
	FACTOR(CLK_TOP_MAINPLL_D6_D2, "mainpll_d6_d2", "mainpll", 1, 12),
	FACTOR(CLK_TOP_MAINPLL_D6_D4, "mainpll_d6_d4", "mainpll", 1, 24),
	FACTOR(CLK_TOP_MAINPLL_D6_D8, "mainpll_d6_d8", "mainpll", 1, 48),
	FACTOR(CLK_TOP_MAINPLL_D7, "mainpll_d7", "mainpll", 1, 7),
	FACTOR(CLK_TOP_MAINPLL_D7_D2, "mainpll_d7_d2", "mainpll", 1, 14),
	FACTOR(CLK_TOP_MAINPLL_D7_D4, "mainpll_d7_d4", "mainpll", 1, 28),
	FACTOR(CLK_TOP_MAINPLL_D7_D8, "mainpll_d7_d8", "mainpll", 1, 56),
	FACTOR(CLK_TOP_MAINPLL_D9, "mainpll_d9", "mainpll", 1, 9),
	FACTOR(CLK_TOP_MMPLL_D4, "mmpll_d4", "mmpll", 1, 4),
	FACTOR(CLK_TOP_MMPLL_D4_D2, "mmpll_d4_d2", "mmpll", 1, 8),
	FACTOR(CLK_TOP_MMPLL_D5, "mmpll_d5", "mmpll", 1, 5),
	FACTOR(CLK_TOP_MMPLL_D5_D2, "mmpll_d5_d2", "mmpll", 1, 10),
	FACTOR(CLK_TOP_MMPLL_D6, "mmpll_d6", "mmpll", 1, 6),
	FACTOR(CLK_TOP_MMPLL_D6_D2, "mmpll_d6_d2", "mmpll", 1, 12),
	FACTOR(CLK_TOP_MMPLL_D7, "mmpll_d7", "mmpll", 1, 7),
	FACTOR(CLK_TOP_MMPLL_D9, "mmpll_d9", "mmpll", 1, 9),
	FACTOR(CLK_TOP_MSDCPLL_D2, "msdcpll_d2", "msdcpll", 1, 2),
	FACTOR(CLK_TOP_TVDPLL_D16, "tvdpll_d16", "tvdpll", 1, 16),
	FACTOR(CLK_TOP_TVDPLL_D2, "tvdpll_d2", "tvdpll", 1, 2),
	FACTOR(CLK_TOP_TVDPLL_D4, "tvdpll_d4", "tvdpll", 1, 4),
	FACTOR(CLK_TOP_TVDPLL_D8, "tvdpll_d8", "tvdpll", 1, 8),
	FACTOR(CLK_TOP_UNIVPLL_192M_D10, "univpll_192m_d10", "univpll", 1, 130),
	FACTOR(CLK_TOP_UNIVPLL_192M_D16, "univpll_192m_d16", "univpll", 1, 208),
	FACTOR(CLK_TOP_UNIVPLL_192M_D2, "univpll_192m_d2", "univpll", 1, 26),
	FACTOR(CLK_TOP_UNIVPLL_192M_D32, "univpll_192m_d32", "univpll", 1, 416),
	FACTOR(CLK_TOP_UNIVPLL_192M_D8, "univpll_192m_d8", "univpll", 1, 104),
	FACTOR(CLK_TOP_UNIVPLL_D3, "univpll_d3", "univpll", 1, 3),
	FACTOR(CLK_TOP_UNIVPLL_D4, "univpll_d4", "univpll", 1, 4),
	FACTOR(CLK_TOP_UNIVPLL_D4_D2, "univpll_d4_d2", "univpll", 1, 8),
	FACTOR(CLK_TOP_UNIVPLL_D4_D4, "univpll_d4_d4", "univpll", 1, 16),
	FACTOR(CLK_TOP_UNIVPLL_D4_D8, "univpll_d4_d8", "univpll", 1, 32),
	FACTOR(CLK_TOP_UNIVPLL_D5, "univpll_d5", "univpll", 1, 5),
	FACTOR(CLK_TOP_UNIVPLL_D5_D2, "univpll_d5_d2", "univpll", 1, 10),
	FACTOR(CLK_TOP_UNIVPLL_D5_D4, "univpll_d5_d4", "univpll", 1, 20),
	FACTOR(CLK_TOP_UNIVPLL_D6, "univpll_d6", "univpll", 1, 6),
	FACTOR(CLK_TOP_UNIVPLL_D6_D16, "univpll_d6_d16", "univpll", 1, 96),
	FACTOR(CLK_TOP_UNIVPLL_D6_D2, "univpll_d6_d2", "univpll", 1, 12),
	FACTOR(CLK_TOP_UNIVPLL_D6_D4, "univpll_d6_d4", "univpll", 1, 24),
	FACTOR(CLK_TOP_UNIVPLL_D6_D8, "univpll_d6_d8", "univpll", 1, 48),
	FACTOR(CLK_TOP_UNIVPLL_D7, "univpll_d7", "univpll", 1, 7),
	FACTOR(CLK_TOP_OSC_D10, "osc_d10", "ulposc", 1, 10),
	FACTOR(CLK_TOP_OSC_D16, "osc_d16", "ulposc", 1, 16),
	FACTOR(CLK_TOP_OSC_D2, "osc_d2", "ulposc", 1, 2),
	FACTOR(CLK_TOP_OSC_D4, "osc_d4", "ulposc", 1, 4),
	FACTOR(CLK_TOP_OSC_D7, "osc_d7", "ulposc", 1, 7),
	FACTOR(CLK_TOP_OSC_D8, "osc_d8", "ulposc", 1, 8),
};

static const char * const peri_hd_faxi_parents[] = {
	"clk26m",
	"mainpll_d4_d4",
	"mainpll_d7_d2",
	"mainpll_d4_d2",
	"mainpll_d5_d2",
	"mainpll_d6_d2",
	"osc_d4",
};

static const char * const ufs_hd_haxi_parents[] = {
	"clk13m",
	"mainpll_d4_d8",
	"mainpll_d7_d4",
	"mainpll_d4_d4",
	"mainpll_d5_d4",
	"mainpll_d6_d4",
	"osc_d8",
};

static const char * const bus_aximem_parents[] = {
	"clk26m",
	"mainpll_d7_d2",
	"mainpll_d5_d2",
	"mainpll_d4_d2",
	"mainpll_d6",
};

static const char * const axi_parents[] = {
	"clk26m",
	"mainpll_d4_d4",
	"mainpll_d7_d2",
	"mainpll_d4_d2",
	"mainpll_d5_d2",
	"mainpll_d6_d2",
	"osc_d4",
};

static const char * const disp0_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"mainpll_d5_d2",
	"mmpll_d6_d2",
	"univpll_d5_d2",
	"univpll_d4_d2",
	"mmpll_d7",
	"univpll_d6",
	"mainpll_d5",
	"mainpll_d4",
	"tvdpll",
	"univpll_d4",
	"mmpll_d4",
	"mmpll_d5_d2",
};

static const char * const disp1_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"mainpll_d5_d2",
	"mmpll_d6_d2",
	"univpll_d5_d2",
	"univpll_d4_d2",
	"mmpll_d7",
	"univpll_d6",
	"mainpll_d5",
	"mainpll_d4",
	"tvdpll",
	"univpll_d4",
	"mmpll_d4",
	"mmpll_d5_d2",
};

static const char * const mdp0_parents[] = {
	"clk26m",
	"mainpll_d5_d2",
	"mmpll_d6_d2",
	"mainpll_d4_d2",
	"mmpll_d4_d2",
	"mainpll_d6",
	"univpll_d6",
	"mainpll_d5",
	"mainpll_d4",
	"tvdpll",
	"univpll_d4",
	"mmpll_d4",
	"mmpll_d5_d2",
};

static const char * const mdp1_parents[] = {
	"clk26m",
	"mainpll_d5_d2",
	"mmpll_d6_d2",
	"mainpll_d4_d2",
	"mmpll_d4_d2",
	"mainpll_d6",
	"univpll_d6",
	"mainpll_d5",
	"mainpll_d4",
	"tvdpll",
	"univpll_d4",
	"mmpll_d4",
	"mmpll_d5_d2",
};

static const char * const mminfra_parents[] = {
	"clk26m",
	"osc_d2",
	"mainpll_d5_d2",
	"mmpll_d6_d2",
	"mainpll_d4_d2",
	"mmpll_d4_d2",
	"univpll_d6",
	"mainpll_d5",
	"univpll_d5",
	"mainpll_d4",
	"univpll_d4",
	"mmpll_d4",
	"mmpll_d5_d2",
};

static const char * const mmup_parents[] = {
	"clk26m",
	"mainpll_d5_d2",
	"mmpll_d4_d2",
	"univpll_d4",
	"mmpll_d4",
	"mainpll_d3",
};

static const char * const dsp_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"univpll_d4_d2",
	"univpll_d5",
	"univpll_d4",
	"mmpll_d4",
	"mainpll_d3",
	"univpll_d3",
};

static const char * const dsp1_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d5",
	"mmpll_d5",
	"univpll_d4",
	"mainpll_d3",
	"univpll_d3",
};

static const char * const dsp2_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d5",
	"mmpll_d5",
	"univpll_d4",
	"mainpll_d3",
	"univpll_d3",
};

static const char * const dsp3_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d5",
	"mmpll_d5",
	"univpll_d4",
	"mainpll_d3",
	"univpll_d3",
};

static const char * const dsp4_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"univpll_d4_d2",
	"mainpll_d4",
	"univpll_d4",
	"mmpll_d4",
	"mainpll_d3",
	"univpll_d3",
};

static const char * const dsp5_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"univpll_d4_d2",
	"mainpll_d4",
	"univpll_d4",
	"mmpll_d4",
	"mainpll_d3",
	"univpll_d3",
};

static const char * const dsp6_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"univpll_d4_d2",
	"mainpll_d4",
	"univpll_d4",
	"mmpll_d4",
	"mainpll_d3",
	"univpll_d3",
};

static const char * const dsp7_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"univpll_d4_d2",
	"univpll_d5",
	"univpll_d4",
	"mmpll_d4",
	"mainpll_d3",
	"univpll_d3",
};

static const char * const ipu_if_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"univpll_d5_d2",
	"mainpll_d4_d2",
	"mainpll_d6",
	"univpll_d5",
	"univpll_d4",
	"mmpll_d4",
};

static const char * const mfg_ref_parents[] = {
	"clk26m",
	"univpll_d6",
	"mainpll_d5_d2",
};

static const char * const mfgsc_ref_parents[] = {
	"clk26m",
	"univpll_d6",
	"mainpll_d5_d2",
};

static const char * const camtg_parents[] = {
	"clk26m",
	"univpll_192m_d8",
	"univpll_d6_d8",
	"osc_d10",
	"univpll_d6_d16",
	"clk13m",
	"univpll_192m_d16",
	"univpll_192m_d32",
	"univpll_192m_d10",
};

static const char * const camtg2_parents[] = {
	"clk26m",
	"univpll_192m_d8",
	"univpll_d6_d8",
	"osc_d10",
	"univpll_d6_d16",
	"clk13m",
	"univpll_192m_d16",
	"univpll_192m_d32",
	"univpll_192m_d10",
};

static const char * const camtg3_parents[] = {
	"clk26m",
	"univpll_192m_d8",
	"univpll_d6_d8",
	"osc_d10",
	"univpll_d6_d16",
	"clk13m",
	"univpll_192m_d16",
	"univpll_192m_d32",
	"univpll_192m_d10",
};

static const char * const camtg4_parents[] = {
	"clk26m",
	"univpll_192m_d8",
	"univpll_d6_d8",
	"osc_d10",
	"univpll_d6_d16",
	"clk13m",
	"univpll_192m_d16",
	"univpll_192m_d32",
	"univpll_192m_d10",
};

static const char * const camtg5_parents[] = {
	"clk26m",
	"univpll_192m_d8",
	"univpll_d6_d8",
	"osc_d10",
	"univpll_d6_d16",
	"clk13m",
	"univpll_192m_d16",
	"univpll_192m_d32",
	"univpll_192m_d10",
};

static const char * const camtg6_parents[] = {
	"clk26m",
	"univpll_192m_d8",
	"univpll_d6_d8",
	"osc_d10",
	"univpll_d6_d16",
	"clk13m",
	"univpll_192m_d16",
	"univpll_192m_d32",
	"univpll_192m_d10",
};

static const char * const camtg7_parents[] = {
	"clk26m",
	"univpll_192m_d8",
	"univpll_d6_d8",
	"osc_d10",
	"univpll_d6_d16",
	"clk13m",
	"univpll_192m_d16",
	"univpll_192m_d32",
	"univpll_192m_d10",
};

static const char * const camtg8_parents[] = {
	"clk26m",
	"univpll_192m_d8",
	"univpll_d6_d8",
	"osc_d10",
	"univpll_d6_d16",
	"clk13m",
	"univpll_192m_d16",
	"univpll_192m_d32",
	"univpll_192m_d10",
};

static const char * const uart_parents[] = {
	"clk26m",
	"univpll_d6_d8",
};

static const char * const spi_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"mainpll_d6_d2",
	"univpll_d4_d4",
	"mainpll_d4_d4",
	"univpll_d5_d4",
	"univpll_d6_d4",
	"mainpll_d7_d4",
};

static const char * const msdc50_0_hclk_parents[] = {
	"clk26m",
	"mainpll_d4_d2",
	"mainpll_d6_d2",
};

static const char * const msdc_macro_parents[] = {
	"clk26m",
	"msdcpll",
	"univpll_d4_d2",
};

static const char * const msdc30_1_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"mainpll_d6_d2",
	"mainpll_d7_d2",
	"msdcpll_d2",
};

static const char * const msdc30_2_parents[] = {
	"clk26m",
	"univpll_d6_d2",
	"mainpll_d6_d2",
	"mainpll_d7_d2",
	"msdcpll_d2",
};

static const char * const audio_parents[] = {
	"clk26m",
	"mainpll_d5_d8",
	"mainpll_d7_d8",
	"mainpll_d4_d16",
};

static const char * const aud_intbus_parents[] = {
	"clk26m",
	"mainpll_d4_d4",
	"mainpll_d7_d4",
};

static const char * const pwrap_ulposc_parents[] = {
	"osc_d10",
	"clk26m",
	"osc_d4",
	"osc_d7",
	"osc_d8",
	"osc_d16",
};

static const char * const atb_parents[] = {
	"clk26m",
	"mainpll_d4_d2",
	"mainpll_d5_d2",
};

static const char * const dp_parents[] = {
	"clk26m",
	"tvdpll_d2",
	"tvdpll_d4",
	"tvdpll_d8",
	"tvdpll_d16",
};

static const char * const disp_pwm_parents[] = {
	"clk26m",
	"univpll_d6_d4",
	"osc_d2",
	"osc_d4",
	"osc_d16",
	"univpll_d5_d4",
	"mainpll_d4_d4",
};

static const char * const usb_top_parents[] = {
	"clk26m",
	"univpll_d5_d4",
	"univpll_d6_d4",
	"univpll_d5_d2",
};

static const char * const ssusb_xhci_parents[] = {
	"clk26m",
	"univpll_d5_d4",
	"univpll_d6_d4",
	"univpll_d5_d2",
};

static const char * const usb_top_1p_parents[] = {
	"clk26m",
	"univpll_d5_d4",
	"univpll_d6_d4",
	"univpll_d5_d2",
};

static const char * const ssusb_xhci_1p_parents[] = {
	"clk26m",
	"univpll_d5_d4",
	"univpll_d6_d4",
	"univpll_d5_d2",
};

static const char * const i2c_parents[] = {
	"clk26m",
	"mainpll_d4_d8",
	"univpll_d5_d4",
	"mainpll_d4_d4",
};

static const char * const seninf_parents[] = {
	"clk26m",
	"osc_d2",
	"univpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d4_d2",
	"univpll_d7",
	"mmpll_d6",
	"univpll_d5",
};

static const char * const seninf1_parents[] = {
	"clk26m",
	"osc_d2",
	"univpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d4_d2",
	"univpll_d7",
	"mmpll_d6",
	"univpll_d5",
};

static const char * const seninf2_parents[] = {
	"clk26m",
	"osc_d2",
	"univpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d4_d2",
	"univpll_d7",
	"mmpll_d6",
	"univpll_d5",
};

static const char * const seninf3_parents[] = {
	"clk26m",
	"osc_d2",
	"univpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d4_d2",
	"univpll_d7",
	"mmpll_d6",
	"univpll_d5",
};

static const char * const seninf4_parents[] = {
	"clk26m",
	"osc_d2",
	"univpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d4_d2",
	"univpll_d7",
	"mmpll_d6",
	"univpll_d5",
};

static const char * const seninf5_parents[] = {
	"clk26m",
	"osc_d2",
	"univpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d4_d2",
	"univpll_d7",
	"mmpll_d6",
	"univpll_d5",
};

static const char * const dxcc_parents[] = {
	"clk26m",
	"mainpll_d4_d2",
	"mainpll_d4_d4",
	"mainpll_d4_d8",
};

static const char * const aud_engen1_parents[] = {
	"clk26m",
	"apll1_d2",
	"apll1_d4",
	"apll1_d8",
};

static const char * const aud_engen2_parents[] = {
	"clk26m",
	"apll2_d2",
	"apll2_d4",
	"apll2_d8",
};

static const char * const aes_ufsfde_parents[] = {
	"clk26m",
	"mainpll_d4",
	"mainpll_d4_d2",
	"mainpll_d6",
	"mainpll_d4_d4",
	"univpll_d4_d2",
	"univpll_d6",
};

static const char * const ufs_parents[] = {
	"clk26m",
	"mainpll_d4_d4",
	"mainpll_d4_d8",
	"univpll_d4_d4",
	"mainpll_d6_d2",
	"mainpll_d5_d2",
	"msdcpll_d2",
	"univpll_d6_d2",
};

static const char * const ufs_mbist_parents[] = {
	"clk26m",
	"mainpll_d4_d2",
	"univpll_d4_d2",
	"tvdpll_d2",
};

static const char * const pextp_mbist_parents[] = {
	"clk26m",
	"mmpll_d6_d2",
	"mainpll_d9",
	"univpll_d5_d2",
};

static const char * const aud_1_parents[] = {
	"clk26m",
	"apll1",
};

static const char * const venc_parents[] = {
	"clk26m",
	"mmpll_d4_d2",
	"mainpll_d6",
	"univpll_d4_d2",
	"mainpll_d4_d2",
	"univpll_d6",
	"mmpll_d6",
	"mainpll_d5_d2",
	"mainpll_d6_d2",
	"mmpll_d9",
	"mmpll_d4",
	"mainpll_d4",
	"univpll_d4",
	"univpll_d5",
	"univpll_d5_d2",
	"mainpll_d5",
};

static const char * const aud_2_parents[] = {
	"clk26m",
	"apll2",
};

static const char * const adsp_parents[] = {
	"clk26m",
	"mainpll_d6",
	"mainpll_d5_d2",
	"univpll_d4_d4",
	"univpll_d4",
	"univpll_d6",
	"ulposc",
	"adsppll",
};

static const char * const dpmaif_main_parents[] = {
	"clk26m",
	"mainpll_d5",
	"univpll_d6",
	"univpll_d4_d4",
	"mainpll_d6",
	"mainpll_d4_d2",
	"univpll_d4_d2",
};

static const char * const vdec_parents[] = {
	"clk26m",
	"univpll_192m_d2",
	"univpll_d5_d4",
	"mainpll_d5",
	"mainpll_d5_d2",
	"mmpll_d6_d2",
	"mainpll_d4_d2",
	"univpll_d5_d2",
	"univpll_d7",
	"mmpll_d7",
	"mmpll_d6",
	"univpll_d6",
	"tvdpll",
	"imgpll_d2",
	"mmpll_d4_d2",
};

static const char * const pwm_parents[] = {
	"clk26m",
	"univpll_d4_d8",
};

static const char * const audio_h_parents[] = {
	"clk26m",
	"univpll_d7",
	"apll1",
	"apll2",
};

static const char * const mcupm_parents[] = {
	"clk26m",
	"mainpll_d5_d2",
	"mainpll_d6_d2",
};

static const char * const spmi_p_mst_parents[] = {
	"clk26m",
	"clk13m",
	"osc_d8",
	"osc_d10",
	"osc_d16",
	"osc_d7",
	"clk32k",
	"mainpll_d7_d8",
	"mainpll_d6_d8",
	"mainpll_d5_d8",
};

static const char * const spmi_m_mst_parents[] = {
	"clk26m",
	"clk13m",
	"osc_d8",
	"osc_d10",
	"osc_d16",
	"osc_d7",
	"clk32k",
	"mainpll_d7_d8",
	"mainpll_d6_d8",
	"mainpll_d5_d8",
};

static const char * const tl_parents[] = {
	"clk26m",
	"univpll_d5_d4",
	"mainpll_d4_d4",
};

static const char * const mem_sub_parents[] = {
	"clk26m",
	"univpll_d4_d4",
	"osc_d2",
	"mainpll_d5_d2",
	"mainpll_d4_d2",
	"mainpll_d6",
	"mmpll_d7",
	"mainpll_d5",
	"univpll_d5",
	"mainpll_d4",
	"univpll_d4",
};

static const char * const peri_hf_fmem_parents[] = {
	"clk26m",
	"univpll_d4_d4",
	"mainpll_d5_d2",
	"mainpll_d4_d2",
	"mainpll_d6",
	"univpll_d6",
	"univpll_d5",
	"mainpll_d4",
};

static const char * const ufs_hf_fmem_parents[] = {
	"clk26m",
	"univpll_d4_d4",
	"mainpll_d5_d2",
	"mainpll_d4_d2",
	"mainpll_d6",
	"univpll_d6",
	"univpll_d5",
	"mainpll_d4",
};

static const char * const aes_msdcfde_parents[] = {
	"clk26m",
	"mainpll_d4_d2",
	"mainpll_d6",
	"mainpll_d4_d4",
	"univpll_d4_d2",
	"univpll_d6",
};

static const char * const dsi_occ_parents[] = {
	"clk26m",
	"mainpll_d6_d2",
	"univpll_d5_d2",
	"univpll_d4_d2",
};

static const char * const dptx_parents[] = {
	"clk26m",
	"mainpll_d7_d4",
	"mainpll_d7_d2",
};

static const char * const ccu_ahb_parents[] = {
	"clk26m",
	"osc_d2",
	"tvdpll",
	"mainpll_d4",
	"univpll_d5",
	"univpll_d6",
	"univpll_d4_d2",
	"mainpll_d4_d2",
};

static const char * const ap2conn_host_parents[] = {
	"clk26m",
	"mainpll_d7_d4",
};

static const char * const img1_parents[] = {
	"clk26m",
	"imgpll_d2",
	"univpll_d4",
	"mainpll_d4",
	"mmpll_d6",
	"univpll_d6",
	"mmpll_d7",
	"mmpll_d4_d2",
	"univpll_d4_d2",
	"mainpll_d4_d2",
	"imgpll_d5",
	"mmpll_d6_d2",
};

static const char * const ipe_parents[] = {
	"clk26m",
	"imgpll_d2",
	"mainpll_d4",
	"mmpll_d6",
	"univpll_d6",
	"mainpll_d6",
	"mmpll_d4_d2",
	"univpll_d4_d2",
	"mainpll_d4_d2",
	"mmpll_d6_d2",
};

static const char * const cam_parents[] = {
	"clk26m",
	"mainpll_d4",
	"mmpll_d4",
	"univpll_d4",
	"mmpll_d6",
	"univpll_d6",
	"mmpll_d7",
	"univpll_d4_d2",
	"mainpll_d4_d2",
	"osc_d2",
};

static const char * const ccusys_parents[] = {
	"clk26m",
	"osc_d2",
	"mmpll_d6",
	"mainpll_d4",
	"univpll_d5",
	"univpll_d6",
	"univpll_d4_d2",
	"mainpll_d4_d2",
};

static const char * const camtm_parents[] = {
	"clk26m",
	"osc_d2",
	"univpll_d6_d2",
	"univpll_d6_d4",
};

static const char * const sflash_parents[] = {
	"clk26m",
	"mainpll_d7_d8",
	"univpll_d6_d8",
};

static const char * const mcu_acp_parents[] = {
	"clk26m",
	"mainpll_d7_d2",
	"mmpll_d5_d2",
	"mmpll_d7",
	"mainpll_d4",
	"univpll_d4",
};

static const char * const tl_ck_parents[] = {
	"clk26m",
	"univpll_d5_d4",
	"mainpll_d4_d4",
};

static const char * const mfg_0_parents[] = {
	"mfg_ref_sel",
	"mfgpll",
};

static const char * const mfg_1_parents[] = {
	"mfgsc_ref_sel",
	"mfgscpll",
};

static const char * const apll_i2s0_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const char * const apll_i2s1_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const char * const apll_i2s2_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const char * const apll_i2s3_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const char * const apll_i2s4_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const char * const apll_i2s5_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const char * const apll_i2s6_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const char * const apll_i2s7_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const char * const apll_i2s8_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const char * const apll_i2s9_mck_parents[] = {
	"aud_1_sel",
	"aud_2_sel",
};

static const struct mtk_mux top_muxes[] = {
	/* peripheral bus */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_PERI_HD_FAXI, "peri_hd_faxi_sel",
				   peri_hd_faxi_parents, CLK_CFG_0, CLK_CFG_0_SET, CLK_CFG_0_CLR,
				   8, 3, 15, CLK_CFG_UPDATE_0, 1,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_UFS_HD_HAXI, "ufs_hd_haxi_sel",
			     ufs_hd_haxi_parents, CLK_CFG_0, CLK_CFG_0_SET, CLK_CFG_0_CLR,
			     16, 3, 23, CLK_CFG_UPDATE_0, 2),
	/* main bus */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_BUS_AXIMEM, "bus_aximem_sel",
				   bus_aximem_parents, CLK_CFG_0, CLK_CFG_0_SET, CLK_CFG_0_CLR, 24,
				   3, 31, CLK_CFG_UPDATE_0, 3,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* main bus */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_AXI, "axi_sel", axi_parents,
				   CLK_CFG_0, CLK_CFG_0_SET, CLK_CFG_0_CLR, 0, 3, 7,
				   CLK_CFG_UPDATE_0, 0, CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DISP0, "disp0_sel", disp0_parents,
			     CLK_CFG_1, CLK_CFG_1_SET, CLK_CFG_1_CLR, 0, 4, 7,
			     CLK_CFG_UPDATE_0, 4),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DISP1, "disp1_sel", disp1_parents,
			     CLK_CFG_1, CLK_CFG_1_SET, CLK_CFG_1_CLR, 8, 4, 15,
			     CLK_CFG_UPDATE_0, 5),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MDP0, "mdp0_sel", mdp0_parents, CLK_CFG_1,
			     CLK_CFG_1_SET, CLK_CFG_1_CLR, 16, 4, 23, CLK_CFG_UPDATE_0, 6),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MDP1, "mdp1_sel", mdp1_parents, CLK_CFG_1,
			     CLK_CFG_1_SET, CLK_CFG_1_CLR, 24, 4, 31, CLK_CFG_UPDATE_0, 7),
	/*
	 * Multimedia infrastructure bus: every display, camera and video
	 * register goes through it. Not modelled as a power domain yet.
	 */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_MMINFRA, "mminfra_sel", mminfra_parents,
				   CLK_CFG_2, CLK_CFG_2_SET, CLK_CFG_2_CLR, 0, 4, 7,
				   CLK_CFG_UPDATE_0, 8, CLK_IS_CRITICAL),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MMUP, "mmup_sel", mmup_parents, CLK_CFG_2,
			     CLK_CFG_2_SET, CLK_CFG_2_CLR, 8, 3, 15, CLK_CFG_UPDATE_0, 9),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DSP, "dsp_sel", dsp_parents, CLK_CFG_2,
			     CLK_CFG_2_SET, CLK_CFG_2_CLR, 16, 3, 23, CLK_CFG_UPDATE_0, 10),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DSP1, "dsp1_sel", dsp1_parents, CLK_CFG_2,
			     CLK_CFG_2_SET, CLK_CFG_2_CLR, 24, 3, 31, CLK_CFG_UPDATE_0, 11),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DSP2, "dsp2_sel", dsp2_parents, CLK_CFG_3,
			     CLK_CFG_3_SET, CLK_CFG_3_CLR, 0, 3, 7, CLK_CFG_UPDATE_0, 12),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DSP3, "dsp3_sel", dsp3_parents, CLK_CFG_3,
			     CLK_CFG_3_SET, CLK_CFG_3_CLR, 8, 3, 15, CLK_CFG_UPDATE_0, 13),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DSP4, "dsp4_sel", dsp4_parents, CLK_CFG_3,
			     CLK_CFG_3_SET, CLK_CFG_3_CLR, 16, 3, 23, CLK_CFG_UPDATE_0, 14),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DSP5, "dsp5_sel", dsp5_parents, CLK_CFG_3,
			     CLK_CFG_3_SET, CLK_CFG_3_CLR, 24, 3, 31, CLK_CFG_UPDATE_0, 15),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DSP6, "dsp6_sel", dsp6_parents, CLK_CFG_4,
			     CLK_CFG_4_SET, CLK_CFG_4_CLR, 0, 3, 7, CLK_CFG_UPDATE_0, 16),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DSP7, "dsp7_sel", dsp7_parents, CLK_CFG_4,
			     CLK_CFG_4_SET, CLK_CFG_4_CLR, 8, 3, 15, CLK_CFG_UPDATE_0, 17),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_IPU_IF, "ipu_if_sel", ipu_if_parents,
			     CLK_CFG_4, CLK_CFG_4_SET, CLK_CFG_4_CLR, 16, 3, 23,
			     CLK_CFG_UPDATE_0, 18),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MFG_REF, "mfg_ref_sel", mfg_ref_parents,
			     CLK_CFG_4, CLK_CFG_4_SET, CLK_CFG_4_CLR, 24, 2, 31,
			     CLK_CFG_UPDATE_0, 19),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MFGSC_REF, "mfgsc_ref_sel",
			     mfgsc_ref_parents, CLK_CFG_5, CLK_CFG_5_SET, CLK_CFG_5_CLR, 0,
			     2, 7, CLK_CFG_UPDATE_0, 20),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CAMTG, "camtg_sel", camtg_parents,
			     CLK_CFG_5, CLK_CFG_5_SET, CLK_CFG_5_CLR, 8, 4, 15,
			     CLK_CFG_UPDATE_0, 21),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CAMTG2, "camtg2_sel", camtg2_parents,
			     CLK_CFG_5, CLK_CFG_5_SET, CLK_CFG_5_CLR, 16, 4, 23,
			     CLK_CFG_UPDATE_0, 22),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CAMTG3, "camtg3_sel", camtg3_parents,
			     CLK_CFG_5, CLK_CFG_5_SET, CLK_CFG_5_CLR, 24, 4, 31,
			     CLK_CFG_UPDATE_0, 23),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CAMTG4, "camtg4_sel", camtg4_parents,
			     CLK_CFG_6, CLK_CFG_6_SET, CLK_CFG_6_CLR, 0, 4, 7,
			     CLK_CFG_UPDATE_0, 24),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CAMTG5, "camtg5_sel", camtg5_parents,
			     CLK_CFG_6, CLK_CFG_6_SET, CLK_CFG_6_CLR, 8, 4, 15,
			     CLK_CFG_UPDATE_0, 25),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CAMTG6, "camtg6_sel", camtg6_parents,
			     CLK_CFG_6, CLK_CFG_6_SET, CLK_CFG_6_CLR, 16, 4, 23,
			     CLK_CFG_UPDATE_0, 26),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CAMTG7, "camtg7_sel", camtg7_parents,
			     CLK_CFG_6, CLK_CFG_6_SET, CLK_CFG_6_CLR, 24, 4, 31,
			     CLK_CFG_UPDATE_0, 27),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CAMTG8, "camtg8_sel", camtg8_parents,
			     CLK_CFG_7, CLK_CFG_7_SET, CLK_CFG_7_CLR, 0, 4, 7,
			     CLK_CFG_UPDATE_0, 28),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_UART, "uart_sel", uart_parents, CLK_CFG_7,
			     CLK_CFG_7_SET, CLK_CFG_7_CLR, 8, 1, 15, CLK_CFG_UPDATE_0, 29),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SPI, "spi_sel", spi_parents, CLK_CFG_7,
			     CLK_CFG_7_SET, CLK_CFG_7_CLR, 16, 3, 23, CLK_CFG_UPDATE_0, 30),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MSDC50_0_HCLK, "msdc50_0_hclk_sel",
			     msdc50_0_hclk_parents, CLK_CFG_7, CLK_CFG_7_SET, CLK_CFG_7_CLR,
			     24, 2, 31, CLK_CFG_UPDATE_1, 0),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MSDC_MACRO, "msdc_macro_sel",
			     msdc_macro_parents, CLK_CFG_8, CLK_CFG_8_SET, CLK_CFG_8_CLR, 0,
			     2, 7, CLK_CFG_UPDATE_1, 1),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MSDC30_1, "msdc30_1_sel", msdc30_1_parents,
			     CLK_CFG_8, CLK_CFG_8_SET, CLK_CFG_8_CLR, 8, 3, 15,
			     CLK_CFG_UPDATE_1, 2),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MSDC30_2, "msdc30_2_sel", msdc30_2_parents,
			     CLK_CFG_8, CLK_CFG_8_SET, CLK_CFG_8_CLR, 16, 3, 23,
			     CLK_CFG_UPDATE_1, 3),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUDIO, "audio_sel", audio_parents,
			     CLK_CFG_8, CLK_CFG_8_SET, CLK_CFG_8_CLR, 24, 2, 31,
			     CLK_CFG_UPDATE_1, 4),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUD_INTBUS, "aud_intbus_sel",
			     aud_intbus_parents, CLK_CFG_9, CLK_CFG_9_SET, CLK_CFG_9_CLR, 0,
			     2, 7, CLK_CFG_UPDATE_1, 5),
	/* PMIF, also used by the co-processors */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_PWRAP_ULPOSC, "pwrap_ulposc_sel",
				   pwrap_ulposc_parents, CLK_CFG_9, CLK_CFG_9_SET, CLK_CFG_9_CLR,
				   8, 3, 15, CLK_CFG_UPDATE_1, 6,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_ATB, "atb_sel", atb_parents, CLK_CFG_9,
			     CLK_CFG_9_SET, CLK_CFG_9_CLR, 16, 2, 23, CLK_CFG_UPDATE_1, 7),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DP, "dp_sel", dp_parents, CLK_CFG_9,
			     CLK_CFG_9_SET, CLK_CFG_9_CLR, 24, 3, 31, CLK_CFG_UPDATE_1, 8),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DISP_PWM, "disp_pwm_sel", disp_pwm_parents,
			     CLK_CFG_10, CLK_CFG_10_SET, CLK_CFG_10_CLR, 0, 3, 7,
			     CLK_CFG_UPDATE_1, 9),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_USB_TOP, "usb_top_sel", usb_top_parents,
			     CLK_CFG_10, CLK_CFG_10_SET, CLK_CFG_10_CLR, 8, 2, 15,
			     CLK_CFG_UPDATE_1, 10),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SSUSB_XHCI, "ssusb_xhci_sel",
			     ssusb_xhci_parents, CLK_CFG_10, CLK_CFG_10_SET, CLK_CFG_10_CLR,
			     16, 2, 23, CLK_CFG_UPDATE_1, 11),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_USB_TOP_1P, "usb_top_1p_sel",
			     usb_top_1p_parents, CLK_CFG_10, CLK_CFG_10_SET, CLK_CFG_10_CLR,
			     24, 2, 31, CLK_CFG_UPDATE_1, 12),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SSUSB_XHCI_1P, "ssusb_xhci_1p_sel",
			     ssusb_xhci_1p_parents, CLK_CFG_11, CLK_CFG_11_SET,
			     CLK_CFG_11_CLR, 0, 2, 7, CLK_CFG_UPDATE_1, 13),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_I2C, "i2c_sel", i2c_parents, CLK_CFG_11,
			     CLK_CFG_11_SET, CLK_CFG_11_CLR, 8, 2, 15, CLK_CFG_UPDATE_1, 14),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SENINF, "seninf_sel", seninf_parents,
			     CLK_CFG_11, CLK_CFG_11_SET, CLK_CFG_11_CLR, 16, 3, 23,
			     CLK_CFG_UPDATE_1, 15),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SENINF1, "seninf1_sel", seninf1_parents,
			     CLK_CFG_11, CLK_CFG_11_SET, CLK_CFG_11_CLR, 24, 3, 31,
			     CLK_CFG_UPDATE_1, 16),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SENINF2, "seninf2_sel", seninf2_parents,
			     CLK_CFG_12, CLK_CFG_12_SET, CLK_CFG_12_CLR, 0, 3, 7,
			     CLK_CFG_UPDATE_1, 17),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SENINF3, "seninf3_sel", seninf3_parents,
			     CLK_CFG_12, CLK_CFG_12_SET, CLK_CFG_12_CLR, 8, 3, 15,
			     CLK_CFG_UPDATE_1, 18),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SENINF4, "seninf4_sel", seninf4_parents,
			     CLK_CFG_12, CLK_CFG_12_SET, CLK_CFG_12_CLR, 16, 3, 23,
			     CLK_CFG_UPDATE_1, 19),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SENINF5, "seninf5_sel", seninf5_parents,
			     CLK_CFG_12, CLK_CFG_12_SET, CLK_CFG_12_CLR, 24, 3, 31,
			     CLK_CFG_UPDATE_1, 20),
	/* crypto engine, used by the secure world */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_DXCC, "dxcc_sel", dxcc_parents,
				   CLK_CFG_13, CLK_CFG_13_SET, CLK_CFG_13_CLR, 0, 2, 7,
				   CLK_CFG_UPDATE_1, 21, CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUD_ENGEN1, "aud_engen1_sel",
			     aud_engen1_parents, CLK_CFG_13, CLK_CFG_13_SET, CLK_CFG_13_CLR,
			     8, 2, 15, CLK_CFG_UPDATE_1, 22),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUD_ENGEN2, "aud_engen2_sel",
			     aud_engen2_parents, CLK_CFG_13, CLK_CFG_13_SET, CLK_CFG_13_CLR,
			     16, 2, 23, CLK_CFG_UPDATE_1, 23),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AES_UFSFDE, "aes_ufsfde_sel",
			     aes_ufsfde_parents, CLK_CFG_13, CLK_CFG_13_SET, CLK_CFG_13_CLR,
			     24, 3, 31, CLK_CFG_UPDATE_1, 24),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_UFS, "ufs_sel", ufs_parents, CLK_CFG_14,
			     CLK_CFG_14_SET, CLK_CFG_14_CLR, 0, 3, 7, CLK_CFG_UPDATE_1, 25),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_UFS_MBIST, "ufs_mbist_sel",
			     ufs_mbist_parents, CLK_CFG_14, CLK_CFG_14_SET, CLK_CFG_14_CLR,
			     8, 2, 15, CLK_CFG_UPDATE_1, 26),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_PEXTP_MBIST, "pextp_mbist_sel",
			     pextp_mbist_parents, CLK_CFG_14, CLK_CFG_14_SET, CLK_CFG_14_CLR,
			     16, 2, 23, CLK_CFG_UPDATE_1, 27),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUD_1, "aud_1_sel", aud_1_parents,
			     CLK_CFG_14, CLK_CFG_14_SET, CLK_CFG_14_CLR, 24, 1, 31,
			     CLK_CFG_UPDATE_1, 28),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_VENC, "venc_sel", venc_parents, CLK_CFG_15,
			     CLK_CFG_15_SET, CLK_CFG_15_CLR, 24, 4, 31, CLK_CFG_UPDATE_2, 1),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUD_2, "aud_2_sel", aud_2_parents,
			     CLK_CFG_15, CLK_CFG_15_SET, CLK_CFG_15_CLR, 0, 1, 7,
			     CLK_CFG_UPDATE_1, 29),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_ADSP, "adsp_sel", adsp_parents, CLK_CFG_15,
			     CLK_CFG_15_SET, CLK_CFG_15_CLR, 8, 3, 15, CLK_CFG_UPDATE_1, 30),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DPMAIF_MAIN, "dpmaif_main_sel",
			     dpmaif_main_parents, CLK_CFG_15, CLK_CFG_15_SET, CLK_CFG_15_CLR,
			     16, 3, 23, CLK_CFG_UPDATE_2, 0),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_VDEC, "vdec_sel", vdec_parents, CLK_CFG_16,
			     CLK_CFG_16_SET, CLK_CFG_16_CLR, 0, 4, 7, CLK_CFG_UPDATE_2, 2),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_PWM, "pwm_sel", pwm_parents, CLK_CFG_16,
			     CLK_CFG_16_SET, CLK_CFG_16_CLR, 8, 1, 15, CLK_CFG_UPDATE_2, 3),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUDIO_H, "audio_h_sel", audio_h_parents,
			     CLK_CFG_16, CLK_CFG_16_SET, CLK_CFG_16_CLR, 16, 2, 23,
			     CLK_CFG_UPDATE_2, 4),
	/* MCUPM, CPU power management co-processor */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_MCUPM, "mcupm_sel", mcupm_parents,
				   CLK_CFG_16, CLK_CFG_16_SET, CLK_CFG_16_CLR, 24, 2, 31,
				   CLK_CFG_UPDATE_2, 5, CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* SPMI, also used by the co-processors */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_SPMI_P_MST, "spmi_p_mst_sel",
				   spmi_p_mst_parents, CLK_CFG_17, CLK_CFG_17_SET, CLK_CFG_17_CLR,
				   0, 4, 7, CLK_CFG_UPDATE_2, 6,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* SPMI, also used by the co-processors */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_SPMI_M_MST, "spmi_m_mst_sel",
				   spmi_m_mst_parents, CLK_CFG_17, CLK_CFG_17_SET, CLK_CFG_17_CLR,
				   8, 4, 15, CLK_CFG_UPDATE_2, 7,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_TL, "tl_sel", tl_parents, CLK_CFG_17,
			     CLK_CFG_17_SET, CLK_CFG_17_CLR, 16, 2, 23, CLK_CFG_UPDATE_2, 8),
	/* memory subsystem */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_MEM_SUB, "mem_sub_sel",
				   mem_sub_parents, CLK_CFG_17, CLK_CFG_17_SET, CLK_CFG_17_CLR, 24,
				   4, 31, CLK_CFG_UPDATE_2, 9,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_PERI_HF_FMEM, "peri_hf_fmem_sel",
			     peri_hf_fmem_parents, CLK_CFG_18, CLK_CFG_18_SET,
			     CLK_CFG_18_CLR, 0, 3, 7, CLK_CFG_UPDATE_2, 10),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_UFS_HF_FMEM, "ufs_hf_fmem_sel",
			     ufs_hf_fmem_parents, CLK_CFG_18, CLK_CFG_18_SET, CLK_CFG_18_CLR,
			     8, 3, 15, CLK_CFG_UPDATE_2, 11),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AES_MSDCFDE, "aes_msdcfde_sel",
			     aes_msdcfde_parents, CLK_CFG_18, CLK_CFG_18_SET, CLK_CFG_18_CLR,
			     16, 3, 23, CLK_CFG_UPDATE_2, 12),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DSI_OCC, "dsi_occ_sel", dsi_occ_parents,
			     CLK_CFG_19, CLK_CFG_19_SET, CLK_CFG_19_CLR, 8, 2, 15,
			     CLK_CFG_UPDATE_2, 15),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DPTX, "dptx_sel", dptx_parents, CLK_CFG_19,
			     CLK_CFG_19_SET, CLK_CFG_19_CLR, 16, 2, 23, CLK_CFG_UPDATE_2,
			     16),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CCU_AHB, "ccu_ahb_sel", ccu_ahb_parents,
			     CLK_CFG_19, CLK_CFG_19_SET, CLK_CFG_19_CLR, 24, 3, 31,
			     CLK_CFG_UPDATE_2, 17),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AP2CONN_HOST, "ap2conn_host_sel",
			     ap2conn_host_parents, CLK_CFG_20, CLK_CFG_20_SET,
			     CLK_CFG_20_CLR, 0, 1, 7, CLK_CFG_UPDATE_2, 18),
	MUX_CLR_SET_UPD(CLK_TOP_IMG1, "img1_sel", img1_parents, CLK_CFG_20,
			CLK_CFG_20_SET, CLK_CFG_20_CLR, 8, 4, CLK_CFG_UPDATE_2, 19),
	MUX_CLR_SET_UPD(CLK_TOP_IPE, "ipe_sel", ipe_parents, CLK_CFG_20,
			CLK_CFG_20_SET, CLK_CFG_20_CLR, 16, 4, CLK_CFG_UPDATE_2, 20),
	MUX_CLR_SET_UPD(CLK_TOP_CAM, "cam_sel", cam_parents, CLK_CFG_20,
			CLK_CFG_20_SET, CLK_CFG_20_CLR, 24, 4, CLK_CFG_UPDATE_2, 21),
	MUX_CLR_SET_UPD(CLK_TOP_CCUSYS, "ccusys_sel", ccusys_parents,
			CLK_CFG_21, CLK_CFG_21_SET, CLK_CFG_21_CLR, 0, 3,
			CLK_CFG_UPDATE_2, 22),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_CAMTM, "camtm_sel", camtm_parents,
			     CLK_CFG_21, CLK_CFG_21_SET, CLK_CFG_21_CLR, 8, 2, 15,
			     CLK_CFG_UPDATE_2, 23),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SFLASH, "sflash_sel", sflash_parents,
			     CLK_CFG_21, CLK_CFG_21_SET, CLK_CFG_21_CLR, 16, 2, 23,
			     CLK_CFG_UPDATE_2, 24),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MCU_ACP, "mcu_acp_sel", mcu_acp_parents,
			     CLK_CFG_21, CLK_CFG_21_SET, CLK_CFG_21_CLR, 24, 3, 31,
			     CLK_CFG_UPDATE_2, 25),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_TL_CK, "tl_ck_sel", tl_ck_parents,
			     CLK_CFG_22, CLK_CFG_22_SET, CLK_CFG_22_CLR, 0, 2, 7,
			     CLK_CFG_UPDATE_2, 26),
	MUX_CLR_SET_UPD(CLK_TOP_MFG_SEL_0, "mfg_sel_0", mfg_0_parents,
			CLK_CFG_30, CLK_CFG_30_SET, CLK_CFG_30_CLR, 16, 1, 0, -1),
	MUX_CLR_SET_UPD(CLK_TOP_MFG_SEL_1, "mfg_sel_1", mfg_1_parents,
			CLK_CFG_30, CLK_CFG_30_SET, CLK_CFG_30_CLR, 17, 1, 0, -1),
};

static const struct mtk_composite top_composites[] = {
	MUX(CLK_TOP_APLL_I2S0_MCK, "apll_i2s0_mck_sel", apll_i2s0_mck_parents,
	    CLK_AUDDIV_0, 16, 1),
	MUX(CLK_TOP_APLL_I2S1_MCK, "apll_i2s1_mck_sel", apll_i2s1_mck_parents,
	    CLK_AUDDIV_0, 17, 1),
	MUX(CLK_TOP_APLL_I2S2_MCK, "apll_i2s2_mck_sel", apll_i2s2_mck_parents,
	    CLK_AUDDIV_0, 18, 1),
	MUX(CLK_TOP_APLL_I2S3_MCK, "apll_i2s3_mck_sel", apll_i2s3_mck_parents,
	    CLK_AUDDIV_0, 19, 1),
	MUX(CLK_TOP_APLL_I2S4_MCK, "apll_i2s4_mck_sel", apll_i2s4_mck_parents,
	    CLK_AUDDIV_0, 20, 1),
	MUX(CLK_TOP_APLL_I2S5_MCK, "apll_i2s5_mck_sel", apll_i2s5_mck_parents,
	    CLK_AUDDIV_0, 21, 1),
	MUX(CLK_TOP_APLL_I2S6_MCK, "apll_i2s6_mck_sel", apll_i2s6_mck_parents,
	    CLK_AUDDIV_0, 22, 1),
	MUX(CLK_TOP_APLL_I2S7_MCK, "apll_i2s7_mck_sel", apll_i2s7_mck_parents,
	    CLK_AUDDIV_0, 23, 1),
	MUX(CLK_TOP_APLL_I2S8_MCK, "apll_i2s8_mck_sel", apll_i2s8_mck_parents,
	    CLK_AUDDIV_0, 24, 1),
	MUX(CLK_TOP_APLL_I2S9_MCK, "apll_i2s9_mck_sel", apll_i2s9_mck_parents,
	    CLK_AUDDIV_0, 25, 1),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV0, "apll12_ck_div0", "apll_i2s0_mck_sel",
		 CLK_AUDDIV_0, 0, CLK_AUDDIV_2, 8, 0),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV1, "apll12_ck_div1", "apll_i2s1_mck_sel",
		 CLK_AUDDIV_0, 1, CLK_AUDDIV_2, 8, 8),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV2, "apll12_ck_div2", "apll_i2s2_mck_sel",
		 CLK_AUDDIV_0, 2, CLK_AUDDIV_2, 8, 16),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV3, "apll12_ck_div3", "apll_i2s3_mck_sel",
		 CLK_AUDDIV_0, 3, CLK_AUDDIV_2, 8, 24),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV4, "apll12_ck_div4", "apll_i2s4_mck_sel",
		 CLK_AUDDIV_0, 4, CLK_AUDDIV_3, 8, 0),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV5, "apll12_ck_div5", "apll_i2s5_mck_sel",
		 CLK_AUDDIV_0, 6, CLK_AUDDIV_3, 8, 16),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV6, "apll12_ck_div6", "apll_i2s6_mck_sel",
		 CLK_AUDDIV_0, 7, CLK_AUDDIV_3, 8, 24),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV7, "apll12_ck_div7", "apll_i2s7_mck_sel",
		 CLK_AUDDIV_0, 8, CLK_AUDDIV_4, 8, 0),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV8, "apll12_ck_div8", "apll_i2s8_mck_sel",
		 CLK_AUDDIV_0, 9, CLK_AUDDIV_4, 8, 8),
	DIV_GATE(CLK_TOP_APLL12_CK_DIV9, "apll12_ck_div9", "apll_i2s9_mck_sel",
		 CLK_AUDDIV_0, 10, CLK_AUDDIV_4, 8, 16),
	DIV_GATE(CLK_TOP_APLL12_CK_DIVB, "apll12_ck_divb", "apll12_ck_div4",
		 CLK_AUDDIV_0, 5, CLK_AUDDIV_3, 8, 8),
};

static const struct mtk_clk_desc top_desc = {
	.factor_clks = top_divs,
	.num_factor_clks = ARRAY_SIZE(top_divs),
	.mux_clks = top_muxes,
	.num_mux_clks = ARRAY_SIZE(top_muxes),
	.composite_clks = top_composites,
	.num_composite_clks = ARRAY_SIZE(top_composites),
	.clk_lock = &mt6983_top_lock,
};

static const struct of_device_id of_match_clk_mt6983_top[] = {
	{ .compatible = "mediatek,mt6983-topckgen", .data = &top_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_top);

static struct platform_driver clk_mt6983_top_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-top",
		.of_match_table = of_match_clk_mt6983_top,
	},
};
module_platform_driver(clk_mt6983_top_drv);

MODULE_DESCRIPTION("MediaTek MT6983 topckgen clocks driver");
MODULE_LICENSE("GPL");
