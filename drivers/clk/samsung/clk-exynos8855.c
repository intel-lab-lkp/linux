// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Author: Raghav Sharma <raghav.s@samsung.com>
 *
 * Common Clock Framework support for Exynos 8855 SoC.
 */

#include <linux/clk-provider.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include <dt-bindings/clock/samsung,exynos8855.h>

#include "clk.h"
#include "clk-exynos-arm64.h"

/* NOTE: Must be equal to the last clock ID increased by one */
#define CLKS_NR_HSI	(CLK_GOUT_HSI_UFS_EMBD_UNIPRO_HSI + 1)
#define CLKS_NR_PERIC	(CLK_GOUT_PERIC_USI05_I2C_IPCLKPORT_IPCLK + 1)
#define CLKS_NR_PERIS	(CLK_GOUT_PERIS_TMU_IPCLKPORT_PCLK + 1)
#define CLKS_NR_TOP	(CLK_GOUT_CLKCMU_G3D_HTU + 1)
#define CLKS_NR_USB	(CLK_GOUT_USB_USB20DRD_TOP_IPCLKPORT_I_USB20DRD_REF_CLK_40 + 1)

#define EXYNOS8855_HSI_GATE_DBG_OFFSET		0x2000
#define EXYNOS8855_PERIS_GATE_DBG_OFFSET	0x2004
#define EXYNOS8855_PERIC_GATE_DBG_OFFSET	0x2024
#define EXYNOS8855_TOP_GATE_DBG_OFFSET		0x20A0
#define EXYNOS8855_USB_GATE_DBG_OFFSET		0x2004

#define EXYNOS8855_DRCG_EN_OFFSET	0x104
#define EXYNOS8855_MEMCLK_OFFSET	0x108

/* ---- CMU_TOP --------------------------------------------------------- */

/* Register Offset definitions for CMU_TOP (0x13900000) */

#define PLL_CON8_PLL_SHARED0		0x0004
#define PLL_LOCKTIME_PLL_SHARED0	0x0008
#define PLL_CON8_PLL_SHARED1		0x000c
#define PLL_LOCKTIME_PLL_SHARED1	0x0010
#define PLL_CON8_PLL_SHARED2		0x0014
#define PLL_LOCKTIME_PLL_SHARED2	0x0018
#define PLL_CON8_PLL_MMC		0x001c
#define PLL_LOCKTIME_PLL_MMC		0x0020
#define PLL_CON8_PLL_SHARED3		0x0024
#define PLL_LOCKTIME_PLL_SHARED3	0x0028
#define PLL_CON8_PLL_MIF_SWITCH	0x002c
#define PLL_LOCKTIME_PLL_MIF_SWITCH	0x0030
#define PLL_CON8_PLL_SHARED4		0x0034
#define PLL_LOCKTIME_PLL_SHARED4	0x0038
#define PLL_LOCKTIME_REG_PLL_SHARED0	0x0080
#define PLL_LOCKTIME_REG_PLL_SHARED1	0x0084
#define PLL_LOCKTIME_REG_PLL_SHARED2	0x0088
#define PLL_LOCKTIME_REG_PLL_MMC	0x008c
#define PLL_LOCKTIME_REG_PLL_SHARED3	0x0090
#define PLL_LOCKTIME_REG_PLL_MIF_SWITCH	0x0094
#define PLL_LOCKTIME_REG_PLL_SHARED4	0x0098
#define PLL_CON0_PLL_SHARED0		0x0100
#define PLL_CON1_PLL_SHARED0		0x0104
#define PLL_CON2_PLL_SHARED0		0x0108
#define PLL_CON3_PLL_SHARED0		0x010c
#define PLL_CON4_PLL_SHARED0		0x0110
#define PLL_CON5_PLL_SHARED0		0x0114
#define PLL_CON6_PLL_SHARED0		0x0118
#define PLL_CON7_PLL_SHARED0		0x011c
#define PLL_CON0_PLL_SHARED1		0x0140
#define PLL_CON1_PLL_SHARED1		0x0144
#define PLL_CON2_PLL_SHARED1		0x0148
#define PLL_CON3_PLL_SHARED1		0x014c
#define PLL_CON4_PLL_SHARED1		0x0150
#define PLL_CON5_PLL_SHARED1		0x0154
#define PLL_CON6_PLL_SHARED1		0x0158
#define PLL_CON7_PLL_SHARED1		0x015c
#define PLL_CON0_PLL_SHARED2		0x0180
#define PLL_CON1_PLL_SHARED2		0x0184
#define PLL_CON2_PLL_SHARED2		0x0188
#define PLL_CON3_PLL_SHARED2		0x018c
#define PLL_CON4_PLL_SHARED2		0x0190
#define PLL_CON5_PLL_SHARED2		0x0194
#define PLL_CON6_PLL_SHARED2		0x0198
#define PLL_CON7_PLL_SHARED2		0x019c
#define PLL_CON0_PLL_MMC		0x01c0
#define PLL_CON1_PLL_MMC		0x01c4
#define PLL_CON2_PLL_MMC		0x01c8
#define PLL_CON3_PLL_MMC		0x01cc
#define PLL_CON4_PLL_MMC		0x01d0
#define PLL_CON5_PLL_MMC		0x01d4
#define PLL_CON6_PLL_MMC		0x01d8
#define PLL_CON7_PLL_MMC		0x01dc
#define PLL_CON0_PLL_SHARED3		0x0200
#define PLL_CON1_PLL_SHARED3		0x0204
#define PLL_CON2_PLL_SHARED3		0x0208
#define PLL_CON3_PLL_SHARED3		0x020c
#define PLL_CON4_PLL_SHARED3		0x0210
#define PLL_CON5_PLL_SHARED3		0x0214
#define PLL_CON6_PLL_SHARED3		0x0218
#define PLL_CON7_PLL_SHARED3		0x021c
#define PLL_CON0_PLL_MIF_SWITCH	0x0240
#define PLL_CON1_PLL_MIF_SWITCH	0x0244
#define PLL_CON2_PLL_MIF_SWITCH	0x0248
#define PLL_CON3_PLL_MIF_SWITCH	0x024c
#define PLL_CON4_PLL_MIF_SWITCH	0x0250
#define PLL_CON5_PLL_MIF_SWITCH	0x0254
#define PLL_CON6_PLL_MIF_SWITCH	0x0258
#define PLL_CON7_PLL_MIF_SWITCH	0x025c
#define PLL_CON0_PLL_SHARED4		0x0280
#define PLL_CON1_PLL_SHARED4		0x0284
#define PLL_CON2_PLL_SHARED4		0x0288
#define PLL_CON3_PLL_SHARED4		0x028c
#define PLL_CON4_PLL_SHARED4		0x0290
#define PLL_CON5_PLL_SHARED4		0x0294
#define PLL_CON6_PLL_SHARED4		0x0298
#define PLL_CON7_PLL_SHARED4		0x029c
#define CONTROLLER_OPTION0_CMU_CTRL	0x0800
#define CLKOUT_CON_CMU_TOP_CLKOUT0	0x0810
#define HCHGEN_CLKMUX_CMU_CUSTOM_TOP_MUX_CMUREF	0x0840
#define CLK_CON_MUX_CLKCMU_AUD_CPU		0x1000
#define CLK_CON_MUX_CLKCMU_AUD_NOC		0x1004
#define CLK_CON_MUX_CLKCMU_CPUCL0_SWITCH	0x1008
#define CLK_CON_MUX_CLKCMU_CPUCL0_NOCP		0x100c
#define CLK_CON_MUX_CLKCMU_DSU_SWITCH		0x1010
#define CLK_CON_MUX_CLKCMU_CPUCL1_SWITCH	0x1014
#define CLK_CON_MUX_CLKCMU_CIS_CLK0		0x1018
#define CLK_CON_MUX_CLKCMU_CIS_CLK1		0x101c
#define CLK_CON_MUX_CLKCMU_CIS_CLK2		0x1020
#define CLK_CON_MUX_CLKCMU_CIS_CLK3		0x1024
#define CLK_CON_MUX_CLKCMU_CIS_CLK4		0x1028
#define CLK_CON_MUX_CLKCMU_CMU_BOOST_TOP	0x102c
#define CLK_CON_MUX_CLKCMU_CMU_BOOST		0x1030
#define CLK_CON_MUX_CLKCMU_CMU_BOOST_CPU	0x1034
#define CLK_CON_MUX_CLKCMU_CMU_BOOST_MIF0	0x1038
#define CLK_CON_MUX_CLKCMU_CSIS_NOC		0x103c
#define CLK_CON_MUX_CLKCMU_CSTAT_NOC		0x1040
#define CLK_CON_MUX_CLKCMU_CSTAT_BYRP		0x1044
#define CLK_CON_MUX_CLKCMU_DPU_NOC		0x1048
#define CLK_CON_MUX_CLKCMU_G3DCORE_SWITCH	0x104c
#define CLK_CON_MUX_CLKCMU_HSI_NOC		0x1050
#define CLK_CON_MUX_CLKCMU_HSI_UFS_EMBD	0x1054
#define CLK_CON_MUX_CLKCMU_M2M_NOC		0x1058
#define CLK_CON_MUX_CLKCMU_M2M_JPEG		0x105c
#define CLK_CON_MUX_CLKCMU_M2M_GDC		0x1060
#define CLK_CON_MUX_CLKCMU_MIF1_NOCP		0x1064
#define CLK_CON_MUX_CLKCMU_MFC_NOC		0x1068
#define CLK_CON_MUX_CLKCMU_MIF0_NOCP		0x106c
#define CLK_CON_MUX_CLKCMU_NOCL0_NOC		0x1070
#define CLK_CON_MUX_CLKCMU_NOCL1A_NOC		0x1074
#define CLK_CON_MUX_CLKCMU_PERIC_NOC		0x1078
#define CLK_CON_MUX_CLKCMU_PERIC_MMC_CARD	0x107c
#define CLK_CON_MUX_CLKCMU_PERIC_IP		0x1080
#define CLK_CON_MUX_CLKCMU_RGBP_NOC		0x1084
#define CLK_CON_MUX_CLKCMU_USB_NOC		0x1088
#define CLK_CON_MUX_CLKCMU_USB_USB20DRD	0x108c
#define CLK_CON_MUX_CLKCMU_YUVP_NOC		0x1090
#define CLK_CON_MUX_CLKCMU_ALIVE_NOC		0x1094
#define CLK_CON_MUX_CLKCMU_CSIS_DCPHY		0x1098
#define CLK_CON_MUX_CLKCMU_CSIS_OIS		0x109c
#define CLK_CON_MUX_CLKCMU_ICPU_NOCD_0		0x10a0
#define CLK_CON_MUX_CLKCMU_ICPU_NOCD_1		0x10a4
#define CLK_CON_CMU_CUSTOM_TOP_MUX_CMUREF	0x10a8
#define CLK_CON_MUX_CLKCMU_GNPU0_NOC		0x10ac
#define CLK_CON_MUX_CLKCMU_GNPU0_XMAA		0x10b0
#define CLK_CON_MUX_CLKCMU_SDMA_NOC		0x10b4
#define CLK_CON_MUX_CLKCMU_DNC_HTU		0x10b8
#define CLK_CON_MUX_CLKCMU_DNC_NOC		0x10bc
#define CLK_CON_MUX_CLKCMU_PSP_NOC		0x10c0
#define CLK_CON_MUX_CLKCMU_PERIS_GIC		0x10c4
#define CLK_CON_MUX_CLKCMU_PERIS_NOC		0x10c8
#define CLK_CON_MUX_CLKCMU_G3D_NOCP		0x10cc
#define CLK_CON_MUX_CLKCMU_USI_NOC		0x10d0
#define CLK_CON_MUX_CLKCMU_USI_IP		0x10d4
#define CLK_CON_MUX_CLKCMU_CPUCL0_DBG_NOC	0x10d8
#define CLK_CON_MUX_CLKCMU_BOOST_RCO		0x10dc
#define CLK_CON_MUX_CLKCMU_MIF0_SWITCH		0x10e0
#define CLK_CON_MUX_CLKCMU_MIF1_SWITCH		0x10e4
#define CLK_CON_MUX_CLKCMU_NOCL1B_NOC		0x10e8
#define CLK_CON_MUX_CLKCMU_CPUCL2_SWITCH	0x10ec
#define CLK_CON_MUX_CLKCMU_CMU_BOOST_MIF1	0x10f0
#define CLK_CON_MUX_CLKCMU_CSTAT_MCSC		0x10f4
#define CLK_CON_MUX_CLKCMU_G3D_HTU		0x10f8
#define CLK_CON_DIV_CLKCMU_AUD_CPU		0x1800
#define CLK_CON_DIV_CLKCMU_AUD_NOC		0x1804
#define CLK_CON_DIV_CLKCMU_CPUCL0_SWITCH	0x1808
#define CLK_CON_DIV_CLKCMU_CPUCL0_NOCP		0x180c
#define CLK_CON_DIV_CLKCMU_DSU_SWITCH		0x1810
#define CLK_CON_DIV_CLKCMU_CPUCL1_SWITCH	0x1814
#define CLK_CON_DIV_CLKCMU_CIS_CLK0		0x1818
#define CLK_CON_DIV_CLKCMU_CIS_CLK1		0x181c
#define CLK_CON_DIV_CLKCMU_CIS_CLK2		0x1820
#define CLK_CON_DIV_CLKCMU_CIS_CLK3		0x1824
#define CLK_CON_DIV_CLKCMU_CIS_CLK4		0x1828
#define CLK_CON_DIV_CLKCMU_CMU_BOOST_TOP	0x182c
#define CLK_CON_DIV_CLKCMU_CMU_BOOST		0x1830
#define CLK_CON_DIV_CLKCMU_CSIS_NOC		0x1834
#define CLK_CON_DIV_CLKCMU_CMU_BOOST_CPU	0x1838
#define CLK_CON_DIV_CLKCMU_CMU_BOOST_MIF0	0x183c
#define CLK_CON_DIV_CLKCMU_CSTAT_NOC		0x1840
#define CLK_CON_DIV_CLKCMU_CSTAT_BYRP		0x1844
#define CLK_CON_DIV_CLKCMU_DPU_NOC		0x1848
#define CLK_CON_DIV_CLKCMU_G3DCORE_SWITCH	0x184c
#define CLK_CON_DIV_CLKCMU_HSI_NOC		0x1850
#define CLK_CON_DIV_CLKCMU_HSI_UFS_EMBD	0x1854
#define CLK_CON_DIV_CLKCMU_M2M_NOC		0x1858
#define CLK_CON_DIV_CLKCMU_M2M_JPEG		0x185c
#define CLK_CON_DIV_CLKCMU_M2M_GDC		0x1860
#define CLK_CON_DIV_CLKCMU_MIF1_NOCP		0x1864
#define CLK_CON_DIV_CLKCMU_MFC_NOC		0x1868
#define CLK_CON_DIV_CLKCMU_MIF0_NOCP		0x186c
#define CLK_CON_DIV_CLKCMU_NOCL0_NOC		0x1870
#define CLK_CON_DIV_CLKCMU_NOCL1A_NOC		0x1874
#define CLK_CON_DIV_CLKCMU_PERIC_NOC		0x1878
#define CLK_CON_DIV_CLKCMU_PERIC_MMC_CARD	0x187c
#define CLK_CON_DIV_CLKCMU_PERIC_IP		0x1880
#define CLK_CON_DIV_CLKCMU_RGBP_NOC		0x1884
#define CLK_CON_DIV_CLKCMU_USB_NOC		0x1888
#define CLK_CON_DIV_CLKCMU_USB_USB20DRD	0x188c
#define CLK_CON_DIV_CLKCMU_YUVP_NOC		0x1890
#define CLK_CON_DIV_CLKCMU_ALIVE_NOC		0x1894
#define CLK_CON_DIV_CLKCMU_CSIS_DCPHY		0x1898
#define CLK_CON_DIV_CLKCMU_CSIS_OIS		0x189c
#define CLK_CON_DIV_CLKCMU_ICPU_NOCD_0		0x18a0
#define CLK_CON_DIV_CLKCMU_ICPU_NOCD_1		0x18a4
#define CLK_CON_DIV_CLKCMU_GNPU0_NOC		0x18a8
#define CLK_CON_DIV_CLKCMU_GNPU0_XMAA		0x18ac
#define CLK_CON_DIV_CLKCMU_SDMA_NOC		0x18b0
#define CLK_CON_DIV_CLKCMU_DNC_HTU		0x18b4
#define CLK_CON_DIV_CLKCMU_DNC_NOC		0x18b8
#define CLK_CON_DIV_CLKCMU_PSP_NOC		0x18bc
#define CLK_CON_DIV_CLKCMU_PERIS_GIC		0x18c0
#define CLK_CON_DIV_CLKCMU_PERIS_NOC		0x18c4
#define CLK_CON_DIV_CLKCMU_G3D_NOCP		0x18c8
#define CLK_CON_DIV_CLKCMU_USI_NOC		0x18cc
#define CLK_CON_DIV_CLKCMU_USI_IP		0x18d0
#define CLK_CON_DIV_CLKCMU_CPUCL0_DBG_NOC	0x18d4
#define CLK_CON_DIV_CLKCMU_NOCL1B_NOC		0x18d8
#define CLK_CON_DIV_CLKCMU_CPUCL2_SWITCH	0x18dc
#define CLK_CON_DIV_CLKCMU_CMU_BOOST_MIF1	0x18e0
#define CLK_CON_DIV_CLKCMU_CSTAT_MCSC		0x18e4
#define CLK_CON_DIV_CLKCMU_G3D_HTU		0x18e8
#define CLK_CON_GAT_GATE_CLKCMU_AUD_CPU	0x2000
#define CLK_CON_GAT_GATE_CLKCMU_AUD_NOC	0x2004
#define CLK_CON_GAT_GATE_CLKCMU_CPUCL0_SWITCH	0x2008
#define CLK_CON_GAT_GATE_CLKCMU_CPUCL0_NOCP	0x200c
#define CLK_CON_GAT_GATE_CLKCMU_DSU_SWITCH	0x2010
#define CLK_CON_GAT_GATE_CLKCMU_CPUCL1_SWITCH	0x2014
#define CLK_CON_GAT_GATE_CLKCMU_CIS_CLK0	0x2018
#define CLK_CON_GAT_GATE_CLKCMU_CIS_CLK1	0x201c
#define CLK_CON_GAT_GATE_CLKCMU_CIS_CLK2	0x2020
#define CLK_CON_GAT_GATE_CLKCMU_CIS_CLK3	0x2024
#define CLK_CON_GAT_GATE_CLKCMU_CIS_CLK4	0x2028
#define CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_TOP	0x202c
#define CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST	0x2030
#define CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_CPU	0x2034
#define CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_MIF0	0x2038
#define CLK_CON_GAT_GATE_CLKCMU_CSIS_NOC	0x203c
#define CLK_CON_GAT_GATE_CLKCMU_CSTAT_NOC	0x2040
#define CLK_CON_GAT_GATE_CLKCMU_CSTAT_BYRP	0x2044
#define CLK_CON_GAT_GATE_CLKCMU_DPU_NOC	0x2048
#define CLK_CON_GAT_GATE_CLKCMU_G3DCORE_SWITCH	0x204c
#define CLK_CON_GAT_GATE_CLKCMU_HSI_NOC	0x2050
#define CLK_CON_GAT_GATE_CLKCMU_HSI_UFS_EMBD	0x2054
#define CLK_CON_GAT_GATE_CLKCMU_M2M_NOC	0x2058
#define CLK_CON_GAT_GATE_CLKCMU_M2M_JPEG	0x205c
#define CLK_CON_GAT_GATE_CLKCMU_M2M_GDC	0x2060
#define CLK_CON_GAT_GATE_CLKCMU_MIF1_NOCP	0x2064
#define CLK_CON_GAT_GATE_CLKCMU_MFC_NOC	0x2068
#define CLK_CON_GAT_GATE_CLKCMU_MIF0_NOCP	0x206c
#define CLK_CON_GAT_GATE_CLKCMU_NOCL0_NOC	0x2070
#define CLK_CON_GAT_GATE_CLKCMU_NOCL1A_NOC	0x2074
#define CLK_CON_GAT_GATE_CLKCMU_PERIC_NOC	0x2078
#define CLK_CON_GAT_GATE_CLKCMU_PERIC_MMC_CARD	0x207c
#define CLK_CON_GAT_GATE_CLKCMU_PERIC_IP	0x2080
#define CLK_CON_GAT_GATE_CLKCMU_RGBP_NOC	0x2084
#define CLK_CON_GAT_GATE_CLKCMU_USB_NOC	0x2088
#define CLK_CON_GAT_GATE_CLKCMU_USB_USB20DRD	0x208c
#define CLK_CON_GAT_GATE_CLKCMU_YUVP_NOC	0x2090
#define CLK_CON_GAT_GATE_CLKCMU_ALIVE_NOC	0x2094
#define CLK_CON_GAT_GATE_CLKCMU_CSIS_DCPHY	0x2098
#define CLK_CON_GAT_GATE_CLKCMU_CSIS_OIS	0x209c
#define CLK_CON_GAT_AP2CP_SHARED0_CLK		0x20a0
#define CLK_CON_GAT_AP2CP_SHARED1_CLK		0x20a4
#define CLK_CON_GAT_AP2CP_SHARED2_CLK		0x20a8
#define CLK_CON_GAT_AP2CP_HISPEEDY_CLK		0x20ac
#define CLK_CON_GAT_GATE_CLKCMU_ICPU_NOCD_0	0x20b0
#define CLK_CON_GAT_GATE_CLKCMU_ICPU_NOCD_1	0x20b4
#define CLK_CON_GAT_GATE_CLKCMU_GNPU0_NOC	0x20b8
#define CLK_CON_GAT_GATE_CLKCMU_GNPU0_XMAA	0x20bc
#define CLK_CON_GAT_GATE_CLKCMU_SDMA_NOC	0x20c0
#define CLK_CON_GAT_GATE_CLKCMU_DNC_HTU	0x20c4
#define CLK_CON_GAT_GATE_CLKCMU_DNC_NOC	0x20c8
#define CLK_CON_GAT_GATE_CLKCMU_PSP_NOC	0x20cc
#define CLK_CON_GAT_GATE_CLKCMU_PERIS_GIC	0x20d0
#define CLK_CON_GAT_GATE_CLKCMU_PERIS_NOC	0x20d4
#define CLK_CON_GAT_GATE_CLKCMU_G3D_NOCP	0x20d8
#define CLK_CON_GAT_GATE_CLKCMU_USI_NOC	0x20dc
#define CLK_CON_GAT_GATE_CLKCMU_USI_IP		0x20e0
#define CLK_CON_GAT_GATE_CLKCMU_CPUCL0_DBG_NOC	0x20e4
#define CLK_CON_GAT_GATE_CLKCMU_MIF0_SWITCH	0x20e8
#define CLK_CON_GAT_GATE_CLKCMU_MIF1_SWITCH	0x20ec
#define CLK_CON_GAT_GATE_CLKCMU_NOCL1B_NOC	0x20f0
#define CLK_CON_GAT_GATE_CLKCMU_CPUCL2_SWITCH	0x20f4
#define CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_MIF1	0x20f8
#define CLK_CON_GAT_GATE_CLKCMU_CSTAT_MCSC	0x20fc
#define CLK_CON_GAT_GATE_CLKCMU_G3D_HTU	0x2100
#define DMYQCH_CON_CMU_CUSTOM_TOP_MUX_CMUREF_QCH	0x3000
#define DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK0	0x3004
#define DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK1	0x3008
#define DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK2	0x300c
#define DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK3	0x3010
#define DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK4	0x3014

