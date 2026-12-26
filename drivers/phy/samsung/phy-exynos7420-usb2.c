// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos7420 HSIC PHY
 *
 * Register definitions based on phy-exynos5250-usb2.c.
 * Copyright (C) 2013 Samsung Electronics Co., Ltd.
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/regmap.h>
#include <linux/types.h>

#include "phy-samsung-usb2.h"

#define EXYNOS_7420_HOSTPHYCTRL0			0x0
#define EXYNOS_7420_HOSTPHYCTRL0_PHYSWRSTALL		BIT(31)
#define EXYNOS_7420_HSICPHYCTRL1			0x10
#define EXYNOS_7420_HSICPHYTUNE1			0x14
#define EXYNOS_7420_HSICPHYTUNE1_TXSRTUNE_MASK		GENMASK(7, 4)
#define EXYNOS_7420_HSICPHYTUNE1_TXSRTUNE_DEFAULT	(0x3 << 4)
#define EXYNOS_7420_HSICPHYTUNE1_TXPRDTUNE_MASK		GENMASK(3, 2)
#define EXYNOS_7420_HSICPHYTUNE1_TXPRDTUNE_DEFAULT	(0x2 << 2)
#define EXYNOS_7420_HSICPHYTUNE1_TXRPUTUNE_MASK		GENMASK(1, 0)
#define EXYNOS_7420_HSICPHYTUNE1_TXRPUTUNE_DEFAULT	0x2
#define EXYNOS_7420_HSICPHYCTRL1_REFCLKSEL_MASK		(0x3 << 23)
#define EXYNOS_7420_HSICPHYCTRL1_REFCLKSEL_DEFAULT	(0x2 << 23)
#define EXYNOS_7420_HSICPHYCTRL1_REFCLKDIV_MASK		(0x7f << 16)
#define EXYNOS_7420_HSICPHYCTRL1_REFCLKDIV_12		(0x24 << 16)
#define EXYNOS_7420_HSICPHYCTRL1_SIDDQ			BIT(6)
#define EXYNOS_7420_HSICPHYCTRL1_FORCESLEEP		BIT(5)
#define EXYNOS_7420_HSICPHYCTRL1_FORCESUSPEND		BIT(4)
#define EXYNOS_7420_HSICPHYCTRL1_PHYSWRST		BIT(0)
#define EXYNOS_7420_HOSTEHCICTRL			0x30
#define EXYNOS_7420_HOSTEHCICTRL_ENAINCRXALIGN		BIT(29)
#define EXYNOS_7420_HOSTEHCICTRL_ENAINCR4		BIT(28)
#define EXYNOS_7420_HOSTEHCICTRL_ENAINCR8		BIT(27)
#define EXYNOS_7420_HOSTEHCICTRL_ENAINCR16		BIT(26)
#define EXYNOS_7420_HOSTOVRCURCTL			0x58
#define EXYNOS_7420_HOSTOVRCURCTL_OVERCUR_SEL		BIT(1)
#define EXYNOS_7420_HOSTOVRCURCTL_OVER_CURRENT		BIT(0)
#define EXYNOS_7420_USB_ISOL_HSIC_OFFSET	0x704
#define EXYNOS_7420_USB_ISOL_HSIC_ENABLE	BIT(1)

