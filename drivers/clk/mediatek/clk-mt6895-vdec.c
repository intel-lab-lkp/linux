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

static const struct mtk_gate_regs vdec0_cg_regs = {
	.set_ofs = 0x0,
	.clr_ofs = 0x4,
	.sta_ofs = 0x0,
};

static const struct mtk_gate_regs vdec1_cg_regs = {
	.set_ofs = 0x190,
	.clr_ofs = 0x190,
	.sta_ofs = 0x190,
};

static const struct mtk_gate_regs vdec2_cg_regs = {
	.set_ofs = 0x200,
	.clr_ofs = 0x204,
	.sta_ofs = 0x200,
};

static const struct mtk_gate_regs vdec3_cg_regs = {
	.set_ofs = 0x8,
	.clr_ofs = 0xc,
	.sta_ofs = 0x8,
};

#define GATE_VDEC0(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &vdec0_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr_inv, CLK_OPS_PARENT_ENABLE)

#define GATE_VDEC1(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &vdec1_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_no_setclr_inv, CLK_OPS_PARENT_ENABLE)

#define GATE_VDEC2(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &vdec2_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr_inv, CLK_OPS_PARENT_ENABLE)

#define GATE_VDEC3(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &vdec3_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr_inv, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate vdec_soc_clks[] = {
	GATE_VDEC0(CLK_VDE1_VDEC_CKEN, "vde1_vdec_cken", "vdec_sel", 0),
	GATE_VDEC0(CLK_VDE1_VDEC_ACTIVE, "vde1_vdec_active", "vdec_sel", 4),
	GATE_VDEC0(CLK_VDE1_VDEC_CKEN_ENG, "vde1_vdec_cken_eng", "vdec_sel", 8),
	GATE_VDEC1(CLK_VDE1_MINI_MDP_CKEN_CFG_RG, "vde1_mini_mdp_cken",
		   "vdec_sel", 0),
	GATE_VDEC2(CLK_VDE1_LAT_CKEN, "vde1_lat_cken", "vdec_sel", 0),
	GATE_VDEC2(CLK_VDE1_LAT_ACTIVE, "vde1_lat_active", "vdec_sel", 4),
	GATE_VDEC2(CLK_VDE1_LAT_CKEN_ENG, "vde1_lat_cken_eng", "vdec_sel", 8),
	GATE_VDEC3(CLK_VDE1_LARB1_CKEN, "vde1_larb1_cken", "vdec_sel", 0),
};

static const struct mtk_gate vdec_clks[] = {
	GATE_VDEC0(CLK_VDE2_VDEC_CKEN, "vde2_vdec_cken", "vdec_sel", 0),
	GATE_VDEC0(CLK_VDE2_VDEC_ACTIVE, "vde2_vdec_active", "vdec_sel", 4),
	GATE_VDEC0(CLK_VDE2_VDEC_CKEN_ENG, "vde2_vdec_cken_eng", "vdec_sel", 8),
	GATE_VDEC2(CLK_VDE2_LAT_CKEN, "vde2_lat_cken", "vdec_sel", 0),
	GATE_VDEC2(CLK_VDE2_LAT_ACTIVE, "vde2_lat_active", "vdec_sel", 4),
	GATE_VDEC2(CLK_VDE2_LAT_CKEN_ENG, "vde2_lat_cken_eng", "vdec_sel", 8),
	GATE_VDEC3(CLK_VDE2_LARB1_CKEN, "vde2_larb1_cken", "vdec_sel", 0),
};

/*
 * SCPSYS needs the larb gate of each block to power VDE0 and VDE1 off, so
 * these controllers must not depend on those domains.
 */
static const struct mtk_clk_desc vdec_soc_desc = {
	.clks = vdec_soc_clks,
	.num_clks = ARRAY_SIZE(vdec_soc_clks),
};

static const struct mtk_clk_desc vdec_desc = {
	.clks = vdec_clks,
	.num_clks = ARRAY_SIZE(vdec_clks),
};

static const struct of_device_id of_match_clk_mt6895_vdec[] = {
	{ .compatible = "mediatek,mt6895-vdecsys-soc", .data = &vdec_soc_desc },
	{ .compatible = "mediatek,mt6895-vdecsys", .data = &vdec_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_vdec);

static struct platform_driver clk_mt6895_vdec_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-vdec",
		.of_match_table = of_match_clk_mt6895_vdec,
	},
};
module_platform_driver(clk_mt6895_vdec_drv);

MODULE_DESCRIPTION("MediaTek MT6895 vdecsys clocks driver");
MODULE_LICENSE("GPL");
