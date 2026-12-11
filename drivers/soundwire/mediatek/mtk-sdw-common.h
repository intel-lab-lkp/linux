/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MediaTek SoundWire master - shared driver structure.
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 */
#ifndef __MTK_SDW_COMMON_H
#define __MTK_SDW_COMMON_H

#include <linux/bitops.h>
#include "mtk-sdw-core.h"
#include "mtk-sdw-top.h"

struct regmap;
struct mtk_sdw;
struct mtk_sdw_dai;
struct mtk_sdw_clk_ops;

enum mtk_sdw_sample_rate {
	RATE_384000 = 384000,
	RATE_352800 = 352800,
	RATE_192000 = 192000,
	RATE_176400 = 176400,
	RATE_96000 = 96000,
	RATE_88200 = 88200,
	RATE_48000 = 48000,
	RATE_44100 = 44100,
	RATE_32000 = 32000,
	RATE_29400 = 29400,
	RATE_24000 = 24000,
	RATE_22050 = 22050,
	RATE_16000 = 16000,
	RATE_14700 = 14700,
	RATE_12000 = 12000,
	RATE_11025 = 11025,
	RATE_8000 = 8000,
	RATE_7350 = 7350,
};

enum mtk_sdw_hw_ver {
	MTK_SDW_HW_VER_MT8195 = 0,   /* first chip       */
	MTK_SDW_HW_VER_MT8901,       /* second chip      */
	MTK_SDW_HW_VER_MT8971,
	MTK_SDW_HW_VER_MAX,
};

enum mtk_sdw_controller_id {
	MTK_SDW_CONTROLLER_0 = 0,
	MTK_SDW_CONTROLLER_1,
	MTK_SDW_CONTROLLER_NUM
};

#define SDW_PDI_CONFIG_NUM (8)
#define MTK_SDW_MAX_DP   16

struct mtk_sdw_link {
	struct mtk_sdw_core core;
	int ip_idx;
	u32 src_base;
	u32 src_num;
	u32 sink_base;
	u32 sink_num;
	u32 dev_count;
};

struct mtk_sdw {
	struct device *dev;
	struct device *afe_dev;
	struct regmap *afe_regmap;
	struct mtk_sdw_link links[MTK_SDW_CONTROLLER_NUM];
	int num_links;
	u32 controller_list;
	u32 controller_en_list;
	struct mtk_sdw_top top;
	const struct mtk_sdw_clk_ops *clk_ops;
	u32 hw_ver;
	/* afe_lock: serializes afe_on_refcnt for afe on/off */
	struct mutex afe_lock;
	int afe_on_refcnt;
	struct mtk_sdw_dai *dais;
	int num_dais;
	u16 dp_pdi_mask[MTK_SDW_MAX_DP];
	struct platform_device *mach_dev;
};

static inline bool mtk_sdw_link_enabled(struct mtk_sdw *mst, int idx)
{
	return (mst->controller_en_list & BIT(idx)) &&
	       mst->links[idx].dev_count;
}

#endif /* __MTK_SDW_COMMON_H */
