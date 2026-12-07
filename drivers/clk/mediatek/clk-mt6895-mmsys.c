// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Ren-Ting Wang <ren-ting.wang@mediatek.com>
 * Copyright (c) 2026 Alexander Letuchiy <asalde.le1@gmail.com>
 */
#include <dt-bindings/clock/mediatek,mt6895-clock.h>

#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs mm0_cg_regs = {
	.set_ofs = 0x104,
	.clr_ofs = 0x108,
	.sta_ofs = 0x100,
};

static const struct mtk_gate_regs mm1_cg_regs = {
	.set_ofs = 0x114,
	.clr_ofs = 0x118,
	.sta_ofs = 0x110,
};

static const struct mtk_gate_regs mm2_cg_regs = {
	.set_ofs = 0x1a4,
	.clr_ofs = 0x1a8,
	.sta_ofs = 0x1a0,
};

#define GATE_MM0(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &mm0_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

#define GATE_MM1(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &mm1_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

#define GATE_MM2(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &mm2_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate mmsys0_clks[] = {
	GATE_MM0(CLK_MM0_DISP_MUTEX0, "mm0_disp_mutex0", "disp0_sel", 0),
	GATE_MM0(CLK_MM0_DISP_OVL0, "mm0_disp_ovl0", "disp0_sel", 1),
	GATE_MM0(CLK_MM0_DISP_MERGE0, "mm0_disp_merge0", "disp0_sel", 2),
	GATE_MM0(CLK_MM0_DISP_FAKE_ENG0, "mm0_disp_fake_eng0", "disp0_sel", 3),
	GATE_MM0(CLK_MM0_INLINEROT0, "mm0_inlinerot0", "disp0_sel", 4),
	GATE_MM0(CLK_MM0_DISP_WDMA0, "mm0_disp_wdma0", "disp0_sel", 5),
	GATE_MM0(CLK_MM0_DISP_FAKE_ENG1, "mm0_disp_fake_eng1", "disp0_sel", 6),
	GATE_MM0(CLK_MM0_DISP_DPI0, "mm0_disp_dpi0", "disp0_sel", 7),
	GATE_MM0(CLK_MM0_DISP_OVL0_2L_NW, "mm0_disp_ovl0_2l_nw",
		 "disp0_sel", 8),
	GATE_MM0(CLK_MM0_DISP_RDMA0, "mm0_disp_rdma0", "disp0_sel", 9),
	GATE_MM0(CLK_MM0_DISP_RDMA1, "mm0_disp_rdma1", "disp0_sel", 10),
	GATE_MM0(CLK_MM0_DISP_DLI_ASYNC0, "mm0_disp_dli_async0",
		 "disp0_sel", 11),
	GATE_MM0(CLK_MM0_DISP_DLI_ASYNC1, "mm0_disp_dli_async1",
		 "disp0_sel", 12),
	GATE_MM0(CLK_MM0_DISP_DLI_ASYNC2, "mm0_disp_dli_async2",
		 "disp0_sel", 13),
	GATE_MM0(CLK_MM0_DISP_DLO_ASYNC0, "mm0_disp_dlo_async0",
		 "disp0_sel", 14),
	GATE_MM0(CLK_MM0_DISP_DLO_ASYNC1, "mm0_disp_dlo_async1",
		 "disp0_sel", 15),
	GATE_MM0(CLK_MM0_DISP_DLO_ASYNC2, "mm0_disp_dlo_async2",
		 "disp0_sel", 16),
	GATE_MM0(CLK_MM0_DISP_RSZ0, "mm0_disp_rsz0", "disp0_sel", 17),
	GATE_MM0(CLK_MM0_DISP_COLOR0, "mm0_disp_color0", "disp0_sel", 18),
	GATE_MM0(CLK_MM0_DISP_CCORR0, "mm0_disp_ccorr0", "disp0_sel", 19),
	GATE_MM0(CLK_MM0_DISP_CCORR1, "mm0_disp_ccorr1", "disp0_sel", 20),
	GATE_MM0(CLK_MM0_DISP_AAL0, "mm0_disp_aal0", "disp0_sel", 21),
	GATE_MM0(CLK_MM0_DISP_GAMMA0, "mm0_disp_gamma0", "disp0_sel", 22),
	GATE_MM0(CLK_MM0_DISP_POSTMASK0, "mm0_disp_postmask0", "disp0_sel", 23),
	GATE_MM0(CLK_MM0_DISP_DITHER0, "mm0_disp_dither0", "disp0_sel", 24),
	GATE_MM0(CLK_MM0_DISP_CM0, "mm0_disp_cm0", "disp0_sel", 25),
	GATE_MM0(CLK_MM0_DISP_SPR0, "mm0_disp_spr0", "disp0_sel", 26),
	GATE_MM0(CLK_MM0_DISP_DSC_WRAP0, "mm0_disp_dsc_wrap0", "disp0_sel", 27),
	GATE_MM0(CLK_MM0_FMM_DISP_DSI0, "mm0_fmm_clk0", "disp0_sel", 29),
	GATE_MM0(CLK_MM0_DISP_UFBC_WDMA0, "mm0_disp_ufbc_wdma0",
		 "disp0_sel", 30),
	GATE_MM0(CLK_MM0_DISP_WDMA1, "mm0_disp_wdma1", "disp0_sel", 31),
	GATE_MM1(CLK_MM0_FMM_DISP_DP_INTF0, "mm0_fmm_dp_clk", "disp0_sel", 0),
	GATE_MM1(CLK_MM0_APB_BUS, "mm0_apb_bus", "disp0_sel", 1),
	GATE_MM1(CLK_MM0_DISP_TDSHP0, "mm0_disp_tdshp0", "disp0_sel", 2),
	GATE_MM1(CLK_MM0_DISP_C3D0, "mm0_disp_c3d0", "disp0_sel", 3),
	GATE_MM1(CLK_MM0_DISP_Y2R0, "mm0_disp_y2r0", "disp0_sel", 4),
	GATE_MM1(CLK_MM0_MDP_AAL0, "mm0_mdp_aal0", "disp0_sel", 5),
	GATE_MM1(CLK_MM0_DISP_CHIST0, "mm0_disp_chist0", "disp0_sel", 6),
	GATE_MM1(CLK_MM0_DISP_CHIST1, "mm0_disp_chist1", "disp0_sel", 7),
	GATE_MM1(CLK_MM0_DISP_OVL0_2L, "mm0_disp_ovl0_2l", "disp0_sel", 8),
	GATE_MM1(CLK_MM0_DISP_DLI_ASYNC3, "mm0_disp_dli_async3",
		 "disp0_sel", 9),
	GATE_MM1(CLK_MM0_DISP_DLO_ASYNC3, "mm0_disp_dlo_async3",
		 "disp0_sel", 10),
	GATE_MM1(CLK_MM0_DISP_OVL1_2L, "mm0_disp_ovl1_2l", "disp0_sel", 12),
	GATE_MM1(CLK_MM0_DISP_OVL1_2L_NW, "mm0_disp_ovl1_2l_nw",
		 "disp0_sel", 16),
	GATE_MM1(CLK_MM0_SMI_COMMON, "mm0_smi_common", "disp0_sel", 20),
	GATE_MM2(CLK_MM0_DISP_DSI, "mm0_clk", "disp0_sel", 0),
	GATE_MM2(CLK_MM0_DISP_DP_INTF0, "mm0_dp_clk", "disp0_sel", 1),
	GATE_MM2(CLK_MM0_SIG_EMI, "mm0_sig_emi", "disp0_sel", 11),
};