static const unsigned long top_clk_regs[] __initconst = {
	PLL_CON8_PLL_SHARED0,
	PLL_LOCKTIME_PLL_SHARED0,
	PLL_CON8_PLL_SHARED1,
	PLL_LOCKTIME_PLL_SHARED1,
	PLL_CON8_PLL_SHARED2,
	PLL_LOCKTIME_PLL_SHARED2,
	PLL_CON8_PLL_MMC,
	PLL_LOCKTIME_PLL_MMC,
	PLL_CON8_PLL_SHARED3,
	PLL_LOCKTIME_PLL_SHARED3,
	PLL_CON8_PLL_MIF_SWITCH,
	PLL_LOCKTIME_PLL_MIF_SWITCH,
	PLL_CON8_PLL_SHARED4,
	PLL_LOCKTIME_PLL_SHARED4,
	PLL_LOCKTIME_REG_PLL_SHARED0,
	PLL_LOCKTIME_REG_PLL_SHARED1,
	PLL_LOCKTIME_REG_PLL_SHARED2,
	PLL_LOCKTIME_REG_PLL_MMC,
	PLL_LOCKTIME_REG_PLL_SHARED3,
	PLL_LOCKTIME_REG_PLL_MIF_SWITCH,
	PLL_LOCKTIME_REG_PLL_SHARED4,
	PLL_CON0_PLL_SHARED0,
	PLL_CON1_PLL_SHARED0,
	PLL_CON2_PLL_SHARED0,
	PLL_CON3_PLL_SHARED0,
	PLL_CON4_PLL_SHARED0,
	PLL_CON5_PLL_SHARED0,
	PLL_CON6_PLL_SHARED0,
	PLL_CON7_PLL_SHARED0,
	PLL_CON0_PLL_SHARED1,
	PLL_CON1_PLL_SHARED1,
	PLL_CON2_PLL_SHARED1,
	PLL_CON3_PLL_SHARED1,
	PLL_CON4_PLL_SHARED1,
	PLL_CON5_PLL_SHARED1,
	PLL_CON6_PLL_SHARED1,
	PLL_CON7_PLL_SHARED1,
	PLL_CON0_PLL_SHARED2,
	PLL_CON1_PLL_SHARED2,
	PLL_CON2_PLL_SHARED2,
	PLL_CON3_PLL_SHARED2,
	PLL_CON4_PLL_SHARED2,
	PLL_CON5_PLL_SHARED2,
	PLL_CON6_PLL_SHARED2,
	PLL_CON7_PLL_SHARED2,
	PLL_CON0_PLL_MMC,
	PLL_CON1_PLL_MMC,
	PLL_CON2_PLL_MMC,
	PLL_CON3_PLL_MMC,
	PLL_CON4_PLL_MMC,
	PLL_CON5_PLL_MMC,
	PLL_CON6_PLL_MMC,
	PLL_CON7_PLL_MMC,
	PLL_CON0_PLL_SHARED3,
	PLL_CON1_PLL_SHARED3,
	PLL_CON2_PLL_SHARED3,
	PLL_CON3_PLL_SHARED3,
	PLL_CON4_PLL_SHARED3,
	PLL_CON5_PLL_SHARED3,
	PLL_CON6_PLL_SHARED3,
	PLL_CON7_PLL_SHARED3,
	PLL_CON0_PLL_MIF_SWITCH,
	PLL_CON1_PLL_MIF_SWITCH,
	PLL_CON2_PLL_MIF_SWITCH,
	PLL_CON3_PLL_MIF_SWITCH,
	PLL_CON4_PLL_MIF_SWITCH,
	PLL_CON5_PLL_MIF_SWITCH,
	PLL_CON6_PLL_MIF_SWITCH,
	PLL_CON7_PLL_MIF_SWITCH,
	PLL_CON0_PLL_SHARED4,
	PLL_CON1_PLL_SHARED4,
	PLL_CON2_PLL_SHARED4,
	PLL_CON3_PLL_SHARED4,
	PLL_CON4_PLL_SHARED4,
	PLL_CON5_PLL_SHARED4,
	PLL_CON6_PLL_SHARED4,
	PLL_CON7_PLL_SHARED4,
	CONTROLLER_OPTION0_CMU_CTRL,
	CLKOUT_CON_CMU_TOP_CLKOUT0,
	HCHGEN_CLKMUX_CMU_CUSTOM_TOP_MUX_CMUREF,
	CLK_CON_MUX_CLKCMU_AUD_CPU,
	CLK_CON_MUX_CLKCMU_AUD_NOC,
	CLK_CON_MUX_CLKCMU_CPUCL0_SWITCH,
	CLK_CON_MUX_CLKCMU_CPUCL0_NOCP,
	CLK_CON_MUX_CLKCMU_DSU_SWITCH,
	CLK_CON_MUX_CLKCMU_CPUCL1_SWITCH,
	CLK_CON_MUX_CLKCMU_CIS_CLK0,
	CLK_CON_MUX_CLKCMU_CIS_CLK1,
	CLK_CON_MUX_CLKCMU_CIS_CLK2,
	CLK_CON_MUX_CLKCMU_CIS_CLK3,
	CLK_CON_MUX_CLKCMU_CIS_CLK4,
	CLK_CON_MUX_CLKCMU_CMU_BOOST_TOP,
	CLK_CON_MUX_CLKCMU_CMU_BOOST,
	CLK_CON_MUX_CLKCMU_CMU_BOOST_CPU,
	CLK_CON_MUX_CLKCMU_CMU_BOOST_MIF0,
	CLK_CON_MUX_CLKCMU_CSIS_NOC,
	CLK_CON_MUX_CLKCMU_CSTAT_NOC,
	CLK_CON_MUX_CLKCMU_CSTAT_BYRP,
	CLK_CON_MUX_CLKCMU_DPU_NOC,
	CLK_CON_MUX_CLKCMU_G3DCORE_SWITCH,
	CLK_CON_MUX_CLKCMU_HSI_NOC,
	CLK_CON_MUX_CLKCMU_HSI_UFS_EMBD,
	CLK_CON_MUX_CLKCMU_M2M_NOC,
	CLK_CON_MUX_CLKCMU_M2M_JPEG,
	CLK_CON_MUX_CLKCMU_M2M_GDC,
	CLK_CON_MUX_CLKCMU_MIF1_NOCP,
	CLK_CON_MUX_CLKCMU_MFC_NOC,
	CLK_CON_MUX_CLKCMU_MIF0_NOCP,
	CLK_CON_MUX_CLKCMU_NOCL0_NOC,
	CLK_CON_MUX_CLKCMU_NOCL1A_NOC,
	CLK_CON_MUX_CLKCMU_PERIC_NOC,
	CLK_CON_MUX_CLKCMU_PERIC_MMC_CARD,
	CLK_CON_MUX_CLKCMU_PERIC_IP,
	CLK_CON_MUX_CLKCMU_RGBP_NOC,
	CLK_CON_MUX_CLKCMU_USB_NOC,
	CLK_CON_MUX_CLKCMU_USB_USB20DRD,
	CLK_CON_MUX_CLKCMU_YUVP_NOC,
	CLK_CON_MUX_CLKCMU_ALIVE_NOC,
	CLK_CON_MUX_CLKCMU_CSIS_DCPHY,
	CLK_CON_MUX_CLKCMU_CSIS_OIS,
	CLK_CON_MUX_CLKCMU_ICPU_NOCD_0,
	CLK_CON_MUX_CLKCMU_ICPU_NOCD_1,
	CLK_CON_CMU_CUSTOM_TOP_MUX_CMUREF,
	CLK_CON_MUX_CLKCMU_GNPU0_NOC,
	CLK_CON_MUX_CLKCMU_GNPU0_XMAA,
	CLK_CON_MUX_CLKCMU_SDMA_NOC,
	CLK_CON_MUX_CLKCMU_DNC_HTU,
	CLK_CON_MUX_CLKCMU_DNC_NOC,
	CLK_CON_MUX_CLKCMU_PSP_NOC,
	CLK_CON_MUX_CLKCMU_PERIS_GIC,
	CLK_CON_MUX_CLKCMU_PERIS_NOC,
	CLK_CON_MUX_CLKCMU_G3D_NOCP,
	CLK_CON_MUX_CLKCMU_USI_NOC,
	CLK_CON_MUX_CLKCMU_USI_IP,
	CLK_CON_MUX_CLKCMU_CPUCL0_DBG_NOC,
	CLK_CON_MUX_CLKCMU_BOOST_RCO,
	CLK_CON_MUX_CLKCMU_MIF0_SWITCH,
	CLK_CON_MUX_CLKCMU_MIF1_SWITCH,
	CLK_CON_MUX_CLKCMU_NOCL1B_NOC,
	CLK_CON_MUX_CLKCMU_CPUCL2_SWITCH,
	CLK_CON_MUX_CLKCMU_CMU_BOOST_MIF1,
	CLK_CON_MUX_CLKCMU_CSTAT_MCSC,
	CLK_CON_MUX_CLKCMU_G3D_HTU,
	CLK_CON_DIV_CLKCMU_AUD_CPU,
	CLK_CON_DIV_CLKCMU_AUD_NOC,
	CLK_CON_DIV_CLKCMU_CPUCL0_SWITCH,
	CLK_CON_DIV_CLKCMU_CPUCL0_NOCP,
	CLK_CON_DIV_CLKCMU_DSU_SWITCH,
	CLK_CON_DIV_CLKCMU_CPUCL1_SWITCH,
	CLK_CON_DIV_CLKCMU_CIS_CLK0,
	CLK_CON_DIV_CLKCMU_CIS_CLK1,
	CLK_CON_DIV_CLKCMU_CIS_CLK2,
	CLK_CON_DIV_CLKCMU_CIS_CLK3,
	CLK_CON_DIV_CLKCMU_CIS_CLK4,
	CLK_CON_DIV_CLKCMU_CMU_BOOST_TOP,
	CLK_CON_DIV_CLKCMU_CMU_BOOST,
	CLK_CON_DIV_CLKCMU_CSIS_NOC,
	CLK_CON_DIV_CLKCMU_CMU_BOOST_CPU,
	CLK_CON_DIV_CLKCMU_CMU_BOOST_MIF0,
	CLK_CON_DIV_CLKCMU_CSTAT_NOC,
	CLK_CON_DIV_CLKCMU_CSTAT_BYRP,
	CLK_CON_DIV_CLKCMU_DPU_NOC,
	CLK_CON_DIV_CLKCMU_G3DCORE_SWITCH,
	CLK_CON_DIV_CLKCMU_HSI_NOC,
	CLK_CON_DIV_CLKCMU_HSI_UFS_EMBD,
	CLK_CON_DIV_CLKCMU_M2M_NOC,
	CLK_CON_DIV_CLKCMU_M2M_JPEG,
	CLK_CON_DIV_CLKCMU_M2M_GDC,
	CLK_CON_DIV_CLKCMU_MIF1_NOCP,
	CLK_CON_DIV_CLKCMU_MFC_NOC,
	CLK_CON_DIV_CLKCMU_MIF0_NOCP,
	CLK_CON_DIV_CLKCMU_NOCL0_NOC,
	CLK_CON_DIV_CLKCMU_NOCL1A_NOC,
	CLK_CON_DIV_CLKCMU_PERIC_NOC,
	CLK_CON_DIV_CLKCMU_PERIC_MMC_CARD,
	CLK_CON_DIV_CLKCMU_PERIC_IP,
	CLK_CON_DIV_CLKCMU_RGBP_NOC,
	CLK_CON_DIV_CLKCMU_USB_NOC,
	CLK_CON_DIV_CLKCMU_USB_USB20DRD,
	CLK_CON_DIV_CLKCMU_YUVP_NOC,
	CLK_CON_DIV_CLKCMU_ALIVE_NOC,
	CLK_CON_DIV_CLKCMU_CSIS_DCPHY,
	CLK_CON_DIV_CLKCMU_CSIS_OIS,
	CLK_CON_DIV_CLKCMU_ICPU_NOCD_0,
	CLK_CON_DIV_CLKCMU_ICPU_NOCD_1,
	CLK_CON_DIV_CLKCMU_GNPU0_NOC,
	CLK_CON_DIV_CLKCMU_GNPU0_XMAA,
	CLK_CON_DIV_CLKCMU_SDMA_NOC,
	CLK_CON_DIV_CLKCMU_DNC_HTU,
	CLK_CON_DIV_CLKCMU_DNC_NOC,
	CLK_CON_DIV_CLKCMU_PSP_NOC,
	CLK_CON_DIV_CLKCMU_PERIS_GIC,
	CLK_CON_DIV_CLKCMU_PERIS_NOC,
	CLK_CON_DIV_CLKCMU_G3D_NOCP,
	CLK_CON_DIV_CLKCMU_USI_NOC,
	CLK_CON_DIV_CLKCMU_USI_IP,
	CLK_CON_DIV_CLKCMU_CPUCL0_DBG_NOC,
	CLK_CON_DIV_CLKCMU_NOCL1B_NOC,
	CLK_CON_DIV_CLKCMU_CPUCL2_SWITCH,
	CLK_CON_DIV_CLKCMU_CMU_BOOST_MIF1,
	CLK_CON_DIV_CLKCMU_CSTAT_MCSC,
	CLK_CON_DIV_CLKCMU_G3D_HTU,
	CLK_CON_GAT_GATE_CLKCMU_AUD_CPU,
	CLK_CON_GAT_GATE_CLKCMU_AUD_NOC,
	CLK_CON_GAT_GATE_CLKCMU_CPUCL0_SWITCH,
	CLK_CON_GAT_GATE_CLKCMU_CPUCL0_NOCP,
	CLK_CON_GAT_GATE_CLKCMU_DSU_SWITCH,
	CLK_CON_GAT_GATE_CLKCMU_CPUCL1_SWITCH,
	CLK_CON_GAT_GATE_CLKCMU_CIS_CLK0,
	CLK_CON_GAT_GATE_CLKCMU_CIS_CLK1,
	CLK_CON_GAT_GATE_CLKCMU_CIS_CLK2,
	CLK_CON_GAT_GATE_CLKCMU_CIS_CLK3,
	CLK_CON_GAT_GATE_CLKCMU_CIS_CLK4,
	CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_TOP,
	CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST,
	CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_CPU,
	CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_MIF0,
	CLK_CON_GAT_GATE_CLKCMU_CSIS_NOC,
	CLK_CON_GAT_GATE_CLKCMU_CSTAT_NOC,
	CLK_CON_GAT_GATE_CLKCMU_CSTAT_BYRP,
	CLK_CON_GAT_GATE_CLKCMU_DPU_NOC,
	CLK_CON_GAT_GATE_CLKCMU_G3DCORE_SWITCH,
	CLK_CON_GAT_GATE_CLKCMU_HSI_NOC,
	CLK_CON_GAT_GATE_CLKCMU_HSI_UFS_EMBD,
	CLK_CON_GAT_GATE_CLKCMU_M2M_NOC,
	CLK_CON_GAT_GATE_CLKCMU_M2M_JPEG,
	CLK_CON_GAT_GATE_CLKCMU_M2M_GDC,
	CLK_CON_GAT_GATE_CLKCMU_MIF1_NOCP,
	CLK_CON_GAT_GATE_CLKCMU_MFC_NOC,
	CLK_CON_GAT_GATE_CLKCMU_MIF0_NOCP,
	CLK_CON_GAT_GATE_CLKCMU_NOCL0_NOC,
	CLK_CON_GAT_GATE_CLKCMU_NOCL1A_NOC,
	CLK_CON_GAT_GATE_CLKCMU_PERIC_NOC,
	CLK_CON_GAT_GATE_CLKCMU_PERIC_MMC_CARD,
	CLK_CON_GAT_GATE_CLKCMU_PERIC_IP,
	CLK_CON_GAT_GATE_CLKCMU_RGBP_NOC,
	CLK_CON_GAT_GATE_CLKCMU_USB_NOC,
	CLK_CON_GAT_GATE_CLKCMU_USB_USB20DRD,
	CLK_CON_GAT_GATE_CLKCMU_YUVP_NOC,
	CLK_CON_GAT_GATE_CLKCMU_ALIVE_NOC,
	CLK_CON_GAT_GATE_CLKCMU_CSIS_DCPHY,
	CLK_CON_GAT_GATE_CLKCMU_CSIS_OIS,
	CLK_CON_GAT_AP2CP_SHARED0_CLK,
	CLK_CON_GAT_AP2CP_SHARED1_CLK,
	CLK_CON_GAT_AP2CP_SHARED2_CLK,
	CLK_CON_GAT_AP2CP_HISPEEDY_CLK,
	CLK_CON_GAT_GATE_CLKCMU_ICPU_NOCD_0,
	CLK_CON_GAT_GATE_CLKCMU_ICPU_NOCD_1,
	CLK_CON_GAT_GATE_CLKCMU_GNPU0_NOC,
	CLK_CON_GAT_GATE_CLKCMU_GNPU0_XMAA,
	CLK_CON_GAT_GATE_CLKCMU_SDMA_NOC,
	CLK_CON_GAT_GATE_CLKCMU_DNC_HTU,
	CLK_CON_GAT_GATE_CLKCMU_DNC_NOC,
	CLK_CON_GAT_GATE_CLKCMU_PSP_NOC,
	CLK_CON_GAT_GATE_CLKCMU_PERIS_GIC,
	CLK_CON_GAT_GATE_CLKCMU_PERIS_NOC,
	CLK_CON_GAT_GATE_CLKCMU_G3D_NOCP,
	CLK_CON_GAT_GATE_CLKCMU_USI_NOC,
	CLK_CON_GAT_GATE_CLKCMU_USI_IP,
	CLK_CON_GAT_GATE_CLKCMU_CPUCL0_DBG_NOC,
	CLK_CON_GAT_GATE_CLKCMU_MIF0_SWITCH,
	CLK_CON_GAT_GATE_CLKCMU_MIF1_SWITCH,
	CLK_CON_GAT_GATE_CLKCMU_NOCL1B_NOC,
	CLK_CON_GAT_GATE_CLKCMU_CPUCL2_SWITCH,
	CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_MIF1,
	CLK_CON_GAT_GATE_CLKCMU_CSTAT_MCSC,
	CLK_CON_GAT_GATE_CLKCMU_G3D_HTU,
	DMYQCH_CON_CMU_CUSTOM_TOP_MUX_CMUREF_QCH,
	DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK0,
	DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK1,
	DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK2,
	DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK3,
	DMYQCH_CON_DFTMUX_TOP_QCH_CIS_CLK4,
};

static const struct samsung_pll_clock top_pll_clks[] __initconst = {
	PLL(pll_4313, FOUT_SHARED0_PLL, "fout_shared0_pll", "oscclk",
	    PLL_LOCKTIME_PLL_SHARED0, PLL_CON3_PLL_SHARED0, NULL),
	PLL(pll_4313, FOUT_SHARED1_PLL, "fout_shared1_pll", "oscclk",
	    PLL_LOCKTIME_PLL_SHARED1, PLL_CON3_PLL_SHARED1, NULL),
	PLL(pll_4313, FOUT_SHARED2_PLL, "fout_shared2_pll", "oscclk",
	    PLL_LOCKTIME_PLL_SHARED2, PLL_CON3_PLL_SHARED2, NULL),
	PLL(pll_4313, FOUT_SHARED3_PLL, "fout_shared3_pll", "oscclk",
	    PLL_LOCKTIME_PLL_SHARED3, PLL_CON3_PLL_SHARED3, NULL),
	PLL(pll_4313, FOUT_SHARED4_PLL, "fout_shared4_pll", "oscclk",
	    PLL_LOCKTIME_PLL_SHARED4, PLL_CON3_PLL_SHARED4, NULL),
	PLL(pll_4313, FOUT_MMC_PLL, "fout_mmc_pll", "oscclk",
	    PLL_LOCKTIME_PLL_MMC, PLL_CON3_PLL_MMC, NULL),
	PLL(pll_4313, FOUT_MIF_SWITCH_PLL, "fout_mif_switch_pll", "oscclk",
	    PLL_LOCKTIME_PLL_MIF_SWITCH, PLL_CON3_PLL_MIF_SWITCH, NULL),
};

