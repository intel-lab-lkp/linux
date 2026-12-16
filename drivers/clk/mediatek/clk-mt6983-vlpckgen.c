// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020 MediaTek Inc.
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 */

#include <dt-bindings/clock/mediatek,mt6983-vlpckgen.h>
#include <linux/clk-provider.h>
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

static DEFINE_SPINLOCK(mt6983_vlp_lock);

static const char * const vlp_26m_osc_parents[] = {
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

static const char * const vlp_spmi_mst_parents[] = {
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

static const char * const sspm_parents[] = {
	"clk26m",
	"osc_d10",
	"mainpll_d5_d2",
	"mainpll_d9",
	"ulposc",
	"mainpll_d4_d2",
	"mainpll_d7",
};

static const char * const apeint_66m_parents[] = {
	"clk26m",
	"osc_d10",
	"osc_d4",
};

/*
 * Bus muxes and the muxes of blocks run by firmware (co-processors, secure
 * world) are registered without their gate, so that Linux never turns them off.
 */
static const struct mtk_mux vlp_muxes[] = {
	MUX_GATE_CLR_SET_UPD(CLK_VLP_APXGPT66M_BCLK, "apxgpt66m_bclk_sel",
			     vlp_26m_osc_parents, VLP_CLK_CFG_0, VLP_CLK_CFG_0_SET,
			     VLP_CLK_CFG_0_CLR, 16, 1, 23, VLP_CLK_CFG_UPDATE, 2),
	/* crypto engine, used by the secure world */
	MUX_CLR_SET_UPD(CLK_VLP_DXCC_VLP, "dxcc_vlp_sel", dxcc_vlp_parents, VLP_CLK_CFG_0,
			VLP_CLK_CFG_0_SET, VLP_CLK_CFG_0_CLR, 24, 3, VLP_CLK_CFG_UPDATE, 3),
	/* SCP co-processor; no rate propagation, as apll1 belongs to audio */
	GATE_CLR_SET_UPD_FLAGS(CLK_VLP_SCP, "scp_sel", scp_parents, VLP_CLK_CFG_0,
			       VLP_CLK_CFG_0_SET, VLP_CLK_CFG_0_CLR, 0, 4, 0,
			       VLP_CLK_CFG_UPDATE, 0, 0, mtk_mux_clr_set_upd_ops),
	/* PMIF, also used by the co-processors */
	MUX_CLR_SET_UPD(CLK_VLP_PWRAP_ULPOSC, "vlp_pwrap_ulposc_sel", vlp_pwrap_ulposc_parents,
			VLP_CLK_CFG_0, VLP_CLK_CFG_0_SET, VLP_CLK_CFG_0_CLR, 8, 3,
			VLP_CLK_CFG_UPDATE, 1),
	/* SPMI, also used by the co-processors */
	MUX_CLR_SET_UPD(CLK_VLP_SPMI_P_MST, "vlp_spmi_p_mst_sel", vlp_spmi_mst_parents,
			VLP_CLK_CFG_1, VLP_CLK_CFG_1_SET, VLP_CLK_CFG_1_CLR, 0, 4,
			VLP_CLK_CFG_UPDATE, 4),
	/* SPMI, also used by the co-processors */
	MUX_CLR_SET_UPD(CLK_VLP_SPMI_M_MST, "vlp_spmi_m_mst_sel", vlp_spmi_mst_parents,
			VLP_CLK_CFG_1, VLP_CLK_CFG_1_SET, VLP_CLK_CFG_1_CLR, 8, 4,
			VLP_CLK_CFG_UPDATE, 5),
	/* DVFS resource controller */
	MUX_CLR_SET_UPD(CLK_VLP_DVFSRC, "dvfsrc_sel", vlp_26m_osc_parents, VLP_CLK_CFG_1,
			VLP_CLK_CFG_1_SET, VLP_CLK_CFG_1_CLR, 16, 1, VLP_CLK_CFG_UPDATE, 6),
	MUX_GATE_CLR_SET_UPD(CLK_VLP_PWM_VLP, "pwm_vlp_sel", pwm_vlp_parents,
			     VLP_CLK_CFG_1, VLP_CLK_CFG_1_SET, VLP_CLK_CFG_1_CLR, 24, 3, 31,
			     VLP_CLK_CFG_UPDATE, 7),
	/* always-on bus */
	MUX_CLR_SET_UPD(CLK_VLP_AXI_VLP, "axi_vlp_sel", axi_vlp_parents, VLP_CLK_CFG_2,
			VLP_CLK_CFG_2_SET, VLP_CLK_CFG_2_CLR, 0, 3, VLP_CLK_CFG_UPDATE, 8),
	MUX_GATE_CLR_SET_UPD(CLK_VLP_DBGAO_26M, "dbgao_26m_sel",
			     dbgao_26m_parents, VLP_CLK_CFG_2, VLP_CLK_CFG_2_SET,
			     VLP_CLK_CFG_2_CLR, 8, 1, 15, VLP_CLK_CFG_UPDATE, 9),
	/* system timer */
	MUX_CLR_SET_UPD(CLK_VLP_SYSTIMER_26M, "systimer_26m_sel", vlp_26m_osc_parents,
			VLP_CLK_CFG_2, VLP_CLK_CFG_2_SET, VLP_CLK_CFG_2_CLR, 16, 1,
			VLP_CLK_CFG_UPDATE, 10),
	/* SSPM co-processor */
	MUX_CLR_SET_UPD(CLK_VLP_SSPM, "sspm_sel", sspm_parents, VLP_CLK_CFG_2, VLP_CLK_CFG_2_SET,
			VLP_CLK_CFG_2_CLR, 24, 3, VLP_CLK_CFG_UPDATE, 11),
	/* SSPM co-processor */
	MUX_CLR_SET_UPD(CLK_VLP_SSPM_F26M, "sspm_f26m_sel", vlp_26m_osc_parents, VLP_CLK_CFG_3,
			VLP_CLK_CFG_3_SET, VLP_CLK_CFG_3_CLR, 0, 1, VLP_CLK_CFG_UPDATE, 12),
	/* EINT controller */
	MUX_CLR_SET_UPD(CLK_VLP_APEINT_66M, "apeint_66m_sel", apeint_66m_parents, VLP_CLK_CFG_3,
			VLP_CLK_CFG_3_SET, VLP_CLK_CFG_3_CLR, 8, 2, VLP_CLK_CFG_UPDATE, 13),
	/* clock and SRAM resource control */
	MUX_CLR_SET_UPD(CLK_VLP_SRCK, "srck_sel", vlp_26m_osc_parents, VLP_CLK_CFG_3,
			VLP_CLK_CFG_3_SET, VLP_CLK_CFG_3_CLR, 16, 1, VLP_CLK_CFG_UPDATE, 14),
	/* clock and SRAM resource control */
	MUX_CLR_SET_UPD(CLK_VLP_SRAMRC, "sramrc_sel", vlp_26m_osc_parents, VLP_CLK_CFG_3,
			VLP_CLK_CFG_3_SET, VLP_CLK_CFG_3_CLR, 24, 1, VLP_CLK_CFG_UPDATE, 15),
};

static const struct mtk_clk_desc vlp_desc = {
	.mux_clks = vlp_muxes,
	.num_mux_clks = ARRAY_SIZE(vlp_muxes),
	.clk_lock = &mt6983_vlp_lock,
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
