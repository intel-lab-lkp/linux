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

static const struct mtk_gate_regs ccu_cg_regs = {
	.set_ofs = 0x4,
	.clr_ofs = 0x8,
	.sta_ofs = 0x0,
};

#define GATE_CCU(_id, _name, _parent, _shift)				\
	GATE_MTK_FLAGS(_id, _name, _parent, &ccu_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_setclr, CLK_OPS_PARENT_ENABLE)

static const struct mtk_gate ccu_clks[] = {
	GATE_CCU(CLK_CCU_LARB19, "ccu_larb19", "ccusys_sel", 0),
	GATE_CCU(CLK_CCU_AHB, "ccu_ahb", "ccusys_sel", 1),
	GATE_CCU(CLK_CCUSYS_CCU0, "ccusys_ccu0", "ccusys_sel", 2),
	GATE_CCU(CLK_CCUSYS_CCU1, "ccusys_ccu1", "ccusys_sel", 3),
};

/*
 * SCPSYS needs the ccu larb gate to switch the CAM_MAIN domain, so this
 * controller must not depend on that domain.
 */
static const struct mtk_clk_desc ccu_desc = {
	.clks = ccu_clks,
	.num_clks = ARRAY_SIZE(ccu_clks),
};

static const struct of_device_id of_match_clk_mt6895_ccu[] = {
	{ .compatible = "mediatek,mt6895-ccusys", .data = &ccu_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_ccu);

static struct platform_driver clk_mt6895_ccu_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-ccu",
		.of_match_table = of_match_clk_mt6895_ccu,
	},
};
module_platform_driver(clk_mt6895_ccu_drv);

MODULE_DESCRIPTION("MediaTek MT6895 ccusys clocks driver");
MODULE_LICENSE("GPL");