/* ---- MUX PARENT NAME ARRAYS ---- */
PNAME(mout_shared0_pll_p) = { "oscclk", "fout_shared0_pll" };
PNAME(mout_shared1_pll_p) = { "oscclk", "fout_shared1_pll" };
PNAME(mout_shared2_pll_p) = { "oscclk", "fout_shared2_pll" };
PNAME(mout_shared3_pll_p) = { "oscclk", "fout_shared3_pll" };
PNAME(mout_shared4_pll_p) = { "oscclk", "fout_shared4_pll" };
PNAME(mout_mmc_pll_p) = { "oscclk", "fout_mmc_pll" };
PNAME(mout_mif_switch_pll_p) = { "oscclk", "fout_mif_switch_pll" };
PNAME(mout_clkcmu_aud_cpu_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_aud_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_cpucl0_switch_p)      = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared3_div1",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_cpucl0_nocp_p)        = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_dsu_switch_p)         = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared3_div1",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_cpucl1_switch_p)      = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared3_div1",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_cis_clk0_p)           = { "oscclk", "dout_shared0_div4"};
PNAME(mout_clkcmu_cis_clk1_p)           = { "oscclk", "dout_shared0_div4"};
PNAME(mout_clkcmu_cis_clk2_p)           = { "oscclk", "dout_shared0_div4"};
PNAME(mout_clkcmu_cis_clk3_p)           = { "oscclk", "dout_shared0_div4"};
PNAME(mout_clkcmu_cis_clk4_p)           = { "oscclk", "dout_shared0_div4"};
PNAME(mout_clkcmu_cmu_boost_top_p)      = { "dout_shared0_div4", "dout_shared1_div4"};
PNAME(mout_clkcmu_cmu_boost_p)          = { "dout_shared0_div4", "dout_shared1_div4"};
PNAME(mout_clkcmu_cmu_boost_cpu_p)      = { "dout_shared0_div4", "dout_shared1_div4"};
PNAME(mout_clkcmu_cmu_boost_mif0_p)     = { "dout_shared0_div4", "dout_shared1_div4"};
PNAME(mout_clkcmu_csis_noc_p)           = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_cstat_noc_p)          = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_cstat_byrp_p)         = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_dpu_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_g3dcore_switch_p)     = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_m2m_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_m2m_jpeg_p)           = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_m2m_gdc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_mif1_nocp_p)          = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_mfc_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_mif0_nocp_p)          = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_nocl0_noc_p)          = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_nocl1a_noc_p)         = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_rgbp_noc_p)           = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_yuvp_noc_p)           = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_alive_noc_p)          = { "dout_shared0_div2", "dout_shared1_div4"};
PNAME(mout_clkcmu_csis_dcphy_p)         = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared0_div4",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_csis_ois_p)           = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared0_div4",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_icpu_nocd_0_p)        = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div1",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_icpu_nocd_1_p)        = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div1",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_gnpu0_noc_p)          = { "dout_shared2_div1", "dout_shared3_div1",
						"dout_shared1_div2", "dout_shared1_div4",
						"dout_shared4_div3", "dout_shared2_div1",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_gnpu0_xmaa_p)         = { "dout_shared2_div1", "dout_shared3_div1",
						"dout_shared1_div2", "dout_shared1_div4",
						"dout_shared4_div3", "dout_shared2_div1",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_sdma_noc_p)           = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared0_div3", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_dnc_htu_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared0_div3", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_dnc_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared0_div3", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_psp_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared0_div3", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_g3d_nocp_p)           = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_usi_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "fout_mmc_pll_div2",
						"dout_shared1_div4", "dout_shared3_div3"};
PNAME(mout_clkcmu_usi_ip_p)             = { "dout_shared0_div4", "dout_shared1_div4"};
PNAME(mout_clkcmu_cpucl0_dbg_noc_p)     = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_boost_rco_p)          = { "oscclk", "clkalive_cmu_boost"};
PNAME(mout_clkcmu_mif0_switch_p)        = { "fout_mif_switch_pll_div1", "dout_shared0_div1",
						"dout_shared0_div2", "dout_shared1_div1"};
PNAME(mout_clkcmu_mif1_switch_p)        = { "fout_mif_switch_pll_div1", "dout_shared0_div1",
						"dout_shared0_div2", "dout_shared1_div1"};
PNAME(mout_clkcmu_nocl1b_noc_p)         = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_cpucl2_switch_p)      = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared3_div1",
						"dout_shared4_div3", "dout_shared3_div3"};
PNAME(mout_clkcmu_cmu_boost_mif1_p)     = { "dout_shared0_div4", "dout_shared1_div4"};
PNAME(mout_clkcmu_cstat_mcsc_p)         = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_g3d_htu_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_peric_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"fout_mmc_pll_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_peric_mmc_card_p)       = { "oscclk", "dout_shared0_div2",
						"fout_mmc_pll_div1", "dout_shared1_div2",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_peric_ip_p)            = { "dout_shared0_div4", "dout_shared1_div4"};
PNAME(mout_clkcmu_peris_gic_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared1_div4", "dout_shared2_div2",
						"fout_mmc_pll_clkout_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_peris_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared1_div4", "dout_shared2_div2",
						"fout_mmc_pll_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_hsi_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_hsi_ufs_embd_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared1_div2", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_usb_noc_p)            = { "dout_shared0_div2", "dout_shared0_div3",
						"dout_shared0_div4", "dout_shared1_div3",
						"dout_shared2_div2", "dout_shared2_div3",
						"dout_shared3_div2", "dout_shared3_div3"};
PNAME(mout_clkcmu_usb_usb20drd_p) = { "dout_shared0_div2", "dout_shared0_div3",
				      "dout_shared0_div4", "dout_shared1_div3",
				      "dout_shared2_div2", "dout_shared2_div3",
				      "dout_shared3_div2", "dout_shared3_div3"};

/* ---- MUX ---- */
static const struct samsung_mux_clock top_mux_clks[] __initconst = {
	MUX(MOUT_SHARED0_PLL, "mout_shared0_pll", mout_shared0_pll_p,
	    PLL_CON0_PLL_SHARED0, 4, 1),
	MUX(MOUT_SHARED1_PLL, "mout_shared1_pll", mout_shared1_pll_p,
	    PLL_CON0_PLL_SHARED1, 4, 1),
	MUX(MOUT_SHARED2_PLL, "mout_shared2_pll", mout_shared2_pll_p,
	    PLL_CON0_PLL_SHARED2, 4, 1),
	MUX(MOUT_SHARED3_PLL, "mout_shared3_pll", mout_shared3_pll_p,
	    PLL_CON0_PLL_SHARED3, 4, 1),
	MUX(MOUT_SHARED4_PLL, "mout_shared4_pll", mout_shared4_pll_p,
	    PLL_CON0_PLL_SHARED4, 4, 1),
	MUX(MOUT_MMC_PLL, "mout_mmc_pll", mout_mmc_pll_p,
	    PLL_CON0_PLL_MMC, 4, 1),
	MUX(CLKCMU_MOUT_PERIC_NOC, "mout_clkcmu_peric_noc",
	    mout_clkcmu_peric_noc_p, CLK_CON_MUX_CLKCMU_PERIC_NOC, 0, 3),
	MUX(CLKCMU_MOUT_PERIC_MMC_CARD, "mout_clkcmu_peric_mmc_card",
	    mout_clkcmu_peric_mmc_card_p, CLK_CON_MUX_CLKCMU_PERIC_MMC_CARD, 0, 3),
	MUX(CLKCMU_MOUT_PERIC_IP, "mout_clkcmu_peric_ip",
	    mout_clkcmu_peric_ip_p, CLK_CON_MUX_CLKCMU_PERIC_IP, 0, 1),
	MUX(CLKCMU_MOUT_PERIS_GIC, "mout_clkcmu_peris_gic",
	    mout_clkcmu_peris_gic_p, CLK_CON_MUX_CLKCMU_PERIS_GIC, 0, 3),
	MUX(CLKCMU_MOUT_PERIS_NOC, "mout_clkcmu_peris_noc",
	    mout_clkcmu_peris_noc_p, CLK_CON_MUX_CLKCMU_PERIS_NOC, 0, 3),
	MUX(CLKCMU_MOUT_HSI_NOC, "mout_clkcmu_hsi_noc",
	    mout_clkcmu_hsi_noc_p, CLK_CON_MUX_CLKCMU_HSI_NOC, 0, 3),
	MUX(CLKCMU_MOUT_HSI_UFS_EMBD, "mout_clkcmu_hsi_ufs_embd",
	    mout_clkcmu_hsi_ufs_embd_p, CLK_CON_MUX_CLKCMU_HSI_UFS_EMBD, 0, 3),
	MUX(CLKCMU_MOUT_USB_NOC, "mout_clkcmu_usb_noc",
	    mout_clkcmu_usb_noc_p, CLK_CON_MUX_CLKCMU_USB_NOC, 0, 3),
	MUX(CLKCMU_MOUT_USB_USB20DRD, "mout_clkcmu_usb_usb20drd",
	    mout_clkcmu_usb_usb20drd_p, CLK_CON_MUX_CLKCMU_USB_USB20DRD, 0, 3),
	MUX(MOUT_MIF_SWITCH_PLL, "mout_mif_switch_pll", mout_mif_switch_pll_p,
	    PLL_CON0_PLL_MIF_SWITCH, 4, 1),
	MUX(CLKCMU_MOUT_AUD_CPU, "mout_clkcmu_aud_cpu",
	    mout_clkcmu_aud_cpu_p, CLK_CON_MUX_CLKCMU_AUD_CPU, 0, 3),
	MUX(CLKCMU_MOUT_AUD_NOC, "mout_clkcmu_aud_noc",
	    mout_clkcmu_aud_noc_p, CLK_CON_MUX_CLKCMU_AUD_NOC, 0, 3),
	MUX(CLKCMU_MOUT_CPUCL0_SWITCH, "mout_clkcmu_cpucl0_switch",
	    mout_clkcmu_cpucl0_switch_p, CLK_CON_MUX_CLKCMU_CPUCL0_SWITCH, 0, 3),
	MUX(CLKCMU_MOUT_CPUCL0_NOCP, "mout_clkcmu_cpucl0_nocp",
	    mout_clkcmu_cpucl0_nocp_p, CLK_CON_MUX_CLKCMU_CPUCL0_NOCP, 0, 3),
	MUX(CLKCMU_MOUT_DSU_SWITCH, "mout_clkcmu_dsu_switch",
	    mout_clkcmu_dsu_switch_p, CLK_CON_MUX_CLKCMU_DSU_SWITCH, 0, 3),
	MUX(CLKCMU_MOUT_CPUCL1_SWITCH, "mout_clkcmu_cpucl1_switch",
	    mout_clkcmu_cpucl1_switch_p, CLK_CON_MUX_CLKCMU_CPUCL1_SWITCH, 0, 3),
	MUX(CLKCMU_MOUT_CIS_CLK0, "mout_clkcmu_cis_clk0",
	    mout_clkcmu_cis_clk0_p, CLK_CON_MUX_CLKCMU_CIS_CLK0, 0, 1),
	MUX(CLKCMU_MOUT_CIS_CLK1, "mout_clkcmu_cis_clk1",
	    mout_clkcmu_cis_clk1_p, CLK_CON_MUX_CLKCMU_CIS_CLK1, 0, 1),
	MUX(CLKCMU_MOUT_CIS_CLK2, "mout_clkcmu_cis_clk2",
	    mout_clkcmu_cis_clk2_p, CLK_CON_MUX_CLKCMU_CIS_CLK2, 0, 1),
	MUX(CLKCMU_MOUT_CIS_CLK3, "mout_clkcmu_cis_clk3",
	    mout_clkcmu_cis_clk3_p, CLK_CON_MUX_CLKCMU_CIS_CLK3, 0, 1),
	MUX(CLKCMU_MOUT_CIS_CLK4, "mout_clkcmu_cis_clk4",
	    mout_clkcmu_cis_clk4_p, CLK_CON_MUX_CLKCMU_CIS_CLK4, 0, 1),
	MUX(CLKCMU_MOUT_CMU_BOOST_TOP, "mout_clkcmu_cmu_boost_top",
	    mout_clkcmu_cmu_boost_top_p, CLK_CON_MUX_CLKCMU_CMU_BOOST_TOP, 0, 1),
	MUX(CLKCMU_MOUT_CMU_BOOST, "mout_clkcmu_cmu_boost",
	    mout_clkcmu_cmu_boost_p, CLK_CON_MUX_CLKCMU_CMU_BOOST, 0, 1),
	MUX(CLKCMU_MOUT_CMU_BOOST_CPU, "mout_clkcmu_cmu_boost_cpu",
	    mout_clkcmu_cmu_boost_cpu_p, CLK_CON_MUX_CLKCMU_CMU_BOOST_CPU, 0, 1),
	MUX(CLKCMU_MOUT_CMU_BOOST_MIF0, "mout_clkcmu_cmu_boost_mif0",
	    mout_clkcmu_cmu_boost_mif0_p, CLK_CON_MUX_CLKCMU_CMU_BOOST_MIF0, 0, 1),
	MUX(CLKCMU_MOUT_CSIS_NOC, "mout_clkcmu_csis_noc",
	    mout_clkcmu_csis_noc_p, CLK_CON_MUX_CLKCMU_CSIS_NOC, 0, 3),
	MUX(CLKCMU_MOUT_CSTAT_NOC, "mout_clkcmu_cstat_noc",
	    mout_clkcmu_cstat_noc_p, CLK_CON_MUX_CLKCMU_CSTAT_NOC, 0, 3),
	MUX(CLKCMU_MOUT_CSTAT_BYRP, "mout_clkcmu_cstat_byrp",
	    mout_clkcmu_cstat_byrp_p, CLK_CON_MUX_CLKCMU_CSTAT_BYRP, 0, 3),
	MUX(CLKCMU_MOUT_DPU_NOC, "mout_clkcmu_dpu_noc",
	    mout_clkcmu_dpu_noc_p, CLK_CON_MUX_CLKCMU_DPU_NOC, 0, 3),
	MUX(CLKCMU_MOUT_G3DCORE_SWITCH, "mout_clkcmu_g3dcore_switch",
	    mout_clkcmu_g3dcore_switch_p, CLK_CON_MUX_CLKCMU_G3DCORE_SWITCH, 0, 3),
	MUX(CLKCMU_MOUT_M2M_NOC, "mout_clkcmu_m2m_noc",
	    mout_clkcmu_m2m_noc_p, CLK_CON_MUX_CLKCMU_M2M_NOC, 0, 3),
	MUX(CLKCMU_MOUT_M2M_JPEG, "mout_clkcmu_m2m_jpeg",
	    mout_clkcmu_m2m_jpeg_p, CLK_CON_MUX_CLKCMU_M2M_JPEG, 0, 3),
	MUX(CLKCMU_MOUT_M2M_GDC, "mout_clkcmu_m2m_gdc",
	    mout_clkcmu_m2m_gdc_p, CLK_CON_MUX_CLKCMU_M2M_GDC, 0, 3),
	MUX(CLKCMU_MOUT_MIF1_NOCP, "mout_clkcmu_mif1_nocp",
	    mout_clkcmu_mif1_nocp_p, CLK_CON_MUX_CLKCMU_MIF1_NOCP, 0, 3),
	MUX(CLKCMU_MOUT_MFC_NOC, "mout_clkcmu_mfc_noc",
	    mout_clkcmu_mfc_noc_p, CLK_CON_MUX_CLKCMU_MFC_NOC, 0, 3),
	MUX(CLKCMU_MOUT_MIF0_NOCP, "mout_clkcmu_mif0_nocp",
	    mout_clkcmu_mif0_nocp_p, CLK_CON_MUX_CLKCMU_MIF0_NOCP, 0, 3),
	MUX(CLKCMU_MOUT_NOCL0_NOC, "mout_clkcmu_nocl0_noc",
	    mout_clkcmu_nocl0_noc_p, CLK_CON_MUX_CLKCMU_NOCL0_NOC, 0, 3),
	MUX(CLKCMU_MOUT_NOCL1A_NOC, "mout_clkcmu_nocl1a_noc",
	    mout_clkcmu_nocl1a_noc_p, CLK_CON_MUX_CLKCMU_NOCL1A_NOC, 0, 3),
	MUX(CLKCMU_MOUT_RGBP_NOC, "mout_clkcmu_rgbp_noc",
	    mout_clkcmu_rgbp_noc_p, CLK_CON_MUX_CLKCMU_RGBP_NOC, 0, 3),
	MUX(CLKCMU_MOUT_YUVP_NOC, "mout_clkcmu_yuvp_noc",
	    mout_clkcmu_yuvp_noc_p, CLK_CON_MUX_CLKCMU_YUVP_NOC, 0, 3),
	MUX(CLKCMU_MOUT_ALIVE_NOC, "mout_clkcmu_alive_noc",
	    mout_clkcmu_alive_noc_p, CLK_CON_MUX_CLKCMU_ALIVE_NOC, 0, 1),
	MUX(CLKCMU_MOUT_CSIS_DCPHY, "mout_clkcmu_csis_dcphy",
	    mout_clkcmu_csis_dcphy_p, CLK_CON_MUX_CLKCMU_CSIS_DCPHY, 0, 3),
	MUX(CLKCMU_MOUT_CSIS_OIS, "mout_clkcmu_csis_ois",
	    mout_clkcmu_csis_ois_p, CLK_CON_MUX_CLKCMU_CSIS_OIS, 0, 3),
	MUX(CLKCMU_MOUT_ICPU_NOCD_0, "mout_clkcmu_icpu_nocd_0",
	    mout_clkcmu_icpu_nocd_0_p, CLK_CON_MUX_CLKCMU_ICPU_NOCD_0, 0, 3),
	MUX(CLKCMU_MOUT_ICPU_NOCD_1, "mout_clkcmu_icpu_nocd_1",
	    mout_clkcmu_icpu_nocd_1_p, CLK_CON_MUX_CLKCMU_ICPU_NOCD_1, 0, 3),
	MUX(CLKCMU_MOUT_GNPU0_NOC, "mout_clkcmu_gnpu0_noc",
	    mout_clkcmu_gnpu0_noc_p, CLK_CON_MUX_CLKCMU_GNPU0_NOC, 0, 3),
	MUX(CLKCMU_MOUT_GNPU0_XMAA, "mout_clkcmu_gnpu0_xmaa",
	    mout_clkcmu_gnpu0_xmaa_p, CLK_CON_MUX_CLKCMU_GNPU0_XMAA, 0, 3),
	MUX(CLKCMU_MOUT_SDMA_NOC, "mout_clkcmu_sdma_noc",
	    mout_clkcmu_sdma_noc_p, CLK_CON_MUX_CLKCMU_SDMA_NOC, 0, 3),
	MUX(CLKCMU_MOUT_DNC_HTU, "mout_clkcmu_dnc_htu",
	    mout_clkcmu_dnc_htu_p, CLK_CON_MUX_CLKCMU_DNC_HTU, 0, 3),
	MUX(CLKCMU_MOUT_DNC_NOC, "mout_clkcmu_dnc_noc",
	    mout_clkcmu_dnc_noc_p, CLK_CON_MUX_CLKCMU_DNC_NOC, 0, 3),
	MUX(CLKCMU_MOUT_PSP_NOC, "mout_clkcmu_psp_noc",
	    mout_clkcmu_psp_noc_p, CLK_CON_MUX_CLKCMU_PSP_NOC, 0, 3),
	MUX(CLKCMU_MOUT_G3D_NOCP, "mout_clkcmu_g3d_nocp",
	    mout_clkcmu_g3d_nocp_p, CLK_CON_MUX_CLKCMU_G3D_NOCP, 0, 3),
	MUX(CLKCMU_MOUT_USI_NOC, "mout_clkcmu_usi_noc",
	    mout_clkcmu_usi_noc_p, CLK_CON_MUX_CLKCMU_USI_NOC, 0, 3),
	MUX(CLKCMU_MOUT_USI_IP, "mout_clkcmu_usi_ip",
	    mout_clkcmu_usi_ip_p, CLK_CON_MUX_CLKCMU_USI_IP, 0, 1),
	MUX(CLKCMU_MOUT_CPUCL0_DBG_NOC, "mout_clkcmu_cpucl0_dbg_noc",
	    mout_clkcmu_cpucl0_dbg_noc_p, CLK_CON_MUX_CLKCMU_CPUCL0_DBG_NOC, 0, 3),
	MUX(CLKCMU_MOUT_BOOST_RCO, "mout_clkcmu_boost_rco",
	    mout_clkcmu_boost_rco_p, CLK_CON_MUX_CLKCMU_BOOST_RCO, 0, 1),
	MUX(CLKCMU_MOUT_MIF0_SWITCH, "mout_clkcmu_mif0_switch",
	    mout_clkcmu_mif0_switch_p, CLK_CON_MUX_CLKCMU_MIF0_SWITCH, 0, 2),
	MUX(CLKCMU_MOUT_MIF1_SWITCH, "mout_clkcmu_mif1_switch",
	    mout_clkcmu_mif1_switch_p, CLK_CON_MUX_CLKCMU_MIF1_SWITCH, 0, 2),
	MUX(CLKCMU_MOUT_NOCL1B_NOC, "mout_clkcmu_nocl1b_noc",
	    mout_clkcmu_nocl1b_noc_p, CLK_CON_MUX_CLKCMU_NOCL1B_NOC, 0, 3),
	MUX(CLKCMU_MOUT_CPUCL2_SWITCH, "mout_clkcmu_cpucl2_switch",
	    mout_clkcmu_cpucl2_switch_p, CLK_CON_MUX_CLKCMU_CPUCL2_SWITCH, 0, 3),
	MUX(CLKCMU_MOUT_CMU_BOOST_MIF1, "mout_clkcmu_cmu_boost_mif1",
	    mout_clkcmu_cmu_boost_mif1_p, CLK_CON_MUX_CLKCMU_CMU_BOOST_MIF1, 0, 1),
	MUX(CLKCMU_MOUT_CSTAT_MCSC, "mout_clkcmu_cstat_mcsc",
	    mout_clkcmu_cstat_mcsc_p, CLK_CON_MUX_CLKCMU_CSTAT_MCSC, 0, 3),
	MUX(CLKCMU_MOUT_G3D_HTU, "mout_clkcmu_g3d_htu",
	    mout_clkcmu_g3d_htu_p, CLK_CON_MUX_CLKCMU_G3D_HTU, 0, 3),
};

