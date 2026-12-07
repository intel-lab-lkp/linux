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

static const struct mtk_gate_regs cam_cg_regs = {
	.set_ofs = 0x4,
	.clr_ofs = 0x8,
	.sta_ofs = 0x0,
};

#define GATE_CAM(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &cam_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate camsys_main_clks[] = {
	GATE_CAM(CLK_CAM_MAIN_LARB13_CON, "cam_m_larb13_con", "cam_sel", 0),
	GATE_CAM(CLK_CAM_MAIN_LARB14_CON, "cam_m_larb14_con", "cam_sel", 1),
	GATE_CAM(CLK_CAM_MAIN_CAM_CON, "cam_m_cam_con", "cam_sel", 2),
	GATE_CAM(CLK_CAM_MAIN_CAM_SUBA_CON, "cam_m_cam_suba_con", "cam_sel", 3),
	GATE_CAM(CLK_CAM_MAIN_CAM_SUBB_CON, "cam_m_cam_subb_con", "cam_sel", 4),
	GATE_CAM(CLK_CAM_MAIN_CAM_SUBC_CON, "cam_m_cam_subc_con", "cam_sel", 5),
	GATE_CAM(CLK_CAM_MAIN_CAM_MRAW_CON, "cam_m_cam_mraw_con", "cam_sel", 6),
	GATE_CAM(CLK_CAM_MAIN_CAMTG_CON, "cam_m_camtg_con", "camtm_sel", 7),
	GATE_CAM(CLK_CAM_MAIN_SENINF_CON, "cam_m_seninf_con", "cam_sel", 8),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVA_CON, "cam_m_gcamsva_con", "cam_sel", 9),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVB_CON, "cam_m_gcamsvb_con", "cam_sel", 10),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVC_CON, "cam_m_gcamsvc_con", "cam_sel", 11),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVD_CON, "cam_m_gcamsvd_con", "cam_sel", 12),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVE_CON, "cam_m_gcamsve_con", "cam_sel", 13),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVF_CON, "cam_m_gcamsvf_con", "cam_sel", 14),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVG_CON, "cam_m_gcamsvg_con", "cam_sel", 15),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVH_CON, "cam_m_gcamsvh_con", "cam_sel", 16),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVI_CON, "cam_m_gcamsvi_con", "cam_sel", 17),
	GATE_CAM(CLK_CAM_MAIN_GCAMSVJ_CON, "cam_m_gcamsvj_con", "cam_sel", 18),
	GATE_CAM(CLK_CAM_MAIN_CAMSV_TOP_CON, "cam_m_camsv_con", "cam_sel", 19),
	GATE_CAM(CLK_CAM_MAIN_CAMSV_CQ_A_CON, "cam_m_camsv_cq_a_con",
		 "cam_sel", 20),
	GATE_CAM(CLK_CAM_MAIN_CAMSV_CQ_B_CON, "cam_m_camsv_cq_b_con",
		 "cam_sel", 21),
	GATE_CAM(CLK_CAM_MAIN_CAMSV_CQ_C_CON, "cam_m_camsv_cq_c_con",
		 "cam_sel", 22),
	GATE_CAM(CLK_CAM_MAIN_ADL_CON, "cam_m_adl_con", "cam_sel", 23),
	GATE_CAM(CLK_CAM_MAIN_ASG_CON, "cam_m_asg_con", "cam_sel", 24),
	GATE_CAM(CLK_CAM_MAIN_PDA0_CON, "cam_m_pda0_con", "cam_sel", 25),
	GATE_CAM(CLK_CAM_MAIN_PDA1_CON, "cam_m_pda1_con", "cam_sel", 26),
	GATE_CAM(CLK_CAM_MAIN_PDA2_CON, "cam_m_pda2_con", "cam_sel", 27),
	GATE_CAM(CLK_CAM_MAIN_FAKE_ENG_CON, "cam_m_fake_eng_con",
		 "cam_sel", 28),
	GATE_CAM(CLK_CAM_MAIN_CAM2MM0_GALS_CON, "cam_m_cam2mm0_gcon",
		 "cam_sel", 29),
	GATE_CAM(CLK_CAM_MAIN_CAM2MM1_GALS_CON, "cam_m_cam2mm1_gcon",
		 "cam_sel", 30),
	GATE_CAM(CLK_CAM_MAIN_CAM2SYS_GALS_CON, "cam_m_cam2sys_gcon",
		 "cam_sel", 31),
};

static const struct mtk_gate camsys_rawa_clks[] = {
	GATE_CAM(CLK_CAM_RA_LARBX, "cam_ra_larbx", "cam_sel", 0),
	GATE_CAM(CLK_CAM_RA_CAM, "cam_ra_cam", "cam_sel", 1),
	GATE_CAM(CLK_CAM_RA_CAMTG, "cam_ra_camtg", "camtm_sel", 2),
};

static const struct mtk_gate camsys_yuva_clks[] = {
	GATE_CAM(CLK_CAM_YA_LARBX, "cam_ya_larbx", "cam_sel", 0),
	GATE_CAM(CLK_CAM_YA_CAM, "cam_ya_cam", "cam_sel", 1),
	GATE_CAM(CLK_CAM_YA_CAMTG, "cam_ya_camtg", "camtm_sel", 2),
};

static const struct mtk_gate camsys_rawb_clks[] = {
	GATE_CAM(CLK_CAM_RB_LARBX, "cam_rb_larbx", "cam_sel", 0),
	GATE_CAM(CLK_CAM_RB_CAM, "cam_rb_cam", "cam_sel", 1),
	GATE_CAM(CLK_CAM_RB_CAMTG, "cam_rb_camtg", "camtm_sel", 2),
};

