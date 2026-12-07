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

static const struct mtk_gate_regs imp_cg_regs = {
	.set_ofs = 0xe08,
	.clr_ofs = 0xe04,
	.sta_ofs = 0xe00,
};

/* The wrapper registers are only accessible while i2c_sel is running. */
#define GATE_IMP(_id, _name, _shift)					\
	GATE_MTK_FLAGS(_id, _name, "i2c_sel", &imp_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate impc_clks[] = {
	GATE_IMP(CLK_IMPC_I2C5, "impc_i2c5", 0),
	GATE_IMP(CLK_IMPC_I2C6, "impc_i2c6", 1),
};

static const struct mtk_gate imps_clks[] = {
	GATE_IMP(CLK_IMPS_I2C1, "imps_i2c1", 0),
	GATE_IMP(CLK_IMPS_I2C2, "imps_i2c2", 1),
	GATE_IMP(CLK_IMPS_I2C3, "imps_i2c3", 2),
	GATE_IMP(CLK_IMPS_I2C4, "imps_i2c4", 3),
	GATE_IMP(CLK_IMPS_I2C7, "imps_i2c7", 4),
	GATE_IMP(CLK_IMPS_I2C8, "imps_i2c8", 5),
	GATE_IMP(CLK_IMPS_I2C9, "imps_i2c9", 6),
};

static const struct mtk_gate impw_clks[] = {
	GATE_IMP(CLK_IMPW_I2C0, "impw_i2c0", 0),
};

static const struct mtk_clk_desc impc_desc = {
	.clks = impc_clks,
	.num_clks = ARRAY_SIZE(impc_clks),
};

static const struct mtk_clk_desc imps_desc = {
	.clks = imps_clks,
	.num_clks = ARRAY_SIZE(imps_clks),
};

static const struct mtk_clk_desc impw_desc = {
	.clks = impw_clks,
	.num_clks = ARRAY_SIZE(impw_clks),
};

static const struct of_device_id of_match_clk_mt6895_imp_iic_wrap[] = {
	{ .compatible = "mediatek,mt6895-imp-iic-wrap-c", .data = &impc_desc },
	{ .compatible = "mediatek,mt6895-imp-iic-wrap-s", .data = &imps_desc },
	{ .compatible = "mediatek,mt6895-imp-iic-wrap-w", .data = &impw_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_imp_iic_wrap);

static struct platform_driver clk_mt6895_imp_iic_wrap_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-imp_iic_wrap",
		.of_match_table = of_match_clk_mt6895_imp_iic_wrap,
	},
};
module_platform_driver(clk_mt6895_imp_iic_wrap_drv);

MODULE_DESCRIPTION("MediaTek MT6895 I2C wrapper clocks driver");
MODULE_LICENSE("GPL");