/* ---- DIV ---- */
static const struct samsung_div_clock top_div_clks[] __initconst = {
	DIV(CLKCMU_DOUT_PERIC_NOC, "dout_clkcmu_peric_noc",
	    "mout_clkcmu_peric_noc", CLK_CON_DIV_CLKCMU_PERIC_NOC,
	    0, 4),
	DIV(CLKCMU_DOUT_PERIC_MMC_CARD, "dout_clkcmu_peric_mmc_card",
	    "mout_clkcmu_peric_mmc_card", CLK_CON_DIV_CLKCMU_PERIC_MMC_CARD,
	    0, 10),
	DIV(CLKCMU_DOUT_PERIC_IP, "dout_clkcmu_peric_ip",
	    "mout_clkcmu_peric_ip", CLK_CON_DIV_CLKCMU_PERIC_IP,
	    0, 4),
	DIV(CLKCMU_DOUT_PERIS_GIC, "dout_clkcmu_peris_gic",
	    "mout_clkcmu_peris_gic", CLK_CON_DIV_CLKCMU_PERIS_GIC,
	    0, 4),
	DIV(CLKCMU_DOUT_PERIS_NOC, "dout_clkcmu_peris_noc",
	    "mout_clkcmu_peris_noc", CLK_CON_DIV_CLKCMU_PERIS_NOC,
	    0, 4),
	DIV(CLKCMU_DOUT_HSI_NOC, "dout_clkcmu_hsi_noc",
	    "mout_clkcmu_hsi_noc", CLK_CON_DIV_CLKCMU_HSI_NOC,
	    0, 4),
	DIV(CLKCMU_DOUT_HSI_UFS_EMBD, "dout_clkcmu_hsi_ufs_embd",
	    "mout_clkcmu_hsi_ufs_embd", CLK_CON_DIV_CLKCMU_HSI_UFS_EMBD,
	    0, 4),
	DIV(CLKCMU_DOUT_USB_NOC, "dout_clkcmu_usb_noc",
	    "mout_clkcmu_usb_noc", CLK_CON_DIV_CLKCMU_USB_NOC,
	    0, 4),
	DIV(CLKCMU_DOUT_USB_USB20DRD, "dout_clkcmu_usb_usb20drd",
	    "mout_clkcmu_usb_usb20drd", CLK_CON_DIV_CLKCMU_USB_USB20DRD,
	    0, 5),
	DIV(CLKCMU_DOUT_AUD_CPU, "dout_clkcmu_aud_cpu",
	    "mout_clkcmu_aud_cpu", CLK_CON_DIV_CLKCMU_AUD_CPU, 0, 4),
	DIV(CLKCMU_DOUT_AUD_NOC, "dout_clkcmu_aud_noc",
	    "mout_clkcmu_aud_noc", CLK_CON_DIV_CLKCMU_AUD_NOC, 0, 4),
	DIV(CLKCMU_DOUT_CPUCL0_SWITCH, "dout_clkcmu_cpucl0_switch",
	    "mout_clkcmu_cpucl0_switch", CLK_CON_DIV_CLKCMU_CPUCL0_SWITCH, 0, 4),
	DIV(CLKCMU_DOUT_CPUCL0_NOCP, "dout_clkcmu_cpucl0_nocp",
	    "mout_clkcmu_cpucl0_nocp", CLK_CON_DIV_CLKCMU_CPUCL0_NOCP, 0, 4),
	DIV(CLKCMU_DOUT_DSU_SWITCH, "dout_clkcmu_dsu_switch",
	    "mout_clkcmu_dsu_switch", CLK_CON_DIV_CLKCMU_DSU_SWITCH, 0, 4),
	DIV(CLKCMU_DOUT_CPUCL1_SWITCH, "dout_clkcmu_cpucl1_switch",
	    "mout_clkcmu_cpucl1_switch", CLK_CON_DIV_CLKCMU_CPUCL1_SWITCH, 0, 4),
	DIV(CLKCMU_DOUT_CIS_CLK0, "dout_clkcmu_cis_clk0",
	    "mout_clkcmu_cis_clk0", CLK_CON_DIV_CLKCMU_CIS_CLK0, 0, 5),
	DIV(CLKCMU_DOUT_CIS_CLK1, "dout_clkcmu_cis_clk1",
	    "mout_clkcmu_cis_clk1", CLK_CON_DIV_CLKCMU_CIS_CLK1, 0, 5),
	DIV(CLKCMU_DOUT_CIS_CLK2, "dout_clkcmu_cis_clk2",
	    "mout_clkcmu_cis_clk2", CLK_CON_DIV_CLKCMU_CIS_CLK2, 0, 5),
	DIV(CLKCMU_DOUT_CIS_CLK3, "dout_clkcmu_cis_clk3",
	    "mout_clkcmu_cis_clk3", CLK_CON_DIV_CLKCMU_CIS_CLK3, 0, 5),
	DIV(CLKCMU_DOUT_CIS_CLK4, "dout_clkcmu_cis_clk4",
	    "mout_clkcmu_cis_clk4", CLK_CON_DIV_CLKCMU_CIS_CLK4, 0, 5),
	DIV(CLKCMU_DOUT_CMU_BOOST_TOP, "dout_clkcmu_cmu_boost_top",
	    "mout_clkcmu_cmu_boost_top", CLK_CON_DIV_CLKCMU_CMU_BOOST_TOP, 0, 4),
	DIV(CLKCMU_DOUT_CMU_BOOST, "dout_clkcmu_cmu_boost",
	    "mout_clkcmu_cmu_boost", CLK_CON_DIV_CLKCMU_CMU_BOOST, 0, 4),
	DIV(CLKCMU_DOUT_CMU_BOOST_CPU, "dout_clkcmu_cmu_boost_cpu",
	    "mout_clkcmu_cmu_boost_cpu", CLK_CON_DIV_CLKCMU_CMU_BOOST_CPU, 0, 4),
	DIV(CLKCMU_DOUT_CMU_BOOST_MIF0, "dout_clkcmu_cmu_boost_mif0",
	    "mout_clkcmu_cmu_boost_mif0", CLK_CON_DIV_CLKCMU_CMU_BOOST_MIF0, 0, 4),
	DIV(CLKCMU_DOUT_CSIS_NOC, "dout_clkcmu_csis_noc",
	    "mout_clkcmu_csis_noc", CLK_CON_DIV_CLKCMU_CSIS_NOC, 0, 4),
	DIV(CLKCMU_DOUT_CSTAT_NOC, "dout_clkcmu_cstat_noc",
	    "mout_clkcmu_cstat_noc", CLK_CON_DIV_CLKCMU_CSTAT_NOC, 0, 4),
	DIV(CLKCMU_DOUT_CSTAT_BYRP, "dout_clkcmu_cstat_byrp",
	    "mout_clkcmu_cstat_byrp", CLK_CON_DIV_CLKCMU_CSTAT_BYRP, 0, 4),
	DIV(CLKCMU_DOUT_DPU_NOC, "dout_clkcmu_dpu_noc",
	    "mout_clkcmu_dpu_noc", CLK_CON_DIV_CLKCMU_DPU_NOC, 0, 4),
	DIV(CLKCMU_DOUT_G3DCORE_SWITCH, "dout_clkcmu_g3dcore_switch",
	    "mout_clkcmu_g3dcore_switch", CLK_CON_DIV_CLKCMU_G3DCORE_SWITCH, 0, 4),
	DIV(CLKCMU_DOUT_M2M_NOC, "dout_clkcmu_m2m_noc",
	    "mout_clkcmu_m2m_noc", CLK_CON_DIV_CLKCMU_M2M_NOC, 0, 4),
	DIV(CLKCMU_DOUT_M2M_JPEG, "dout_clkcmu_m2m_jpeg",
	    "mout_clkcmu_m2m_jpeg", CLK_CON_DIV_CLKCMU_M2M_JPEG, 0, 4),
	DIV(CLKCMU_DOUT_M2M_GDC, "dout_clkcmu_m2m_gdc",
	    "mout_clkcmu_m2m_gdc", CLK_CON_DIV_CLKCMU_M2M_GDC, 0, 4),
	DIV(CLKCMU_DOUT_MIF1_NOCP, "dout_clkcmu_mif1_nocp",
	    "mout_clkcmu_mif1_nocp", CLK_CON_DIV_CLKCMU_MIF1_NOCP, 0, 4),
	DIV(CLKCMU_DOUT_MFC_NOC, "dout_clkcmu_mfc_noc",
	    "mout_clkcmu_mfc_noc", CLK_CON_DIV_CLKCMU_MFC_NOC, 0, 4),
	DIV(CLKCMU_DOUT_MIF0_NOCP, "dout_clkcmu_mif0_nocp",
	    "mout_clkcmu_mif0_nocp", CLK_CON_DIV_CLKCMU_MIF0_NOCP, 0, 4),
	DIV(CLKCMU_DOUT_NOCL0_NOC, "dout_clkcmu_nocl0_noc",
	    "mout_clkcmu_nocl0_noc", CLK_CON_DIV_CLKCMU_NOCL0_NOC, 0, 4),
	DIV(CLKCMU_DOUT_NOCL1A_NOC, "dout_clkcmu_nocl1a_noc",
	    "mout_clkcmu_nocl1a_noc", CLK_CON_DIV_CLKCMU_NOCL1A_NOC, 0, 4),
	DIV(CLKCMU_DOUT_RGBP_NOC, "dout_clkcmu_rgbp_noc",
	    "mout_clkcmu_rgbp_noc", CLK_CON_DIV_CLKCMU_RGBP_NOC, 0, 4),
	DIV(CLKCMU_DOUT_YUVP_NOC, "dout_clkcmu_yuvp_noc",
	    "mout_clkcmu_yuvp_noc", CLK_CON_DIV_CLKCMU_YUVP_NOC, 0, 4),
	DIV(CLKCMU_DOUT_ALIVE_NOC, "dout_clkcmu_alive_noc",
	    "mout_clkcmu_alive_noc", CLK_CON_DIV_CLKCMU_ALIVE_NOC, 0, 4),
	DIV(CLKCMU_DOUT_CSIS_DCPHY, "dout_clkcmu_csis_dcphy",
	    "mout_clkcmu_csis_dcphy", CLK_CON_DIV_CLKCMU_CSIS_DCPHY, 0, 4),
	DIV(CLKCMU_DOUT_CSIS_OIS, "dout_clkcmu_csis_ois",
	    "mout_clkcmu_csis_ois", CLK_CON_DIV_CLKCMU_CSIS_OIS, 0, 4),
	DIV(CLKCMU_DOUT_ICPU_NOCD_0, "dout_clkcmu_icpu_nocd_0",
	    "mout_clkcmu_icpu_nocd_0", CLK_CON_DIV_CLKCMU_ICPU_NOCD_0, 0, 4),
	DIV(CLKCMU_DOUT_ICPU_NOCD_1, "dout_clkcmu_icpu_nocd_1",
	    "mout_clkcmu_icpu_nocd_1", CLK_CON_DIV_CLKCMU_ICPU_NOCD_1, 0, 4),
	DIV(CLKCMU_DOUT_GNPU0_NOC, "dout_clkcmu_gnpu0_noc",
	    "mout_clkcmu_gnpu0_noc", CLK_CON_DIV_CLKCMU_GNPU0_NOC, 0, 4),
	DIV(CLKCMU_DOUT_GNPU0_XMAA, "dout_clkcmu_gnpu0_xmaa",
	    "mout_clkcmu_gnpu0_xmaa", CLK_CON_DIV_CLKCMU_GNPU0_XMAA, 0, 4),
	DIV(CLKCMU_DOUT_SDMA_NOC, "dout_clkcmu_sdma_noc",
	    "mout_clkcmu_sdma_noc", CLK_CON_DIV_CLKCMU_SDMA_NOC, 0, 4),
	DIV(CLKCMU_DOUT_DNC_HTU, "dout_clkcmu_dnc_htu",
	    "mout_clkcmu_dnc_htu", CLK_CON_DIV_CLKCMU_DNC_HTU, 0, 4),
	DIV(CLKCMU_DOUT_DNC_NOC, "dout_clkcmu_dnc_noc",
	    "mout_clkcmu_dnc_noc", CLK_CON_DIV_CLKCMU_DNC_NOC, 0, 4),
	DIV(CLKCMU_DOUT_PSP_NOC, "dout_clkcmu_psp_noc",
	    "mout_clkcmu_psp_noc", CLK_CON_DIV_CLKCMU_PSP_NOC, 0, 4),
	DIV(CLKCMU_DOUT_G3D_NOCP, "dout_clkcmu_g3d_nocp",
	    "mout_clkcmu_g3d_nocp", CLK_CON_DIV_CLKCMU_G3D_NOCP, 0, 4),
	DIV(CLKCMU_DOUT_USI_NOC, "dout_clkcmu_usi_noc",
	    "mout_clkcmu_usi_noc", CLK_CON_DIV_CLKCMU_USI_NOC, 0, 4),
	DIV(CLKCMU_DOUT_USI_IP, "dout_clkcmu_usi_ip",
	    "mout_clkcmu_usi_ip", CLK_CON_DIV_CLKCMU_USI_IP, 0, 4),
	DIV(CLKCMU_DOUT_CPUCL0_DBG_NOC, "dout_clkcmu_cpucl0_dbg_noc",
	    "mout_clkcmu_cpucl0_dbg_noc", CLK_CON_DIV_CLKCMU_CPUCL0_DBG_NOC, 0, 4),
	DIV(CLKCMU_DOUT_NOCL1B_NOC, "dout_clkcmu_nocl1b_noc",
	    "mout_clkcmu_nocl1b_noc", CLK_CON_DIV_CLKCMU_NOCL1B_NOC, 0, 4),
	DIV(CLKCMU_DOUT_CPUCL2_SWITCH, "dout_clkcmu_cpucl2_switch",
	    "mout_clkcmu_cpucl2_switch", CLK_CON_DIV_CLKCMU_CPUCL2_SWITCH, 0, 4),
	DIV(CLKCMU_DOUT_CMU_BOOST_MIF1, "dout_clkcmu_cmu_boost_mif1",
	    "mout_clkcmu_cmu_boost_mif1", CLK_CON_DIV_CLKCMU_CMU_BOOST_MIF1, 0, 4),
	DIV(CLKCMU_DOUT_CSTAT_MCSC, "dout_clkcmu_cstat_mcsc",
	    "mout_clkcmu_cstat_mcsc", CLK_CON_DIV_CLKCMU_CSTAT_MCSC, 0, 4),
	DIV(CLKCMU_DOUT_G3D_HTU, "dout_clkcmu_g3d_htu",
	    "mout_clkcmu_g3d_htu", CLK_CON_DIV_CLKCMU_G3D_HTU, 0, 4),
};

/* ---- FIXED FACTOR ---- */
static const struct samsung_fixed_factor_clock top_fixed_factor_clks[] __initconst = {
	FFACTOR(DOUT_SHARED0_DIV1, "dout_shared0_div1",
		"mout_shared0_pll", 1, 1, 0),
	FFACTOR(DOUT_SHARED0_DIV2, "dout_shared0_div2",
		"mout_shared0_pll", 1, 2, 0),
	FFACTOR(DOUT_SHARED0_DIV3, "dout_shared0_div3",
		"mout_shared0_pll", 1, 3, 0),
	FFACTOR(DOUT_SHARED0_DIV4, "dout_shared0_div4",
		"mout_shared0_pll", 1, 4, 0),
	FFACTOR(DOUT_SHARED1_DIV1, "dout_shared1_div1",
		"mout_shared1_pll", 1, 1, 0),
	FFACTOR(DOUT_SHARED1_DIV2, "dout_shared1_div2",
		"mout_shared1_pll", 1, 2, 0),
	FFACTOR(DOUT_SHARED1_DIV3, "dout_shared1_div3",
		"mout_shared1_pll", 1, 3, 0),
	FFACTOR(DOUT_SHARED1_DIV4, "dout_shared1_div4",
		"mout_shared1_pll", 1, 4, 0),
	FFACTOR(DOUT_SHARED2_DIV1, "dout_shared2_div1",
		"mout_shared2_pll", 1, 1, 0),
	FFACTOR(DOUT_SHARED2_DIV2, "dout_shared2_div2",
		"mout_shared2_pll", 1, 2, 0),
	FFACTOR(DOUT_SHARED2_DIV3, "dout_shared2_div3",
		"mout_shared2_pll", 1, 3, 0),
	FFACTOR(DOUT_SHARED2_DIV4, "dout_shared2_div4",
		"mout_shared2_pll", 1, 4, 0),
	FFACTOR(DOUT_SHARED3_DIV1, "dout_shared3_div1",
		"mout_shared3_pll", 1, 1, 0),
	FFACTOR(DOUT_SHARED3_DIV2, "dout_shared3_div2",
		"mout_shared3_pll", 1, 2, 0),
	FFACTOR(DOUT_SHARED3_DIV3, "dout_shared3_div3",
		"mout_shared3_pll", 1, 3, 0),
	FFACTOR(DOUT_SHARED3_DIV4, "dout_shared3_div4",
		"mout_shared3_pll", 1, 4, 0),
	FFACTOR(DOUT_SHARED4_DIV1, "dout_shared4_div1",
		"mout_shared4_pll", 1, 1, 0),
	FFACTOR(DOUT_SHARED4_DIV2, "dout_shared4_div2",
		"mout_shared4_pll", 1, 2, 0),
	FFACTOR(DOUT_SHARED4_DIV3, "dout_shared4_div3",
		"mout_shared4_pll", 1, 3, 0),
	FFACTOR(DOUT_SHARED4_DIV4, "dout_shared4_div4",
		"mout_shared4_pll", 1, 4, 0),
	FFACTOR(FOUT_MMC_PLL_DIV1, "fout_mmc_pll_div1",
		"mout_mmc_pll", 1, 1, 0),
	FFACTOR(FOUT_MMC_PLL_DIV2, "fout_mmc_pll_div2",
		"mout_mmc_pll", 1, 2, 0),
	FFACTOR(FOUT_MMC_PLL_CLKOUT_DIV2, "fout_mmc_pll_clkout_div2",
		"mout_mmc_pll", 1, 2, 0),
	FFACTOR(FOUT_MMC_PLL_DIV3, "fout_mmc_pll_div3",
		"mout_mmc_pll", 1, 3, 0),
	FFACTOR(FOUT_MMC_PLL_DIV4, "fout_mmc_pll_div4",
		"mout_mmc_pll", 1, 4, 0),
	FFACTOR(FOUT_MIF_SWITCH_PLL_DIV1, "fout_mif_switch_pll_div1",
		"mout_mif_switch_pll", 1, 1, 0),
	FFACTOR(FOUT_MIF_SWITCH_PLL_DIV2, "fout_mif_switch_pll_div2",
		"mout_mif_switch_pll", 1, 2, 0),
	FFACTOR(FOUT_MIF_SWITCH_PLL_DIV3, "fout_mif_switch_pll_div3",
		"mout_mif_switch_pll", 1, 3, 0),
	FFACTOR(FOUT_MIF_SWITCH_PLL_DIV4, "fout_mif_switch_pll_div4",
		"mout_mif_switch_pll", 1, 4, 0),
};

/* ---- FIXED RATE ---- */
static const struct samsung_fixed_rate_clock top_fixed_rate_clks[] __initconst = {
	FRATE(0, "oscclk_usb_link", NULL, 0, 19200000),
};

