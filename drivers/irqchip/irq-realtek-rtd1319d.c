// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek RTD1319D and RTD1325 interrupt controller driver
 *
 * Copyright (c) 2023-2026 Realtek Semiconductor Corporation
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include "irq-realtek-intc-common.h"

#define ISO_NMI_WDT_MASK	0x08008090
#define ISO_NORMAL_MASK		0xf7ff7f6e
#define MISC_NORMAL_MASK	0xffe0ded6
#define MISC_UART1_MASK		0x00000028
#define MISC_UART2_MASK		0x00002100

#define ISO_ISR_EN_OFFSET	0x40
#define ISO_ISR_OFFSET		0
#define MISC_ISR_EN_OFFSET	0x80
#define MISC_ISR_OFFSET		0xc

enum rtd1319d_iso_isr_bits {
	RTD1319D_ISO_ISR_TC3_SHIFT		= 1,
	RTD1319D_ISO_ISR_UR0_SHIFT		= 2,
	RTD1319D_ISO_ISR_LSADC0_SHIFT		= 3,
	RTD1319D_ISO_ISR_WDOG1_NMI_SHIFT	= 4,
	RTD1319D_ISO_ISR_IRDA_SHIFT		= 5,
	RTD1319D_ISO_ISR_SPI1_SHIFT		= 6,
	RTD1319D_ISO_ISR_WDOG2_NMI_SHIFT	= 7,
	RTD1319D_ISO_ISR_I2C0_SHIFT		= 8,
	RTD1319D_ISO_ISR_TC4_SHIFT		= 9,
	RTD1319D_ISO_ISR_TC7_SHIFT		= 10,
	RTD1319D_ISO_ISR_I2C1_SHIFT		= 11,
	RTD1319D_ISO_ISR_HIFI_WAKEUP_SHIFT	= 14,
	RTD1319D_ISO_ISR_WDOG4_NMI_SHIFT	= 15,
	RTD1319D_ISO_ISR_TC8_SHIFT		= 16,
	RTD1319D_ISO_ISR_VFD_SHIFT		= 17,
	RTD1319D_ISO_ISR_VTC_SHIFT		= 18,
	RTD1319D_ISO_ISR_GPIOA_SHIFT		= 19,
	RTD1319D_ISO_ISR_GPIODA_SHIFT		= 20,
	RTD1319D_ISO_ISR_ISO_MISC_SHIFT		= 21,
	RTD1319D_ISO_ISR_CBUS_SHIFT		= 22,
	RTD1319D_ISO_ISR_ETN_SHIFT		= 23,
	RTD1319D_ISO_ISR_USB_HOST_SHIFT		= 24,
	RTD1319D_ISO_ISR_USB_U3_DRD_SHIFT	= 25,
	RTD1319D_ISO_ISR_USB_U2_DRD_SHIFT	= 26,
	RTD1319D_ISO_ISR_WDOG3_NMI_SHIFT	= 27,
	RTD1319D_ISO_ISR_PORB_HV_CEN_SHIFT	= 28,
	RTD1319D_ISO_ISR_PORB_DV_CEN_SHIFT	= 29,
	RTD1319D_ISO_ISR_PORB_AV_CEN_SHIFT	= 30,
	RTD1319D_ISO_ISR_I2C1_REQ_SHIFT		= 31,
};