static void exynos7420_hsic_configure(struct samsung_usb2_phy_driver *drv)
{
	u32 val;

	/*
	 * Follow the Exynos7420 CAL sequence from Samsung's universal7420
	 * kernel (drivers/usb/phy/phy-samsung-usb2-cal.c:28-67 at
	 * cfd6a2f80d15). Release HOSTPHYCTRL0_PHYSWRSTALL before
	 * configuring HSICPHYCTRL1. Vendor phy-samsung-usb2-cal.c:35-37,
	 * 74-76 only toggle HOST_CTRL0_PHYSWRSTALL on HOSTPHYCTRL0 and
	 * do not issue the Exynos5250 PHYSWRST pulse.
	 */
	val = readl(drv->reg_phy + EXYNOS_7420_HOSTPHYCTRL0);
	val &= ~EXYNOS_7420_HOSTPHYCTRL0_PHYSWRSTALL;
	writel(val, drv->reg_phy + EXYNOS_7420_HOSTPHYCTRL0);

	val = readl(drv->reg_phy + EXYNOS_7420_HSICPHYCTRL1);
	val &= ~(EXYNOS_7420_HSICPHYCTRL1_REFCLKSEL_MASK |
		 EXYNOS_7420_HSICPHYCTRL1_REFCLKDIV_MASK |
		 EXYNOS_7420_HSICPHYCTRL1_SIDDQ |
		 EXYNOS_7420_HSICPHYCTRL1_FORCESLEEP |
		 EXYNOS_7420_HSICPHYCTRL1_FORCESUSPEND |
		 EXYNOS_7420_HSICPHYCTRL1_PHYSWRST);
	val |= EXYNOS_7420_HSICPHYCTRL1_REFCLKSEL_DEFAULT |
	       EXYNOS_7420_HSICPHYCTRL1_REFCLKDIV_12;
	writel(val, drv->reg_phy + EXYNOS_7420_HSICPHYCTRL1);

	val = readl(drv->reg_phy + EXYNOS_7420_HOSTEHCICTRL);
	val |= EXYNOS_7420_HOSTEHCICTRL_ENAINCRXALIGN |
	       EXYNOS_7420_HOSTEHCICTRL_ENAINCR4 |
	       EXYNOS_7420_HOSTEHCICTRL_ENAINCR8 |
	       EXYNOS_7420_HOSTEHCICTRL_ENAINCR16;
	writel(val, drv->reg_phy + EXYNOS_7420_HOSTEHCICTRL);

	val = readl(drv->reg_phy + EXYNOS_7420_HSICPHYTUNE1);
	val &= ~(EXYNOS_7420_HSICPHYTUNE1_TXSRTUNE_MASK |
		 EXYNOS_7420_HSICPHYTUNE1_TXPRDTUNE_MASK |
		 EXYNOS_7420_HSICPHYTUNE1_TXRPUTUNE_MASK);
	val |= EXYNOS_7420_HSICPHYTUNE1_TXSRTUNE_DEFAULT |
	       EXYNOS_7420_HSICPHYTUNE1_TXPRDTUNE_DEFAULT |
	       EXYNOS_7420_HSICPHYTUNE1_TXRPUTUNE_DEFAULT;
	writel(val, drv->reg_phy + EXYNOS_7420_HSICPHYTUNE1);

	/*
	 * Program HOSTOVRCURCTL after releasing PHYSWRSTALL so the write
	 * is not lost while the host block is held in reset. Samsung's
	 * universal7420 driver (drivers/usb/phy/phy-samsung-usb2.c:242-252)
	 * writes HOSTOVRCURCTL before samsung_exynos5_cal_usb2phy_enable()
	 * with a REVISIT comment asking to move it below that call. The
	 * internal HSIC link has no external overcurrent input.
	 */
	val = readl(drv->reg_phy + EXYNOS_7420_HOSTOVRCURCTL);
	val |= EXYNOS_7420_HOSTOVRCURCTL_OVERCUR_SEL |
	       EXYNOS_7420_HOSTOVRCURCTL_OVER_CURRENT;
	writel(val, drv->reg_phy + EXYNOS_7420_HOSTOVRCURCTL);

	fsleep(50);
}

static int exynos7420_hsic_power_on(struct samsung_usb2_phy_instance *inst)
{
	struct samsung_usb2_phy_driver *drv = inst->drv;
	int ret;

	/* Bit 0 in the same register controls the USB3 PHY. */
	ret = regmap_set_bits(drv->reg_pmu, EXYNOS_7420_USB_ISOL_HSIC_OFFSET,
			      EXYNOS_7420_USB_ISOL_HSIC_ENABLE);
	if (ret)
		return ret;

	fsleep(10);
	exynos7420_hsic_configure(drv);

	return 0;
}

static int exynos7420_hsic_power_off(struct samsung_usb2_phy_instance *inst)
{
	struct samsung_usb2_phy_driver *drv = inst->drv;
	void __iomem *host = drv->reg_phy + EXYNOS_7420_HOSTPHYCTRL0;
	void __iomem *hsic = drv->reg_phy + EXYNOS_7420_HSICPHYCTRL1;
	u32 host_ctrl = readl(host);
	u32 hsic_ctrl = readl(hsic);
	int ret;

	writel(host_ctrl | EXYNOS_7420_HOSTPHYCTRL0_PHYSWRSTALL, host);
	writel(hsic_ctrl | EXYNOS_7420_HSICPHYCTRL1_SIDDQ |
	       EXYNOS_7420_HSICPHYCTRL1_FORCESLEEP |
	       EXYNOS_7420_HSICPHYCTRL1_FORCESUSPEND, hsic);

	ret = regmap_clear_bits(drv->reg_pmu, EXYNOS_7420_USB_ISOL_HSIC_OFFSET,
				EXYNOS_7420_USB_ISOL_HSIC_ENABLE);
	if (ret)
		/*
		 * The PHY core retains the power reference on error, and
		 * PHYSWRSTALL may have reset the host/tune/overcurrent
		 * registers. Re-apply the full power-up sequence.
		 */
		exynos7420_hsic_configure(drv);

	return ret;
}

/* Set the HSIC PLL rate before programming its 48 MHz divider. */
static const struct samsung_usb2_phy_clk exynos7420_hsic_clks[] = {
	{ "ahb" },
	{ "ahb2axi" },
	{ "axius" },
	{ "hsic", 480 * MHZ },
	{ "usbhost", 48 * MHZ },
	{ "free", 60 * MHZ },
	{ "hsic_phy", 60 * MHZ },
};

static const struct samsung_usb2_common_phy exynos7420_phys[] = {
	{
		.label		= "hsic",
		.id		= 0,
		.power_on	= exynos7420_hsic_power_on,
		.power_off	= exynos7420_hsic_power_off,
	},
};

const struct samsung_usb2_phy_config exynos7420_usb2_phy_config = {
	.no_vbus		= true,
	.extra_clks		= exynos7420_hsic_clks,
	.num_extra_clks		= ARRAY_SIZE(exynos7420_hsic_clks),
	.ref_rate		= 12 * MHZ,
	.num_phys		= ARRAY_SIZE(exynos7420_phys),
	.phys			= exynos7420_phys,
};
