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

static const struct mtk_gate_regs mminfra0_cg_regs = {
	.set_ofs = 0x104,
	.clr_ofs = 0x108,
	.sta_ofs = 0x100,
};

static const struct mtk_gate_regs mminfra1_cg_regs = {
	.set_ofs = 0x114,
	.clr_ofs = 0x118,
	.sta_ofs = 0x110,
};

#define GATE_MMINFRA0(_id, _name, _parent, _shift)			\
	GATE_MTK_FLAGS(_id, _name, _parent, &mminfra0_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

#define GATE_MMINFRA1(_id, _name, _parent, _shift)			\
	GATE_MTK_FLAGS(_id, _name, _parent, &mminfra1_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate mminfra_config_clks[] = {
	GATE_MMINFRA0(CLK_MMINFRA_GCE_D, "mminfra_gce_d", "mminfra_sel", 0),
	GATE_MMINFRA0(CLK_MMINFRA_GCE_M, "mminfra_gce_m", "mminfra_sel", 1),
	GATE_MMINFRA0(CLK_MMINFRA_SMI, "mminfra_smi", "clk26m", 2),
	GATE_MMINFRA1(CLK_MMINFRA_GCE_26M, "mminfra_gce_26m",
		      "mminfra_sel", 17),
};

static const struct mtk_clk_desc mminfra_config_desc = {
	.clks = mminfra_config_clks,
	.num_clks = ARRAY_SIZE(mminfra_config_clks),
};

static const struct of_device_id of_match_clk_mt6895_mminfra[] = {
	{ .compatible = "mediatek,mt6895-mminfra-config",
	  .data = &mminfra_config_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_mminfra);

static struct platform_driver clk_mt6895_mminfra_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-mminfra",
		.of_match_table = of_match_clk_mt6895_mminfra,
	},
};
module_platform_driver(clk_mt6895_mminfra_drv);

MODULE_DESCRIPTION("MediaTek MT6895 mminfra_config clocks driver");
MODULE_LICENSE("GPL");
