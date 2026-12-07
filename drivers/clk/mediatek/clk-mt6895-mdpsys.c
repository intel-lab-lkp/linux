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

static const struct mtk_gate_regs mdp_cg_regs = {
	.set_ofs = 0x104,
	.clr_ofs = 0x108,
	.sta_ofs = 0x100,
};

#define GATE_MDP(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &mdp_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate mdp0_clks[] = {
	GATE_MDP(CLK_MDP_MUTEX0, "mdp_mutex0", "mdp0_sel", 0),
	GATE_MDP(CLK_MDP_APB_BUS, "mdp_apb_bus", "mdp0_sel", 1),
	GATE_MDP(CLK_MDP_SMI0, "mdp_smi0", "mdp0_sel", 2),
	GATE_MDP(CLK_MDP_RDMA0, "mdp_rdma0", "mdp0_sel", 3),
	GATE_MDP(CLK_MDP_FG0, "mdp_fg0", "mdp0_sel", 4),
	GATE_MDP(CLK_MDP_HDR0, "mdp_hdr0", "mdp0_sel", 5),
	GATE_MDP(CLK_MDP_AAL0, "mdp_aal0", "mdp0_sel", 6),
	GATE_MDP(CLK_MDP_RSZ0, "mdp_rsz0", "mdp0_sel", 7),
	GATE_MDP(CLK_MDP_TDSHP0, "mdp_tdshp0", "mdp0_sel", 8),
	GATE_MDP(CLK_MDP_COLOR0, "mdp_color0", "mdp0_sel", 9),
	GATE_MDP(CLK_MDP_WROT0, "mdp_wrot0", "mdp0_sel", 10),
	GATE_MDP(CLK_MDP_FAKE_ENG0, "mdp_fake_eng0", "mdp0_sel", 11),
	GATE_MDP(CLK_MDP_DLI_ASYNC0, "mdp_dli_async0", "mdp0_sel", 12),
	GATE_MDP(CLK_MDP_DLI_ASYNC1, "mdp_dli_async1", "mdp0_sel", 13),
	GATE_MDP(CLK_MDP_RDMA1, "mdp_rdma1", "mdp0_sel", 15),
	GATE_MDP(CLK_MDP_FG1, "mdp_fg1", "mdp0_sel", 16),
	GATE_MDP(CLK_MDP_HDR1, "mdp_hdr1", "mdp0_sel", 17),
	GATE_MDP(CLK_MDP_AAL1, "mdp_aal1", "mdp0_sel", 18),
	GATE_MDP(CLK_MDP_RSZ1, "mdp_rsz1", "mdp0_sel", 19),
	GATE_MDP(CLK_MDP_TDSHP1, "mdp_tdshp1", "mdp0_sel", 20),
	GATE_MDP(CLK_MDP_COLOR1, "mdp_color1", "mdp0_sel", 21),
	GATE_MDP(CLK_MDP_WROT1, "mdp_wrot1", "mdp0_sel", 22),
	GATE_MDP(CLK_MDP_RSZ2, "mdp_rsz2", "mdp0_sel", 24),
	GATE_MDP(CLK_MDP_WROT2, "mdp_wrot2", "mdp0_sel", 25),
	GATE_MDP(CLK_MDP_DLO_ASYNC0, "mdp_dlo_async0", "mdp0_sel", 26),
	GATE_MDP(CLK_MDP_RSZ3, "mdp_rsz3", "mdp0_sel", 28),
	GATE_MDP(CLK_MDP_WROT3, "mdp_wrot3", "mdp0_sel", 29),
	GATE_MDP(CLK_MDP_DLO_ASYNC1, "mdp_dlo_async1", "mdp0_sel", 30),
	GATE_MDP(CLK_MDP_HRE_TOP_MDPSYS, "mdp_hre_mdpsys", "mdp0_sel", 31),
};

