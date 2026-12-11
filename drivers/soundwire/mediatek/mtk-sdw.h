/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MediaTek SoundWire master driver header.
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 */
#ifndef __MTK_SDW_H
#define __MTK_SDW_H

#include "mtk-sdw-common.h"

enum mtk_sdw_clk_domain {
	MTK_SDW_HOPPING_CLK_DOMAIN = 0,
	MTK_SDW_APLL_CLK_DOMAIN = 1,
};

#define IS_48K_RATE_DOMAIN(x) (((x) % 8000) == 0)

#define SDW_DEFAULT_CH_PER_PDI 2

#define MTK_SDW_AFE_HID "NVDA9022"

#define SDW_DEFAULT_MCLK_CLK_FREQ       (24576000)

struct mtk_sdw_dai {
	struct mtk_sdw_link *link;
	unsigned int port_num;
	struct sdw_stream_runtime *sruntime;
	unsigned int pdi_count;
	struct mtk_sdw_pdi_params pdi_params[SDW_PDI_CONFIG_NUM];
	struct mtk_sdw_top_pdi_params top_pdi_params[SDW_PDI_CONFIG_NUM];
	struct mtk_sdw_top_stream top_stream;
	bool suspended;
};

#endif /* __MTK_SDW_H */
