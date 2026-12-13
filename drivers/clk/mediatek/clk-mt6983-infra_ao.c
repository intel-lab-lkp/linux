// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 *
 * Register layout from the MediaTek MT6983 vendor clock driver.
 */

#include <dt-bindings/clock/mediatek,mt6983-clk.h>
#include <dt-bindings/reset/mediatek,mt6983-resets.h>
#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"
#include "reset.h"

static const struct mtk_gate_regs ifrao2_cg_regs = {
	.set_ofs = 0x80,
	.clr_ofs = 0x84,
	.sta_ofs = 0x90,
};

#define GATE_IFRAO2(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao2_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_setclr)

static const struct mtk_gate_regs ifrao3_cg_regs = {
	.set_ofs = 0x88,
	.clr_ofs = 0x8c,
	.sta_ofs = 0x94,
};

#define GATE_IFRAO3(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao3_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_setclr)

#define GATE_IFRAO3_FLAGS(_id, _name, _parent, _shift, _flags)	\
	GATE_MTK_FLAGS(_id, _name, _parent, &ifrao3_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, _flags)

static const struct mtk_gate_regs ifrao4_cg_regs = {
	.set_ofs = 0xa4,
	.clr_ofs = 0xa8,
	.sta_ofs = 0xac,
};

#define GATE_IFRAO4(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao4_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_setclr)

static const struct mtk_gate_regs ifrao5_cg_regs = {
	.set_ofs = 0xc0,
	.clr_ofs = 0xc4,
	.sta_ofs = 0xc8,
};

#define GATE_IFRAO5(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao5_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_setclr)

#define GATE_IFRAO5_FLAGS(_id, _name, _parent, _shift, _flags)	\
	GATE_MTK_FLAGS(_id, _name, _parent, &ifrao5_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, _flags)

static const struct mtk_gate_regs ifrao6_cg_regs = {
	.set_ofs = 0xe0,
	.clr_ofs = 0xe4,
	.sta_ofs = 0xe8,
};

#define GATE_IFRAO6(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &ifrao6_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_setclr)

#define GATE_IFRAO6_FLAGS(_id, _name, _parent, _shift, _flags)	\
	GATE_MTK_FLAGS(_id, _name, _parent, &ifrao6_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, _flags)