static const struct mtk_gate mdp1_clks[] = {
	GATE_MDP(CLK_MDP1_MDP_MUTEX0, "mdp1_mdp_mutex0", "mdp1_sel", 0),
	GATE_MDP(CLK_MDP1_APB_BUS, "mdp1_apb_bus", "mdp1_sel", 1),
	GATE_MDP(CLK_MDP1_SMI0, "mdp1_smi0", "mdp1_sel", 2),
	GATE_MDP(CLK_MDP1_MDP_RDMA0, "mdp1_mdp_rdma0", "mdp1_sel", 3),
	GATE_MDP(CLK_MDP1_MDP_FG0, "mdp1_mdp_fg0", "mdp1_sel", 4),
	GATE_MDP(CLK_MDP1_MDP_HDR0, "mdp1_mdp_hdr0", "mdp1_sel", 5),
	GATE_MDP(CLK_MDP1_MDP_AAL0, "mdp1_mdp_aal0", "mdp1_sel", 6),
	GATE_MDP(CLK_MDP1_MDP_RSZ0, "mdp1_mdp_rsz0", "mdp1_sel", 7),
	GATE_MDP(CLK_MDP1_MDP_TDSHP0, "mdp1_mdp_tdshp0", "mdp1_sel", 8),
	GATE_MDP(CLK_MDP1_MDP_COLOR0, "mdp1_mdp_color0", "mdp1_sel", 9),
	GATE_MDP(CLK_MDP1_MDP_WROT0, "mdp1_mdp_wrot0", "mdp1_sel", 10),
	GATE_MDP(CLK_MDP1_MDP_FAKE_ENG0, "mdp1_mdp_fake_eng0", "mdp1_sel", 11),
	GATE_MDP(CLK_MDP1_MDP_DLI_ASYNC0, "mdp1_mdp_dli_async0",
		 "mdp1_sel", 12),
	GATE_MDP(CLK_MDP1_MDP_DLI_ASYNC1, "mdp1_mdp_dli_async1",
		 "mdp1_sel", 13),
	GATE_MDP(CLK_MDP1_MDP_RDMA1, "mdp1_mdp_rdma1", "mdp1_sel", 15),
	GATE_MDP(CLK_MDP1_MDP_FG1, "mdp1_mdp_fg1", "mdp1_sel", 16),
	GATE_MDP(CLK_MDP1_MDP_HDR1, "mdp1_mdp_hdr1", "mdp1_sel", 17),
	GATE_MDP(CLK_MDP1_MDP_AAL1, "mdp1_mdp_aal1", "mdp1_sel", 18),
	GATE_MDP(CLK_MDP1_MDP_RSZ1, "mdp1_mdp_rsz1", "mdp1_sel", 19),
	GATE_MDP(CLK_MDP1_MDP_TDSHP1, "mdp1_mdp_tdshp1", "mdp1_sel", 20),
	GATE_MDP(CLK_MDP1_MDP_COLOR1, "mdp1_mdp_color1", "mdp1_sel", 21),
	GATE_MDP(CLK_MDP1_MDP_WROT1, "mdp1_mdp_wrot1", "mdp1_sel", 22),
	GATE_MDP(CLK_MDP1_MDP_RSZ2, "mdp1_mdp_rsz2", "mdp1_sel", 24),
	GATE_MDP(CLK_MDP1_MDP_WROT2, "mdp1_mdp_wrot2", "mdp1_sel", 25),
	GATE_MDP(CLK_MDP1_MDP_DLO_ASYNC0, "mdp1_mdp_dlo_async0",
		 "mdp1_sel", 26),
	GATE_MDP(CLK_MDP1_MDP_RSZ3, "mdp1_mdp_rsz3", "mdp1_sel", 28),
	GATE_MDP(CLK_MDP1_MDP_WROT3, "mdp1_mdp_wrot3", "mdp1_sel", 29),
	GATE_MDP(CLK_MDP1_MDP_DLO_ASYNC1, "mdp1_mdp_dlo_async1",
		 "mdp1_sel", 30),
	GATE_MDP(CLK_MDP1_HRE_TOP_MDPSYS, "mdp1_hre_mdpsys", "mdp1_sel", 31),
};

static const struct mtk_clk_desc mdp0_desc = {
	.clks = mdp0_clks,
	.num_clks = ARRAY_SIZE(mdp0_clks),
};

static const struct mtk_clk_desc mdp1_desc = {
	.clks = mdp1_clks,
	.num_clks = ARRAY_SIZE(mdp1_clks),
};

static const struct of_device_id of_match_clk_mt6895_mdpsys[] = {
	{ .compatible = "mediatek,mt6895-mdpsys0", .data = &mdp0_desc },
	{ .compatible = "mediatek,mt6895-mdpsys1", .data = &mdp1_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_mdpsys);

static struct platform_driver clk_mt6895_mdpsys_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-mdpsys",
		.of_match_table = of_match_clk_mt6895_mdpsys,
	},
};
module_platform_driver(clk_mt6895_mdpsys_drv);

MODULE_DESCRIPTION("MediaTek MT6895 mdpsys clocks driver");
MODULE_LICENSE("GPL");
