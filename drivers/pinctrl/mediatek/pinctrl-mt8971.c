// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 MediaTek Inc.
 */

#include <dt-bindings/pinctrl/mt65xx.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "mtk-eint.h"
#include "pinctrl-mtk-acpi.h"
#include "pinctrl-mtk-common-v2.h"
#include "pinctrl-mtk-mt8971.h"

/* _DSD ChipId assigned to MT8971 by firmware */
#define MT8971_ACPI_CHIP_ID	0

/* Pin register bases. The remaining memory resources are EINT banks. */
static const char * const mt8971_pinctrl_register_base_name[] = {
	"iocfg0", "iocfg1",
};

static const struct mtk_eint_hw mt8971_eint_hw = {
	.port_mask = 0xf,
	.ports     = 4,
	.ap_num    = 216,
	.db_cnt    = 32,
	/*
	 * Do not use hardware debounce, for the same reasons as on MT8901
	 * (see mt8901_eint_hw): ACPI requests debounce for every GpioInt,
	 * even with a timeout of 0, and before the trigger type is set.
	 */
	.db_time   = NULL,
	/*
	 * MT8971 has wake event mask registers (EVENT_MASK, 0x800). Enable
	 * them so that:
	 * - EINT20 (eint_event_mt8971[]) is always a wake source: its event
	 *   mask is cleared at probe and again on resume;
	 * - enable_irq_wake() turns on wake for an EINT, and
	 *   disable_irq_wake() turns it off again.
	 */
	.has_event_mask = true,
};

static const unsigned int eint_event_mt8971[] = {20};

/* EINT215 is used by firmware for PROCHOT and must stay unmasked. */
static const unsigned int mt8971_skip_eint_list[] = {215};

static const struct mtk_pin_soc mt8971_data = {
	.reg_order = mt8971_reg_order,
	.reg_order_stride = 0x4000,
	.pins = mtk_pins_mt8971,
	.npins = ARRAY_SIZE(mtk_pins_mt8971),
	.ngrps = ARRAY_SIZE(mtk_pins_mt8971),
	.eint_hw = &mt8971_eint_hw,
	.eint_pin = eint_pins_mt8971,
	.nfuncs = 16,
	.gpio_m = 0,
	.base_names = mt8971_pinctrl_register_base_name,
	.nbase_names = ARRAY_SIZE(mt8971_pinctrl_register_base_name),
	.pull_type_reg = &mt8971_pull_type_reg,
	.pull_type_map = mt8971_pull_type_map,
	.n_pull_type_map = ARRAY_SIZE(mt8971_pull_type_map),
	.bias_set_combo = mtk_pinconf_bias_set_combo,
	.bias_get_combo = mtk_pinconf_bias_get_combo,
	/*
	 * No adv_drive_set/get: MT8971's advanced drive field is a 5-bit raw
	 * value, not the format drive-strength-microamp expects (see
	 * mt8971_reg_order). Firmware keeps it; Linux would otherwise also
	 * reset it to 0 on every pin configuration.
	 */
	.drive_set = mtk_pinconf_drive_set_rev1,
	.drive_get = mtk_pinconf_drive_get_rev1,
	.eint_event = eint_event_mt8971,
	.total_wake_eints = ARRAY_SIZE(eint_event_mt8971),
	.skip_eint_list = mt8971_skip_eint_list,
	.n_skip_eint = ARRAY_SIZE(mt8971_skip_eint_list),
};

static int mt8971_pinctrl_probe(struct platform_device *pdev)
{
	return mtk_pinctrl_acpi_probe(pdev, &mt8971_data, MT8971_ACPI_CHIP_ID);
}

static const struct acpi_device_id mt8971_pinctrl_acpi_match[] = {
	{ .id = "NVDA9221" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, mt8971_pinctrl_acpi_match);

static struct platform_driver mt8971_pinctrl_driver = {
	.driver = {
		.name = "mt8971-pinctrl",
		.acpi_match_table = mt8971_pinctrl_acpi_match,
		.pm = pm_sleep_ptr(&mtk_paris_pinctrl_pm_ops),
	},
	.probe = mt8971_pinctrl_probe,
};

static int __init mt8971_pinctrl_init(void)
{
	return platform_driver_register(&mt8971_pinctrl_driver);
}
arch_initcall(mt8971_pinctrl_init);

MODULE_DESCRIPTION("MediaTek MT8971 Pinctrl Driver");
MODULE_LICENSE("GPL");