static const struct mtk_gate ifrao_clks[] = {
	GATE_IFRAO2(CLK_IFRAO_THERM, "ifrao_therm", "axi_sel", 10),
	GATE_IFRAO2(CLK_IFRAO_DMA, "ifrao_dma", "axi_sel", 28),
	GATE_IFRAO3(CLK_IFRAO_TRNG, "ifrao_trng", "axi_sel", 9),
	GATE_IFRAO3(CLK_IFRAO_CPUM, "ifrao_cpum", "axi_sel", 11),
	GATE_IFRAO3(CLK_IFRAO_CCIF1_AP, "ifrao_ccif1_ap", "axi_sel", 12),
	GATE_IFRAO3(CLK_IFRAO_CCIF1_MD, "ifrao_ccif1_md", "axi_sel", 13),
	GATE_IFRAO3(CLK_IFRAO_CCIF_AP, "ifrao_ccif_ap", "axi_sel", 23),
	GATE_IFRAO3(CLK_IFRAO_DEBUGSYS, "ifrao_debugsys", "axi_sel", 24),
	GATE_IFRAO3(CLK_IFRAO_CCIF_MD, "ifrao_ccif_md", "axi_sel", 26),
	/* crypto engine, used by the secure world */
	GATE_IFRAO3_FLAGS(CLK_IFRAO_SECORE, "ifrao_secore", "dxcc_sel", 27,
			  CLK_IS_CRITICAL),
	/* crypto engine, used by the secure world */
	GATE_IFRAO3_FLAGS(CLK_IFRAO_DXCC_AO, "ifrao_dxcc_ao", "dxcc_sel", 28,
			  CLK_IS_CRITICAL),
	GATE_IFRAO3(CLK_IFRAO_DBG_TRACE, "ifrao_dbg_trace", "axi_sel", 29),
	GATE_IFRAO4(CLK_IFRAO_CLDMABCLK, "ifrao_cldmabclk", "axi_sel", 3),
	GATE_IFRAO4(CLK_IFRAO_CQ_DMA, "ifrao_cq_dma", "axi_sel", 27),
	GATE_IFRAO5(CLK_IFRAO_CCIF5_AP, "ifrao_ccif5_ap", "axi_sel", 9),
	GATE_IFRAO5(CLK_IFRAO_CCIF5_MD, "ifrao_ccif5_md", "axi_sel", 10),
	GATE_IFRAO5(CLK_IFRAO_CCIF2_AP, "ifrao_ccif2_ap", "axi_sel", 16),
	GATE_IFRAO5(CLK_IFRAO_CCIF2_MD, "ifrao_ccif2_md", "axi_sel", 17),
	GATE_IFRAO5(CLK_IFRAO_CCIF3_AP, "ifrao_ccif3_ap", "axi_sel", 18),
	GATE_IFRAO5(CLK_IFRAO_CCIF3_MD, "ifrao_ccif3_md", "axi_sel", 19),
	GATE_IFRAO5(CLK_IFRAO_FBIST2FPC, "ifrao_fbist2fpc", "msdc_macro_sel",
		    24),
	/* device APC, used by the secure world */
	GATE_IFRAO5_FLAGS(CLK_IFRAO_DAPC_SYNC, "ifrao_dapc_sync", "axi_sel", 25,
			  CLK_IS_CRITICAL),
	GATE_IFRAO5(CLK_IFRAO_DPMAIF_MAIN, "ifrao_dpmaif_main",
		    "dpmaif_main_sel", 26),
	GATE_IFRAO5(CLK_IFRAO_CCIF4_AP, "ifrao_ccif4_ap", "axi_sel", 28),
	GATE_IFRAO5(CLK_IFRAO_CCIF4_MD, "ifrao_ccif4_md", "axi_sel", 29),
	GATE_IFRAO6(CLK_IFRAO_DPMAIF_26M, "ifrao_dpmaif_26m", "clk26m", 17),
	/* memory subsystem */
	GATE_IFRAO6_FLAGS(CLK_IFRAO_RG_HF_FMEM_SUB_CK,
			  "ifrao_rg_hf_fmem_sub_ck", "mem_sub_sel", 29, CLK_IS_CRITICAL),
};

static u16 infra_ao_rst_ofs[] = {
	INFRA_RST0_SET_OFFSET,
	INFRA_RST4_SET_OFFSET,
};

static u16 infra_ao_idx_map[] = {
	[MT6983_INFRA_RST0_THERM_CTRL_SWRST] = 0 * RST_NR_PER_BANK + 0,
	[MT6983_INFRA_RST4_THERM_CTRL_MCU_SWRST] = 1 * RST_NR_PER_BANK + 12,
};

static const struct mtk_clk_rst_desc infra_ao_rst_desc = {
	.version = MTK_RST_SET_CLR,
	.rst_bank_ofs = infra_ao_rst_ofs,
	.rst_bank_nr = ARRAY_SIZE(infra_ao_rst_ofs),
	.rst_idx_map = infra_ao_idx_map,
	.rst_idx_map_nr = ARRAY_SIZE(infra_ao_idx_map),
};

static const struct mtk_clk_desc ifrao_desc = {
	.clks = ifrao_clks,
	.num_clks = ARRAY_SIZE(ifrao_clks),
	.rst_desc = &infra_ao_rst_desc,
};

static const struct of_device_id of_match_clk_mt6983_infra_ao[] = {
	{ .compatible = "mediatek,mt6983-infracfg-ao", .data = &ifrao_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_infra_ao);

static struct platform_driver clk_mt6983_infra_ao_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-infra-ao",
		.of_match_table = of_match_clk_mt6983_infra_ao,
	},
};
module_platform_driver(clk_mt6983_infra_ao_drv);

MODULE_DESCRIPTION("MediaTek MT6983 infracfg_ao clocks driver");
MODULE_LICENSE("GPL");
