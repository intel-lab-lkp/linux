// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Ren-Ting Wang <ren-ting.wang@mediatek.com>
 * Copyright (c) 2026 Alexander Letuchiy <asalde.le1@gmail.com>
 */
#include <dt-bindings/clock/mediatek,mt6895-clock.h>
#include <dt-bindings/reset/mediatek,mt6895-resets.h>

#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs ifrao0_cg_regs = {
	.set_ofs = 0x80,
	.clr_ofs = 0x84,
	.sta_ofs = 0x90,
};

static const struct mtk_gate_regs ifrao1_cg_regs = {
	.set_ofs = 0x88,
	.clr_ofs = 0x8c,
	.sta_ofs = 0x94,
};

static const struct mtk_gate_regs ifrao2_cg_regs = {
	.set_ofs = 0xa4,
	.clr_ofs = 0xa8,
	.sta_ofs = 0xac,
};

static const struct mtk_gate_regs ifrao3_cg_regs = {
	.set_ofs = 0xc0,
	.clr_ofs = 0xc4,
	.sta_ofs = 0xc8,
};

static const struct mtk_gate_regs ifrao4_cg_regs = {
	.set_ofs = 0xe0,
	.clr_ofs = 0xe4,
	.sta_ofs = 0xe8,
};

#define GATE_IFRAO0(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao0_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_setclr)

#define GATE_IFRAO1(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao1_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_setclr)

#define GATE_IFRAO2(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao2_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_setclr)

#define GATE_IFRAO3(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao3_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_setclr)

#define GATE_IFRAO4(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao4_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_setclr)

static const struct mtk_gate ifrao_clks[] = {
	/* IFRAO0 */
	GATE_IFRAO0(CLK_IFRAO_THERM, "ifrao_therm", "axi_sel", 10),
	/* IFRAO1 */
	GATE_IFRAO1(CLK_IFRAO_CCIF1_AP, "ifrao_ccif1_ap", "axi_sel", 12),
	GATE_IFRAO1(CLK_IFRAO_CCIF1_MD, "ifrao_ccif1_md", "axi_sel", 13),
	GATE_IFRAO1(CLK_IFRAO_CCIF_AP, "ifrao_ccif_ap", "axi_sel", 23),
	GATE_IFRAO1(CLK_IFRAO_CCIF_MD, "ifrao_ccif_md", "axi_sel", 26),
	/* IFRAO2 */
	GATE_IFRAO2(CLK_IFRAO_CLDMA_BCLK, "ifrao_cldma_bclk", "axi_sel", 3),
	GATE_IFRAO2(CLK_IFRAO_CQ_DMA, "ifrao_cq_dma", "axi_sel", 27),
	/* IFRAO3 */
	GATE_IFRAO3(CLK_IFRAO_CCIF5_MD, "ifrao_ccif5_md", "axi_sel", 10),
	GATE_IFRAO3(CLK_IFRAO_CCIF2_AP, "ifrao_ccif2_ap", "axi_sel", 16),
	GATE_IFRAO3(CLK_IFRAO_CCIF2_MD, "ifrao_ccif2_md", "axi_sel", 17),
	GATE_IFRAO3(CLK_IFRAO_FBIST2FPC, "ifrao_fbist2fpc", "msdc30_1_sel", 24),
	GATE_IFRAO3(CLK_IFRAO_DPMAIF_MAIN, "ifrao_dpmaif_main",
		    "dpmaif_main_sel", 26),
	GATE_IFRAO3(CLK_IFRAO_CCIF4_MD, "ifrao_ccif4_md", "axi_sel", 29),
	/* IFRAO4 */
	GATE_IFRAO4(CLK_IFRAO_DPMAIF_26M, "ifrao_dpmaif_26m", "clk26m", 17),
};

static u16 ifrao_rst_ofs[] = {
	INFRA_RST0_SET_OFFSET,
	INFRA_RST4_SET_OFFSET,
};

static u16 ifrao_rst_idx_map[] = {
	[MT6895_INFRA_RST0_THERM_CTRL_SWRST] = 0 * RST_NR_PER_BANK + 0,
	[MT6895_INFRA_RST4_THERM_CTRL_MCU_SWRST] = 1 * RST_NR_PER_BANK + 12,
};

static const struct mtk_clk_rst_desc ifrao_rst_desc = {
	.version = MTK_RST_SET_CLR,
	.rst_bank_ofs = ifrao_rst_ofs,
	.rst_bank_nr = ARRAY_SIZE(ifrao_rst_ofs),
	.rst_idx_map = ifrao_rst_idx_map,
	.rst_idx_map_nr = ARRAY_SIZE(ifrao_rst_idx_map),
};

static const struct mtk_clk_desc ifrao_desc = {
	.clks = ifrao_clks,
	.num_clks = ARRAY_SIZE(ifrao_clks),
	.rst_desc = &ifrao_rst_desc,
};

static const struct of_device_id of_match_clk_mt6895_infra_ao[] = {
	{ .compatible = "mediatek,mt6895-infracfg-ao", .data = &ifrao_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_infra_ao);

static struct platform_driver clk_mt6895_infra_ao_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-infra_ao",
		.of_match_table = of_match_clk_mt6895_infra_ao,
	},
};
module_platform_driver(clk_mt6895_infra_ao_drv);

MODULE_DESCRIPTION("MediaTek MT6895 infrastructure clocks driver");
MODULE_LICENSE("GPL");