/* ---- GATE (CMU output gates, en bit = GATE_CLKCMU_*__CGVAL = 21) ---- */
static const struct samsung_gate_clock top_gate_clks[] __initconst = {
	GATE(CLK_GOUT_CLKCMU_AUD_CPU, "gout_clkcmu_aud_cpu",
	     "mout_clkcmu_aud_cpu",
	     CLK_CON_GAT_GATE_CLKCMU_AUD_CPU,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_AUD_NOC, "gout_clkcmu_aud_noc",
	     "mout_clkcmu_aud_noc",
	     CLK_CON_GAT_GATE_CLKCMU_AUD_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CPUCL0_SWITCH, "gout_clkcmu_cpucl0_switch",
	     "mout_clkcmu_cpucl0_switch",
	     CLK_CON_GAT_GATE_CLKCMU_CPUCL0_SWITCH,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CPUCL0_NOCP, "gout_clkcmu_cpucl0_nocp",
	     "mout_clkcmu_cpucl0_nocp",
	     CLK_CON_GAT_GATE_CLKCMU_CPUCL0_NOCP,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_DSU_SWITCH, "gout_clkcmu_dsu_switch",
	     "mout_clkcmu_dsu_switch",
	     CLK_CON_GAT_GATE_CLKCMU_DSU_SWITCH,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CPUCL1_SWITCH, "gout_clkcmu_cpucl1_switch",
	     "mout_clkcmu_cpucl1_switch",
	     CLK_CON_GAT_GATE_CLKCMU_CPUCL1_SWITCH,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CIS_CLK0, "gout_clkcmu_cis_clk0",
	     "mout_clkcmu_cis_clk0",
	     CLK_CON_GAT_GATE_CLKCMU_CIS_CLK0,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CIS_CLK1, "gout_clkcmu_cis_clk1",
	     "mout_clkcmu_cis_clk1",
	     CLK_CON_GAT_GATE_CLKCMU_CIS_CLK1,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CIS_CLK2, "gout_clkcmu_cis_clk2",
	     "mout_clkcmu_cis_clk2",
	     CLK_CON_GAT_GATE_CLKCMU_CIS_CLK2,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CIS_CLK3, "gout_clkcmu_cis_clk3",
	     "mout_clkcmu_cis_clk3",
	     CLK_CON_GAT_GATE_CLKCMU_CIS_CLK3,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CIS_CLK4, "gout_clkcmu_cis_clk4",
	     "mout_clkcmu_cis_clk4",
	     CLK_CON_GAT_GATE_CLKCMU_CIS_CLK4,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CMU_BOOST_TOP, "gout_clkcmu_cmu_boost_top",
	     "mout_clkcmu_cmu_boost_top",
	     CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_TOP,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CMU_BOOST, "gout_clkcmu_cmu_boost",
	     "mout_clkcmu_cmu_boost",
	     CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CMU_BOOST_CPU, "gout_clkcmu_cmu_boost_cpu",
	     "mout_clkcmu_cmu_boost_cpu",
	     CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_CPU,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CMU_BOOST_MIF0, "gout_clkcmu_cmu_boost_mif0",
	     "mout_clkcmu_cmu_boost_mif0",
	     CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_MIF0,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CSIS_NOC, "gout_clkcmu_csis_noc",
	     "mout_clkcmu_csis_noc",
	     CLK_CON_GAT_GATE_CLKCMU_CSIS_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CSTAT_NOC, "gout_clkcmu_cstat_noc",
	     "mout_clkcmu_cstat_noc",
	     CLK_CON_GAT_GATE_CLKCMU_CSTAT_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CSTAT_BYRP, "gout_clkcmu_cstat_byrp",
	     "mout_clkcmu_cstat_byrp",
	     CLK_CON_GAT_GATE_CLKCMU_CSTAT_BYRP,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_DPU_NOC, "gout_clkcmu_dpu_noc",
	     "mout_clkcmu_dpu_noc",
	     CLK_CON_GAT_GATE_CLKCMU_DPU_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_G3DCORE_SWITCH, "gout_clkcmu_g3dcore_switch",
	     "mout_clkcmu_g3dcore_switch",
	     CLK_CON_GAT_GATE_CLKCMU_G3DCORE_SWITCH,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_HSI_NOC, "gout_clkcmu_hsi_noc",
	     "mout_clkcmu_hsi_noc",
	     CLK_CON_GAT_GATE_CLKCMU_HSI_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_HSI_UFS_EMBD, "gout_clkcmu_hsi_ufs_embd",
	     "mout_clkcmu_hsi_ufs_embd",
	     CLK_CON_GAT_GATE_CLKCMU_HSI_UFS_EMBD,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_M2M_NOC, "gout_clkcmu_m2m_noc",
	     "mout_clkcmu_m2m_noc",
	     CLK_CON_GAT_GATE_CLKCMU_M2M_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_M2M_JPEG, "gout_clkcmu_m2m_jpeg",
	     "mout_clkcmu_m2m_jpeg",
	     CLK_CON_GAT_GATE_CLKCMU_M2M_JPEG,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_M2M_GDC, "gout_clkcmu_m2m_gdc",
	     "mout_clkcmu_m2m_gdc",
	     CLK_CON_GAT_GATE_CLKCMU_M2M_GDC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_MIF1_NOCP, "gout_clkcmu_mif1_nocp",
	     "mout_clkcmu_mif1_nocp",
	     CLK_CON_GAT_GATE_CLKCMU_MIF1_NOCP,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_MFC_NOC, "gout_clkcmu_mfc_noc",
	     "mout_clkcmu_mfc_noc",
	     CLK_CON_GAT_GATE_CLKCMU_MFC_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_MIF0_NOCP, "gout_clkcmu_mif0_nocp",
	     "mout_clkcmu_mif0_nocp",
	     CLK_CON_GAT_GATE_CLKCMU_MIF0_NOCP,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_NOCL0_NOC, "gout_clkcmu_nocl0_noc",
	     "mout_clkcmu_nocl0_noc",
	     CLK_CON_GAT_GATE_CLKCMU_NOCL0_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_NOCL1A_NOC, "gout_clkcmu_nocl1a_noc",
	     "mout_clkcmu_nocl1a_noc",
	     CLK_CON_GAT_GATE_CLKCMU_NOCL1A_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_PERIC_NOC, "gout_clkcmu_peric_noc",
	     "mout_clkcmu_peric_noc",
	     CLK_CON_GAT_GATE_CLKCMU_PERIC_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_PERIC_MMC_CARD, "gout_clkcmu_peric_mmc_card",
	     "mout_clkcmu_peric_mmc_card",
	     CLK_CON_GAT_GATE_CLKCMU_PERIC_MMC_CARD,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_PERIC_IP, "gout_clkcmu_peric_ip",
	     "mout_clkcmu_peric_ip",
	     CLK_CON_GAT_GATE_CLKCMU_PERIC_IP,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_RGBP_NOC, "gout_clkcmu_rgbp_noc",
	     "mout_clkcmu_rgbp_noc",
	     CLK_CON_GAT_GATE_CLKCMU_RGBP_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_USB_NOC, "gout_clkcmu_usb_noc",
	     "mout_clkcmu_usb_noc",
	     CLK_CON_GAT_GATE_CLKCMU_USB_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_USB_USB20DRD, "gout_clkcmu_usb_usb20drd",
	     "mout_clkcmu_usb_usb20drd",
	     CLK_CON_GAT_GATE_CLKCMU_USB_USB20DRD,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_YUVP_NOC, "gout_clkcmu_yuvp_noc",
	     "mout_clkcmu_yuvp_noc",
	     CLK_CON_GAT_GATE_CLKCMU_YUVP_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_ALIVE_NOC, "gout_clkcmu_alive_noc",
	     "mout_clkcmu_alive_noc",
	     CLK_CON_GAT_GATE_CLKCMU_ALIVE_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CSIS_DCPHY, "gout_clkcmu_csis_dcphy",
	     "mout_clkcmu_csis_dcphy",
	     CLK_CON_GAT_GATE_CLKCMU_CSIS_DCPHY,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CSIS_OIS, "gout_clkcmu_csis_ois",
	     "mout_clkcmu_csis_ois",
	     CLK_CON_GAT_GATE_CLKCMU_CSIS_OIS,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_AP2CP_SHARED0_CLK, "gout_ap2cp_shared0_clk",
	     "mout_shared1_pll",
	     CLK_CON_GAT_AP2CP_SHARED0_CLK,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_AP2CP_SHARED1_CLK, "gout_ap2cp_shared1_clk",
	     "mout_shared0_pll",
	     CLK_CON_GAT_AP2CP_SHARED1_CLK,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_AP2CP_SHARED2_CLK, "gout_ap2cp_shared2_clk",
	     "mout_shared0_pll",
	     CLK_CON_GAT_AP2CP_SHARED2_CLK,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_AP2CP_HISPEEDY_CLK, "gout_ap2cp_hispeedy_clk",
	     "mout_shared0_pll",
	     CLK_CON_GAT_AP2CP_HISPEEDY_CLK,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_ICPU_NOCD_0, "gout_clkcmu_icpu_nocd_0",
	     "mout_clkcmu_icpu_nocd_0",
	     CLK_CON_GAT_GATE_CLKCMU_ICPU_NOCD_0,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_ICPU_NOCD_1, "gout_clkcmu_icpu_nocd_1",
	     "mout_clkcmu_icpu_nocd_1",
	     CLK_CON_GAT_GATE_CLKCMU_ICPU_NOCD_1,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_GNPU0_NOC, "gout_clkcmu_gnpu0_noc",
	     "mout_clkcmu_gnpu0_noc",
	     CLK_CON_GAT_GATE_CLKCMU_GNPU0_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_GNPU0_XMAA, "gout_clkcmu_gnpu0_xmaa",
	     "mout_clkcmu_gnpu0_xmaa",
	     CLK_CON_GAT_GATE_CLKCMU_GNPU0_XMAA,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_SDMA_NOC, "gout_clkcmu_sdma_noc",
	     "mout_clkcmu_sdma_noc",
	     CLK_CON_GAT_GATE_CLKCMU_SDMA_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_DNC_HTU, "gout_clkcmu_dnc_htu",
	     "mout_clkcmu_dnc_htu",
	     CLK_CON_GAT_GATE_CLKCMU_DNC_HTU,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_DNC_NOC, "gout_clkcmu_dnc_noc",
	     "mout_clkcmu_dnc_noc",
	     CLK_CON_GAT_GATE_CLKCMU_DNC_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_PSP_NOC, "gout_clkcmu_psp_noc",
	     "mout_clkcmu_psp_noc",
	     CLK_CON_GAT_GATE_CLKCMU_PSP_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_PERIS_GIC, "gout_clkcmu_peris_gic",
	     "mout_clkcmu_peris_gic",
	     CLK_CON_GAT_GATE_CLKCMU_PERIS_GIC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_PERIS_NOC, "gout_clkcmu_peris_noc",
	     "mout_clkcmu_peris_noc",
	     CLK_CON_GAT_GATE_CLKCMU_PERIS_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_G3D_NOCP, "gout_clkcmu_g3d_nocp",
	     "mout_clkcmu_g3d_nocp",
	     CLK_CON_GAT_GATE_CLKCMU_G3D_NOCP,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_USI_NOC, "gout_clkcmu_usi_noc",
	     "mout_clkcmu_usi_noc",
	     CLK_CON_GAT_GATE_CLKCMU_USI_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_USI_IP, "gout_clkcmu_usi_ip",
	     "mout_clkcmu_usi_ip",
	     CLK_CON_GAT_GATE_CLKCMU_USI_IP,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CPUCL0_DBG_NOC, "gout_clkcmu_cpucl0_dbg_noc",
	     "mout_clkcmu_cpucl0_dbg_noc",
	     CLK_CON_GAT_GATE_CLKCMU_CPUCL0_DBG_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_MIF0_SWITCH, "gout_clkcmu_mif0_switch",
	     "mout_clkcmu_mif0_switch",
	     CLK_CON_GAT_GATE_CLKCMU_MIF0_SWITCH,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_MIF1_SWITCH, "gout_clkcmu_mif1_switch",
	     "mout_clkcmu_mif1_switch",
	     CLK_CON_GAT_GATE_CLKCMU_MIF1_SWITCH,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_NOCL1B_NOC, "gout_clkcmu_nocl1b_noc",
	     "mout_clkcmu_nocl1b_noc",
	     CLK_CON_GAT_GATE_CLKCMU_NOCL1B_NOC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CPUCL2_SWITCH, "gout_clkcmu_cpucl2_switch",
	     "mout_clkcmu_cpucl2_switch",
	     CLK_CON_GAT_GATE_CLKCMU_CPUCL2_SWITCH,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CMU_BOOST_MIF1, "gout_clkcmu_cmu_boost_mif1",
	     "mout_clkcmu_cmu_boost_mif1",
	     CLK_CON_GAT_GATE_CLKCMU_CMU_BOOST_MIF1,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_CSTAT_MCSC, "gout_clkcmu_cstat_mcsc",
	     "mout_clkcmu_cstat_mcsc",
	     CLK_CON_GAT_GATE_CLKCMU_CSTAT_MCSC,
	     21, CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_CLKCMU_G3D_HTU, "gout_clkcmu_g3d_htu",
	     "mout_clkcmu_g3d_htu",
	     CLK_CON_GAT_GATE_CLKCMU_G3D_HTU,
	     21, CLK_SET_RATE_PARENT, 0),
};

static const struct samsung_cmu_info top_cmu_info __initconst = {
	.pll_clks		= top_pll_clks,
	.nr_pll_clks		= ARRAY_SIZE(top_pll_clks),
	.mux_clks               = top_mux_clks,
	.nr_mux_clks            = ARRAY_SIZE(top_mux_clks),
	.div_clks               = top_div_clks,
	.nr_div_clks            = ARRAY_SIZE(top_div_clks),
	.gate_clks		= top_gate_clks,
	.nr_gate_clks		= ARRAY_SIZE(top_gate_clks),
	.fixed_factor_clks	= top_fixed_factor_clks,
	.nr_fixed_factor_clks	= ARRAY_SIZE(top_fixed_factor_clks),
	.fixed_clks             = top_fixed_rate_clks,
	.nr_fixed_clks          = ARRAY_SIZE(top_fixed_rate_clks),
	.nr_clk_ids             = CLKS_NR_TOP,
	.clk_regs               = top_clk_regs,
	.nr_clk_regs            = ARRAY_SIZE(top_clk_regs),
	.auto_clock_gate        = true,
	.gate_dbg_offset        = EXYNOS8855_TOP_GATE_DBG_OFFSET,
	.option_offset          = CONTROLLER_OPTION0_CMU_CTRL,
};

static void __init exynos8855_cmu_top_init(struct device_node *np)
{
	exynos_arm64_register_cmu(NULL, np, &top_cmu_info);
}

/* Register CMU_TOP early, as it's a dependency for other early domains */
CLK_OF_DECLARE(exynos8855_cmu_top, "samsung,exynos8855-cmu-top",
	       exynos8855_cmu_top_init);

/* ---- CMU_PERIC -------------------------------------------- */

/* Register Offset defination for CMU_PERIC (0x15400000) */
#define PLL_CON0_MUX_CLKCMU_PERIC_IP_USER	0x0600
#define PLL_CON1_MUX_CLKCMU_PERIC_IP_USER	0x0604
#define PLL_CON0_MUX_CLKCMU_PERIC_MMC_CARD_USER	0x0610
#define PLL_CON1_MUX_CLKCMU_PERIC_MMC_CARD_USER	0x0614
#define PLL_CON0_MUX_CLKCMU_PERIC_NOC_USER	0x0620
#define PLL_CON1_MUX_CLKCMU_PERIC_NOC_USER	0x0624
#define CLK_PERIC_CONTROLLER_OPTION0		0x0800
#define CLKOUT_CON_CMU_PERIC_CLKOUT0		0x0810
#define CLK_CON_MUX_CLK_PERIC_I2C		0x1000
#define CLK_CON_MUX_CLK_PERIC_UART_DBG		0x1004
#define CLK_CON_MUX_CLK_PERIC_USI00		0x1008
#define CLK_CON_MUX_CLK_PERIC_USI01		0x100c
#define CLK_CON_MUX_CLK_PERIC_USI02		0x1010
#define CLK_CON_MUX_CLK_PERIC_USI03		0x1014
#define CLK_CON_MUX_CLK_PERIC_USI04		0x1018
#define CLK_CON_MUX_CLK_PERIC_USI09_USI_OIS	0x101c
#define CLK_CON_MUX_CLK_PERIC_USI10_USI_OIS	0x1020
#define CLK_CON_DIV_CLK_PERIC_NOCP		0x1800
#define CLK_CON_DIV_CLK_PERIC_UART_DBG		0x1804
#define CLK_CON_DIV_CLK_PERIC_USI00_USI		0x1808
#define CLK_CON_DIV_CLK_PERIC_USI01_USI		0x180c
#define CLK_CON_DIV_CLK_PERIC_USI02_USI		0x1810
#define CLK_CON_DIV_CLK_PERIC_USI03_USI		0x1814
#define CLK_CON_DIV_CLK_PERIC_USI04_USI		0x1818
#define CLK_CON_DIV_CLK_PERIC_USI09_USI_OIS	0x181c
#define CLK_CON_DIV_CLK_PERIC_USI10_USI_OIS	0x1820
#define CLK_CON_DIV_CLK_PERIC_USI_I2C		0x1824
#define CLK_CON_GAT_BLK_PERIC_UID_MMC_CARD_IPCLKPORT_SDCLKIN	0x2000
#define CLK_CON_GAT_BLK_PERIC_UID_CMU_PERIC_IPCLKPORT_PCLK	0x2004
#define CLK_CON_GAT_BLK_PERIC_UID_D_TZPC_PERIC_IPCLKPORT_PCLK	0x2008
#define CLK_CON_GAT_BLK_PERIC_UID_GPIO_PERIC_IPCLKPORT_PCLK	0x200c
#define CLK_CON_GAT_BLK_PERIC_UID_GPIO_PERICMMC_IPCLKPORT_PCLK	0x2010
#define CLK_CON_GAT_BLK_PERIC_UID_I3C00_OIS_IPCLKPORT_I_PCLK	0x2014
#define CLK_CON_GAT_BLK_PERIC_UID_MMC_CARD_IPCLKPORT_I_ACLK	0x2018
#define CLK_CON_GAT_BLK_PERIC_UID_PDMA_PERIC_IPCLKPORT_ACLK_PDMA0	0x201c
#define CLK_CON_GAT_BLK_PERIC_UID_PPMU_D_PERIC_IPCLKPORT_ACLK	0x2020
#define CLK_CON_GAT_BLK_PERIC_UID_PPMU_D_PERIC_IPCLKPORT_PCLK	0x2024
#define CLK_CON_GAT_BLK_PERIC_UID_QE_D_PDMA_IPCLKPORT_ACLK	0x2028
#define CLK_CON_GAT_BLK_PERIC_UID_QE_D_PDMA_IPCLKPORT_PCLK	0x202c
#define CLK_CON_GAT_BLK_PERIC_UID_QE_D_SPDMA_IPCLKPORT_ACLK	0x2030
#define CLK_CON_GAT_BLK_PERIC_UID_QE_D_SPDMA_IPCLKPORT_PCLK	0x2034
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_CLK_PERIC_NOCP_IPCLKPORT_CLK		0x2038
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_NOCP_IPCLKPORT_CLK	0x203c
#define CLK_CON_GAT_BLK_PERIC_UID_S2MPU_S0_PERIC_IPCLKPORT_CLK			0x2040
#define CLK_CON_GAT_BLK_PERIC_UID_S2MPU_S0_PMMU0_PERIC_IPCLKPORT_CLK		0x2044
#define CLK_CON_GAT_BLK_PERIC_UID_S2PC_PERIC_IPCLKPORT_PCLK			0x2048
#define CLK_CON_GAT_BLK_PERIC_UID_SLH_AXI_MI_LP_CSIS_PERIC_IPCLKPORT_I_CLK	0x204c
#define CLK_CON_GAT_BLK_PERIC_UID_SLH_AXI_MI_P_PERIC_IPCLKPORT_I_CLK		0x2050
#define CLK_CON_GAT_BLK_PERIC_UID_SLH_AXI_SI_D_PERIC_IPCLKPORT_I_CLK		0x2054
#define CLK_CON_GAT_BLK_PERIC_UID_SPC_PERIC_IPCLKPORT_PCLK			0x2058
#define CLK_CON_GAT_BLK_PERIC_UID_SPDMA_PERIC_IPCLKPORT_ACLK_PDMA1		0x205c
#define CLK_CON_GAT_BLK_PERIC_UID_SYSREG_PERIC_IPCLKPORT_PCLK	0x2060
#define CLK_CON_GAT_BLK_PERIC_UID_UART_DBG_IPCLKPORT_PCLK	0x2064
#define CLK_CON_GAT_BLK_PERIC_UID_USI00_I2C_IPCLKPORT_PCLK	0x2068
#define CLK_CON_GAT_BLK_PERIC_UID_USI00_USI_IPCLKPORT_PCLK	0x206c
#define CLK_CON_GAT_BLK_PERIC_UID_USI01_I2C_IPCLKPORT_PCLK	0x2070
#define CLK_CON_GAT_BLK_PERIC_UID_USI01_USI_IPCLKPORT_PCLK	0x2074
#define CLK_CON_GAT_BLK_PERIC_UID_USI02_I2C_IPCLKPORT_PCLK	0x2078
#define CLK_CON_GAT_BLK_PERIC_UID_USI02_USI_IPCLKPORT_PCLK	0x207c
#define CLK_CON_GAT_BLK_PERIC_UID_USI03_I2C_IPCLKPORT_PCLK	0x2080
#define CLK_CON_GAT_BLK_PERIC_UID_USI03_USI_IPCLKPORT_PCLK	0x2084
#define CLK_CON_GAT_BLK_PERIC_UID_USI04_I2C_IPCLKPORT_PCLK	0x2088
#define CLK_CON_GAT_BLK_PERIC_UID_USI04_USI_IPCLKPORT_PCLK	0x208c
#define CLK_CON_GAT_BLK_PERIC_UID_USI05_I2C_IPCLKPORT_PCLK	0x2090
#define CLK_CON_GAT_BLK_PERIC_UID_USI09_USI_OIS_IPCLKPORT_PCLK	0x2094
#define CLK_CON_GAT_BLK_PERIC_UID_USI10_USI_OIS_IPCLKPORT_PCLK	0x2098
#define CLK_CON_GAT_BLK_PERIC_UID_VGEN_D_PDMA_IPCLKPORT_CLK	0x209c
#define CLK_CON_GAT_BLK_PERIC_UID_VGEN_D_SPDMA_IPCLKPORT_CLK	0x20a0
#define CLK_CON_GAT_BLK_PERIC_UID_VGEN_LITE_D_PERIC_IPCLKPORT_CLK	0x20a4
#define CLK_CON_GAT_BLK_PERIC_UID_XIU_D0_PERIC_IPCLKPORT_ACLK	0x20a8
#define CLK_CON_GAT_BLK_PERIC_UID_XIU_D1_PERIC_IPCLKPORT_ACLK	0x20ac
#define CLK_CON_GAT_BLK_PERIC_UID_XIU_MMU_PERIC_IPCLKPORT_ACLK	0x20b0
#define CLK_CON_GAT_BLK_PERIC_UID_XIU_P_PERIC_IPCLKPORT_ACLK	0x20b4
#define CLK_CON_GAT_BLK_PERIC_UID_BLK_PERIC_FRC_OTP_DESERIAL_IPCLKPORT_I_CLK	0x20b8
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_CLK_PERIC_OSCCLK_IPCLKPORT_CLK	0x20bc
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_UART_DBG_IPCLKPORT_CLK	0x20c0
#define CLK_CON_GAT_BLK_PERIC_UID_UART_DBG_IPCLKPORT_IPCLK	0x20c4
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI00_USI_IPCLKPORT_CLK	0x20c8
#define CLK_CON_GAT_BLK_PERIC_UID_USI00_USI_IPCLKPORT_IPCLK	0x20cc
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI01_USI_IPCLKPORT_CLK	0x20d0
#define CLK_CON_GAT_BLK_PERIC_UID_USI01_USI_IPCLKPORT_IPCLK	0x20d4
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI02_USI_IPCLKPORT_CLK	0x20d8
#define CLK_CON_GAT_BLK_PERIC_UID_USI02_USI_IPCLKPORT_IPCLK	0x20dc
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI03_USI_IPCLKPORT_CLK	0x20e0
#define CLK_CON_GAT_BLK_PERIC_UID_USI03_USI_IPCLKPORT_IPCLK	0x20e4
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI04_USI_IPCLKPORT_CLK	0x20e8
#define CLK_CON_GAT_BLK_PERIC_UID_USI04_USI_IPCLKPORT_IPCLK	0x20ec
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI09_USI_OIS_IPCLKPORT_CLK	0x20f0
#define CLK_CON_GAT_BLK_PERIC_UID_USI09_USI_OIS_IPCLKPORT_IPCLK	0x20f4
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI10_USI_OIS_IPCLKPORT_CLK	0x20f8
#define CLK_CON_GAT_BLK_PERIC_UID_USI10_USI_OIS_IPCLKPORT_IPCLK	0x20fc
#define CLK_CON_GAT_BLK_PERIC_UID_I3C00_OIS_IPCLKPORT_I_SCLK	0x2100
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_CLK_PERIC_USI_I2C_IPCLKPORT_CLK	0x2104
#define CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI_I2C_IPCLKPORT_CLK	0x2108
#define CLK_CON_GAT_BLK_PERIC_UID_USI00_I2C_IPCLKPORT_IPCLK	0x210c
#define CLK_CON_GAT_BLK_PERIC_UID_USI01_I2C_IPCLKPORT_IPCLK	0x2110
#define CLK_CON_GAT_BLK_PERIC_UID_USI02_I2C_IPCLKPORT_IPCLK	0x2114
#define CLK_CON_GAT_BLK_PERIC_UID_USI03_I2C_IPCLKPORT_IPCLK	0x2118
#define CLK_CON_GAT_BLK_PERIC_UID_USI04_I2C_IPCLKPORT_IPCLK	0x211c
#define CLK_CON_GAT_BLK_PERIC_UID_USI05_I2C_IPCLKPORT_IPCLK	0x2120
#define QCH_CON_MMC_CARD_QCH	0x3000
#define QCH_CON_CMU_PERIC_QCH	0x3004
#define QCH_CON_D_TZPC_PERIC_QCH	0x3008
#define QCH_CON_GPIO_PERIC_QCH_GPIO	0x300c
#define QCH_CON_GPIO_PERICMMC_QCH_GPIO	0x3010
#define QCH_CON_PDMA_PERIC_QCH	0x3014
#define QCH_CON_PPMU_D_PERIC_QCH	0x3018
#define QCH_CON_S2MPU_S0_PERIC_QCH_S0	0x3024
#define QCH_CON_S2MPU_S0_PMMU0_PERIC_QCH_S0	0x3028
#define QCH_CON_S2PC_PERIC_QCH	0x302c
#define QCH_CON_SPC_PERIC_QCH	0x3048
#define QCH_CON_SPDMA_PERIC_QCH	0x304c
#define QCH_CON_SYSREG_PERIC_QCH	0x3050
#define QCH_CON_UART_DBG_QCH	0x3054
#define QCH_CON_USI00_I2C_QCH	0x3058
#define QCH_CON_USI00_USI_QCH	0x305c
#define QCH_CON_USI01_I2C_QCH	0x3060
#define QCH_CON_USI01_USI_QCH	0x3064
#define QCH_CON_USI02_I2C_QCH	0x3068
#define QCH_CON_USI02_USI_QCH	0x306c
#define QCH_CON_USI03_I2C_QCH	0x3070
#define QCH_CON_USI03_USI_QCH	0x3074
#define QCH_CON_USI04_I2C_QCH	0x3078
#define QCH_CON_USI04_USI_QCH	0x307c
#define QCH_CON_USI05_I2C_QCH	0x3080
#define QCH_CON_USI09_USI_OIS_QCH	0x3084
#define QCH_CON_USI10_USI_OIS_QCH	0x3088

