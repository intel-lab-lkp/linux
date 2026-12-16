// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020 MediaTek Inc.
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 */

#include <dt-bindings/clock/mediatek,mt6983-vencsys.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs venc_cg_regs = {
	.set_ofs = 0x4,
	.clr_ofs = 0x8,
	.sta_ofs = 0x0,
};

#define GATE_VENC(_id, _name, _shift)					\
	GATE_MTK(_id, _name, "venc_sel", &venc_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_setclr_inv)

static const struct mtk_gate venc0_clks[] = {
	GATE_VENC(CLK_VENC_LARB, "venc0_larb", 0),
	GATE_VENC(CLK_VENC_VENC, "venc0_venc", 4),
	GATE_VENC(CLK_VENC_JPGENC, "venc0_jpgenc", 8),
	GATE_VENC(CLK_VENC_JPGDEC, "venc0_jpgdec", 12),
	GATE_VENC(CLK_VENC_JPGDEC_C1, "venc0_jpgdec_c1", 16),
	GATE_VENC(CLK_VENC_GALS, "venc0_gals", 28),
	GATE_VENC(CLK_VENC_GALS_SRAM, "venc0_gals_sram", 31),
};

static const struct mtk_gate venc1_clks[] = {
	GATE_VENC(CLK_VENC_LARB, "venc1_larb", 0),
	GATE_VENC(CLK_VENC_VENC, "venc1_venc", 4),
	GATE_VENC(CLK_VENC_JPGENC, "venc1_jpgenc", 8),
	GATE_VENC(CLK_VENC_JPGDEC, "venc1_jpgdec", 12),
	GATE_VENC(CLK_VENC_JPGDEC_C1, "venc1_jpgdec_c1", 16),
	GATE_VENC(CLK_VENC_GALS, "venc1_gals", 28),
	GATE_VENC(CLK_VENC_GALS_SRAM, "venc1_gals_sram", 31),
};

static const struct mtk_clk_desc venc0_desc = {
	.clks = venc0_clks,
	.num_clks = ARRAY_SIZE(venc0_clks),
	.need_runtime_pm = true,
};

static const struct mtk_clk_desc venc1_desc = {
	.clks = venc1_clks,
	.num_clks = ARRAY_SIZE(venc1_clks),
	.need_runtime_pm = true,
};

static const struct of_device_id of_match_clk_mt6983_venc[] = {
	{ .compatible = "mediatek,mt6983-vencsys", .data = &venc0_desc },
	{ .compatible = "mediatek,mt6983-vencsys-c1", .data = &venc1_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_venc);

static struct platform_driver clk_mt6983_venc_driver = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-venc",
		.of_match_table = of_match_clk_mt6983_venc,
	},
};
module_platform_driver(clk_mt6983_venc_driver);

MODULE_DESCRIPTION("MediaTek MT6983 video encoder clocks");
MODULE_LICENSE("GPL");
