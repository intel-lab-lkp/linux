/* SPDX-License-Identifier: GPL-2.0 */

#ifndef _CDNSP_SKY1_H
#define _CDNSP_SKY1_H
#include <linux/clk.h>
#include <linux/reset.h>
#include <linux/types.h>

#define MODE_STRAP_OTG                  0

#define AXI_HALT                        BIT(31)
#define AXI_BMAX_VALUE_DEFAULT          0x7

#define D_XEC_CFG_3XPORT_MODE           0x2040
#define D_XEC_AXI_CAP                   0x2174
#define D_XEC_AXI_CTRL0                 0x217C
#define D_XEC_PRE_REG_250NS             0x21E8
#define D_XEC_PRE_REG_1US               0x21EC
#define D_XEC_PRE_REG_10US              0x21F0
#define D_XEC_PRE_REG_100US             0x21F4
#define D_XEC_PRE_REG_125US             0x21F8
#define D_XEC_PRE_REG_1MS               0x21FC
#define D_XEC_PRE_REG_10MS              0x2200
#define D_XEC_PRE_REG_100MS             0x2204
#define D_XEC_LPM_PRE_REG_250NS         0x2208
#define D_XEC_LPM_PRE_REG_1US           0x220C
#define D_XEC_LPM_PRE_REG_10US          0x2210
#define D_XEC_LPM_PRE_REG_100US         0x2214
#define D_XEC_LPM_PRE_REG_125US         0x2218
#define D_XEC_LPM_PRE_REG_1MS           0x221C
#define D_XEC_LPM_PRE_REG_10MS          0x2220
#define D_XEC_LPM_PRE_REG_100MS         0x2224

#define XEC_CFG_3XPORT_MODE             0x2040
#define XEC_PRE_REG_250NS               0x21E8
#define XEC_PRE_REG_1US                 0x21EC
#define XEC_PRE_REG_10US                0x21F0
#define XEC_PRE_REG_100US               0x21F4
#define XEC_PRE_REG_125US               0x21F8
#define XEC_PRE_REG_1MS                 0x21FC
#define XEC_PRE_REG_10MS                0x2200
#define XEC_PRE_REG_100MS               0x2204
#define XEC_LPM_PRE_REG_250NS           0x2208
#define XEC_LPM_PRE_REG_1US             0x220C
#define XEC_LPM_PRE_REG_10US            0x2210
#define XEC_LPM_PRE_REG_100US           0x2214
#define XEC_LPM_PRE_REG_125US           0x2218
#define XEC_LPM_PRE_REG_1MS             0x221C
#define XEC_LPM_PRE_REG_10MS            0x2220
#define XEC_LPM_PRE_REG_100MS           0x2224
#define XEC_USBSSP_CHICKEN_BITS_3       0x2230
#define XEC_USBSSP_CLK_GATING_CTRL      0x2234
#define XECP_PM_PMCSR                   0x2240

/* XEC_USBSSP_CLK_GATING_CTRL */
#define HOST20_ACLK_GATING_DISABLE      BIT(4)
#define HOST20_UTMI_GATING_DISABLE      BIT(5)

/* XECP_PM_PMCSR */
#define PS_MASK                         GENMASK(1, 0)
#define PS_D0                           0
#define PS_D3                           3
#define PS_PME_En                       BIT(8)

#define D_XEC_CFG_3XPORT_MODE_VALUE     0xa0031e07
#define XEC_CFG_3XPORT_MODE_VALUE       0xa0031e07
#define CFG_3XPORT_MODE_DIS_SSP         (~BIT(31))

#define CFG_APB_TIMEOUT_PSLVERR_EN      BIT(22)
#define CFG_APB_PSLVERR_EN              BIT(23)

#define CIX_USB_CLK_NUM                 (4)
/* Clocks that are gated while the controller is suspended */
#define CIX_USB_CLK_SUSPEND_MASK        (BIT(0) | BIT(1))
#define CIX_USB_CLK_ALL_MASK            GENMASK(CIX_USB_CLK_NUM - 1, 0)
#define CIX_USB_AXI_WR_CACHE_VALUE      0x33
#define CIX_USB_CLK_32K                 32000
#define CIX_USB_CLK_8M                  8000000

#define AXI_CLOCK_VALID                 BIT(1)

struct cdnsp_sky1 {
	struct device *dev;
	void __iomem *rcsu_base;
	unsigned int rcsu_status_offset;
	void __iomem *xhci_base;
	void __iomem *device_base;
	struct reset_control *reset;
	struct reset_control *preset;
	struct clk *cix_usb_clks[CIX_USB_CLK_NUM];
	unsigned long clks_enabled;
	unsigned int strap_offset;
	unsigned int strap_bit;
	struct regmap	*usb_syscon;
	int lpm_clk_freq;
	int sof_clk_freq;
	bool u3_disable;
	bool ssp_disable;
	int axi_bmax_value;
};

#endif /* _CDNSP_SKY1_H */
