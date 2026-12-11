/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MediaTek SoundWire master - clock control.
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 */
#ifndef __MTK_SDW_CLK_H
#define __MTK_SDW_CLK_H

struct mtk_sdw;

struct mtk_sdw_clk_ops {
	int (*enable_link_clock)(struct mtk_sdw *mst, int link);
	int (*disable_link_clock)(struct mtk_sdw *mst, int link);
	int (*derive_fs_mode)(struct mtk_sdw *mst, unsigned int rate);
};

int mtk_sdw_clk_ops_select(struct mtk_sdw *mst, int hw_ver);
int mtk_sdw_enable_top_clock(struct mtk_sdw *mst, int link);
int mtk_sdw_disable_top_clock(struct mtk_sdw *mst, int link);
int mtk_sdw_derive_fs_mode(struct mtk_sdw *mst, unsigned int rate);

#endif /* __MTK_SDW_CLK_H */
