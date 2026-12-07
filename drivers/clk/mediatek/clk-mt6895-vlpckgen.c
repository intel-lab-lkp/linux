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
#include "clk-mux.h"

static DEFINE_SPINLOCK(mt6895_clk_vlp_lock);

static const char * const vlp_scp_parents[] = {
	"tck_26m_mx9_ck",
	"univpll_d4",
	"univpll_d3",
	"mainpll_d3",
	"univpll_d6",
	"apll1",
	"mainpll_d4",
	"mainpll_d7",
	"osc_d10"
};

static const char * const vlp_pwrap_ulposc_parents[] = {
	"tck_26m_mx9_ck",
	"osc_d10",
	"osc_d7",
	"osc_d8",
	"osc_d16"
};

static const char * const vlp_dxcc_vlp_parents[] = {
	"tck_26m_mx9_ck",
	"mainpll_d4_d2",
	"mainpll_d4_d4",
	"mainpll_d4_d8",
	"osc_d10"
};

static const char * const vlp_spmi_parents[] = {
	"tck_26m_mx9_ck",
	"clk13m",
	"osc_d8",
	"osc_d10",
	"osc_d16",
	"osc_d7",
	"clk32k",
	"mainpll_d7_d8",
	"mainpll_d6_d8",
	"mainpll_d5_d8"
};

static const char * const vlp_pwm_vlp_parents[] = {
	"osc_d10",
	"osc_d4",
	"clk32k",
	"tck_26m_mx9_ck"
};

static const char * const vlp_axi_vlp_parents[] = {
	"tck_26m_mx9_ck",
	"osc_d10",
	"osc_d2",
	"mainpll_d7_d4",
	"mainpll_d7_d2"
};

static const char * const vlp_oscd10_26m_parents[] = {
	"osc_d10",
	"tck_26m_mx9_ck"
};

static const char * const vlp_26m_oscd10_parents[] = {
	"tck_26m_mx9_ck",
	"osc_d10"
};

static const char * const vlp_apeint_66m_parents[] = {
	"tck_26m_mx9_ck",
	"osc_d10",
	"osc_d4"
};

static const char * const vlp_sspm_parents[] = {
	"tck_26m_mx9_ck",
	"osc_d10",
	"mainpll_d5_d2",
	"ulposc",
	"mainpll_d7"
};

static const char * const vlp_scp_iic_spi_parents[] = {
	"tck_26m_mx9_ck",
	"mainpll_d7_d2",
	"mainpll_d5_d4",
	"osc_d10"
};

