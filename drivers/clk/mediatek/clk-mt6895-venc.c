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

static const struct mtk_gate_regs venc_cg_regs = {
	.set_ofs = 0x4,
	.clr_ofs = 0x8,
	.sta_ofs = 0x0,
};

#define GATE_VENC(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &venc_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr_inv, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate venc_clks[] = {
	GATE_VENC(CLK_VEN1_CKE0_LARB, "ven1_cke0_larb", "venc_sel", 0),
	GATE_VENC(CLK_VEN1_CKE1_VENC, "ven1_cke1_venc", "venc_sel", 4),
	GATE_VENC(CLK_VEN1_CKE2_JPGENC, "ven1_cke2_jpgenc", "venc_sel", 8),
	GATE_VENC(CLK_VEN1_CKE3_JPGDEC, "ven1_cke3_jpgdec", "venc_sel", 12),
	GATE_VENC(CLK_VEN1_CKE4_JPGDEC_C1, "ven1_cke4_jpgdec_c1",
		  "venc_sel", 16),
	GATE_VENC(CLK_VEN1_CKE5_GALS, "ven1_cke5_gals", "venc_sel", 28),
	GATE_VENC(CLK_VEN1_CKE6_GALS_SRAM, "ven1_cke6_gals_sram",
		  "venc_sel", 31),
};

static const struct mtk_gate venc_c1_clks[] = {
	GATE_VENC(CLK_VEN2_CKE0_LARB, "ven2_cke0_larb", "venc_sel", 0),
	GATE_VENC(CLK_VEN2_CKE1_VENC, "ven2_cke1_venc", "venc_sel", 4),
	GATE_VENC(CLK_VEN2_CKE2_JPGENC, "ven2_cke2_jpgenc", "venc_sel", 8),
	GATE_VENC(CLK_VEN2_CKE3_JPGDEC, "ven2_cke3_jpgdec", "venc_sel", 12),
	GATE_VENC(CLK_VEN2_CKE4_JPGDEC_C1, "ven2_cke4_jpgdec_c1",
		  "venc_sel", 16),
	GATE_VENC(CLK_VEN2_CKE5_GALS, "ven2_cke5_gals", "venc_sel", 28),
	GATE_VENC(CLK_VEN2_CKE6_GALS_SRAM, "ven2_cke6_gals_sram",
		  "venc_sel", 31),
};

static const struct mtk_clk_desc venc_desc = {
	.clks = venc_clks,
	.num_clks = ARRAY_SIZE(venc_clks),
	.need_runtime_pm = true,
};

static const struct mtk_clk_desc venc_c1_desc = {
	.clks = venc_c1_clks,
	.num_clks = ARRAY_SIZE(venc_c1_clks),
	.need_runtime_pm = true,
};

static const struct of_device_id of_match_clk_mt6895_venc[] = {
	{ .compatible = "mediatek,mt6895-vencsys", .data = &venc_desc },
	{ .compatible = "mediatek,mt6895-vencsys-c1", .data = &venc_c1_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_venc);

static struct platform_driver clk_mt6895_venc_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-venc",
		.of_match_table = of_match_clk_mt6895_venc,
	},
};
module_platform_driver(clk_mt6895_venc_drv);

MODULE_DESCRIPTION("MediaTek MT6895 vencsys clocks driver");
MODULE_LICENSE("GPL");
