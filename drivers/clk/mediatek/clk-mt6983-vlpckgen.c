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

#define VLP_CLK_CFG_UPDATE		0x0004
#define VLP_CLK_CFG_0			0x0008
#define VLP_CLK_CFG_0_SET		0x000c
#define VLP_CLK_CFG_0_CLR		0x0010
#define VLP_CLK_CFG_1			0x0014
#define VLP_CLK_CFG_1_SET		0x0018
#define VLP_CLK_CFG_1_CLR		0x001c
#define VLP_CLK_CFG_2			0x0020
#define VLP_CLK_CFG_2_SET		0x0024
#define VLP_CLK_CFG_2_CLR		0x0028
#define VLP_CLK_CFG_3			0x002c
#define VLP_CLK_CFG_3_SET		0x0030
#define VLP_CLK_CFG_3_CLR		0x0034

static const char * const apxgpt66m_bclk_parents[] = {
	"clk26m",
	"osc_d10",
};

static const char * const dxcc_vlp_parents[] = {
	"clk26m",
	"mainpll_d4_d2",
	"mainpll_d4_d4",
	"mainpll_d4_d8",
	"osc_d10",
};

static const char * const scp_parents[] = {
	"clk26m",
	"univpll_d4",
	"univpll_d3",
	"mainpll_d3",
	"univpll_d6",
	"apll1",
	"mainpll_d4",
	"mainpll_d7",
	"osc_d10",
};

static const char * const vlp_pwrap_ulposc_parents[] = {
	"clk26m",
	"osc_d10",
	"osc_d7",
	"osc_d8",
	"osc_d16",
	"mainpll_d7_d8",
};

