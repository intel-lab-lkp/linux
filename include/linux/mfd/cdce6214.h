/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Register definitions for the TI CDCE6214 clock generator
 *
 * Copyright (c) 2023 Alvin Šipraga <alsi@bang-olufsen.dk>
 * Copyright (c) 2025 Sascha Hauer <s.hauer@pengutronix.de>
 */

#ifndef __LINUX_MFD_CDCE6214_H
#define __LINUX_MFD_CDCE6214_H

#include <linux/bits.h>

#define R0	0
#define RO_I2C_A0			BIT(15)
#define RO_PDN_INPUT_SEL		BIT(14)
#define RO_GPIO4_DIR_SEL		BIT(13)
#define RO_GPIO1_DIR_SEL		BIT(12)
#define RO_ZDM_CLOCKSEL			BIT(10)
#define RO_ZDM_EN			BIT(8)
#define RO_SYNC				BIT(5)
#define RO_RECAL			BIT(4)
#define RO_RESETN_SOFT			BIT(3)
#define RO_SWRST			BIT(2)
#define RO_POWERDOWN			BIT(1)
#define RO_MODE				BIT(0)

#define R1	1
#define R1_GPIO4_INPUT_SEL		GENMASK(15, 12)
#define R1_GPIO3_INPUT_SEL		GENMASK(11, 8)
#define R1_GPIO2_INPUT_SEL		GENMASK(7, 4)
#define R1_GPIO1_INPUT_SEL		GENMASK(3, 0)

#define R2	2
#define R2_GPIO4_OUTPUT_SEL		GENMASK(9, 6)
#define R2_GPIO1_OUTPUT_SEL		GENMASK(5, 2)
#define R2_REFSEL_SW			GENMASK(1, 0)
#define R2_REFSEL_SW_SECREF		2
#define R2_REFSEL_SW_PRIREF		3

#define R3	3
#define R3_DISABLE_CRC			BIT(13)
#define R3_UPDATE_CRC			BIT(12)
#define R3_NVMCOMMIT			BIT(11)
#define R3_REGCOMMIT			BIT(10)
#define R3_REGCOMMIT_PAGE		BIT(9)
#define R3_FREQ_DEC_REG			BIT(6)
#define R3_FREQ_INC_REG			BIT(5)
#define R3_FREQ_INC_DEC_REG_MODE	BIT(4)
#define R3_FREQ_INC_DEC_EN		BIT(3)

#define R4	4
#define R4_CH4_PD			BIT(7)
#define R4_CH3_PD			BIT(6)
#define R4_CH2_PD			BIT(5)
#define R4_CH1_PD			BIT(4)
#define R4_POST_EE_DLY			GENMASK(3, 0)

#define R5	5
#define R5_PLL_VCOBUFF_LDO_PD		BIT(8)
#define R5_PLL_VCO_LDO_PD		BIT(7)
#define R5_PLL_VCO_BUFF_PD		BIT(6)
#define R5_PLL_CP_LDO_PD		BIT(5)
#define R5_PLL_LOCKDET_PD		BIT(4)
#define R5_PLL_PSB_PD			BIT(3)
#define R5_PLL_PSA_PD			BIT(2)
#define R5_PLL_PFD_PD			BIT(1)

#define R7	7
#define R7_NVMCRCERR			BIT(5)
#define R7_LOCK_DET_S			BIT(1)
#define R7_LOCK_DET			BIT(0)

#define R9	9
#define R9_NVMLCRC			GENMASK(15, 0)

#define R10	10
#define R10_NVMSCRC			GENMASK(15, 0)

#define R11	11
#define R11_NVM_RD_ADDR			GENMASK(5, 0)

#define R12	12
#define R12_NVM_RD_DATA			GENMASK(15, 0)

#define R13	13
#define R13_NVM_WR_ADDR			GENMASK(5, 0)

#define R14	14
#define R14_NVM_WR_DATA			GENMASK(15, 0)

#define R15	15
#define R15_EE_LOCK			GENMASK(15, 12)
#define R15_CAL_MUTE			BIT(5)

