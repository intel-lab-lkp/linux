/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Intel Low Power Subsystem private register definitions and helpers.
 *
 * Copyright (C) 2014-2015, Intel Corporation
 */

#ifndef __PLATFORM_DATA_X86_LPSS_H
#define __PLATFORM_DATA_X86_LPSS_H

#include <linux/bits.h>
#include <linux/dev_printk.h>
#include <linux/io.h>
#include <linux/types.h>

/* Offsets relative to LPSS private register base */
#define LPSS_RESETS			0x04
#define LPSS_RESETS_RESET_FUNC		BIT(0)
#define LPSS_RESETS_RESET_APB		BIT(1)

#define LPSS_PRV_REG_COUNT		9

static inline void lpss_deassert_reset(void __iomem *prv_base)
{
	u32 val;

	val = readl(prv_base + LPSS_RESETS);
	val |= LPSS_RESETS_RESET_APB | LPSS_RESETS_RESET_FUNC;
	writel(val, prv_base + LPSS_RESETS);
}

static inline void lpss_save_ctx(struct device *dev, void __iomem *prv_base,
				 u32 *ctx)
{
	unsigned int i;

	for (i = 0; i < LPSS_PRV_REG_COUNT; i++) {
		unsigned long offset = i * sizeof(u32);

		ctx[i] = readl(prv_base + offset);
		dev_dbg(dev, "saving 0x%08x from LPSS reg at offset 0x%02lx\n",
			ctx[i], offset);
	}
}

static inline void lpss_restore_ctx(struct device *dev, void __iomem *prv_base,
				    const u32 *ctx)
{
	unsigned int i;

	for (i = 0; i < LPSS_PRV_REG_COUNT; i++) {
		unsigned long offset = i * sizeof(u32);

		writel(ctx[i], prv_base + offset);
		dev_dbg(dev, "restoring 0x%08x to LPSS reg at offset 0x%02lx\n",
			ctx[i], offset);
	}
}

#endif /* __PLATFORM_DATA_X86_LPSS_H */