static const u32 rtd1319d_iso_isr_to_scpu_int_en_mask[32] = {
	[RTD1319D_ISO_ISR_SPI1_SHIFT]		= BIT(1),
	[RTD1319D_ISO_ISR_UR0_SHIFT]		= BIT(2),
	[RTD1319D_ISO_ISR_LSADC0_SHIFT]		= BIT(3),
	[RTD1319D_ISO_ISR_IRDA_SHIFT]		= BIT(5),
	[RTD1319D_ISO_ISR_I2C0_SHIFT]		= BIT(8),
	[RTD1319D_ISO_ISR_I2C1_SHIFT]		= BIT(11),
	[RTD1319D_ISO_ISR_VFD_SHIFT]		= BIT(17),
	[RTD1319D_ISO_ISR_GPIOA_SHIFT]		= BIT(19),
	[RTD1319D_ISO_ISR_GPIODA_SHIFT]		= BIT(20),
	[RTD1319D_ISO_ISR_PORB_HV_CEN_SHIFT]	= BIT(28),
	[RTD1319D_ISO_ISR_PORB_DV_CEN_SHIFT]	= BIT(29),
	[RTD1319D_ISO_ISR_PORB_AV_CEN_SHIFT]	= BIT(30),
	[RTD1319D_ISO_ISR_I2C1_REQ_SHIFT]	= BIT(31),
	[RTD1319D_ISO_ISR_WDOG1_NMI_SHIFT]	= IRQ_ALWAYS_ENABLED,
	[RTD1319D_ISO_ISR_WDOG2_NMI_SHIFT]	= IRQ_ALWAYS_ENABLED,
	[RTD1319D_ISO_ISR_WDOG3_NMI_SHIFT]	= IRQ_ALWAYS_ENABLED,
	[RTD1319D_ISO_ISR_WDOG4_NMI_SHIFT]	= IRQ_ALWAYS_ENABLED,
};

enum rtd1319d_misc_isr_bits {
	RTD1319D_MISC_ISR_UR1_SHIFT		= 3,
	RTD1319D_MISC_ISR_TC5_SHIFT		= 4,
	RTD1319D_MISC_ISR_UR1_TO_SHIFT		= 5,
	RTD1319D_MISC_ISR_TC0_SHIFT		= 6,
	RTD1319D_MISC_ISR_TC1_SHIFT		= 7,
	RTD1319D_MISC_ISR_UR2_SHIFT		= 8,
	RTD1319D_MISC_ISR_UR2_TO_SHIFT		= 13,
	RTD1319D_MISC_ISR_I2C5_SHIFT		= 14,
	RTD1319D_MISC_ISR_I2C4_SHIFT		= 15,
	RTD1319D_MISC_ISR_DRTC_HSEC_SHIFT	= 16,
	RTD1319D_MISC_ISR_DRTC_MIN_SHIFT	= 17,
	RTD1319D_MISC_ISR_DRTC_HOUR_SHIFT	= 18,
	RTD1319D_MISC_ISR_DRTC_DATE_SHIFT	= 19,
	RTD1319D_MISC_ISR_DRTC_ALARM_SHIFT	= 20,
	RTD1319D_MISC_ISR_I2C3_SHIFT		= 23,
	RTD1319D_MISC_ISR_SC0_SHIFT		= 24,
	RTD1319D_MISC_ISR_SC1_SHIFT		= 25,
	RTD1319D_MISC_ISR_SPI_SHIFT		= 27,
	RTD1319D_MISC_ISR_FAN_SHIFT		= 29,
};

static const u32 rtd1319d_misc_isr_to_scpu_int_en_mask[32] = {
	[RTD1319D_MISC_ISR_UR1_SHIFT]		= BIT(3),
	[RTD1319D_MISC_ISR_UR1_TO_SHIFT]	= BIT(5),
	[RTD1319D_MISC_ISR_UR2_TO_SHIFT]	= BIT(6),
	[RTD1319D_MISC_ISR_UR2_SHIFT]		= BIT(7),
	[RTD1319D_MISC_ISR_I2C5_SHIFT]		= BIT(14),
	[RTD1319D_MISC_ISR_I2C4_SHIFT]		= BIT(15),
	[RTD1319D_MISC_ISR_DRTC_HSEC_SHIFT]	= BIT(16),
	[RTD1319D_MISC_ISR_DRTC_MIN_SHIFT]	= BIT(17),
	[RTD1319D_MISC_ISR_DRTC_HOUR_SHIFT]	= BIT(18),
	[RTD1319D_MISC_ISR_DRTC_DATE_SHIFT]	= BIT(19),
	[RTD1319D_MISC_ISR_DRTC_ALARM_SHIFT]	= BIT(20),
	[RTD1319D_MISC_ISR_SC0_SHIFT]		= BIT(24),
	[RTD1319D_MISC_ISR_SC1_SHIFT]		= BIT(25),
	[RTD1319D_MISC_ISR_SPI_SHIFT]		= BIT(27),
	[RTD1319D_MISC_ISR_I2C3_SHIFT]		= BIT(28),
	[RTD1319D_MISC_ISR_FAN_SHIFT]		= BIT(29),
};

