// SPDX-License-Identifier: GPL-2.0
/*
 * mtk-sdw-clk.c -- clock control of the MediaTek SoundWire controller
 * driver, dispatched to the chip-specific clock operations.
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 */

#include <linux/device.h>
#include "mtk-sdw-clk.h"
#include "mtk-sdw-common.h"
#include "mt8901-afe-clk.h"

int mtk_sdw_clk_ops_select(struct mtk_sdw *mst, int hw_ver)
{
	switch (hw_ver) {
	case MTK_SDW_HW_VER_MT8901:
	case MTK_SDW_HW_VER_MT8971:
		mst->clk_ops = &mt8901_clk_ops;
		break;
	default:
		dev_err(mst->dev,
			"no clock control ops for hw-ver %u\n",
			hw_ver);
		return -EINVAL;
	}

	return 0;
}

int mtk_sdw_enable_top_clock(struct mtk_sdw *mst, int link)
{
	int ret;

	if (!mst->clk_ops || !mst->clk_ops->enable_link_clock)
		return 0;

	ret = mst->clk_ops->enable_link_clock(mst, link);
	if (ret)
		dev_err(mst->dev, "[%d]failed to enable top clock, ret %d\n",
			link, ret);

	return ret;
}

int mtk_sdw_disable_top_clock(struct mtk_sdw *mst, int link)
{
	int ret;

	if (!mst->clk_ops || !mst->clk_ops->disable_link_clock)
		return 0;

	ret = mst->clk_ops->disable_link_clock(mst, link);
	if (ret)
		dev_err(mst->dev, "[%d]failed to disable top clock, ret %d\n",
			link, ret);

	return ret;
}

int mtk_sdw_derive_fs_mode(struct mtk_sdw *mst, unsigned int rate)
{
	int ret;

	if (!mst->clk_ops || !mst->clk_ops->derive_fs_mode)
		return 0;

	ret = mst->clk_ops->derive_fs_mode(mst, rate);
	if (ret < 0)
		dev_err(mst->dev, "failed to derive fs mode, ret %d\n",
			ret);

	return ret;
}