static const unsigned long peric_clk_regs[] __initconst = {
	PLL_CON0_MUX_CLKCMU_PERIC_IP_USER,
	PLL_CON1_MUX_CLKCMU_PERIC_IP_USER,
	PLL_CON0_MUX_CLKCMU_PERIC_MMC_CARD_USER,
	PLL_CON1_MUX_CLKCMU_PERIC_MMC_CARD_USER,
	PLL_CON0_MUX_CLKCMU_PERIC_NOC_USER,
	PLL_CON1_MUX_CLKCMU_PERIC_NOC_USER,
	CLK_PERIC_CONTROLLER_OPTION0,
	CLKOUT_CON_CMU_PERIC_CLKOUT0,
	CLK_CON_MUX_CLK_PERIC_I2C,
	CLK_CON_MUX_CLK_PERIC_UART_DBG,
	CLK_CON_MUX_CLK_PERIC_USI00,
	CLK_CON_MUX_CLK_PERIC_USI01,
	CLK_CON_MUX_CLK_PERIC_USI02,
	CLK_CON_MUX_CLK_PERIC_USI03,
	CLK_CON_MUX_CLK_PERIC_USI04,
	CLK_CON_MUX_CLK_PERIC_USI09_USI_OIS,
	CLK_CON_MUX_CLK_PERIC_USI10_USI_OIS,
	CLK_CON_DIV_CLK_PERIC_NOCP,
	CLK_CON_DIV_CLK_PERIC_UART_DBG,
	CLK_CON_DIV_CLK_PERIC_USI00_USI,
	CLK_CON_DIV_CLK_PERIC_USI01_USI,
	CLK_CON_DIV_CLK_PERIC_USI02_USI,
	CLK_CON_DIV_CLK_PERIC_USI03_USI,
	CLK_CON_DIV_CLK_PERIC_USI04_USI,
	CLK_CON_DIV_CLK_PERIC_USI09_USI_OIS,
	CLK_CON_DIV_CLK_PERIC_USI10_USI_OIS,
	CLK_CON_DIV_CLK_PERIC_USI_I2C,
	CLK_CON_GAT_BLK_PERIC_UID_MMC_CARD_IPCLKPORT_SDCLKIN,
	CLK_CON_GAT_BLK_PERIC_UID_CMU_PERIC_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_D_TZPC_PERIC_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_GPIO_PERIC_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_GPIO_PERICMMC_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_I3C00_OIS_IPCLKPORT_I_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_MMC_CARD_IPCLKPORT_I_ACLK,
	CLK_CON_GAT_BLK_PERIC_UID_PDMA_PERIC_IPCLKPORT_ACLK_PDMA0,
	CLK_CON_GAT_BLK_PERIC_UID_PPMU_D_PERIC_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_PERIC_UID_PPMU_D_PERIC_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_QE_D_PDMA_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_PERIC_UID_QE_D_PDMA_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_QE_D_SPDMA_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_PERIC_UID_QE_D_SPDMA_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_CLK_PERIC_NOCP_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_NOCP_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_S2MPU_S0_PERIC_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_S2MPU_S0_PMMU0_PERIC_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_S2PC_PERIC_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_SLH_AXI_MI_LP_CSIS_PERIC_IPCLKPORT_I_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_SLH_AXI_MI_P_PERIC_IPCLKPORT_I_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_SLH_AXI_SI_D_PERIC_IPCLKPORT_I_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_SPC_PERIC_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_SPDMA_PERIC_IPCLKPORT_ACLK_PDMA1,
	CLK_CON_GAT_BLK_PERIC_UID_SYSREG_PERIC_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_UART_DBG_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI00_I2C_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI00_USI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI01_I2C_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI01_USI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI02_I2C_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI02_USI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI03_I2C_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI03_USI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI04_I2C_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI04_USI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI05_I2C_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI09_USI_OIS_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI10_USI_OIS_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIC_UID_VGEN_D_PDMA_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_VGEN_D_SPDMA_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_VGEN_LITE_D_PERIC_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_XIU_D0_PERIC_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_PERIC_UID_XIU_D1_PERIC_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_PERIC_UID_XIU_MMU_PERIC_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_PERIC_UID_XIU_P_PERIC_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_PERIC_UID_BLK_PERIC_FRC_OTP_DESERIAL_IPCLKPORT_I_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_CLK_PERIC_OSCCLK_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_UART_DBG_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_UART_DBG_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI00_USI_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI00_USI_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI01_USI_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI01_USI_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI02_USI_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI02_USI_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI03_USI_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI03_USI_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI04_USI_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI04_USI_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI09_USI_OIS_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI09_USI_OIS_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI10_USI_OIS_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI10_USI_OIS_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_I3C00_OIS_IPCLKPORT_I_SCLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_CLK_PERIC_USI_I2C_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI_I2C_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI00_I2C_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI01_I2C_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI02_I2C_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI03_I2C_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI04_I2C_IPCLKPORT_IPCLK,
	CLK_CON_GAT_BLK_PERIC_UID_USI05_I2C_IPCLKPORT_IPCLK,
	QCH_CON_MMC_CARD_QCH,
	QCH_CON_CMU_PERIC_QCH,
	QCH_CON_D_TZPC_PERIC_QCH,
	QCH_CON_GPIO_PERIC_QCH_GPIO,
	QCH_CON_GPIO_PERICMMC_QCH_GPIO,
	QCH_CON_PDMA_PERIC_QCH,
	QCH_CON_PPMU_D_PERIC_QCH,
	QCH_CON_S2MPU_S0_PERIC_QCH_S0,
	QCH_CON_S2MPU_S0_PMMU0_PERIC_QCH_S0,
	QCH_CON_S2PC_PERIC_QCH,
	QCH_CON_SPC_PERIC_QCH,
	QCH_CON_SPDMA_PERIC_QCH,
	QCH_CON_SYSREG_PERIC_QCH,
	QCH_CON_UART_DBG_QCH,
	QCH_CON_USI00_I2C_QCH,
	QCH_CON_USI00_USI_QCH,
	QCH_CON_USI01_I2C_QCH,
	QCH_CON_USI01_USI_QCH,
	QCH_CON_USI02_I2C_QCH,
	QCH_CON_USI02_USI_QCH,
	QCH_CON_USI03_I2C_QCH,
	QCH_CON_USI03_USI_QCH,
	QCH_CON_USI04_I2C_QCH,
	QCH_CON_USI04_USI_QCH,
	QCH_CON_USI05_I2C_QCH,
	QCH_CON_USI09_USI_OIS_QCH,
	QCH_CON_USI10_USI_OIS_QCH,
};

/* ---- MUX PARENT NAME ARRAYS ---- */
PNAME(mout_clkcmu_peric_ip_user_p) = { "oscclk", "dout_clkcmu_peric_ip" };
PNAME(mout_clkcmu_peric_mmc_card_user_p) = { "oscclk", "dout_clkcmu_peric_mmc_card" };
PNAME(mout_clkcmu_peric_noc_user_p) = { "oscclk", "dout_clkcmu_peric_noc" };
PNAME(mout_clkcmu_peric_i2c_p) = { "oscclk", "mout_clkcmu_peric_ip_user" };
PNAME(mout_clkcmu_peric_uart_dbg_p) = { "oscclk", "mout_clkcmu_peric_ip_user" };
PNAME(mout_clkcmu_peric_usi0n_p) = { "oscclk", "mout_clkcmu_peric_ip_user" };
PNAME(mout_clkcmu_peric_usi09_usi_ois_p) = { "oscclk", "mout_clkcmu_peric_ip_user" };
PNAME(mout_clkcmu_peric_usi10_usi_ois_p) = { "oscclk", "mout_clkcmu_peric_ip_user" };

/* ---- MUX ---- */
static const struct samsung_mux_clock peric_mux_clks[] __initconst = {
	MUX(CLK_MOUT_PERIC_IP_USER, "mout_clkcmu_peric_ip_user",
	    mout_clkcmu_peric_ip_user_p, PLL_CON0_MUX_CLKCMU_PERIC_IP_USER, 4, 1),
	MUX(CLK_MOUT_PERIC_MMC_CARD_USER, "mout_clkcmu_peric_mmc_card_user",
	    mout_clkcmu_peric_mmc_card_user_p, PLL_CON0_MUX_CLKCMU_PERIC_MMC_CARD_USER,
		4, 1),
	MUX(CLK_MOUT_PERIC_NOC_USER, "mout_clkcmu_peric_noc_user",
	    mout_clkcmu_peric_noc_user_p, PLL_CON0_MUX_CLKCMU_PERIC_NOC_USER, 4, 1),
	MUX(CLK_MOUT_PERIC_I2C, "mout_clkcmu_peric_i2c",
	    mout_clkcmu_peric_i2c_p, CLK_CON_MUX_CLK_PERIC_I2C, 0, 1),
	MUX(CLK_MOUT_PERIC_UART_DBG, "mout_clkcmu_peric_uart_dbg",
	    mout_clkcmu_peric_uart_dbg_p, CLK_CON_MUX_CLK_PERIC_UART_DBG, 0, 1),
	MUX(CLK_MOUT_PERIC_USI00, "mout_clkcmu_peric_usi00",
	    mout_clkcmu_peric_usi0n_p, CLK_CON_MUX_CLK_PERIC_USI00, 0, 1),
	MUX(CLK_MOUT_PERIC_USI01, "mout_clkcmu_peric_usi01",
	    mout_clkcmu_peric_usi0n_p, CLK_CON_MUX_CLK_PERIC_USI01, 0, 1),
	MUX(CLK_MOUT_PERIC_USI02, "mout_clkcmu_peric_usi02",
	    mout_clkcmu_peric_usi0n_p, CLK_CON_MUX_CLK_PERIC_USI02, 0, 1),
	MUX(CLK_MOUT_PERIC_USI03, "mout_clkcmu_peric_usi03",
	    mout_clkcmu_peric_usi0n_p, CLK_CON_MUX_CLK_PERIC_USI03, 0, 1),
	MUX(CLK_MOUT_PERIC_USI04, "mout_clkcmu_peric_usi04",
	    mout_clkcmu_peric_usi0n_p, CLK_CON_MUX_CLK_PERIC_USI04, 0, 1),
	MUX(CLK_MOUT_PERIC_USI09_USI_OIS, "mout_clkcmu_peric_usi09_usi_ois",
	    mout_clkcmu_peric_usi09_usi_ois_p, CLK_CON_MUX_CLK_PERIC_USI09_USI_OIS, 0, 1),
	MUX(CLK_MOUT_PERIC_USI10_USI_OIS, "mout_clkcmu_peric_usi10_usi_ois",
	    mout_clkcmu_peric_usi10_usi_ois_p, CLK_CON_MUX_CLK_PERIC_USI10_USI_OIS, 0, 1),
};

/* ---- DIV ---- */
static const struct samsung_div_clock peric_div_clks[] __initconst = {
	DIV(CLK_DOUT_PERIC_NOCP, "dout_clkcmu_peric_nocp",
	    "mout_clkcmu_peric_noc_user", CLK_CON_DIV_CLK_PERIC_NOCP,
	    0, 4),
	DIV(CLK_DOUT_PERIC_UART_DBG, "dout_clkcmu_peric_uart_dbg",
	    "mout_clkcmu_peric_uart_dbg", CLK_CON_DIV_CLK_PERIC_UART_DBG,
	    0, 4),
	DIV(CLK_DOUT_PERIC_USI00_USI, "dout_clkcmu_peric_usi00_usi",
	    "mout_clkcmu_peric_usi00", CLK_CON_DIV_CLK_PERIC_USI00_USI,
	    0, 4),
	DIV(CLK_DOUT_PERIC_USI01_USI, "dout_clkcmu_peric_usi01_usi",
	    "mout_clkcmu_peric_usi01", CLK_CON_DIV_CLK_PERIC_USI01_USI,
	    0, 4),
	DIV(CLK_DOUT_PERIC_USI02_USI, "dout_clkcmu_peric_usi02_usi",
	    "mout_clkcmu_peric_usi02", CLK_CON_DIV_CLK_PERIC_USI02_USI,
	    0, 4),
	DIV(CLK_DOUT_PERIC_USI03_USI, "dout_clkcmu_peric_usi03_usi",
	    "mout_clkcmu_peric_usi03", CLK_CON_DIV_CLK_PERIC_USI03_USI,
	    0, 4),
	DIV(CLK_DOUT_PERIC_USI04_USI, "dout_clkcmu_peric_usi04_usi",
	    "mout_clkcmu_peric_usi04", CLK_CON_DIV_CLK_PERIC_USI04_USI,
	    0, 4),
	DIV(CLK_DOUT_PERIC_USI09_USI_OIS, "dout_clkcmu_peric_usi09_usi_ois",
	    "mout_clkcmu_peric_usi09_usi_ois", CLK_CON_DIV_CLK_PERIC_USI09_USI_OIS,
	    0, 4),
	DIV(CLK_DOUT_PERIC_USI10_USI_OIS, "dout_clkcmu_peric_usi10_usi_ois",
	    "mout_clkcmu_peric_usi10_usi_ois", CLK_CON_DIV_CLK_PERIC_USI10_USI_OIS,
	    0, 4),
	DIV(CLK_DOUT_PERIC_USI_I2C, "dout_clkcmu_peric_usi_i2c",
	    "mout_clkcmu_peric_i2c", CLK_CON_DIV_CLK_PERIC_USI_I2C,
	    0, 4),
};

