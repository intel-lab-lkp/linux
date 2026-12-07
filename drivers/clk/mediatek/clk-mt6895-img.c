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

static const struct mtk_gate_regs img_cg_regs = {
	.set_ofs = 0x4,
	.clr_ofs = 0x8,
	.sta_ofs = 0x0,
};

#define GATE_IMG(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &img_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate imgsys_main_clks[] = {
	GATE_IMG(CLK_IMG_LARB9, "img_larb9", "img1_sel", 0),
	GATE_IMG(CLK_IMG_TRAW0, "img_traw0", "img1_sel", 1),
	GATE_IMG(CLK_IMG_TRAW1, "img_traw1", "img1_sel", 2),
	GATE_IMG(CLK_IMG_VCORE_GALS, "img_vcore_gals", "img1_sel", 3),
	GATE_IMG(CLK_IMG_DIP0, "img_dip0", "img1_sel", 8),
	GATE_IMG(CLK_IMG_WPE0, "img_wpe0", "img1_sel", 9),
	GATE_IMG(CLK_IMG_IPE, "img_ipe", "img1_sel", 10),
	GATE_IMG(CLK_IMG_WPE1, "img_wpe1", "img1_sel", 12),
	GATE_IMG(CLK_IMG_WPE2, "img_wpe2", "img1_sel", 13),
	GATE_IMG(CLK_IMG_ADL_LARB, "img_adl_larb", "img1_sel", 14),
	GATE_IMG(CLK_IMG_ADL_TOP0, "img_adl_top0", "img1_sel", 15),
	GATE_IMG(CLK_IMG_ADL_TOP1, "img_adl_top1", "img1_sel", 16),
	GATE_IMG(CLK_IMG_GALS, "img_gals", "img1_sel", 31),
};

static const struct mtk_gate dip_top_dip1_clks[] = {
	GATE_IMG(CLK_DIP_TOP_DIP1_LARB10, "dip_dip1_larb10", "img1_sel", 0),
	GATE_IMG(CLK_DIP_TOP_DIP1_DIP_TOP, "dip_dip1_dip_top", "img1_sel", 1),
};

static const struct mtk_gate dip_nr_dip1_clks[] = {
	GATE_IMG(CLK_DIP_NR_DIP1_LARB15, "dip_nr_dip1_larb15", "img1_sel", 0),
	GATE_IMG(CLK_DIP_NR_DIP1_DIP_NR, "dip_nr_dip1_dip_nr", "img1_sel", 1),
};

static const struct mtk_gate wpe1_dip1_clks[] = {
	GATE_IMG(CLK_WPE1_DIP1_LARB11, "wpe1_dip1_larb11", "img1_sel", 0),
	GATE_IMG(CLK_WPE1_DIP1_WPE, "wpe1_dip1_wpe", "img1_sel", 1),
};

static const struct mtk_gate wpe2_dip1_clks[] = {
	GATE_IMG(CLK_WPE2_DIP1_LARB11, "wpe2_dip1_larb11", "img1_sel", 0),
	GATE_IMG(CLK_WPE2_DIP1_WPE, "wpe2_dip1_wpe", "img1_sel", 1),
};

static const struct mtk_gate wpe3_dip1_clks[] = {
	GATE_IMG(CLK_WPE3_DIP1_LARB11, "wpe3_dip1_larb11", "img1_sel", 0),
	GATE_IMG(CLK_WPE3_DIP1_WPE, "wpe3_dip1_wpe", "img1_sel", 1),
};

static const struct mtk_gate ipesys_clks[] = {
	GATE_IMG(CLK_IPE_DPE, "ipe_dpe", "ipe_sel", 0),
	GATE_IMG(CLK_IPE_FDVT, "ipe_fdvt", "ipe_sel", 1),
	GATE_IMG(CLK_IPE_ME, "ipe_me", "ipe_sel", 2),
	GATE_IMG(CLK_IPESYS_TOP, "ipesys_top", "ipe_sel", 3),
	GATE_IMG(CLK_IPE_SMI_LARB12, "ipe_smi_larb12", "ipe_sel", 4),
};

/*
 * SCPSYS needs the imgsys_main larb gates to power ISP_MAIN off, and its
 * dip, wpe and ipe gates to switch ISP_DIP1 and ISP_IPE, so this
 * controller must not depend on the ISP_MAIN domain.
 */
static const struct mtk_clk_desc imgsys_main_desc = {
	.clks = imgsys_main_clks,
	.num_clks = ARRAY_SIZE(imgsys_main_clks),
};

static const struct mtk_clk_desc dip_top_dip1_desc = {
	.clks = dip_top_dip1_clks,
	.num_clks = ARRAY_SIZE(dip_top_dip1_clks),
	.need_runtime_pm = true,
};

static const struct mtk_clk_desc dip_nr_dip1_desc = {
	.clks = dip_nr_dip1_clks,
	.num_clks = ARRAY_SIZE(dip_nr_dip1_clks),
	.need_runtime_pm = true,
};

static const struct mtk_clk_desc wpe1_dip1_desc = {
	.clks = wpe1_dip1_clks,
	.num_clks = ARRAY_SIZE(wpe1_dip1_clks),
	.need_runtime_pm = true,
};

static const struct mtk_clk_desc wpe2_dip1_desc = {
	.clks = wpe2_dip1_clks,
	.num_clks = ARRAY_SIZE(wpe2_dip1_clks),
	.need_runtime_pm = true,
};

static const struct mtk_clk_desc wpe3_dip1_desc = {
	.clks = wpe3_dip1_clks,
	.num_clks = ARRAY_SIZE(wpe3_dip1_clks),
	.need_runtime_pm = true,
};

static const struct mtk_clk_desc ipesys_desc = {
	.clks = ipesys_clks,
	.num_clks = ARRAY_SIZE(ipesys_clks),
	.need_runtime_pm = true,
};

static const struct of_device_id of_match_clk_mt6895_img[] = {
	{ .compatible = "mediatek,mt6895-imgsys-main",
	  .data = &imgsys_main_desc },
	{ .compatible = "mediatek,mt6895-dip-top-dip1",
	  .data = &dip_top_dip1_desc },
	{ .compatible = "mediatek,mt6895-dip-nr-dip1",
	  .data = &dip_nr_dip1_desc },
	{ .compatible = "mediatek,mt6895-wpe1-dip1", .data = &wpe1_dip1_desc },
	{ .compatible = "mediatek,mt6895-wpe2-dip1", .data = &wpe2_dip1_desc },
	{ .compatible = "mediatek,mt6895-wpe3-dip1", .data = &wpe3_dip1_desc },
	{ .compatible = "mediatek,mt6895-ipesys", .data = &ipesys_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_img);

static struct platform_driver clk_mt6895_img_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-img",
		.of_match_table = of_match_clk_mt6895_img,
	},
};
module_platform_driver(clk_mt6895_img_drv);

MODULE_DESCRIPTION("MediaTek MT6895 imgsys clocks driver");
MODULE_LICENSE("GPL");
