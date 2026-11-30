/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 MediaTek Inc.
 */

#ifndef __PINCTRL_MTK_ACPI_H
#define __PINCTRL_MTK_ACPI_H

#include <linux/types.h>

struct mtk_pin_soc;
struct platform_device;

int mtk_pinctrl_acpi_probe(struct platform_device *pdev,
			   const struct mtk_pin_soc *soc, u32 chip_id);

#endif /* __PINCTRL_MTK_ACPI_H */