static const struct mtk_gate camsys_yuvb_clks[] = {
	GATE_CAM(CLK_CAM_YB_LARBX, "cam_yb_larbx", "cam_sel", 0),
	GATE_CAM(CLK_CAM_YB_CAM, "cam_yb_cam", "cam_sel", 1),
	GATE_CAM(CLK_CAM_YB_CAMTG, "cam_yb_camtg", "camtm_sel", 2),
};

static const struct mtk_gate camsys_rawc_clks[] = {
	GATE_CAM(CLK_CAM_RC_LARBX, "cam_rc_larbx", "cam_sel", 0),
	GATE_CAM(CLK_CAM_RC_CAM, "cam_rc_cam", "cam_sel", 1),
	GATE_CAM(CLK_CAM_RC_CAMTG, "cam_rc_camtg", "camtm_sel", 2),
};

static const struct mtk_gate camsys_yuvc_clks[] = {
	GATE_CAM(CLK_CAM_YC_LARBX, "cam_yc_larbx", "cam_sel", 0),
	GATE_CAM(CLK_CAM_YC_CAM, "cam_yc_cam", "cam_sel", 1),
	GATE_CAM(CLK_CAM_YC_CAMTG, "cam_yc_camtg", "camtm_sel", 2),
};

static const struct mtk_gate camsys_mraw_clks[] = {
	GATE_CAM(CLK_CAM_MR_LARBX, "cam_mr_larbx", "cam_sel", 0),
	GATE_CAM(CLK_CAM_MR_CAMTG, "cam_mr_camtg", "camtm_sel", 2),
	GATE_CAM(CLK_CAM_MR_MRAW0, "cam_mr_mraw0", "cam_sel", 3),
	GATE_CAM(CLK_CAM_MR_MRAW1, "cam_mr_mraw1", "cam_sel", 4),
	GATE_CAM(CLK_CAM_MR_MRAW2, "cam_mr_mraw2", "cam_sel", 5),
	GATE_CAM(CLK_CAM_MR_MRAW3, "cam_mr_mraw3", "cam_sel", 6),
	GATE_CAM(CLK_CAM_MR_PDA0, "cam_mr_pda0", "cam_sel", 7),
	GATE_CAM(CLK_CAM_MR_PDA1, "cam_mr_pda1", "cam_sel", 8),
};

/*
 * SCPSYS needs the larb, GALS and sub-block gates of camsys_main and the
 * larb gates of the raw, yuv and mraw blocks to switch the camera power
 * domains, so these controllers must not depend on those domains.
 */
static const struct mtk_clk_desc camsys_main_desc = {
	.clks = camsys_main_clks,
	.num_clks = ARRAY_SIZE(camsys_main_clks),
};

static const struct mtk_clk_desc camsys_rawa_desc = {
	.clks = camsys_rawa_clks,
	.num_clks = ARRAY_SIZE(camsys_rawa_clks),
};

static const struct mtk_clk_desc camsys_yuva_desc = {
	.clks = camsys_yuva_clks,
	.num_clks = ARRAY_SIZE(camsys_yuva_clks),
};

static const struct mtk_clk_desc camsys_rawb_desc = {
	.clks = camsys_rawb_clks,
	.num_clks = ARRAY_SIZE(camsys_rawb_clks),
};

static const struct mtk_clk_desc camsys_yuvb_desc = {
	.clks = camsys_yuvb_clks,
	.num_clks = ARRAY_SIZE(camsys_yuvb_clks),
};

static const struct mtk_clk_desc camsys_rawc_desc = {
	.clks = camsys_rawc_clks,
	.num_clks = ARRAY_SIZE(camsys_rawc_clks),
};

static const struct mtk_clk_desc camsys_yuvc_desc = {
	.clks = camsys_yuvc_clks,
	.num_clks = ARRAY_SIZE(camsys_yuvc_clks),
};

static const struct mtk_clk_desc camsys_mraw_desc = {
	.clks = camsys_mraw_clks,
	.num_clks = ARRAY_SIZE(camsys_mraw_clks),
};

static const struct of_device_id of_match_clk_mt6895_cam[] = {
	{ .compatible = "mediatek,mt6895-camsys-main",
	  .data = &camsys_main_desc },
	{ .compatible = "mediatek,mt6895-camsys-rawa",
	  .data = &camsys_rawa_desc },
	{ .compatible = "mediatek,mt6895-camsys-yuva",
	  .data = &camsys_yuva_desc },
	{ .compatible = "mediatek,mt6895-camsys-rawb",
	  .data = &camsys_rawb_desc },
	{ .compatible = "mediatek,mt6895-camsys-yuvb",
	  .data = &camsys_yuvb_desc },
	{ .compatible = "mediatek,mt6895-camsys-rawc",
	  .data = &camsys_rawc_desc },
	{ .compatible = "mediatek,mt6895-camsys-yuvc",
	  .data = &camsys_yuvc_desc },
	{ .compatible = "mediatek,mt6895-camsys-mraw",
	  .data = &camsys_mraw_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_cam);

static struct platform_driver clk_mt6895_cam_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-cam",
		.of_match_table = of_match_clk_mt6895_cam,
	},
};
module_platform_driver(clk_mt6895_cam_drv);

MODULE_DESCRIPTION("MediaTek MT6895 camsys clocks driver");
MODULE_LICENSE("GPL");
