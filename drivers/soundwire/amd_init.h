/* SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause) */
/*
 * Copyright (C) 2024 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef __AMD_INIT_H
#define __AMD_INIT_H

#include <linux/soundwire/sdw_amd.h>

#define ACP_PAD_PULLDOWN_CTRL				0x0001448
#define ACP_PAD_SCHMEN_CTRL				0x0001450
#define ACP_SW_PAD_KEEPER_EN				0x0001454
#define ACP_PAD_DISABLE_OE_CTRL				0x0001468

#define AMD_SDW0_PAD_PULLDOWN_MASK			(BIT(5) | BIT(6))
#define AMD_SDW1_PAD_PULLDOWN_MASK			(BIT(0) | BIT(2))
#define AMD_SDW_PAD_PULLDOWN_MASK	(AMD_SDW0_PAD_PULLDOWN_MASK | AMD_SDW1_PAD_PULLDOWN_MASK)
#define AMD_SDW0_PAD_KEEPER_EN_MASK			BIT(0)
#define AMD_SDW1_PAD_KEEPER_EN_MASK			BIT(4)
#define AMD_SDW_PAD_KEEPER_EN_MASK	(AMD_SDW0_PAD_KEEPER_EN_MASK | AMD_SDW1_PAD_KEEPER_EN_MASK)
#define AMD_SDW0_PAD_OE_CTRL_MASK			(BIT(5) | BIT(6))
#define AMD_SDW1_PAD_OE_CTRL_MASK			(BIT(0) | BIT(2))
#define AMD_SDW_PAD_OE_CTRL_MASK	(AMD_SDW0_PAD_OE_CTRL_MASK | AMD_SDW1_PAD_OE_CTRL_MASK)
#define AMD_SDW0_PAD_SCHMEN_MASK			(BIT(5) | BIT(6))
#define AMD_SDW1_PAD_SCHMEN_MASK			(BIT(0) | BIT(2))
#define AMD_SDW_PAD_SCHMEN_MASK		(AMD_SDW0_PAD_SCHMEN_MASK | AMD_SDW1_PAD_SCHMEN_MASK)

int amd_sdw_manager_start(struct amd_sdw_manager *amd_manager);

static inline void amd_updatel(void __iomem *mmio, int offset, u32 mask, u32 val)
{
	u32 tmp;

	tmp = readl(mmio + offset);
	tmp = (tmp & ~mask) | val;
	writel(tmp, mmio + offset);
}
#endif
