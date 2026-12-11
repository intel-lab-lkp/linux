// SPDX-License-Identifier: GPL-2.0
/*
 * mt8901-afe-clk.c  --  MediaTek 8901 afe clock ctrl
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 *         Weiyi Hsieh <weiyi.hsieh@mediatek.com>
 */

#include <linux/regmap.h>
#include "mtk-sdw-clk.h"
#include "mtk-sdw-common.h"
#include "mt8901-afe-clk.h"

#define AUDIO_ENGEN_CON0_USER1   (0x0018)
#define AUDIO_ENGEN_CON0_APLL2_MASK         BIT(3)
#define AUDIO_ENGEN_CON0_APLL1_MASK         BIT(2)
#define AUDIO_ENGEN_CON0_26M_MASK           BIT(0)

static int mt8901_afe_enable_afe_on(struct mtk_sdw *mst)
{
	unsigned int mask = AUDIO_ENGEN_CON0_APLL2_MASK |
			    AUDIO_ENGEN_CON0_APLL1_MASK |
			    AUDIO_ENGEN_CON0_26M_MASK;
	int ret;

	guard(mutex)(&mst->afe_lock);

	if (!mst->afe_on_refcnt) {
		ret = regmap_set_bits(mst->afe_regmap, AUDIO_ENGEN_CON0_USER1,
				      mask);
		if (ret)
			return ret;
	}
	mst->afe_on_refcnt++;

	return 0;
}

static int mt8901_afe_disable_afe_on(struct mtk_sdw *mst)
{
	unsigned int mask = AUDIO_ENGEN_CON0_APLL2_MASK |
			    AUDIO_ENGEN_CON0_APLL1_MASK |
			    AUDIO_ENGEN_CON0_26M_MASK;

	guard(mutex)(&mst->afe_lock);

	if (mst->afe_on_refcnt > 0)
		mst->afe_on_refcnt--;

	if (!mst->afe_on_refcnt)
		return regmap_clear_bits(mst->afe_regmap,
					 AUDIO_ENGEN_CON0_USER1, mask);

	return 0;
}

static int mt8901_sdw_enable_link_clock(struct mtk_sdw *mst, int link)
{
	return mt8901_afe_enable_afe_on(mst);
}

static int mt8901_sdw_disable_link_clock(struct mtk_sdw *mst, int link)
{
	return mt8901_afe_disable_afe_on(mst);
}

static int mt8901_sdw_derive_fs_mode(struct mtk_sdw *mst, unsigned int rate)
{
	int fs;

	switch (rate) {
	case RATE_384000:
		fs = MT8901_FS_384K;
		break;
	case RATE_352800:
		fs = MT8901_FS_352D8K;
		break;
	case RATE_192000:
		fs = MT8901_FS_192K;
		break;
	case RATE_176400:
		fs = MT8901_FS_176D4K;
		break;
	case RATE_96000:
		fs = MT8901_FS_96K;
		break;
	case RATE_88200:
		fs = MT8901_FS_88D2K;
		break;
	case RATE_48000:
		fs = MT8901_FS_48K;
		break;
	case RATE_44100:
		fs = MT8901_FS_44D1K;
		break;
	case RATE_32000:
		fs = MT8901_FS_32K;
		break;
	case RATE_24000:
		fs = MT8901_FS_24K;
		break;
	case RATE_22050:
		fs = MT8901_FS_22D05K;
		break;
	case RATE_16000:
		fs = MT8901_FS_16K;
		break;
	case RATE_12000:
		fs = MT8901_FS_12K;
		break;
	case RATE_8000:
		fs = MT8901_FS_8K;
		break;
	default:
		return -EINVAL;
	}

	return fs;
}

const struct mtk_sdw_clk_ops mt8901_clk_ops = {
	.enable_link_clock       = mt8901_sdw_enable_link_clock,
	.disable_link_clock      = mt8901_sdw_disable_link_clock,
	.derive_fs_mode          = mt8901_sdw_derive_fs_mode,
};
