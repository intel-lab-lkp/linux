// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 *
 * Register layout from the MediaTek MT6983 vendor clock driver.
 */

#include <dt-bindings/clock/mediatek,mt6983-clk.h>
#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs imp_cg_regs = {
	.set_ofs = 0xe08,
	.clr_ofs = 0xe04,
	.sta_ofs = 0xe00,
};

#define GATE_IMP(_id, _name, _parent, _shift)			\
	GATE_MTK_FLAGS(_id, _name, _parent, &imp_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate imp0_clks[] = {
	GATE_IMP(CLK_IMPC_I2C10, "imp_i2c10", "i2c_sel", 0),
	GATE_IMP(CLK_IMPC_I2C11, "imp_i2c11", "i2c_sel", 1),
	GATE_IMP(CLK_IMPC_I2C12, "imp_i2c12", "i2c_sel", 2),
	GATE_IMP(CLK_IMPC_I2C13, "imp_i2c13", "i2c_sel", 3),
};

static const struct mtk_clk_desc imp0_desc = {
	.clks = imp0_clks,
	.num_clks = ARRAY_SIZE(imp0_clks),
};

static const struct mtk_gate imp1_clks[] = {
	GATE_IMP(CLK_IMPS_I2C1, "imp_i2c1", "i2c_sel", 0),
	GATE_IMP(CLK_IMPS_I2C2, "imp_i2c2", "i2c_sel", 1),
	GATE_IMP(CLK_IMPS_I2C3, "imp_i2c3", "i2c_sel", 2),
	GATE_IMP(CLK_IMPS_I2C4, "imp_i2c4", "i2c_sel", 3),
	GATE_IMP(CLK_IMPS_I2C7, "imp_i2c7", "i2c_sel", 4),
	GATE_IMP(CLK_IMPS_I2C8, "imp_i2c8", "i2c_sel", 5),
	GATE_IMP(CLK_IMPS_I2C9, "imp_i2c9", "i2c_sel", 6),
};

static const struct mtk_clk_desc imp1_desc = {
	.clks = imp1_clks,
	.num_clks = ARRAY_SIZE(imp1_clks),
};

static const struct mtk_gate imp2_clks[] = {
	GATE_IMP(CLK_IMPW_I2C0, "imp_i2c0", "i2c_sel", 0),
	GATE_IMP(CLK_IMPW_I2C5, "imp_i2c5", "i2c_sel", 1),
	GATE_IMP(CLK_IMPW_I2C6, "imp_i2c6", "i2c_sel", 2),
};

static const struct mtk_clk_desc imp2_desc = {
	.clks = imp2_clks,
	.num_clks = ARRAY_SIZE(imp2_clks),
};

static const struct of_device_id of_match_clk_mt6983_imp_iic_wrap[] = {
	{ .compatible = "mediatek,mt6983-imp-iic-wrap-c", .data = &imp0_desc },
	{ .compatible = "mediatek,mt6983-imp-iic-wrap-s", .data = &imp1_desc },
	{ .compatible = "mediatek,mt6983-imp-iic-wrap-w", .data = &imp2_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_imp_iic_wrap);

static struct platform_driver clk_mt6983_imp_iic_wrap_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-imp-iic-wrap",
		.of_match_table = of_match_clk_mt6983_imp_iic_wrap,
	},
};
module_platform_driver(clk_mt6983_imp_iic_wrap_drv);

MODULE_DESCRIPTION("MediaTek MT6983 imp_iic_wrap clocks driver");
MODULE_LICENSE("GPL");
