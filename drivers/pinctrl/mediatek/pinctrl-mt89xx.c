// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 MediaTek Inc.
 *
 * MediaTek MT8901/MT8971 pinctrl driver
 *
 * Both SoCs use the same ACPI HID, so the SoC data is selected from the
 * ChipId property in the vendor _DSD. The _DSD also carries size fields;
 * they are only checked against the built-in tables, not applied.
 */

#include <linux/acpi.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "pinctrl-mtk-common-v2.h"
#include "pinctrl-mtk-dsd.h"
#include "pinctrl-paris.h"

/* ChipId values are defined by firmware. */
enum mtk_gpio_chip_id {
	MTK_GPIO_CHIP_MT8971 = 0,
	MTK_GPIO_CHIP_MT8901 = 1,
	/* ChipId 2 and 3 are not supported. */
	MTK_GPIO_CHIP_MAX = 4,
};

static const struct mtk_pin_soc *const mtk_gpio_soc_table[MTK_GPIO_CHIP_MAX] = {
	[MTK_GPIO_CHIP_MT8971] = &mt8971_data,
	[MTK_GPIO_CHIP_MT8901] = &mt8901_data,
};

static int mtk89xx_probe(struct platform_device *pdev)
{
	struct mtk_gpio_dsd_info dsd = { 0 };
	const struct mtk_pin_soc *soc;
	int ret;

	ret = mtk_gpio_read_dsd_info(&pdev->dev, &dsd);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Failed to read MediaTek GPIO _DSD ChipId\n");

	if (dsd.chip_id >= MTK_GPIO_CHIP_MAX ||
	    !mtk_gpio_soc_table[dsd.chip_id])
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "Unsupported/unimplemented ChipId(%u)\n",
				     dsd.chip_id);

	soc = mtk_gpio_soc_table[dsd.chip_id];

	dev_info(&pdev->dev,
		 "ChipId(%u) RegLength(0x%x) EintRegLength(0x%x) TotalGpios(%u)\n",
		 dsd.chip_id, dsd.reg_length, dsd.eint_reg_length,
		 dsd.total_gpios);
	dev_info(&pdev->dev,
		 "TotalEintPins(%u) IoBaseAddrMaxIdx(%u) EintBaseIdx(%u)\n",
		 dsd.total_eint_pins, dsd.io_base_addr_max_idx,
		 dsd.eint_base_idx);
	dev_info(&pdev->dev,
		 "NumberOfPinsPerBank(%u) EintModuleIdx(%u) BankCount(%u)\n",
		 dsd.number_of_pins_per_bank, dsd.eint_module_idx,
		 dsd.bank_count);

	/* Cross check these values against the ACPI values. */
	if (dsd.total_gpios && dsd.total_gpios != soc->npins)
		dev_warn(&pdev->dev,
			 "_DSD TotalGpios(%u) != compiled npins(%u) for ChipId(%u), not applied\n",
			 dsd.total_gpios, soc->npins, dsd.chip_id);

	if (dsd.total_eint_pins && soc->eint_hw &&
	    dsd.total_eint_pins != soc->eint_hw->ap_num)
		dev_warn(&pdev->dev,
			 "_DSD TotalEintPins(%u) != compiled ap_num(%u) for ChipId(%u), not applied\n",
			 dsd.total_eint_pins, soc->eint_hw->ap_num, dsd.chip_id);

	return mtk_paris_pinctrl_probe_soc(pdev, soc);
}

static const struct acpi_device_id mtk89xx_acpi_match[] = {
	{ "NVDA9221", 0 },
	{ }
};
MODULE_DEVICE_TABLE(acpi, mtk89xx_acpi_match);

static struct platform_driver mtk89xx_pinctrl_driver = {
	.driver = {
		.name = "mtk89xx-pinctrl",
		.acpi_match_table = mtk89xx_acpi_match,
		.pm = pm_sleep_ptr(&mtk_paris_pinctrl_pm_ops),
	},
	.probe = mtk89xx_probe,
};

static int __init mtk89xx_pinctrl_init(void)
{
	return platform_driver_register(&mtk89xx_pinctrl_driver);
}
arch_initcall(mtk89xx_pinctrl_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MediaTek MT8901/MT8971 single-binary Pinctrl Driver");