static const struct mtk_gate mmsys1_clks[] = {
	GATE_MM0(CLK_MM1_DISP_MUTEX0, "mm1_disp_mutex0", "disp1_sel", 0),
	GATE_MM0(CLK_MM1_DISP_OVL0, "mm1_disp_ovl0", "disp1_sel", 1),
	GATE_MM0(CLK_MM1_DISP_MERGE0, "mm1_disp_merge0", "disp1_sel", 2),
	GATE_MM0(CLK_MM1_DISP_FAKE_ENG0, "mm1_disp_fake_eng0", "disp1_sel", 3),
	GATE_MM0(CLK_MM1_INLINEROT0, "mm1_inlinerot0", "disp1_sel", 4),
	GATE_MM0(CLK_MM1_DISP_WDMA0, "mm1_disp_wdma0", "disp1_sel", 5),
	GATE_MM0(CLK_MM1_DISP_FAKE_ENG1, "mm1_disp_fake_eng1", "disp1_sel", 6),
	GATE_MM0(CLK_MM1_DISP_DPI0, "mm1_disp_dpi0", "disp1_sel", 7),
	GATE_MM0(CLK_MM1_DISP_OVL0_2L_NW, "mm1_disp_ovl0_2l_nw",
		 "disp1_sel", 8),
	GATE_MM0(CLK_MM1_DISP_RDMA0, "mm1_disp_rdma0", "disp1_sel", 9),
	GATE_MM0(CLK_MM1_DISP_RDMA1, "mm1_disp_rdma1", "disp1_sel", 10),
	GATE_MM0(CLK_MM1_DISP_DLI_ASYNC0, "mm1_disp_dli_async0",
		 "disp1_sel", 11),
	GATE_MM0(CLK_MM1_DISP_DLI_ASYNC1, "mm1_disp_dli_async1",
		 "disp1_sel", 12),
	GATE_MM0(CLK_MM1_DISP_DLI_ASYNC2, "mm1_disp_dli_async2",
		 "disp1_sel", 13),
	GATE_MM0(CLK_MM1_DISP_DLO_ASYNC0, "mm1_disp_dlo_async0",
		 "disp1_sel", 14),
	GATE_MM0(CLK_MM1_DISP_DLO_ASYNC1, "mm1_disp_dlo_async1",
		 "disp1_sel", 15),
	GATE_MM0(CLK_MM1_DISP_DLO_ASYNC2, "mm1_disp_dlo_async2",
		 "disp1_sel", 16),
	GATE_MM0(CLK_MM1_DISP_RSZ0, "mm1_disp_rsz0", "disp1_sel", 17),
	GATE_MM0(CLK_MM1_DISP_COLOR0, "mm1_disp_color0", "disp1_sel", 18),
	GATE_MM0(CLK_MM1_DISP_CCORR0, "mm1_disp_ccorr0", "disp1_sel", 19),
	GATE_MM0(CLK_MM1_DISP_CCORR1, "mm1_disp_ccorr1", "disp1_sel", 20),
	GATE_MM0(CLK_MM1_DISP_AAL0, "mm1_disp_aal0", "disp1_sel", 21),
	GATE_MM0(CLK_MM1_DISP_GAMMA0, "mm1_disp_gamma0", "disp1_sel", 22),
	GATE_MM0(CLK_MM1_DISP_POSTMASK0, "mm1_disp_postmask0", "disp1_sel", 23),
	GATE_MM0(CLK_MM1_DISP_DITHER0, "mm1_disp_dither0", "disp1_sel", 24),
	GATE_MM0(CLK_MM1_DISP_CM0, "mm1_disp_cm0", "disp1_sel", 25),
	GATE_MM0(CLK_MM1_DISP_SPR0, "mm1_disp_spr0", "disp1_sel", 26),
	GATE_MM0(CLK_MM1_DISP_DSC_WRAP0, "mm1_disp_dsc_wrap0", "disp1_sel", 27),
	GATE_MM0(CLK_MM1_FMM_DISP_DSI0, "mm1_fmm_clk0", "disp1_sel", 29),
	GATE_MM0(CLK_MM1_DISP_UFBC_WDMA0, "mm1_disp_ufbc_wdma0",
		 "disp1_sel", 30),
	GATE_MM0(CLK_MM1_DISP_WDMA1, "mm1_disp_wdma1", "disp1_sel", 31),
	GATE_MM1(CLK_MM1_FMM_DISP_DP_INTF0, "mm1_fmm_dp_clk", "disp1_sel", 0),
	GATE_MM1(CLK_MM1_APB_BUS, "mm1_apb_bus", "disp1_sel", 1),
	GATE_MM1(CLK_MM1_DISP_TDSHP0, "mm1_disp_tdshp0", "disp1_sel", 2),
	GATE_MM1(CLK_MM1_DISP_C3D0, "mm1_disp_c3d0", "disp1_sel", 3),
	GATE_MM1(CLK_MM1_DISP_Y2R0, "mm1_disp_y2r0", "disp1_sel", 4),
	GATE_MM1(CLK_MM1_MDP_AAL0, "mm1_mdp_aal0", "disp1_sel", 5),
	GATE_MM1(CLK_MM1_DISP_CHIST0, "mm1_disp_chist0", "disp1_sel", 6),
	GATE_MM1(CLK_MM1_DISP_CHIST1, "mm1_disp_chist1", "disp1_sel", 7),
	GATE_MM1(CLK_MM1_DISP_OVL0_2L, "mm1_disp_ovl0_2l", "disp1_sel", 8),
	GATE_MM1(CLK_MM1_DISP_DLI_ASYNC3, "mm1_disp_dli_async3",
		 "disp1_sel", 9),
	GATE_MM1(CLK_MM1_DISP_DLO_ASYNC3, "mm1_disp_dlo_async3",
		 "disp1_sel", 10),
	GATE_MM1(CLK_MM1_DISP_OVL1_2L, "mm1_disp_ovl1_2l", "disp1_sel", 12),
	GATE_MM1(CLK_MM1_DISP_OVL1_2L_NW, "mm1_disp_ovl1_2l_nw",
		 "disp1_sel", 16),
	GATE_MM1(CLK_MM1_SMI_COMMON, "mm1_smi_common", "disp1_sel", 20),
	GATE_MM2(CLK_MM1_DISP_DSI, "mm1_clk", "disp1_sel", 0),
	GATE_MM2(CLK_MM1_DISP_DP_INTF0, "mm1_dp_clk", "disp1_sel", 1),
	GATE_MM2(CLK_MM1_SIG_EMI, "mm1_sig_emi", "disp1_sel", 11),
};

static const struct mtk_clk_desc mmsys0_desc = {
	.clks = mmsys0_clks,
	.num_clks = ARRAY_SIZE(mmsys0_clks),
};

static const struct mtk_clk_desc mmsys1_desc = {
	.clks = mmsys1_clks,
	.num_clks = ARRAY_SIZE(mmsys1_clks),
};

static const struct platform_device_id clk_mt6895_mmsys_id_table[] = {
	{ .name = "clk-mt6895-mmsys0",
	  .driver_data = (kernel_ulong_t)&mmsys0_desc },
	{ .name = "clk-mt6895-mmsys1",
	  .driver_data = (kernel_ulong_t)&mmsys1_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(platform, clk_mt6895_mmsys_id_table);

static struct platform_driver clk_mt6895_mmsys_drv = {
	.probe = mtk_clk_pdev_probe,
	.remove = mtk_clk_pdev_remove,
	.driver = {
		.name = "clk-mt6895-mmsys",
	},
	.id_table = clk_mt6895_mmsys_id_table,
};
module_platform_driver(clk_mt6895_mmsys_drv);

MODULE_DESCRIPTION("MediaTek MT6895 mmsys clocks driver");
MODULE_LICENSE("GPL");