static const struct mtk_mux vlp_ck_muxes[] = {
	/* VLP_CLK_CFG_0 */
	MUX_GATE_CLR_SET_UPD(CLK_VLP_SCP_SEL, "vlp_scp_sel",
			     vlp_scp_parents, 0x008, 0x00c, 0x010,
			     0, 4, 7, 0x004, 0),
	MUX_CLR_SET_UPD(CLK_VLP_PWRAP_ULPOSC_SEL, "vlp_pwrap_ulposc_sel",
			vlp_pwrap_ulposc_parents, 0x008, 0x00c, 0x010,
			8, 3, 0x004, 1),
	MUX_CLR_SET_UPD(CLK_VLP_GPT_BCLK_SEL, "vlp_gpt_bclk_sel",
			vlp_26m_oscd10_parents, 0x008, 0x00c, 0x010,
			16, 1, 0x004, 2),
	MUX_CLR_SET_UPD(CLK_VLP_DXCC_VLP_SEL, "vlp_dxcc_vlp_sel",
			vlp_dxcc_vlp_parents, 0x008, 0x00c, 0x010,
			24, 3, 0x004, 3),
	/* VLP_CLK_CFG_1 */
	MUX_CLR_SET_UPD(CLK_VLP_SPMI_P_SEL, "vlp_spmi_p_sel",
			vlp_spmi_parents, 0x014, 0x018, 0x01c,
			0, 4, 0x004, 4),
	MUX_CLR_SET_UPD(CLK_VLP_SPMI_M_SEL, "vlp_spmi_m_sel",
			vlp_spmi_parents, 0x014, 0x018, 0x01c,
			8, 4, 0x004, 5),
	MUX_CLR_SET_UPD(CLK_VLP_DVFSRC_SEL, "vlp_dvfsrc_sel",
			vlp_26m_oscd10_parents, 0x014, 0x018, 0x01c,
			16, 1, 0x004, 6),
	MUX_CLR_SET_UPD(CLK_VLP_PWM_VLP_SEL, "vlp_pwm_vlp_sel",
			vlp_pwm_vlp_parents, 0x014, 0x018, 0x01c,
			24, 2, 0x004, 7),
	/* VLP_CLK_CFG_2 */
	MUX_CLR_SET_UPD(CLK_VLP_AXI_VLP_SEL, "vlp_axi_vlp_sel",
			vlp_axi_vlp_parents, 0x020, 0x024, 0x028,
			0, 3, 0x004, 8),
	MUX_CLR_SET_UPD(CLK_VLP_DBGAO_26M_SEL, "vlp_dbgao_26m_sel",
			vlp_oscd10_26m_parents, 0x020, 0x024, 0x028,
			8, 1, 0x004, 9),
	MUX_CLR_SET_UPD(CLK_VLP_SYSTIMER_26M_SEL, "vlp_systimer_26m_sel",
			vlp_26m_oscd10_parents, 0x020, 0x024, 0x028,
			16, 1, 0x004, 10),
	MUX_CLR_SET_UPD(CLK_VLP_SSPM_SEL, "vlp_sspm_sel",
			vlp_sspm_parents, 0x020, 0x024, 0x028,
			24, 3, 0x004, 11),
	/* VLP_CLK_CFG_3 */
	MUX_CLR_SET_UPD(CLK_VLP_SSPM_F26M_SEL, "vlp_sspm_f26m_sel",
			vlp_26m_oscd10_parents, 0x02c, 0x030, 0x034,
			0, 1, 0x004, 12),
	MUX_CLR_SET_UPD(CLK_VLP_APEINT_66M_SEL, "vlp_apeint_66m_sel",
			vlp_apeint_66m_parents, 0x02c, 0x030, 0x034,
			8, 2, 0x004, 13),
	MUX_CLR_SET_UPD(CLK_VLP_SRCK_SEL, "vlp_srck_sel",
			vlp_26m_oscd10_parents, 0x02c, 0x030, 0x034,
			16, 1, 0x004, 14),
	MUX_CLR_SET_UPD(CLK_VLP_SRAMRC_SEL, "vlp_sramrc_sel",
			vlp_26m_oscd10_parents, 0x02c, 0x030, 0x034,
			24, 1, 0x004, 15),
	/* VLP_CLK_CFG_4 */
	MUX_CLR_SET_UPD(CLK_VLP_SCP_SPI_SEL, "vlp_scp_spi_sel",
			vlp_scp_iic_spi_parents, 0x038, 0x03c, 0x040,
			0, 2, 0x004, 16),
	MUX_CLR_SET_UPD(CLK_VLP_SCP_IIC_SEL, "vlp_scp_iic_sel",
			vlp_scp_iic_spi_parents, 0x038, 0x03c, 0x040,
			8, 2, 0x004, 17),
};

static const struct mtk_clk_desc vlpck_desc = {
	.mux_clks = vlp_ck_muxes,
	.num_mux_clks = ARRAY_SIZE(vlp_ck_muxes),
	.clk_lock = &mt6895_clk_vlp_lock,
};

static const struct of_device_id of_match_clk_mt6895_vlpck[] = {
	{ .compatible = "mediatek,mt6895-vlpckgen", .data = &vlpck_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_vlpck);

static struct platform_driver clk_mt6895_vlpck_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-vlpck",
		.of_match_table = of_match_clk_mt6895_vlpck,
	},
};
module_platform_driver(clk_mt6895_vlpck_drv);

MODULE_DESCRIPTION("MediaTek MT6895 VLP clock generators driver");
MODULE_LICENSE("GPL");