/* ---- GATE ---- */
static const struct samsung_gate_clock peric_gate_clks[] __initconst = {
	GATE(CLK_GOUT_PERIC_CMU_PERIC_PCLK, "gout_peric_cmu_peric_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_CMU_PERIC_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_SYSREG_PERIC_PCLK, "gout_preic_sysreg_peric_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_SYSREG_PERIC_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_UART_DBG_PERIC_PCLK, "gout_peric_uart_dbg_peric_pclk",
	     "dout_clkcmu_peric_uart_dbg",
	     CLK_CON_GAT_BLK_PERIC_UID_UART_DBG_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI_PERIC_PCLK, "gout_peric_usi_peric_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI00_USI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_MMC_CARD_IPCLKPORT_SDCLKIN,
	     "gout_peric_mmc_card_ipclkport_sdclkin",
	     "mout_clkcmu_peric_mmc_card_user",
	     CLK_CON_GAT_BLK_PERIC_UID_MMC_CARD_IPCLKPORT_SDCLKIN,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_D_TZPC_PERIC_IPCLKPORT_PCLK,
	     "gout_peric_d_tzpc_peric_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_D_TZPC_PERIC_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_GPIO_PERIC_IPCLKPORT_PCLK,
	     "gout_peric_gpio_peric_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_GPIO_PERIC_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_GPIO_PERICMMC_IPCLKPORT_PCLK,
	     "gout_peric_gpio_pericmmc_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_GPIO_PERICMMC_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_I3C00_OIS_IPCLKPORT_I_PCLK,
	     "gout_peric_i3c00_ois_ipclkport_i_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_I3C00_OIS_IPCLKPORT_I_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_MMC_CARD_IPCLKPORT_I_ACLK,
	     "gout_peric_mmc_card_ipclkport_i_aclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_MMC_CARD_IPCLKPORT_I_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_PDMA_PERIC_IPCLKPORT_ACLK_PDMA0,
	     "gout_peric_pdma_peric_ipclkport_aclk_pdma0",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_PDMA_PERIC_IPCLKPORT_ACLK_PDMA0,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_PPMU_D_PERIC_IPCLKPORT_ACLK,
	     "gout_peric_ppmu_d_peric_ipclkport_aclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_PPMU_D_PERIC_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_PPMU_D_PERIC_IPCLKPORT_PCLK,
	     "gout_peric_ppmu_d_peric_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_PPMU_D_PERIC_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_QE_D_PDMA_IPCLKPORT_ACLK,
	     "gout_peric_qe_d_pdma_ipclkport_aclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_QE_D_PDMA_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_QE_D_PDMA_IPCLKPORT_PCLK,
	     "gout_peric_qe_d_pdma_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_QE_D_PDMA_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_QE_D_SPDMA_IPCLKPORT_ACLK,
	     "gout_peric_qe_d_spdma_ipclkport_aclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_QE_D_SPDMA_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_QE_D_SPDMA_IPCLKPORT_PCLK,
	     "gout_peric_qe_d_spdma_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_QE_D_SPDMA_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_CLK_PERIC_NOCP_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_clk_peric_nocp_ipclkport_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_CLK_PERIC_NOCP_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_NOCP_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_nocp_ipclkport_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_NOCP_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_S2MPU_S0_PERIC_IPCLKPORT_CLK,
	     "gout_peric_s2mpu_s0_peric_ipclkport_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_S2MPU_S0_PERIC_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_S2MPU_S0_PMMU0_PERIC_IPCLKPORT_CLK,
	     "gout_peric_s2mpu_s0_pmmu0_peric_ipclkport_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_S2MPU_S0_PMMU0_PERIC_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_S2PC_PERIC_IPCLKPORT_PCLK,
	     "gout_peric_s2pc_peric_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_S2PC_PERIC_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_SLH_AXI_MI_LP_CSIS_PERIC_IPCLKPORT_I_CLK,
	     "gout_peric_slh_axi_mi_lp_csis_peric_ipclkport_i_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_SLH_AXI_MI_LP_CSIS_PERIC_IPCLKPORT_I_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_SLH_AXI_MI_P_PERIC_IPCLKPORT_I_CLK,
	     "gout_peric_slh_axi_mi_p_peric_ipclkport_i_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_SLH_AXI_MI_P_PERIC_IPCLKPORT_I_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_SLH_AXI_SI_D_PERIC_IPCLKPORT_I_CLK,
	     "gout_peric_slh_axi_si_d_peric_ipclkport_i_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_SLH_AXI_SI_D_PERIC_IPCLKPORT_I_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_SPC_PERIC_IPCLKPORT_PCLK,
	     "gout_peric_spc_peric_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_SPC_PERIC_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_SPDMA_PERIC_IPCLKPORT_ACLK_PDMA1,
	     "gout_peric_spdma_peric_ipclkport_aclk_pdma1",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_SPDMA_PERIC_IPCLKPORT_ACLK_PDMA1,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI00_I2C_IPCLKPORT_PCLK,
	     "gout_peric_usi00_i2c_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI00_I2C_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI01_I2C_IPCLKPORT_PCLK,
	     "gout_peric_usi01_i2c_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI01_I2C_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI01_USI_IPCLKPORT_PCLK,
	     "gout_peric_usi01_usi_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI01_USI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI02_I2C_IPCLKPORT_PCLK,
	     "gout_peric_usi02_i2c_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI02_I2C_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI02_USI_IPCLKPORT_PCLK,
	     "gout_peric_usi02_usi_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI02_USI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI03_I2C_IPCLKPORT_PCLK,
	     "gout_peric_usi03_i2c_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI03_I2C_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI03_USI_IPCLKPORT_PCLK,
	     "gout_peric_usi03_usi_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI03_USI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI04_I2C_IPCLKPORT_PCLK,
	     "gout_peric_usi04_i2c_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI04_I2C_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI04_USI_IPCLKPORT_PCLK,
	     "gout_peric_usi04_usi_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI04_USI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI05_I2C_IPCLKPORT_PCLK,
	     "gout_peric_usi05_i2c_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI05_I2C_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI09_USI_OIS_IPCLKPORT_PCLK,
	     "gout_peric_usi09_usi_ois_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI09_USI_OIS_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI10_USI_OIS_IPCLKPORT_PCLK,
	     "gout_peric_usi10_usi_ois_ipclkport_pclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_USI10_USI_OIS_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_VGEN_D_PDMA_IPCLKPORT_CLK,
	     "gout_peric_vgen_d_pdma_ipclkport_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_VGEN_D_PDMA_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_VGEN_D_SPDMA_IPCLKPORT_CLK,
	     "gout_peric_vgen_d_spdma_ipclkport_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_VGEN_D_SPDMA_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_VGEN_LITE_D_PERIC_IPCLKPORT_CLK,
	     "gout_peric_vgen_lite_d_peric_ipclkport_clk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_VGEN_LITE_D_PERIC_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_XIU_D0_PERIC_IPCLKPORT_ACLK,
	     "gout_peric_xiu_d0_peric_ipclkport_aclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_XIU_D0_PERIC_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_XIU_D1_PERIC_IPCLKPORT_ACLK,
	     "gout_peric_xiu_d1_peric_ipclkport_aclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_XIU_D1_PERIC_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_XIU_MMU_PERIC_IPCLKPORT_ACLK,
	     "gout_peric_xiu_mmu_peric_ipclkport_aclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_XIU_MMU_PERIC_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_XIU_P_PERIC_IPCLKPORT_ACLK,
	     "gout_peric_xiu_p_peric_ipclkport_aclk",
	     "dout_clkcmu_peric_nocp",
	     CLK_CON_GAT_BLK_PERIC_UID_XIU_P_PERIC_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_UART_DBG_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_uart_dbg_ipclkport_clk",
	     "dout_clkcmu_peric_uart_dbg",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_UART_DBG_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_UART_DBG_IPCLKPORT_IPCLK,
	     "gout_peric_uart_dbg_ipclkport_ipclk",
	     "dout_clkcmu_peric_uart_dbg",
	     CLK_CON_GAT_BLK_PERIC_UID_UART_DBG_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_USI00_USI_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_usi00_usi_ipclkport_clk",
	     "dout_clkcmu_peric_usi00_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI00_USI_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI00_USI_IPCLKPORT_IPCLK,
	     "gout_peric_usi00_usi_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi00_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_USI00_USI_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_USI01_USI_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_usi01_usi_ipclkport_clk",
	     "dout_clkcmu_peric_usi01_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI01_USI_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI01_USI_IPCLKPORT_IPCLK,
	     "gout_peric_usi01_usi_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi01_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_USI01_USI_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_USI02_USI_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_usi02_usi_ipclkport_clk",
	     "dout_clkcmu_peric_usi02_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI02_USI_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI02_USI_IPCLKPORT_IPCLK,
	     "gout_peric_usi02_usi_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi02_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_USI02_USI_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_USI03_USI_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_usi03_usi_ipclkport_clk",
	     "dout_clkcmu_peric_usi03_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI03_USI_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI03_USI_IPCLKPORT_IPCLK,
	     "gout_peric_usi03_usi_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi03_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_USI03_USI_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_USI04_USI_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_usi04_usi_ipclkport_clk",
	     "dout_clkcmu_peric_usi04_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI04_USI_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI04_USI_IPCLKPORT_IPCLK,
	     "gout_peric_usi04_usi_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi04_usi",
	     CLK_CON_GAT_BLK_PERIC_UID_USI04_USI_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_USI09_USI_OIS_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_usi09_usi_ois_ipclkport_clk",
	     "dout_clkcmu_peric_usi09_usi_ois",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI09_USI_OIS_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI09_USI_OIS_IPCLKPORT_IPCLK,
	     "gout_peric_usi09_usi_ois_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi09_usi_ois",
	     CLK_CON_GAT_BLK_PERIC_UID_USI09_USI_OIS_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_USI10_USI_OIS_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_usi10_usi_ois_ipclkport_clk",
	     "dout_clkcmu_peric_usi10_usi_ois",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI10_USI_OIS_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI10_USI_OIS_IPCLKPORT_IPCLK,
	     "gout_peric_usi10_usi_ois_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi10_usi_ois",
	     CLK_CON_GAT_BLK_PERIC_UID_USI10_USI_OIS_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_I3C00_OIS_IPCLKPORT_I_SCLK,
	     "gout_peric_i3c00_ois_ipclkport_i_sclk",
	     "dout_clkcmu_peric_usi_i2c",
	     CLK_CON_GAT_BLK_PERIC_UID_I3C00_OIS_IPCLKPORT_I_SCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_CLK_PERIC_USI_I2C_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_clk_peric_usi_i2c_ipclkport_clk",
	     "dout_clkcmu_peric_usi_i2c",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_CLK_PERIC_USI_I2C_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_RSTNSYNC_SR_CLK_PERIC_USI_I2C_IPCLKPORT_CLK,
	     "gout_peric_rstnsync_sr_clk_peric_usi_i2c_ipclkport_clk",
	     "dout_clkcmu_peric_usi_i2c",
	     CLK_CON_GAT_BLK_PERIC_UID_RSTNSYNC_SR_CLK_PERIC_USI_I2C_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI00_I2C_IPCLKPORT_IPCLK,
	     "gout_peric_usi00_i2c_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi_i2c",
	     CLK_CON_GAT_BLK_PERIC_UID_USI00_I2C_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI01_I2C_IPCLKPORT_IPCLK,
	     "gout_peric_usi01_i2c_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi_i2c",
	     CLK_CON_GAT_BLK_PERIC_UID_USI01_I2C_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI02_I2C_IPCLKPORT_IPCLK,
	     "gout_peric_usi02_i2c_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi_i2c",
	     CLK_CON_GAT_BLK_PERIC_UID_USI02_I2C_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI03_I2C_IPCLKPORT_IPCLK,
	     "gout_peric_usi03_i2c_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi_i2c",
	     CLK_CON_GAT_BLK_PERIC_UID_USI03_I2C_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI04_I2C_IPCLKPORT_IPCLK,
	     "gout_peric_usi04_i2c_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi_i2c",
	     CLK_CON_GAT_BLK_PERIC_UID_USI04_I2C_IPCLKPORT_IPCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIC_USI05_I2C_IPCLKPORT_IPCLK,
	     "gout_peric_usi05_i2c_ipclkport_ipclk",
	     "dout_clkcmu_peric_usi_i2c",
	     CLK_CON_GAT_BLK_PERIC_UID_USI05_I2C_IPCLKPORT_IPCLK,
	     21, 0, 0),
};

static const unsigned long dcrg_memclk_sysreg[] __initconst = {
	EXYNOS8855_DRCG_EN_OFFSET,
	EXYNOS8855_MEMCLK_OFFSET,
};

static const struct samsung_cmu_info peric_cmu_info __initconst = {
	.mux_clks		= peric_mux_clks,
	.nr_mux_clks		= ARRAY_SIZE(peric_mux_clks),
	.div_clks		= peric_div_clks,
	.nr_div_clks		= ARRAY_SIZE(peric_div_clks),
	.gate_clks		= peric_gate_clks,
	.nr_gate_clks		= ARRAY_SIZE(peric_gate_clks),
	.nr_clk_ids		= CLKS_NR_PERIC,
	.clk_regs		= peric_clk_regs,
	.nr_clk_regs		= ARRAY_SIZE(peric_clk_regs),
	.sysreg_clk_regs	= dcrg_memclk_sysreg,
	.nr_sysreg_clk_regs	= ARRAY_SIZE(dcrg_memclk_sysreg),
	.clk_name               = "bus",
	.auto_clock_gate	= true,
	.gate_dbg_offset	= EXYNOS8855_PERIC_GATE_DBG_OFFSET,
	.option_offset		= CLK_PERIC_CONTROLLER_OPTION0,
	.drcg_offset            = EXYNOS8855_DRCG_EN_OFFSET,
	.memclk_offset          = EXYNOS8855_MEMCLK_OFFSET,
};

/* ---- CMU_PERIS --------------------------------------------------------- */

/* Register Offset definitions for CMU_PERIS (0x10030000) */
#define PLL_CON0_MUX_CLKCMU_PERIS_NOC_USER	0x0600
#define PLL_CON1_MUX_CLKCMU_PERIS_NOC_USER	0x0604
#define PLL_CON0_MUX_CLK_PERIS_GIC_USER	0x0610
#define PLL_CON1_MUX_CLK_PERIS_GIC_USER	0x0614
#define CMU_PERIS_CONTROLLER_OPTION0_CMU_CTRL                  0x800
#define CLKOUT_CON_CMU_PERIS_CLKOUT0	0x0810
#define CLK_CON_MUX_CLK_PERIS_GIC	0x1000
#define CLK_CON_DIV_CLK_PERIS_NOCP	0x1800
#define CLK_CON_DIV_CLK_PERIS_OTP	0x1804
#define CLK_CON_GAT_BLK_PERIS_UID_GIC_IPCLKPORT_GICCLK	0x2004
#define CLK_CON_GAT_BLK_PERIS_UID_CMU_PERIS_IPCLKPORT_PCLK	0x201c
#define CLK_CON_GAT_BLK_PERIS_UID_D_TZPC_PERIS_IPCLKPORT_PCLK	0x2020
#define CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_SUB_IPCLKPORT_PCLK	0x2024
#define CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_TOP_IPCLKPORT_PCLK	0x2028
#define CLK_CON_GAT_BLK_PERIS_UID_PWM_IPCLKPORT_I_PCLK_S0	0x202c
#define CLK_CON_GAT_BLK_PERIS_UID_SPC_PERIS_IPCLKPORT_PCLK	0x203c
#define CLK_CON_GAT_BLK_PERIS_UID_SYSREG_PERIS_IPCLKPORT_PCLK	0x2040
#define CLK_CON_GAT_BLK_PERIS_UID_TMU_IPCLKPORT_PCLK	0x2044
#define CLK_CON_GAT_BLK_PERIS_UID_WDT0_IPCLKPORT_PCLK	0x2048
#define CLK_CON_GAT_BLK_PERIS_UID_WDT1_IPCLKPORT_PCLK	0x204c
#define CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_SUB_IPCLKPORT_I_OSCCLK	0x2050
#define CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_TOP_IPCLKPORT_I_OSCCLK	0x2054
#define DMYQCH_CON_DFTMUX_PERIS_QCH	0x3000
#define QCH_CON_GIC_QCH			0x3004
#define QCH_CON_CMU_PERIS_QCH		0x3020
#define QCH_CON_D_TZPC_PERIS_QCH	0x3024
#define QCH_CON_PWM_QCH			0x3028
#define QCH_CON_SPC_PERIS_QCH		0x3034
#define QCH_CON_SYSREG_PERIS_QCH	0x3038
#define QCH_CON_TMU_QCH			0x303c
#define QCH_CON_WDT0_QCH		0x3040
#define QCH_CON_WDT1_QCH		0x3044
#define QCH_CON_OTP_CON_SUB_QCH		0x3048
#define QCH_CON_OTP_CON_TOP_QCH		0x304c

static const unsigned long peris_clk_regs[] __initconst = {
	PLL_CON0_MUX_CLKCMU_PERIS_NOC_USER,
	PLL_CON1_MUX_CLKCMU_PERIS_NOC_USER,
	PLL_CON0_MUX_CLK_PERIS_GIC_USER,
	PLL_CON1_MUX_CLK_PERIS_GIC_USER,
	CMU_PERIS_CONTROLLER_OPTION0_CMU_CTRL,
	CLKOUT_CON_CMU_PERIS_CLKOUT0,
	CLK_CON_MUX_CLK_PERIS_GIC,
	CLK_CON_DIV_CLK_PERIS_NOCP,
	CLK_CON_DIV_CLK_PERIS_OTP,
	CLK_CON_GAT_BLK_PERIS_UID_GIC_IPCLKPORT_GICCLK,
	CLK_CON_GAT_BLK_PERIS_UID_CMU_PERIS_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIS_UID_D_TZPC_PERIS_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_SUB_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_TOP_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIS_UID_PWM_IPCLKPORT_I_PCLK_S0,
	CLK_CON_GAT_BLK_PERIS_UID_SPC_PERIS_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIS_UID_SYSREG_PERIS_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIS_UID_TMU_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIS_UID_WDT0_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIS_UID_WDT1_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_SUB_IPCLKPORT_I_OSCCLK,
	CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_TOP_IPCLKPORT_I_OSCCLK,
	DMYQCH_CON_DFTMUX_PERIS_QCH,
	DMYQCH_CON_DFTMUX_PERIS_QCH,
	QCH_CON_GIC_QCH,
	QCH_CON_CMU_PERIS_QCH,
	QCH_CON_D_TZPC_PERIS_QCH,
	QCH_CON_PWM_QCH,
	QCH_CON_SPC_PERIS_QCH,
	QCH_CON_SYSREG_PERIS_QCH,
	QCH_CON_TMU_QCH,
	QCH_CON_WDT0_QCH,
	QCH_CON_WDT1_QCH,
	QCH_CON_OTP_CON_SUB_QCH,
	QCH_CON_OTP_CON_TOP_QCH,
};

/* List of parent clocks for Muxes in CMU_PERIS */
PNAME(mout_clkcmu_peris_noc_user_p) = { "oscclk", "dout_clkcmu_peris_noc" };
PNAME(mout_clk_peris_gic_p) = { "oscclk", "mout_clkcmu_peris_gic_user" };
PNAME(mout_clkcmu_peris_gic_user_p) = { "oscclk", "dout_clkcmu_peris_gic" };

static const struct samsung_mux_clock peris_mux_clks[] __initconst = {
	MUX(CLK_MOUT_PERIS_NOC_USER, "mout_clkcmu_peris_noc_user",
	    mout_clkcmu_peris_noc_user_p, PLL_CON0_MUX_CLKCMU_PERIS_NOC_USER, 4, 1),
	MUX(CLK_MOUT_PERIS_GIC, "mout_clk_peris_gic",
	    mout_clk_peris_gic_p, CLK_CON_MUX_CLK_PERIS_GIC, 0, 1),
	MUX(CLK_MOUT_PERIS_GIC_USER, "mout_clkcmu_peris_gic_user",
	    mout_clkcmu_peris_gic_user_p, PLL_CON0_MUX_CLK_PERIS_GIC_USER, 4, 1),
};

static const struct samsung_div_clock peris_div_clks[] __initconst = {
	DIV(CLK_DOUT_PERIS_NOCP, "dout_clkcmu_peris_nocp",
	    "mout_clkcmu_peris_noc_user", CLK_CON_DIV_CLK_PERIS_NOCP,
	    0, 4),
	DIV(CLK_DOUT_PERIS_OTP, "dout_clkcmu_peris_otp",
	    "oscclk", CLK_CON_DIV_CLK_PERIS_OTP,
	    0, 4),
};

static const struct samsung_gate_clock peris_gate_clks[] __initconst = {
	GATE(CLK_GOUT_PERIS_CMU_PERIS_PCLK, "gout_peris_cmu_peris_pclk",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_CMU_PERIS_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_SYSREG_PERIS_PCLK, "gout_peris_sysreg_peris_pclk",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_SYSREG_PERIS_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_WDT0_PERIS_PCLK, "gout_peris_wdt0_peris_pclk",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_WDT0_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_WDT1_PERIS_PCLK, "gout_peris_wdt1_peris_pclk",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_WDT1_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_GIC_IPCLKPORT_GICCLK, "gout_peris_gic_ipclkport_gicclk",
	     "mout_clk_peris_gic",
	     CLK_CON_GAT_BLK_PERIS_UID_GIC_IPCLKPORT_GICCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_D_TZPC_PERIS_IPCLKPORT_PCLK,
	     "gout_peris_d_tzpc_peris_ipclkport_pclk",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_D_TZPC_PERIS_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_OTP_CON_SUB_IPCLKPORT_PCLK,
	     "gout_peris_otp_con_sub_ipclkport_pclk",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_SUB_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_OTP_CON_TOP_IPCLKPORT_PCLK,
	     "gout_peris_otp_con_top_ipclkport_pclk",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_OTP_CON_TOP_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_PWM_IPCLKPORT_I_PCLK_S0,
	     "gout_peris_pwm_ipclkport_i_pclk_s0",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_PWM_IPCLKPORT_I_PCLK_S0,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_SPC_PERIS_IPCLKPORT_PCLK,
	     "gout_peris_spc_peris_ipclkport_pclk",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_SPC_PERIS_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_PERIS_TMU_IPCLKPORT_PCLK, "gout_peris_tmu_ipclkport_pclk",
	     "dout_clkcmu_peris_nocp",
	     CLK_CON_GAT_BLK_PERIS_UID_TMU_IPCLKPORT_PCLK,
	     21, 0, 0),
};

static const unsigned long dcrg_sysreg[] __initconst = {
	EXYNOS8855_DRCG_EN_OFFSET,
};

static const struct samsung_cmu_info peris_cmu_info __initconst = {
	.mux_clks               = peris_mux_clks,
	.nr_mux_clks            = ARRAY_SIZE(peris_mux_clks),
	.div_clks               = peris_div_clks,
	.nr_div_clks            = ARRAY_SIZE(peris_div_clks),
	.gate_clks              = peris_gate_clks,
	.nr_gate_clks           = ARRAY_SIZE(peris_gate_clks),
	.nr_clk_ids             = CLKS_NR_PERIS,
	.clk_regs               = peris_clk_regs,
	.nr_clk_regs            = ARRAY_SIZE(peris_clk_regs),
	.sysreg_clk_regs	= dcrg_sysreg,
	.nr_sysreg_clk_regs	= ARRAY_SIZE(dcrg_sysreg),
	.clk_name               = "bus",
	.auto_clock_gate        = true,
	.gate_dbg_offset        = EXYNOS8855_PERIS_GATE_DBG_OFFSET,
	.option_offset          = CMU_PERIS_CONTROLLER_OPTION0_CMU_CTRL,
	.drcg_offset            = EXYNOS8855_DRCG_EN_OFFSET,
};

/* ---- CMU_HSI --------------------------------------------------------- */

/* Register Offset definitions for CMU_HSI (0x17000000) */
#define PLL_CON0_MUX_CLKCMU_HSI_NOC_USER	0x0600
#define PLL_CON1_MUX_CLKCMU_HSI_NOC_USER	0x0604
#define PLL_CON0_MUX_CLKCMU_HSI_UFS_EMBD_USER	0x0610
#define PLL_CON1_MUX_CLKCMU_HSI_UFS_EMBD_USER	0x0614
#define CMU_HSI_CONTROLLER_OPTION0_CMU_CTRL	0x0800
#define CLKOUT_CON_CMU_HSI_CLKOUT0		0x0810
#define CLK_CON_GAT_BLK_HSI_UID_CMU_HSI_IPCLKPORT_PCLK		0x2000
#define CLK_CON_GAT_BLK_HSI_UID_D_TZPC_HSI_IPCLKPORT_PCLK	0x2004
#define CLK_CON_GAT_BLK_HSI_UID_ECU_HSI_IPCLKPORT_PCLK		0x2008
#define CLK_CON_GAT_BLK_HSI_UID_GPIO_HSI_UFS_IPCLKPORT_PCLK	0x200c
#define CLK_CON_GAT_BLK_HSI_UID_PPMU_D_HSI_IPCLKPORT_ACLK	0x2014
#define CLK_CON_GAT_BLK_HSI_UID_PPMU_D_HSI_IPCLKPORT_PCLK	0x2018
#define CLK_CON_GAT_BLK_HSI_UID_S2MPU_S0_HSI_IPCLKPORT_CLK	0x2024
#define CLK_CON_GAT_BLK_HSI_UID_S2MPU_S0_PMMU0_HSI_IPCLKPORT_CLK	0x2028
#define CLK_CON_GAT_BLK_HSI_UID_S2PC_HSI_IPCLKPORT_PCLK		0x202c
#define CLK_CON_GAT_BLK_HSI_UID_SPC_HSI_IPCLKPORT_PCLK		0x2034
#define CLK_CON_GAT_BLK_HSI_UID_SYSREG_HSI_IPCLKPORT_PCLK	0x2038
#define CLK_CON_GAT_BLK_HSI_UID_UFS_EMBD_IPCLKPORT_I_ACLK	0x203c
#define CLK_CON_GAT_BLK_HSI_UID_UFS_EMBD_IPCLKPORT_I_FMP_CLK	0x2040
#define CLK_CON_GAT_BLK_HSI_UID_UFS_EMBD_IPCLKPORT_I_CLK_UNIPRO	0x2058
#define QCH_CON_CMU_HSI_QCH		0x3000
#define QCH_CON_D_TZPC_HSI_QCH		0x3004
#define QCH_CON_ECU_HSI_QCH		0x3008
#define QCH_CON_GPIO_HSI_UFS_QCH	0x300c
#define QCH_CON_PPMU_D_HSI_QCH		0x3018
#define QCH_CON_S2MPU_S0_HSI_QCH_S0	0x3020
#define QCH_CON_S2MPU_S0_PMMU0_HSI_QCH_S0	0x3024
#define QCH_CON_S2PC_HSI_QCH		0x3028
#define QCH_CON_SPC_HSI_QCH		0x3034
#define QCH_CON_SYSREG_HSI_QCH		0x3038
#define QCH_CON_UFS_EMBD_QCH		0x3040
#define QCH_CON_UFS_EMBD_QCH_FMP	0x3044
#define QCH_CON_UFS_EMBD_QCH_FPC	0x3050
#define QCH_CON_UFS_EMBD_QCH_PCS	0x3054