#define R24	24
#define R24_IP_PRIREF_BUF_SEL		BIT(15)
#define R24_IP_XO_CLOAD			GENMASK(12, 8)
#define R24_IP_BIAS_SEL_XO		GENMASK(5, 2)
#define R24_IP_SECREF_BUF_SEL		GENMASK(1, 0)
#define R24_IP_SECREF_BUF_SEL_XTAL	0
#define R24_IP_SECREF_BUF_SEL_LVCMOS	1
#define R24_IP_SECREF_BUF_SEL_DIFF	2

#define R25	25
#define R25_IP_REF_TO_OUT4_EN		BIT(14)
#define R25_IP_REF_TO_OUT3_EN		BIT(13)
#define R25_IP_REF_TO_OUT2_EN		BIT(12)
#define R25_IP_REF_TO_OUT1_EN		BIT(11)
#define R25_IP_BYP_OUT0_EN		BIT(10)
#define R25_REF_CH_MUX			BIT(9)
#define R25_IP_RDIV			GENMASK(7, 0)

#define R27	27
#define R27_MASH_ORDER			GENMASK(1, 0)

#define R30	30
#define R30_PLL_NDIV			GENMASK(14, 0)

#define R31	31
#define R31_PLL_NUM_15_0		GENMASK(15, 0)

#define R32	32
#define R32_PLL_NUM_23_16		GENMASK(7, 0)

#define R33	33
#define R33_PLL_DEN_15_0		GENMASK(15, 0)

#define R34	34
#define R34_PLL_DEN_23_16		GENMASK(7, 0)

#define R41	41
#define R41_SSC_EN			BIT(15)

#define R42	42
#define R42_SSC_TYPE			BIT(5)
#define R42_SSC_SEL			GENMASK(3, 1)

#define R43	43
#define R43_FREQ_INC_DEC_DELTA		GENMASK(15, 0)

#define R47	47
#define R47_PLL_CP_DN			GENMASK(12, 7)
#define R47_PLL_PSB			GENMASK(6, 5)
#define R47_PLL_PSA			GENMASK(4, 3)

#define R48	48
#define R48_PLL_LF_RES			GENMASK(14, 11)
#define R48_PLL_CP_UP			GENMASK(5, 0)

#define R49	49
#define R49_PLL_LF_ZCAP			GENMASK(4, 0)

#define R50	50
#define R50_PLL_LOCKDET_WINDOW		GENMASK(10, 8)

#define R51	51
#define R51_PLL_PFD_DLY_EN		BIT(10)
#define R51_PLL_PFD_CTRL		BIT(6)

#define R52	52
#define R52_PLL_NCTRL_EN		BIT(6)
#define R52_PLL_CP_EN			BIT(3)

#define R55	55
#define R55_PLL_LF_3_PCTRIM		GENMASK(9, 8)
#define R55_PLL_LF_3_PRTRIM		GENMASK(7, 6)

#define R56	56
#define R56_CH1_MUX			GENMASK(15, 14)
#define R56_CH1_DIV			GENMASK(13, 0)

#define R57	57
#define R57_CH1_LPHCSL_EN		BIT(14)
#define R57_CH1_1P8VDET			BIT(12)
#define R57_CH1_GLITCHLESS_EN		BIT(9)
#define R57_CH1_SYNC_DELAY		GENMASK(8, 4)
#define R57_CH1_SYNC_EN			BIT(3)
#define R57_CH1_MUTE_SEL		BIT(1)
#define R57_CH1_MUTE			BIT(0)

#define R59	59
#define R59_CH1_LVDS_EN			BIT(15)
#define R59_CH1_CMOSN_EN		BIT(14)
#define R59_CH1_CMOSP_EN		BIT(13)
#define R59_CH1_CMOSN_POL		BIT(12)
#define R59_CH1_CMOSP_POL		BIT(11)

