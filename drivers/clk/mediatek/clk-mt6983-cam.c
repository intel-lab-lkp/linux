// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020 MediaTek Inc.
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 */

#include <dt-bindings/clock/mediatek,mt6983-camsys.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs cam_cg_regs = {
	.sta_ofs = 0x0,
	.set_ofs = 0x4,
	.clr_ofs = 0x8,
};

#define GATE_CAM(_id, _name, _parent, _bit) \
	GATE_MTK(_id, _name, _parent, &cam_cg_regs, _bit, &mtk_clk_gate_ops_setclr)

static const struct mtk_gate cam_clks[] = {
	GATE_CAM(CLK_CAM_LARB13, "cam_larb13", "cam_sel", 0),
	GATE_CAM(CLK_CAM_MAIN, "cam_main", "cam_sel", 2),
	GATE_CAM(CLK_CAM_TG, "cam_tg", "camtm_sel", 7),
	GATE_CAM(CLK_CAM_SENINF, "cam_seninf", "cam_sel", 8),
	GATE_CAM(CLK_CAM_CAMSVA, "cam_camsva", "cam_sel", 9),
	GATE_CAM(CLK_CAM_CAMSV_TOP, "cam_camsv_top", "cam_sel", 19),
	GATE_CAM(CLK_CAM_CAMSV_CQ_A, "cam_camsv_cq_a", "cam_sel", 20),
	GATE_CAM(CLK_CAM_CAMSV_CQ_C, "cam_camsv_cq_c", "cam_sel", 22),
	GATE_CAM(CLK_CAM_ADL, "cam_adl", "cam_sel", 23),
	GATE_CAM(CLK_CAM_CAM2MM0_GALS, "cam_cam2mm0_gals", "cam_sel", 29),
	GATE_CAM(CLK_CAM_CAM2MM1_GALS, "cam_cam2mm1_gals", "cam_sel", 30),
	GATE_CAM(CLK_CAM_CAM2SYS_GALS, "cam_cam2sys_gals", "cam_sel", 31),
};

static const struct mtk_clk_desc cam_desc = {
	.clks = cam_clks,
	.num_clks = ARRAY_SIZE(cam_clks),
	.need_runtime_pm = true,
};

static const struct of_device_id of_match_clk_mt6983_cam[] = {
	{ .compatible = "mediatek,mt6983-camsys", .data = &cam_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_cam);

static struct platform_driver mt6983_cam_clk_driver = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-cam",
		.of_match_table = of_match_clk_mt6983_cam,
	},
};
module_platform_driver(mt6983_cam_clk_driver);

MODULE_DESCRIPTION("MediaTek MT6983 camera subsystem clocks");
MODULE_LICENSE("GPL");
