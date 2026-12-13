// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 *
 * The UFS configuration blocks of the MT6983 hold the resets of the UFS
 * host controller. Their clock gates are left alone: the MediaTek
 * kernel does not describe them on this SoC.
 */

#include <dt-bindings/reset/mediatek,mt6983-resets.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-mtk.h"

/* Writing a 1 asserts a reset at UFSCFG_RST_SET, deasserts it at +0x4 */
#define UFSCFG_RST_SET		0x44

static u16 ufscfg_rst_ofs[] = { UFSCFG_RST_SET };

static u16 ufsao_rst_idx_map[] = {
	[MT6983_UFSAO_RST_UNIPRO] = 1,
};

static u16 ufspdn_rst_idx_map[] = {
	[MT6983_UFSPDN_RST_CRYPTO] = 0,
	[MT6983_UFSPDN_RST_UFSHCI] = 1,
};

static const struct mtk_clk_rst_desc ufsao_rst_desc = {
	.version = MTK_RST_SET_CLR,
	.rst_bank_ofs = ufscfg_rst_ofs,
	.rst_bank_nr = ARRAY_SIZE(ufscfg_rst_ofs),
	.rst_idx_map = ufsao_rst_idx_map,
	.rst_idx_map_nr = ARRAY_SIZE(ufsao_rst_idx_map),
};

static const struct mtk_clk_rst_desc ufspdn_rst_desc = {
	.version = MTK_RST_SET_CLR,
	.rst_bank_ofs = ufscfg_rst_ofs,
	.rst_bank_nr = ARRAY_SIZE(ufscfg_rst_ofs),
	.rst_idx_map = ufspdn_rst_idx_map,
	.rst_idx_map_nr = ARRAY_SIZE(ufspdn_rst_idx_map),
};

static const struct mtk_clk_desc ufsao_desc = {
	.rst_desc = &ufsao_rst_desc,
};

static const struct mtk_clk_desc ufspdn_desc = {
	.rst_desc = &ufspdn_rst_desc,
};

static const struct of_device_id of_match_clk_mt6983_ufs[] = {
	{ .compatible = "mediatek,mt6983-ufscfg-ao", .data = &ufsao_desc },
	{ .compatible = "mediatek,mt6983-ufscfg-pdn", .data = &ufspdn_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_ufs);

static struct platform_driver clk_mt6983_ufs_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-ufs",
		.of_match_table = of_match_clk_mt6983_ufs,
	},
};
module_platform_driver(clk_mt6983_ufs_drv);

MODULE_DESCRIPTION("MediaTek MT6983 UFS configuration resets driver");
MODULE_LICENSE("GPL");