#define R60	60
#define R60_CH1_DIFFBUF_IBIAS_TRIM	GENMASK(15, 12)
#define R60_CH1_LVDS_CMTRIM_INC		GENMASK(11, 10)
#define R60_CH1_LVDS_CMTRIM_DEC		GENMASK(5, 4)
#define R60_CH1_CMOS_SLEW_RATE_CTRL	GENMASK(3, 0)

#define R62	62
#define R62_CH2_MUX			GENMASK(15, 14)
#define R62_CH2_DIV			GENMASK(13, 0)

#define R63	63
#define R63_CH2_LPHCSL_EN		BIT(13)
#define R63_CH2_1P8VDET			BIT(12)
#define R63_CH2_GLITCHLESS_EN		BIT(9)
#define R63_CH2_SYNC_DELAY		GENMASK(8, 4)
#define R63_CH2_SYNC_EN			BIT(3)
#define R63_CH2_MUTE_SEL		BIT(1)
#define R63_CH2_MUTE			BIT(0)

#define R65	65
#define R65_CH2_LVDS_CMTRIM_DEC		GENMASK(14, 13)
#define R65_CH2_LVDS_EN			BIT(11)

#define R66	66
#define R66_CH2_LVDS_CMTRIM_IN		GENMASK(5, 4)
#define R66_CH2_DIFFBUF_IBIAS_TRIM	GENMASK(3, 0)

#define R67	67
#define R67_CH3_MUX			GENMASK(15, 14)
#define R67_CH3_DIV			GENMASK(13, 0)

#define R68	68
#define R68_CH3_LPHCSL_EN		BIT(13)
#define R68_CH3_1P8VDET			BIT(12)
#define R68_CH3_GLITCHLESS_EN		BIT(9)
#define R68_CH3_SYNC_DELAY		GENMASK(8, 4)
#define R68_CH3_SYNC_EN			BIT(3)
#define R68_CH3_MUTE_SEL		BIT(1)
#define R68_CH3_MUTE			BIT(0)

#define R70	70
#define R70_CH3_LVDS_EN			BIT(11)

#define R71	71
#define R71_CH3_LVDS_CMTRIM_DEC		GENMASK(10, 9)
#define R71_CH3_LVDS_CMTRIM_INC		GENMASK(5, 4)
#define R71_CH3_DIFFBUF_IBIAS_TR	GENMASK(3, 0)

#define R72	72
#define R72_CH4_MUX			GENMASK(15, 14)
#define R72_CH4_DIV			GENMASK(13, 0)

#define R73	73
#define R73_CH4_LPHCSL_EN		BIT(13)
#define R73_CH4_1P8VDET			BIT(12)
#define R73_CH4_GLITCHLESS_EN		BIT(9)
#define R73_CH4_SYNC_DELAY		GENMASK(8, 4)
#define R73_CH4_SYNC_EN			BIT(3)
#define R73_CH4_MUTE_SEL		BIT(1)
#define R73_CH4_MUTE			BIT(0)

#define R75	75
#define R75_CH4_LVDS_EN			BIT(15)
#define R75_CH4_CMOSP_EN		BIT(14)
#define R75_CH4_CMOSN_EN		BIT(13)
#define R75_CH4_CMOSP_POL		BIT(12)
#define R75_CH4_CMOSN_POL		BIT(11)

#define R76	76
#define R76_CH4_DIFFBUF_IBIAS_TRIM	GENMASK(9, 6)
#define R76_CH4_LVDS_CMTRIM_IN		GENMASK(5, 4)
#define R76_CH4_CMOS_SLEW_RATE_CTRL	GENMASK(3, 0)

#define R77	77
#define R77_CH4_LVDS_CMTRIM_DEC		GENMASK(1, 0)

#define R78	78
#define R78_CH0_EN			BIT(12)

#define R79	79
#define R79_SAFETY_1P8V_MODE		BIT(9)
#define R79_CH0_CMOS_SLEW_RATE_CTRL	GENMASK(3, 0)

#define R81	81
#define R81_PLL_LOCK_MASK		BIT(3)

#endif /* __LINUX_MFD_CDCE6214_H */
