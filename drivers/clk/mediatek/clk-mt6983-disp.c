// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6983 display subsystem (DISPSYS0/DISPSYS1) clocks
 */

#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include <dt-bindings/clock/mediatek,mt6983-clk.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs disp_0_cg_regs = {
	.set_ofs = 0x104,
	.clr_ofs = 0x108,
	.sta_ofs = 0x100,
};

static const struct mtk_gate_regs disp_1_cg_regs = {
	.set_ofs = 0x114,
	.clr_ofs = 0x118,
	.sta_ofs = 0x110,
};

static const struct mtk_gate_regs disp_2_cg_regs = {
	.set_ofs = 0x1a4,
	.clr_ofs = 0x1a8,
	.sta_ofs = 0x1a0,
};

#define GATE_DISP(_bank, _id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &disp_##_bank##_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_setclr)

#define GATE_DISP_FLAGS(_bank, _id, _name, _parent, _shift, _flags)	\
	GATE_MTK_FLAGS(_id, _name, _parent, &disp_##_bank##_cg_regs,	\
		       _shift, &mtk_clk_gate_ops_setclr, _flags)

static const struct mtk_gate disp0_clks[] = {
	GATE_DISP(0, CLK_DISP0_DISP_MUTEX, "disp0_disp_mutex", "disp0_sel", 0),
	GATE_DISP(0, CLK_DISP0_DISP_OVL0, "disp0_disp_ovl0", "disp0_sel", 1),
	GATE_DISP(0, CLK_DISP0_DISP_MERGE0, "disp0_disp_merge0", "disp0_sel", 2),
	GATE_DISP(0, CLK_DISP0_DISP_FAKE_ENG0, "disp0_disp_fake_eng0", "disp0_sel", 3),
	GATE_DISP(0, CLK_DISP0_INLINEROT, "disp0_inlinerot", "disp0_sel", 4),
	GATE_DISP(0, CLK_DISP0_DISP_WDMA0, "disp0_disp_wdma0", "disp0_sel", 5),
	GATE_DISP(0, CLK_DISP0_DISP_FAKE_ENG1, "disp0_disp_fake_eng1", "disp0_sel", 6),
	GATE_DISP(0, CLK_DISP0_DISP_DPI0, "disp0_disp_dpi0", "disp0_sel", 7),
	GATE_DISP(0, CLK_DISP0_DISP_OVL0_2L_NWCG, "disp0_disp_ovl0_2l_nwcg", "disp0_sel", 8),
	GATE_DISP(0, CLK_DISP0_DISP_RDMA0, "disp0_disp_rdma0", "disp0_sel", 9),
	GATE_DISP(0, CLK_DISP0_DISP_RDMA1, "disp0_disp_rdma1", "disp0_sel", 10),
	GATE_DISP(0, CLK_DISP0_DISP_DLI_ASYNC0, "disp0_disp_dli_async0", "disp0_sel", 11),
	GATE_DISP(0, CLK_DISP0_DISP_DLI_ASYNC1, "disp0_disp_dli_async1", "disp0_sel", 12),
	GATE_DISP(0, CLK_DISP0_DISP_DLI_ASYNC2, "disp0_disp_dli_async2", "disp0_sel", 13),
	GATE_DISP(0, CLK_DISP0_DISP_DLO_ASYNC0, "disp0_disp_dlo_async0", "disp0_sel", 14),
	GATE_DISP(0, CLK_DISP0_DISP_DLO_ASYNC1, "disp0_disp_dlo_async1", "disp0_sel", 15),
	GATE_DISP(0, CLK_DISP0_DISP_DLO_ASYNC2, "disp0_disp_dlo_async2", "disp0_sel", 16),
	GATE_DISP(0, CLK_DISP0_DISP_RSZ0, "disp0_disp_rsz0", "disp0_sel", 17),
	GATE_DISP(0, CLK_DISP0_DISP_COLOR0, "disp0_disp_color0", "disp0_sel", 18),
	GATE_DISP(0, CLK_DISP0_DISP_CCORR0, "disp0_disp_ccorr0", "disp0_sel", 19),
	GATE_DISP(0, CLK_DISP0_DISP_CCORR1, "disp0_disp_ccorr1", "disp0_sel", 20),
	GATE_DISP(0, CLK_DISP0_DISP_AAL0, "disp0_disp_aal0", "disp0_sel", 21),
	GATE_DISP(0, CLK_DISP0_DISP_GAMMA0, "disp0_disp_gamma0", "disp0_sel", 22),
	GATE_DISP(0, CLK_DISP0_DISP_POSTMASK0, "disp0_disp_postmask0", "disp0_sel", 23),
	GATE_DISP(0, CLK_DISP0_DISP_DITHER0, "disp0_disp_dither0", "disp0_sel", 24),
	GATE_DISP(0, CLK_DISP0_DISP_CM0, "disp0_disp_cm0", "disp0_sel", 25),
	GATE_DISP(0, CLK_DISP0_DISP_SPR0, "disp0_disp_spr0", "disp0_sel", 26),
	GATE_DISP(0, CLK_DISP0_DISP_DSC_WRAP0, "disp0_disp_dsc_wrap0", "disp0_sel", 27),
	GATE_DISP(0, CLK_DISP0_DISP_DSI0, "disp0_disp_dsi0", "disp0_sel", 29),
	GATE_DISP(0, CLK_DISP0_DISP_UFBC_WDMA0, "disp0_disp_ufbc_wdma0", "disp0_sel", 30),
	GATE_DISP(0, CLK_DISP0_DISP_WDMA1, "disp0_disp_wdma1", "disp0_sel", 31),
	GATE_DISP(1, CLK_DISP0_DISP_DP_INTF0, "disp0_disp_dp_intf0", "disp0_sel", 0),
	GATE_DISP_FLAGS(1, CLK_DISP0_APB_BUS, "disp0_apb_bus", "disp0_sel", 1, CLK_IS_CRITICAL),
	GATE_DISP(1, CLK_DISP0_DISP_TDSHP0, "disp0_disp_tdshp0", "disp0_sel", 2),
	GATE_DISP(1, CLK_DISP0_DISP_C3D0, "disp0_disp_c3d0", "disp0_sel", 3),
	GATE_DISP(1, CLK_DISP0_DISP_Y2R0, "disp0_disp_y2r0", "disp0_sel", 4),
	GATE_DISP(1, CLK_DISP0_DISP_MDP_AAL0, "disp0_disp_mdp_aal0", "disp0_sel", 5),
	GATE_DISP(1, CLK_DISP0_DISP_CHIST0, "disp0_disp_chist0", "disp0_sel", 6),
	GATE_DISP(1, CLK_DISP0_DISP_CHIST1, "disp0_disp_chist1", "disp0_sel", 7),
	GATE_DISP(1, CLK_DISP0_DISP_OVL0_2L, "disp0_disp_ovl0_2l", "disp0_sel", 8),
	GATE_DISP(1, CLK_DISP0_DISP_DLI_ASYNC3, "disp0_disp_dli_async3", "disp0_sel", 9),
	GATE_DISP(1, CLK_DISP0_DISP_DLO_ASYNC3, "disp0_disp_dlo_async3", "disp0_sel", 10),
	GATE_DISP(1, CLK_DISP0_DISP_OVL1_2L, "disp0_disp_ovl1_2l", "disp0_sel", 12),
	GATE_DISP(1, CLK_DISP0_DISP_OVL1_2L_NWCG, "disp0_disp_ovl1_2l_nwcg", "disp0_sel", 16),
	GATE_DISP_FLAGS(1, CLK_DISP0_SMI_SUB_COMM, "disp0_smi_sub_comm", "disp0_sel", 20,
			CLK_IS_CRITICAL),
	GATE_DISP(2, CLK_DISP0_DSI_CLK, "disp0_dsi_clk", "disp0_sel", 0),
	GATE_DISP(2, CLK_DISP0_DP_CLK, "disp0_dp_clk", "disp0_sel", 1),
	GATE_DISP(2, CLK_DISP0_26M_CLK, "disp0_26m_clk", "disp0_sel", 11),
};

