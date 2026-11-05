/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 MediaTek Inc.
 *
 * ACPI _DSD reader for the MediaTek GPIO vendor UUID.
 *
 * Used where one ACPI HID covers several SoCs (MT8901 and MT8971). The
 * ChipId property selects the SoC.
 */
#ifndef __PINCTRL_MTK_DSD_H
#define __PINCTRL_MTK_DSD_H

#include <linux/types.h>

struct device;

struct mtk_gpio_dsd_info {
	u32 chip_id;
	u32 reg_length;
	u32 eint_reg_length;
	u32 total_gpios;
	u32 total_eint_pins;
	u32 io_base_addr_max_idx;
	u32 eint_base_idx;
	u32 number_of_pins_per_bank;
	u32 eint_module_idx;
	u32 bank_count;
};

/*
 * Return 0 on success with info->chip_id valid; other fields are 0
 * if firmware does not provide them. Negative errno on failure.
 */
int mtk_gpio_read_dsd_info(struct device *dev, struct mtk_gpio_dsd_info *info);

#endif /* __PINCTRL_MTK_DSD_H */