static const struct realtek_intc_mask rtd1319d_intc_iso_cfgs[] = {
	{ ISO_NORMAL_MASK, },
	{ ISO_NMI_WDT_MASK, },
};

static const struct realtek_intc_info rtd1319d_intc_iso_info[] = {
	{
		.isr_offset		 = ISO_ISR_OFFSET,
		.scpu_int_en_offset	 = ISO_ISR_EN_OFFSET,
		.isr_to_scpu_int_en_mask = rtd1319d_iso_isr_to_scpu_int_en_mask,
		.subset_mask		 = rtd1319d_intc_iso_cfgs,
		.subset_num		 = ARRAY_SIZE(rtd1319d_intc_iso_cfgs),
	},
};

static const struct realtek_intc_desc rtd1319d_intc_iso_desc = {
	.banks    = rtd1319d_intc_iso_info,
	.bank_num = ARRAY_SIZE(rtd1319d_intc_iso_info),
};

static const struct realtek_intc_mask rtd1319d_intc_misc_cfgs[] = {
	{ MISC_NORMAL_MASK, },
	{ MISC_UART1_MASK, },
	{ MISC_UART2_MASK, },
};

static const struct realtek_intc_info rtd1319d_intc_misc_info[] = {
	{
		.isr_offset		 = MISC_ISR_OFFSET,
		.scpu_int_en_offset	 = MISC_ISR_EN_OFFSET,
		.isr_to_scpu_int_en_mask = rtd1319d_misc_isr_to_scpu_int_en_mask,
		.subset_mask		 = rtd1319d_intc_misc_cfgs,
		.subset_num		 = ARRAY_SIZE(rtd1319d_intc_misc_cfgs),
	},
};

static const struct realtek_intc_desc rtd1319d_intc_misc_desc = {
	.banks    = rtd1319d_intc_misc_info,
	.bank_num = ARRAY_SIZE(rtd1319d_intc_misc_info),
};

static const struct of_device_id realtek_intc_rtd1319d_dt_matches[] = {
	{
		.compatible = "realtek,rtd1319d-iso",
		.data = &rtd1319d_intc_iso_desc,
	}, {
		.compatible = "realtek,rtd1319d-misc",
		.data = &rtd1319d_intc_misc_desc,
	},
	{
		.compatible = "realtek,rtd1325-iso",
		.data = &rtd1319d_intc_iso_desc,
	}, {
		.compatible = "realtek,rtd1325-misc",
		.data = &rtd1319d_intc_misc_desc,
	},
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, realtek_intc_rtd1319d_dt_matches);

static DEFINE_NOIRQ_DEV_PM_OPS(realtek_intc_rtd1319d_pm_ops, realtek_intc_suspend,
				realtek_intc_resume);

static int rtd1319d_intc_probe(struct platform_device *pdev)
{
	const struct realtek_intc_desc *desc;

	desc = of_device_get_match_data(&pdev->dev);
	if (!desc)
		return -EINVAL;

	return realtek_intc_probe(pdev, desc);
}

static struct platform_driver realtek_intc_rtd1319d_driver = {
	.probe = rtd1319d_intc_probe,
	.remove = realtek_intc_remove,
	.driver = {
		.name = "realtek_intc_rtd1319d",
		.of_match_table = realtek_intc_rtd1319d_dt_matches,
		.pm = pm_sleep_ptr(&realtek_intc_rtd1319d_pm_ops),
	},
};
module_platform_driver(realtek_intc_rtd1319d_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Realtek RTD1319D and RTD1325 Interrupt Controller Driver");
