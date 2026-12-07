// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Ren-Ting Wang <ren-ting.wang@mediatek.com>
 * Copyright (c) 2026 Alexander Letuchiy <asalde.le1@gmail.com>
 */
#include <dt-bindings/clock/mediatek,mt6895-clock.h>
#include <dt-bindings/reset/mediatek,mt6895-resets.h>

#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

#define MT6895_UFS_RST0_SET_OFFSET	0x44

static const struct mtk_gate_regs ufs_cg_regs = {
	.set_ofs = 0x4,
	.clr_ofs = 0x8,
	.sta_ofs = 0x4,
};

#define GATE_UFS(_id, _name, _parent, _shift)				\
	GATE_MTK(_id, _name, _parent, &ufs_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_setclr)

static const struct mtk_gate ufsao_clks[] = {
	GATE_UFS(CLK_UFSAO_UNIPRO_TX_SYM, "ufsao_unipro_tx_sym", "clk26m", 0),
	GATE_UFS(CLK_UFSAO_UNIPRO_RX_SYM0, "ufsao_unipro_rx_sym0", "clk26m", 1),
	GATE_UFS(CLK_UFSAO_UNIPRO_RX_SYM1, "ufsao_unipro_rx_sym1", "clk26m", 2),
	GATE_UFS(CLK_UFSAO_UNIPRO_SYS, "ufsao_unipro_sys", "ufs_sel", 3),
	GATE_UFS(CLK_UFSAO_UNIPRO_SAP, "ufsao_unipro_sap", "clk26m", 4),
	GATE_UFS(CLK_UFSAO_PHY_SAP, "ufsao_phy_sap", "clk26m", 8),
};

static const struct mtk_gate ufspdn_clks[] = {
	GATE_UFS(CLK_UFSPDN_UFSHCI_UFS, "ufspdn_ufshci_ufs", "ufs_sel", 0),
	GATE_UFS(CLK_UFSPDN_UFSHCI_AES, "ufspdn_ufshci_aes",
		 "aes_ufsfde_sel", 1),
};

static u16 ufs_rst_ofs[] = {
	MT6895_UFS_RST0_SET_OFFSET,
};

static u16 ufsao_rst_idx_map[] = {
	[MT6895_UFSAO_RST0_UFS_UNIPRO] = 1,
};

static u16 ufspdn_rst_idx_map[] = {
	[MT6895_UFSPDN_RST0_UFS_CRYPTO] = 0,
	[MT6895_UFSPDN_RST0_UFSHCI] = 1,
};

static const struct mtk_clk_rst_desc ufsao_rst_desc = {
	.version = MTK_RST_SET_CLR,
	.rst_bank_ofs = ufs_rst_ofs,
	.rst_bank_nr = ARRAY_SIZE(ufs_rst_ofs),
	.rst_idx_map = ufsao_rst_idx_map,
	.rst_idx_map_nr = ARRAY_SIZE(ufsao_rst_idx_map),
};

static const struct mtk_clk_rst_desc ufspdn_rst_desc = {
	.version = MTK_RST_SET_CLR,
	.rst_bank_ofs = ufs_rst_ofs,
	.rst_bank_nr = ARRAY_SIZE(ufs_rst_ofs),
	.rst_idx_map = ufspdn_rst_idx_map,
	.rst_idx_map_nr = ARRAY_SIZE(ufspdn_rst_idx_map),
};

static const struct mtk_clk_desc ufsao_desc = {
	.clks = ufsao_clks,
	.num_clks = ARRAY_SIZE(ufsao_clks),
	.rst_desc = &ufsao_rst_desc,
};

static const struct mtk_clk_desc ufspdn_desc = {
	.clks = ufspdn_clks,
	.num_clks = ARRAY_SIZE(ufspdn_clks),
	.rst_desc = &ufspdn_rst_desc,
	.need_runtime_pm = true,
};

static const struct of_device_id of_match_clk_mt6895_ufs[] = {
	{ .compatible = "mediatek,mt6895-ufscfg-ao", .data = &ufsao_desc },
	{ .compatible = "mediatek,mt6895-ufscfg-pdn", .data = &ufspdn_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_ufs);

static struct platform_driver clk_mt6895_ufs_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-ufs",
		.of_match_table = of_match_clk_mt6895_ufs,
	},
};
module_platform_driver(clk_mt6895_ufs_drv);

MODULE_DESCRIPTION("MediaTek MT6895 UFS clocks driver");
MODULE_LICENSE("GPL");
