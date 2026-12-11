/* SPDX-License-Identifier: GPL-2.0 */
/*
 * mt8901-afe-clk.h  --  MediaTek 8901 afe clock ctrl definition
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 *         Weiyi Hsieh <weiyi.hsieh@mediatek.com>
 */

#ifndef _MT8901_AFE_CLK_H_
#define _MT8901_AFE_CLK_H_

#include "mtk-sdw-common.h"

enum mt8901_afe_fs_mode {
	MT8901_FS_8K = 0,
	MT8901_FS_11D025K = 1,
	MT8901_FS_12K = 2,
	MT8901_FS_16K = 4,
	MT8901_FS_22D05K = 5,
	MT8901_FS_24K = 6,
	MT8901_FS_32K = 8,
	MT8901_FS_44D1K = 9,
	MT8901_FS_48K = 10,
	MT8901_FS_88D2K = 13,
	MT8901_FS_96K = 14,
	MT8901_FS_176D4K = 17,
	MT8901_FS_192K = 18,
	MT8901_FS_352D8K = 21,
	MT8901_FS_384K = 22,
	MT8901_FS_TOP_PDI_IP0_PDI0 = 24,
	MT8901_FS_TOP_PDI_IP1_PDI0 = 25,
	MT8901_FS_TOP_PDI_IP0_PDI1 = 26,
	MT8901_FS_TOP_PDI_IP1_PDI1 = 27,
};

extern const struct mtk_sdw_clk_ops mt8901_clk_ops;

#endif