static const char * const vlp_spmi_p_mst_parents[] = {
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

static const char * const vlp_spmi_m_mst_parents[] = {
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

static const char * const dvfsrc_parents[] = {
	"clk26m",
	"osc_d10",
};

static const char * const pwm_vlp_parents[] = {
	"clk26m",
	"osc_d4",
	"clk32k",
	"osc_d10",
	"mainpll_d4_d8",
};

static const char * const axi_vlp_parents[] = {
	"clk26m",
	"osc_d10",
	"osc_d2",
	"mainpll_d7_d4",
	"mainpll_d7_d2",
};

static const char * const dbgao_26m_parents[] = {
	"osc_d10",
	"clk26m",
};

static const char * const systimer_26m_parents[] = {
	"clk26m",
	"osc_d10",
};

static const char * const sspm_parents[] = {
	"clk26m",
	"osc_d10",
	"mainpll_d5_d2",
	"mainpll_d9",
	"ulposc",
	"mainpll_d4_d2",
	"mainpll_d7",
};

static const char * const sspm_f26m_parents[] = {
	"clk26m",
	"osc_d10",
};

static const char * const apeint_66m_parents[] = {
	"clk26m",
	"osc_d10",
	"osc_d4",
};

static const char * const srck_parents[] = {
	"clk26m",
	"osc_d10",
};

static const char * const sramrc_parents[] = {
	"clk26m",
	"osc_d10",
};

static const struct mtk_mux vlp_muxes[] = {
	MUX_GATE_CLR_SET_UPD(CLK_VLP_APXGPT66M_BCLK, "apxgpt66m_bclk_sel",
			     apxgpt66m_bclk_parents, VLP_CLK_CFG_0, VLP_CLK_CFG_0_SET,
			     VLP_CLK_CFG_0_CLR, 16, 1, 23, VLP_CLK_CFG_UPDATE, 2),
	/* crypto engine, used by the secure world */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_DXCC_VLP, "dxcc_vlp_sel",
				   dxcc_vlp_parents, VLP_CLK_CFG_0, VLP_CLK_CFG_0_SET,
				   VLP_CLK_CFG_0_CLR, 24, 3, 31, VLP_CLK_CFG_UPDATE, 3,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* SCP co-processor */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_SCP, "scp_sel", scp_parents,
				   VLP_CLK_CFG_0, VLP_CLK_CFG_0_SET, VLP_CLK_CFG_0_CLR, 0, 4, 7,
				   VLP_CLK_CFG_UPDATE, 0, CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* PMIF, also used by the co-processors */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_PWRAP_ULPOSC, "vlp_pwrap_ulposc_sel",
				   vlp_pwrap_ulposc_parents, VLP_CLK_CFG_0, VLP_CLK_CFG_0_SET,
				   VLP_CLK_CFG_0_CLR, 8, 3, 15, VLP_CLK_CFG_UPDATE, 1,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* SPMI, also used by the co-processors */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_SPMI_P_MST, "vlp_spmi_p_mst_sel",
				   vlp_spmi_p_mst_parents, VLP_CLK_CFG_1, VLP_CLK_CFG_1_SET,
				   VLP_CLK_CFG_1_CLR, 0, 4, 7, VLP_CLK_CFG_UPDATE, 4,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* SPMI, also used by the co-processors */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_SPMI_M_MST, "vlp_spmi_m_mst_sel",
				   vlp_spmi_m_mst_parents, VLP_CLK_CFG_1, VLP_CLK_CFG_1_SET,
				   VLP_CLK_CFG_1_CLR, 8, 4, 15, VLP_CLK_CFG_UPDATE, 5,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* DVFS resource controller, not handled by Linux */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_DVFSRC, "dvfsrc_sel", dvfsrc_parents,
				   VLP_CLK_CFG_1, VLP_CLK_CFG_1_SET, VLP_CLK_CFG_1_CLR, 16, 1, 23,
				   VLP_CLK_CFG_UPDATE, 6, CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	MUX_GATE_CLR_SET_UPD(CLK_VLP_PWM_VLP, "pwm_vlp_sel", pwm_vlp_parents,
			     VLP_CLK_CFG_1, VLP_CLK_CFG_1_SET, VLP_CLK_CFG_1_CLR, 24, 3, 31,
			     VLP_CLK_CFG_UPDATE, 7),
	/* always-on bus */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_AXI_VLP, "axi_vlp_sel",
				   axi_vlp_parents, VLP_CLK_CFG_2, VLP_CLK_CFG_2_SET,
				   VLP_CLK_CFG_2_CLR, 0, 3, 7, VLP_CLK_CFG_UPDATE, 8,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	MUX_GATE_CLR_SET_UPD(CLK_VLP_DBGAO_26M, "dbgao_26m_sel",
			     dbgao_26m_parents, VLP_CLK_CFG_2, VLP_CLK_CFG_2_SET,
			     VLP_CLK_CFG_2_CLR, 8, 1, 15, VLP_CLK_CFG_UPDATE, 9),
	/* system timer (arch timer) */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_SYSTIMER_26M, "systimer_26m_sel",
				   systimer_26m_parents, VLP_CLK_CFG_2, VLP_CLK_CFG_2_SET,
				   VLP_CLK_CFG_2_CLR, 16, 1, 23, VLP_CLK_CFG_UPDATE, 10,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* SSPM co-processor */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_SSPM, "sspm_sel", sspm_parents,
				   VLP_CLK_CFG_2, VLP_CLK_CFG_2_SET, VLP_CLK_CFG_2_CLR, 24, 3, 31,
				   VLP_CLK_CFG_UPDATE, 11, CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* SSPM co-processor */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_SSPM_F26M, "sspm_f26m_sel",
				   sspm_f26m_parents, VLP_CLK_CFG_3, VLP_CLK_CFG_3_SET,
				   VLP_CLK_CFG_3_CLR, 0, 1, 7, VLP_CLK_CFG_UPDATE, 12,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* EINT controller, which takes no clock in its binding */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_APEINT_66M, "apeint_66m_sel",
				   apeint_66m_parents, VLP_CLK_CFG_3, VLP_CLK_CFG_3_SET,
				   VLP_CLK_CFG_3_CLR, 8, 2, 15, VLP_CLK_CFG_UPDATE, 13,
				   CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* clock and SRAM resource control */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_SRCK, "srck_sel", srck_parents,
				   VLP_CLK_CFG_3, VLP_CLK_CFG_3_SET, VLP_CLK_CFG_3_CLR, 16, 1, 23,
				   VLP_CLK_CFG_UPDATE, 14, CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
	/* clock and SRAM resource control */
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_VLP_SRAMRC, "sramrc_sel", sramrc_parents,
				   VLP_CLK_CFG_3, VLP_CLK_CFG_3_SET, VLP_CLK_CFG_3_CLR, 24, 1, 31,
				   VLP_CLK_CFG_UPDATE, 15, CLK_IS_CRITICAL | CLK_SET_RATE_PARENT),
};

static const struct mtk_clk_desc vlp_desc = {
	.mux_clks = vlp_muxes,
	.num_mux_clks = ARRAY_SIZE(vlp_muxes),
};

static const struct of_device_id of_match_clk_mt6983_vlp[] = {
	{ .compatible = "mediatek,mt6983-vlpckgen", .data = &vlp_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_vlp);

static struct platform_driver clk_mt6983_vlp_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-vlp",
		.of_match_table = of_match_clk_mt6983_vlp,
	},
};
module_platform_driver(clk_mt6983_vlp_drv);

MODULE_DESCRIPTION("MediaTek MT6983 vlpckgen clocks driver");
MODULE_LICENSE("GPL");