static const unsigned long hsi_clk_regs[] __initconst = {
	PLL_CON0_MUX_CLKCMU_HSI_NOC_USER,
	PLL_CON1_MUX_CLKCMU_HSI_NOC_USER,
	PLL_CON0_MUX_CLKCMU_HSI_UFS_EMBD_USER,
	PLL_CON1_MUX_CLKCMU_HSI_UFS_EMBD_USER,
	CMU_HSI_CONTROLLER_OPTION0_CMU_CTRL,
	CLKOUT_CON_CMU_HSI_CLKOUT0,
	CLK_CON_GAT_BLK_HSI_UID_CMU_HSI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_HSI_UID_D_TZPC_HSI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_HSI_UID_ECU_HSI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_HSI_UID_GPIO_HSI_UFS_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_HSI_UID_PPMU_D_HSI_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_HSI_UID_PPMU_D_HSI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_HSI_UID_S2MPU_S0_HSI_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_HSI_UID_S2MPU_S0_PMMU0_HSI_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_HSI_UID_S2PC_HSI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_HSI_UID_SPC_HSI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_HSI_UID_SYSREG_HSI_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_HSI_UID_UFS_EMBD_IPCLKPORT_I_ACLK,
	CLK_CON_GAT_BLK_HSI_UID_UFS_EMBD_IPCLKPORT_I_FMP_CLK,
	CLK_CON_GAT_BLK_HSI_UID_UFS_EMBD_IPCLKPORT_I_CLK_UNIPRO,
	QCH_CON_CMU_HSI_QCH,
	QCH_CON_D_TZPC_HSI_QCH,
	QCH_CON_ECU_HSI_QCH,
	QCH_CON_GPIO_HSI_UFS_QCH,
	QCH_CON_PPMU_D_HSI_QCH,
	QCH_CON_S2MPU_S0_HSI_QCH_S0,
	QCH_CON_S2MPU_S0_PMMU0_HSI_QCH_S0,
	QCH_CON_S2PC_HSI_QCH,
	QCH_CON_SPC_HSI_QCH,
	QCH_CON_SYSREG_HSI_QCH,
	QCH_CON_UFS_EMBD_QCH,
	QCH_CON_UFS_EMBD_QCH_FMP,
	QCH_CON_UFS_EMBD_QCH_FPC,
	QCH_CON_UFS_EMBD_QCH_PCS,
};

/* List of parent clocks for Muxes in CMU_HSI */
PNAME(mout_clkcmu_hsi_noc_user_p) = { "oscclk", "dout_clkcmu_hsi_noc" };
PNAME(mout_clkcmu_hsi_ufs_embd_user_p) = { "oscclk", "dout_clkcmu_hsi_ufs_embd" };

static const struct samsung_mux_clock hsi_mux_clks[] __initconst = {
	MUX(CLK_MOUT_HSI_NOC_USER, "mout_clkcmu_hsi_noc_user",
	    mout_clkcmu_hsi_noc_user_p, PLL_CON0_MUX_CLKCMU_HSI_NOC_USER, 4, 1),
	MUX(CLK_MOUT_HSI_UFS_EMBD_USER, "mout_clkcmu_hsi_ufs_embd_user",
	    mout_clkcmu_hsi_ufs_embd_user_p, PLL_CON0_MUX_CLKCMU_HSI_UFS_EMBD_USER, 4, 1),
};

static const struct samsung_gate_clock hsi_gate_clks[] __initconst = {
	GATE(CLK_GOUT_HSI_CMU_HSI_PCLK, "gout_hsi_cmu_hsi_pclk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_CMU_HSI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_SYSREG_HSI_PCLK, "gout_hsi_sysreg_hsi_pclk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_SYSREG_HSI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_UFS_EMBD_ACLK_HSI, "gout_ufs_embd_aclk_hsi",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_UFS_EMBD_IPCLKPORT_I_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_D_TZPC_HSI_IPCLKPORT_PCLK,
	     "gout_hsi_d_tzpc_hsi_ipclkport_pclk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_D_TZPC_HSI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_ECU_HSI_IPCLKPORT_PCLK, "gout_hsi_ecu_hsi_ipclkport_pclk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_ECU_HSI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_GPIO_HSI_UFS_IPCLKPORT_PCLK,
	     "gout_hsi_gpio_hsi_ufs_ipclkport_pclk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_GPIO_HSI_UFS_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_PPMU_D_HSI_IPCLKPORT_ACLK,
	     "gout_hsi_ppmu_d_hsi_ipclkport_aclk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_PPMU_D_HSI_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_PPMU_D_HSI_IPCLKPORT_PCLK,
	     "gout_hsi_ppmu_d_hsi_ipclkport_pclk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_PPMU_D_HSI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_S2MPU_S0_HSI_IPCLKPORT_CLK,
	     "gout_hsi_s2mpu_s0_hsi_ipclkport_clk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_S2MPU_S0_HSI_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_S2MPU_S0_PMMU0_HSI_IPCLKPORT_CLK,
	     "gout_hsi_s2mpu_s0_pmmu0_hsi_ipclkport_clk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_S2MPU_S0_PMMU0_HSI_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_S2PC_HSI_IPCLKPORT_PCLK, "gout_hsi_s2pc_hsi_ipclkport_pclk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_S2PC_HSI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_SPC_HSI_IPCLKPORT_PCLK, "gout_hsi_spc_hsi_ipclkport_pclk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_SPC_HSI_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_UFS_EMBD_IPCLKPORT_I_FMP_CLK,
	     "gout_hsi_ufs_embd_ipclkport_i_fmp_clk",
	     "mout_clkcmu_hsi_noc_user",
	     CLK_CON_GAT_BLK_HSI_UID_UFS_EMBD_IPCLKPORT_I_FMP_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_HSI_UFS_EMBD_UNIPRO_HSI, "gout_ufs_embd_unipro_hsi",
	     "mout_clkcmu_hsi_ufs_embd_user",
	     CLK_CON_GAT_BLK_HSI_UID_UFS_EMBD_IPCLKPORT_I_CLK_UNIPRO,
	     21, 0, 0),
};

static const struct samsung_cmu_info hsi_cmu_info __initconst = {
	.mux_clks               = hsi_mux_clks,
	.nr_mux_clks            = ARRAY_SIZE(hsi_mux_clks),
	.gate_clks              = hsi_gate_clks,
	.nr_gate_clks           = ARRAY_SIZE(hsi_gate_clks),
	.nr_clk_ids             = CLKS_NR_HSI,
	.clk_regs               = hsi_clk_regs,
	.nr_clk_regs            = ARRAY_SIZE(hsi_clk_regs),
	.sysreg_clk_regs	= dcrg_memclk_sysreg,
	.nr_sysreg_clk_regs	= ARRAY_SIZE(dcrg_memclk_sysreg),
	.clk_name               = "bus",
	.auto_clock_gate        = true,
	.gate_dbg_offset        = EXYNOS8855_HSI_GATE_DBG_OFFSET,
	.option_offset          = CMU_HSI_CONTROLLER_OPTION0_CMU_CTRL,
	.drcg_offset            = EXYNOS8855_DRCG_EN_OFFSET,
	.memclk_offset          = EXYNOS8855_MEMCLK_OFFSET,
};

/* ---- CMU_USB --------------------------------------------------------- */

/* Register Offset definitions for CMU_USB (0x13000000) */

#define PLL_CON0_MUX_CLKCMU_USB_NOC_USER	0x0600
#define PLL_CON1_MUX_CLKCMU_USB_NOC_USER	0x0604
#define PLL_CON0_MUX_CLKCMU_USB_USB20DRD_USER	0x0610
#define PLL_CON1_MUX_CLKCMU_USB_USB20DRD_USER	0x0614
#define CMU_USB_CONTROLLER_OPTION0_CMU_CTRL	0x0800
#define CLKOUT_CON_CMU_USB_CLKOUT0		0x0810
#define CLK_CON_MUX_CLK_USB_USB20DRD		0x1000
#define CLK_CON_DIV_CLK_USB_NOC_DIV3		0x1800
#define CLK_CON_GAT_BLK_USB_UID_CMU_USB_IPCLKPORT_PCLK		0x2000
#define CLK_CON_GAT_BLK_USB_UID_D_TZPC_USB_IPCLKPORT_PCLK	0x2004
#define CLK_CON_GAT_BLK_USB_UID_PPMU_D_USB_IPCLKPORT_ACLK	0x200c
#define CLK_CON_GAT_BLK_USB_UID_PPMU_D_USB_IPCLKPORT_PCLK	0x2010
#define CLK_CON_GAT_BLK_USB_UID_S2MPU_S0_PMMU0_USB_IPCLKPORT_CLK	0x201c
#define CLK_CON_GAT_BLK_USB_UID_S2MPU_S0_USB_IPCLKPORT_CLK	0x2020
#define CLK_CON_GAT_BLK_USB_UID_S2PC_USB_IPCLKPORT_PCLK		0x2024
#define CLK_CON_GAT_BLK_USB_UID_SPC_USB_IPCLKPORT_PCLK		0x202c
#define CLK_CON_GAT_BLK_USB_UID_SYSREG_USB_IPCLKPORT_PCLK	0x2030
#define CLK_CON_GAT_BLK_USB_UID_URAM_IPCLKPORT_ACLK		0x2034
#define CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_EUSB_CTRL_PCLK	0x2038
#define CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_USBLINK_ACLK	0x203c
#define CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_USBSUBCTL_APB_PCLK	0x2040
#define CLK_CON_GAT_BLK_USB_UID_AS_APB_EUSBPHY_USB_IPCLKPORT_PCLKM	0x2050
#define CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_EUSB_APB_CLK	0x2058
#define CLK_CON_GAT_BLK_USB_UID_BLK_USB_FRC_OTP_DESERIAL_IPCLKPORT_I_CLK	0x205c
#define CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_USB20DRD_REF_CLK_40	0x2060
#define QCH_CON_CMU_USB_QCH		0x3000
#define QCH_CON_D_TZPC_USB_QCH		0x3004
#define QCH_CON_PPMU_D_USB_QCH		0x3010
#define QCH_CON_S2MPU_S0_PMMU0_USB_QCH_S0	0x3014
#define QCH_CON_S2MPU_S0_USB_QCH_S0		0x301c
#define QCH_CON_S2PC_USB_QCH		0x3020
#define QCH_CON_SPC_USB_QCH		0x302c
#define QCH_CON_SYSREG_USB_QCH		0x3030
#define QCH_CON_USB20DRD_TOP_QCH_S_EUSBCTL	0x303c
#define QCH_CON_USB20DRD_TOP_QCH_S_SUBCTRL	0x3040
#define QCH_CON_USB20DRD_TOP_QCH_S_EUSBPHY	0x3048
#define QCH_CON_USB20DRD_TOP_QCH_S_LINK		0x304c

static const unsigned long usb_clk_regs[] __initconst = {
	PLL_CON0_MUX_CLKCMU_USB_NOC_USER,
	PLL_CON1_MUX_CLKCMU_USB_NOC_USER,
	PLL_CON0_MUX_CLKCMU_USB_USB20DRD_USER,
	PLL_CON1_MUX_CLKCMU_USB_USB20DRD_USER,
	CMU_USB_CONTROLLER_OPTION0_CMU_CTRL,
	CLKOUT_CON_CMU_USB_CLKOUT0,
	CLK_CON_MUX_CLK_USB_USB20DRD,
	CLK_CON_DIV_CLK_USB_NOC_DIV3,
	CLK_CON_GAT_BLK_USB_UID_CMU_USB_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_USB_UID_D_TZPC_USB_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_USB_UID_PPMU_D_USB_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_USB_UID_PPMU_D_USB_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_USB_UID_S2MPU_S0_PMMU0_USB_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_USB_UID_S2MPU_S0_USB_IPCLKPORT_CLK,
	CLK_CON_GAT_BLK_USB_UID_S2PC_USB_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_USB_UID_SPC_USB_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_USB_UID_SYSREG_USB_IPCLKPORT_PCLK,
	CLK_CON_GAT_BLK_USB_UID_URAM_IPCLKPORT_ACLK,
	CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_EUSB_CTRL_PCLK,
	CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_USBLINK_ACLK,
	CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_USBSUBCTL_APB_PCLK,
	CLK_CON_GAT_BLK_USB_UID_AS_APB_EUSBPHY_USB_IPCLKPORT_PCLKM,
	CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_EUSB_APB_CLK,
	CLK_CON_GAT_BLK_USB_UID_BLK_USB_FRC_OTP_DESERIAL_IPCLKPORT_I_CLK,
	CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_USB20DRD_REF_CLK_40,
	QCH_CON_CMU_USB_QCH,
	QCH_CON_D_TZPC_USB_QCH,
	QCH_CON_PPMU_D_USB_QCH,
	QCH_CON_S2MPU_S0_PMMU0_USB_QCH_S0,
	QCH_CON_S2MPU_S0_USB_QCH_S0,
	QCH_CON_S2PC_USB_QCH,
	QCH_CON_SPC_USB_QCH,
	QCH_CON_SYSREG_USB_QCH,
	QCH_CON_USB20DRD_TOP_QCH_S_EUSBCTL,
	QCH_CON_USB20DRD_TOP_QCH_S_SUBCTRL,
	QCH_CON_USB20DRD_TOP_QCH_S_EUSBPHY,
	QCH_CON_USB20DRD_TOP_QCH_S_LINK,
};

/* List of parent clocks for Muxes in CMU_USB */
PNAME(mout_clkcmu_usb_noc_user_p) = { "oscclk", "dout_clkcmu_usb_noc" };
PNAME(mout_clkcmu_usb_usb20drd_user_p) = { "oscclk", "dout_clkcmu_usb_usb20drd" };
PNAME(mout_clk_usb_usb20drd_p) = { "oscclk_usb_link", "mout_clkcmu_usb_usb20drd_user" };

static const struct samsung_mux_clock usb_mux_clks[] __initconst = {
	MUX(CLK_MOUT_USB_NOC_USER, "mout_clkcmu_usb_noc_user",
	    mout_clkcmu_usb_noc_user_p, PLL_CON0_MUX_CLKCMU_USB_NOC_USER, 4, 1),
	MUX(CLK_MOUT_USB_USB20DRD_USER, "mout_clkcmu_usb_usb20drd_user",
	    mout_clkcmu_usb_usb20drd_user_p, PLL_CON0_MUX_CLKCMU_USB_USB20DRD_USER, 4, 1),
	MUX(CLK_MOUT_USB_USB20DRD, "mout_clk_usb_usb20drd",
	    mout_clk_usb_usb20drd_p, CLK_CON_MUX_CLK_USB_USB20DRD, 0, 1),
};

static const struct samsung_div_clock usb_div_clks[] __initconst = {
	DIV(CLK_DOUT_USB_NOC_DIV3, "dout_clkcmu_usb_noc_div3",
	    "mout_clkcmu_usb_noc_user", CLK_CON_DIV_CLK_USB_NOC_DIV3,
	    0, 4),
};

static const struct samsung_gate_clock usb_gate_clks[] __initconst = {
	GATE(CLK_GOUT_USB_CMU_USB_PCLK, "gout_usb_cmu_usb_pclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_CMU_USB_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_SYSREG_USB_PCLK, "gout_usb_sysreg_usb_pclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_SYSREG_USB_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_D_TZPC_USB_IPCLKPORT_PCLK,
	     "gout_usb_d_tzpc_usb_ipclkport_pclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_D_TZPC_USB_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_PPMU_D_USB_IPCLKPORT_ACLK,
	     "gout_usb_ppmu_d_usb_ipclkport_aclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_PPMU_D_USB_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_PPMU_D_USB_IPCLKPORT_PCLK,
	     "gout_usb_ppmu_d_usb_ipclkport_pclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_PPMU_D_USB_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_S2MPU_S0_PMMU0_USB_IPCLKPORT_CLK,
	     "gout_usb_s2mpu_s0_pmmu0_usb_ipclkport_clk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_S2MPU_S0_PMMU0_USB_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_S2MPU_S0_USB_IPCLKPORT_CLK,
	     "gout_usb_s2mpu_s0_usb_ipclkport_clk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_S2MPU_S0_USB_IPCLKPORT_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_S2PC_USB_IPCLKPORT_PCLK, "gout_usb_s2pc_usb_ipclkport_pclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_S2PC_USB_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_SPC_USB_IPCLKPORT_PCLK, "gout_usb_spc_usb_ipclkport_pclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_SPC_USB_IPCLKPORT_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_URAM_IPCLKPORT_ACLK, "gout_usb_uram_ipclkport_aclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_URAM_IPCLKPORT_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_USB20DRD_TOP_IPCLKPORT_I_EUSB_CTRL_PCLK,
	     "gout_usb_usb20drd_top_ipclkport_i_eusb_ctrl_pclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_EUSB_CTRL_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_USB20DRD_TOP_IPCLKPORT_I_USBLINK_ACLK,
	     "gout_usb_usb20drd_top_ipclkport_i_usblink_aclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_USBLINK_ACLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_USB20DRD_TOP_IPCLKPORT_I_USBSUBCTL_APB_PCLK,
	     "gout_usb_usb20drd_top_ipclkport_i_usbsubctl_apb_pclk",
	     "mout_clkcmu_usb_noc_user",
	     CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_USBSUBCTL_APB_PCLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_AS_APB_EUSBPHY_USB_IPCLKPORT_PCLKM,
	     "gout_usb_as_apb_eusbphy_usb_ipclkport_pclkm",
	     "dout_clkcmu_usb_noc_div3",
	     CLK_CON_GAT_BLK_USB_UID_AS_APB_EUSBPHY_USB_IPCLKPORT_PCLKM,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_USB20DRD_TOP_IPCLKPORT_I_EUSB_APB_CLK,
	     "gout_usb_usb20drd_top_ipclkport_i_eusb_apb_clk",
	     "dout_clkcmu_usb_noc_div3",
	     CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_EUSB_APB_CLK,
	     21, 0, 0),
	GATE(CLK_GOUT_USB_USB20DRD_TOP_IPCLKPORT_I_USB20DRD_REF_CLK_40,
	     "gout_usb_usb20drd_top_ipclkport_i_usb20drd_ref_clk_40",
	     "mout_clk_usb_usb20drd",
	     CLK_CON_GAT_BLK_USB_UID_USB20DRD_TOP_IPCLKPORT_I_USB20DRD_REF_CLK_40,
	     21, 0, 0),
};

static const struct samsung_cmu_info usb_cmu_info __initconst = {
	.mux_clks               = usb_mux_clks,
	.nr_mux_clks            = ARRAY_SIZE(usb_mux_clks),
	.div_clks               = usb_div_clks,
	.nr_div_clks            = ARRAY_SIZE(usb_div_clks),
	.gate_clks              = usb_gate_clks,
	.nr_gate_clks           = ARRAY_SIZE(usb_gate_clks),
	.nr_clk_ids             = CLKS_NR_USB,
	.clk_regs               = usb_clk_regs,
	.nr_clk_regs            = ARRAY_SIZE(usb_clk_regs),
	.sysreg_clk_regs	= dcrg_memclk_sysreg,
	.nr_sysreg_clk_regs	= ARRAY_SIZE(dcrg_memclk_sysreg),
	.clk_name               = "bus",
	.auto_clock_gate        = true,
	.gate_dbg_offset        = EXYNOS8855_USB_GATE_DBG_OFFSET,
	.option_offset          = CMU_USB_CONTROLLER_OPTION0_CMU_CTRL,
	.drcg_offset            = EXYNOS8855_DRCG_EN_OFFSET,
	.memclk_offset          = EXYNOS8855_MEMCLK_OFFSET,
};

static int __init exynos8855_cmu_probe(struct platform_device *pdev)
{
	const struct samsung_cmu_info *info;
	struct device *dev = &pdev->dev;

	info = of_device_get_match_data(dev);
	exynos_arm64_register_cmu(dev, dev->of_node, info);

	return 0;
}

static const struct of_device_id exynos8855_cmu_of_match[] = {
	{
		.compatible = "samsung,exynos8855-cmu-hsi",
		.data = &hsi_cmu_info,
	}, {
		.compatible = "samsung,exynos8855-cmu-peric",
		.data = &peric_cmu_info
	}, {
		.compatible = "samsung,exynos8855-cmu-peris",
		.data = &peris_cmu_info,
	}, {
		.compatible = "samsung,exynos8855-cmu-top",
		.data = &top_cmu_info,
	}, {
		.compatible = "samsung,exynos8855-cmu-usb",
		.data = &usb_cmu_info,
	},
	{ }
};

static struct platform_driver exynos8855_cmu_driver __refdata = {
	.driver = {
		.name = "exynos8855-cmu",
		.of_match_table = exynos8855_cmu_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = exynos8855_cmu_probe,
};

static int __init exynos8855_cmu_init(void)
{
	return platform_driver_register(&exynos8855_cmu_driver);
}
core_initcall(exynos8855_cmu_init);