static const struct mtk_gate disp1_clks[] = {
	GATE_DISP(0, CLK_DISP1_DISP_MUTEX, "disp1_disp_mutex", "disp1_sel", 0),
	GATE_DISP(0, CLK_DISP1_DISP_OVL0, "disp1_disp_ovl0", "disp1_sel", 1),
	GATE_DISP(0, CLK_DISP1_DISP_MERGE0, "disp1_disp_merge0", "disp1_sel", 2),
	GATE_DISP(0, CLK_DISP1_DISP_FAKE_ENG0, "disp1_disp_fake_eng0", "disp1_sel", 3),
	GATE_DISP(0, CLK_DISP1_INLINEROT, "disp1_inlinerot", "disp1_sel", 4),
	GATE_DISP(0, CLK_DISP1_DISP_WDMA0, "disp1_disp_wdma0", "disp1_sel", 5),
	GATE_DISP(0, CLK_DISP1_DISP_FAKE_ENG1, "disp1_disp_fake_eng1", "disp1_sel", 6),
	GATE_DISP(0, CLK_DISP1_DISP_DPI0, "disp1_disp_dpi0", "disp1_sel", 7),
	GATE_DISP(0, CLK_DISP1_DISP_OVL0_2L_NWCG, "disp1_disp_ovl0_2l_nwcg", "disp1_sel", 8),
	GATE_DISP(0, CLK_DISP1_DISP_RDMA0, "disp1_disp_rdma0", "disp1_sel", 9),
	GATE_DISP(0, CLK_DISP1_DISP_RDMA1, "disp1_disp_rdma1", "disp1_sel", 10),
	GATE_DISP(0, CLK_DISP1_DISP_DLI_ASYNC0, "disp1_disp_dli_async0", "disp1_sel", 11),
	GATE_DISP(0, CLK_DISP1_DISP_DLI_ASYNC1, "disp1_disp_dli_async1", "disp1_sel", 12),
	GATE_DISP(0, CLK_DISP1_DISP_DLI_ASYNC2, "disp1_disp_dli_async2", "disp1_sel", 13),
	GATE_DISP(0, CLK_DISP1_DISP_DLO_ASYNC0, "disp1_disp_dlo_async0", "disp1_sel", 14),
	GATE_DISP(0, CLK_DISP1_DISP_DLO_ASYNC1, "disp1_disp_dlo_async1", "disp1_sel", 15),
	GATE_DISP(0, CLK_DISP1_DISP_DLO_ASYNC2, "disp1_disp_dlo_async2", "disp1_sel", 16),
	GATE_DISP(0, CLK_DISP1_DISP_RSZ0, "disp1_disp_rsz0", "disp1_sel", 17),
	GATE_DISP(0, CLK_DISP1_DISP_COLOR0, "disp1_disp_color0", "disp1_sel", 18),
	GATE_DISP(0, CLK_DISP1_DISP_CCORR0, "disp1_disp_ccorr0", "disp1_sel", 19),
	GATE_DISP(0, CLK_DISP1_DISP_CCORR1, "disp1_disp_ccorr1", "disp1_sel", 20),
	GATE_DISP(0, CLK_DISP1_DISP_AAL0, "disp1_disp_aal0", "disp1_sel", 21),
	GATE_DISP(0, CLK_DISP1_DISP_GAMMA0, "disp1_disp_gamma0", "disp1_sel", 22),
	GATE_DISP(0, CLK_DISP1_DISP_POSTMASK0, "disp1_disp_postmask0", "disp1_sel", 23),
	GATE_DISP(0, CLK_DISP1_DISP_DITHER0, "disp1_disp_dither0", "disp1_sel", 24),
	GATE_DISP(0, CLK_DISP1_DISP_CM0, "disp1_disp_cm0", "disp1_sel", 25),
	GATE_DISP(0, CLK_DISP1_DISP_SPR0, "disp1_disp_spr0", "disp1_sel", 26),
	GATE_DISP(0, CLK_DISP1_DISP_DSC_WRAP0, "disp1_disp_dsc_wrap0", "disp1_sel", 27),
	GATE_DISP(0, CLK_DISP1_DISP_DSI0, "disp1_disp_dsi0", "disp1_sel", 29),
	GATE_DISP(0, CLK_DISP1_DISP_UFBC_WDMA0, "disp1_disp_ufbc_wdma0", "disp1_sel", 30),
	GATE_DISP(0, CLK_DISP1_DISP_WDMA1, "disp1_disp_wdma1", "disp1_sel", 31),
	GATE_DISP(1, CLK_DISP1_DISP_DP_INTF0, "disp1_disp_dp_intf0", "disp1_sel", 0),
	GATE_DISP_FLAGS(1, CLK_DISP1_APB_BUS, "disp1_apb_bus", "disp1_sel", 1, CLK_IS_CRITICAL),
	GATE_DISP(1, CLK_DISP1_DISP_TDSHP0, "disp1_disp_tdshp0", "disp1_sel", 2),
	GATE_DISP(1, CLK_DISP1_DISP_C3D0, "disp1_disp_c3d0", "disp1_sel", 3),
	GATE_DISP(1, CLK_DISP1_DISP_Y2R0, "disp1_disp_y2r0", "disp1_sel", 4),
	GATE_DISP(1, CLK_DISP1_DISP_MDP_AAL0, "disp1_disp_mdp_aal0", "disp1_sel", 5),
	GATE_DISP(1, CLK_DISP1_DISP_CHIST0, "disp1_disp_chist0", "disp1_sel", 6),
	GATE_DISP(1, CLK_DISP1_DISP_CHIST1, "disp1_disp_chist1", "disp1_sel", 7),
	GATE_DISP(1, CLK_DISP1_DISP_OVL0_2L, "disp1_disp_ovl0_2l", "disp1_sel", 8),
	GATE_DISP(1, CLK_DISP1_DISP_DLI_ASYNC3, "disp1_disp_dli_async3", "disp1_sel", 9),
	GATE_DISP(1, CLK_DISP1_DISP_DLO_ASYNC3, "disp1_disp_dlo_async3", "disp1_sel", 10),
	GATE_DISP(1, CLK_DISP1_DISP_OVL1_2L, "disp1_disp_ovl1_2l", "disp1_sel", 12),
	GATE_DISP(1, CLK_DISP1_DISP_OVL1_2L_NWCG, "disp1_disp_ovl1_2l_nwcg", "disp1_sel", 16),
	GATE_DISP_FLAGS(1, CLK_DISP1_SMI_SUB_COMM, "disp1_smi_sub_comm", "disp1_sel", 20,
			CLK_IS_CRITICAL),
	GATE_DISP(2, CLK_DISP1_DSI_CLK, "disp1_dsi_clk", "disp1_sel", 0),
	GATE_DISP(2, CLK_DISP1_DP_CLK, "disp1_dp_clk", "disp1_sel", 1),
	GATE_DISP(2, CLK_DISP1_26M_CLK, "disp1_26m_clk", "disp1_sel", 11),
};

static const struct mtk_clk_desc disp0_desc = {
	.clks = disp0_clks,
	.num_clks = ARRAY_SIZE(disp0_clks),
};

static const struct mtk_clk_desc disp1_desc = {
	.clks = disp1_clks,
	.num_clks = ARRAY_SIZE(disp1_clks),
};

static const struct platform_device_id clk_mt6983_disp_id_table[] = {
	{ .name = "clk-mt6983-disp0", .driver_data = (kernel_ulong_t)&disp0_desc },
	{ .name = "clk-mt6983-disp1", .driver_data = (kernel_ulong_t)&disp1_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(platform, clk_mt6983_disp_id_table);

static struct platform_driver clk_mt6983_disp_drv = {
	.probe = mtk_clk_pdev_probe,
	.remove = mtk_clk_pdev_remove,
	.driver = {
		.name = "clk-mt6983-disp",
	},
	.id_table = clk_mt6983_disp_id_table,
};
module_platform_driver(clk_mt6983_disp_drv);

MODULE_DESCRIPTION("MediaTek MT6983 display subsystem clocks driver");
MODULE_LICENSE("GPL");
