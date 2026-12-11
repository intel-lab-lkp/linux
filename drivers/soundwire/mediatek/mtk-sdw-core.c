// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek SoundWire master - controller core.
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 */

#include "mtk-sdw-core.h"

/* ---- register helpers ---- */
static u32 core_readl(struct mtk_sdw_core *core, u32 off)
{
	return readl(core->regs + off);
}

static void core_writel(struct mtk_sdw_core *core, u32 off, u32 val)
{
	writel(val, core->regs + off);
}

static void core_updatel(struct mtk_sdw_core *core, u32 off, u32 mask, u32 val)
{
	u32 tmp = core_readl(core, off);

	core_writel(core, off, (tmp & ~mask) | (val & mask));
}
