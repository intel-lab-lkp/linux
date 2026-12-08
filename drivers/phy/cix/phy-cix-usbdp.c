// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 CIX Technology Group Co., Ltd.
 *
 * CIX Sky1 USB/DP combo PHY driver
 */

#include <dt-bindings/phy/phy.h>
#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>

#include "phy-cix-usbdp.h"

/* Distance between the registers of two consecutive PMA lanes. */
#define PHY_LANE_STRIDE			0x200

/* Polling of the PMA status registers. */
#define UDPHY_POLL_SLEEP_US		10
#define UDPHY_POLL_TIMEOUT_US		10000

enum {
	UDPHY_MODE_NONE		= 0,
	UDPHY_MODE_USB		= BIT(0),
	UDPHY_MODE_DP		= BIT(1),
	UDPHY_MODE_DP_USB	= BIT(1) | BIT(0),
};

struct cix_udphy;

struct cix_udphy_con_dir {
	u16 offset;
	u8 bit;
};

struct cix_udphy_cfg {
	const struct cix_udphy_con_dir *con_dir;
	int (*udphy_init)(struct cix_udphy *udphy);
	int (*udphy_reinit)(struct cix_udphy *udphy);
	int (*udphy_exit)(struct cix_udphy *udphy);
};

/*
 * USB 3.0/3.1 Type C Alt Mode
 *   port 0: USB_TCAM; port 1, DP, 8.1 Gbps by default
 */
static const struct reg_sequence sky1_udphy_usbdp_conf_normal[] = {
	{CMN_SSM_BIAS_TMR,              0x0018},
	{CMN_PLLSM0_PLLPRE_TMR,         0x0030},
	{CMN_PLLSM0_PLLLOCK_TMR,        0x00f0},
	{CMN_PLLSM1_PLLPRE_TMR,         0x0030},
	{CMN_PLLSM1_PLLLOCK_TMR,        0x00f0},
	{CMN_BGCAL_INIT_TMR,            0x0078},
	{CMN_BGCAL_ITER_TMR,            0x0078},
	{CMN_IBCAL_INIT_TMR,            0x0018},
	{CMN_TXPUCAL_INIT_TMR,          0x001d},
	{CMN_TXPDCAL_INIT_TMR,          0x001d},
	{CMN_RXCAL_INIT_TMR,            0x02d0},
	{CMN_SD_CAL_PLLCNT_START,       0x0137},

	{RX_SDCAL0_INIT_TMR_LANE0,      0x0018},
	{RX_SDCAL0_INIT_TMR_LANE1,      0x0018},
	{RX_SDCAL0_INIT_TMR_LANE2,      0x0018},
	{RX_SDCAL0_INIT_TMR_LANE3,      0x0018},
	{RX_SDCAL0_ITER_TMR_LANE0,      0x0078},
	{RX_SDCAL0_ITER_TMR_LANE1,      0x0078},
	{RX_SDCAL0_ITER_TMR_LANE2,      0x0078},
	{RX_SDCAL0_ITER_TMR_LANE3,      0x0078},
	{RX_SDCAL1_INIT_TMR_LANE0,      0x0018},
	{RX_SDCAL1_INIT_TMR_LANE1,      0x0018},
	{RX_SDCAL1_INIT_TMR_LANE2,      0x0018},
	{RX_SDCAL1_INIT_TMR_LANE3,      0x0018},
	{RX_SDCAL1_ITER_TMR_LANE0,      0x0078},
	{RX_SDCAL1_ITER_TMR_LANE1,      0x0078},
	{RX_SDCAL1_ITER_TMR_LANE2,      0x0078},
	{RX_SDCAL1_ITER_TMR_LANE3,      0x0078},
	{TX_RCVDET_ST_TMR_LANE0,        0x0960},
	{TX_RCVDET_ST_TMR_LANE1,        0x0960},
	{TX_RCVDET_ST_TMR_LANE2,        0x0960},
	{TX_RCVDET_ST_TMR_LANE3,        0x0960},

	{CMN_PDIAG_PLL0_CLK_SEL_M0,     0x8600},
	{CMN_PDIAG_PLL1_CLK_SEL_M0,     0x0601},
	{XCVR_DIAG_PLLDRC_CTRL_LANE0,   0x0041},
	{XCVR_DIAG_PLLDRC_CTRL_LANE1,   0x0041},
	{XCVR_DIAG_HSCLK_SEL_LANE2,     0x0001},
	{XCVR_DIAG_HSCLK_SEL_LANE3,     0x0001},
	{XCVR_DIAG_HSCLK_DIV_LANE2,     0x0000},
	{XCVR_DIAG_HSCLK_DIV_LANE3,     0x0000},
	{XCVR_DIAG_PLLDRC_CTRL_LANE2,   0x0019},
	{XCVR_DIAG_PLLDRC_CTRL_LANE3,   0x0019},

	{CMN_PLL0_DSM_DIAG_M0,          0x0004},
	{CMN_PLL1_DSM_DIAG_M0,          0x8004},
	{CMN_PDIAG_PLL1_ITRIM_M0,       0x003f},
	{CMN_PDIAG_PLL0_CP_PADJ_M0,     0x0b17},
	{CMN_PDIAG_PLL1_CP_PADJ_M0,     0x0b17},
	{CMN_PDIAG_PLL0_CP_IADJ_M0,     0x0e01},
	{CMN_PDIAG_PLL1_CP_IADJ_M0,     0x0e01},
	{CMN_PDIAG_PLL0_FILT_PADJ_M0,   0x0d05},
	{CMN_PDIAG_PLL1_FILT_PADJ_M0,   0x0d05},

	{CMN_PLL0_INTDIV_M0,            0x01a0},
	{CMN_PLL1_INTDIV_M0,            0x01c2},
	{CMN_PLL0_FRACDIVL_M0,          0xaaab},

	{CMN_PLL1_FRACDIVL_M0,          0x0000}, /* reset value. */

	{CMN_PLL0_FRACDIVH_M0,          0x0002},
	{CMN_PLL1_FRACDIVH_M0,          0x0002},
	{CMN_PLL0_HIGH_THR_M0,          0x0116},
	{CMN_PLL1_HIGH_THR_M0,          0x012c},
	{CMN_PDIAG_PLL0_CTRL_M0,        0x1002},
	{CMN_PDIAG_PLL1_CTRL_M0,        0x1002},
	{CMN_PLL0_SS_CTRL1_M0,          0x0001},
	{CMN_PLL1_SS_CTRL1_M0,          0x0001},
	{CMN_PLL0_SS_CTRL2_M0,          0x0416},
	{CMN_PLL1_SS_CTRL2_M0,          0x044f},
	{CMN_PLL0_SS_CTRL3_M0,          0x007c},
	{CMN_PLL1_SS_CTRL3_M0,          0x007f},
	{CMN_PLL0_SS_CTRL4_M0,          0x0003},
	{CMN_PLL1_SS_CTRL4_M0,          0x0003},
	{CMN_PLL0_VCOCAL_INIT_TMR,      0x00f0},
	{CMN_PLL1_VCOCAL_INIT_TMR,      0x00f0},
	{CMN_PLL0_VCOCAL_ITER_TMR,      0x0004},
	{CMN_PLL1_VCOCAL_ITER_TMR,      0x0004},
	{CMN_PLL0_VCOCAL_REFTIM_START,  0x02f8},
	{CMN_PLL1_VCOCAL_REFTIM_START,  0x02f8},
	{CMN_PLL0_VCOCAL_PLLCNT_START,  0x02f6},
	{CMN_PLL1_VCOCAL_PLLCNT_START,  0x02f6},
	{CMN_PLL0_VCOCAL_TCTRL,         0x0003},
	{CMN_PLL1_VCOCAL_TCTRL,         0x0003},
	{CMN_PLL0_LOCK_REFCNT_START,    0x00bf},
	{CMN_PLL1_LOCK_REFCNT_START,    0x00bf},
	{CMN_PLL0_LOCK_PLLCNT_START,    0x00bf},
	{CMN_PLL1_LOCK_PLLCNT_START,    0x00bf},
	{CMN_PLL0_LOCK_PLLCNT_THR,      0x0005},
	{CMN_PLL1_LOCK_PLLCNT_THR,      0x0005},

	/* usb_part */
	{PHY_PMA_LANE_MAP,              0x5100},
	{PHY_LANE_OFF_CTRL,             0x0100},
	{PHY_PIPE_USB3_GEN2_PRE_CFG0,   0x0a0a},
	{PHY_PIPE_USB3_GEN2_POST_CFG0,  0x1000},
	{PHY_PIPE_USB3_GEN2_POST_CFG1,  0x0010},
	{CMN_CDIAG_CDB_PWRI_OVRD,       0x8200},
	{CMN_CDIAG_XCVRC_PWRI_OVRD,     0x8200},
	{TX_PSC_A0_LANE0,               0x02ff},
	{TX_PSC_A1_LANE0,               0x06af},
	{TX_PSC_A2_LANE0,               0x06ae},
	{TX_PSC_A3_LANE0,               0x06ae},
	{RX_PSC_A0_LANE1,               0x0d1d},
	{RX_PSC_A1_LANE1,               0x0d1d},
	{RX_PSC_A2_LANE1,               0x0d00},
	{RX_PSC_A3_LANE1,               0x0500},
	{TX_TXCC_CTRL_LANE0,            0x2a82},
	{TX_TXCC_CPOST_MULT_01_LANE0,   0x0014},
	{TX_TXCC_MGNFS_MULT_000_LANE0,  0x0007},
	{RX_SIGDET_HL_FILT_TMR_LANE1,   0x0013},
	{RX_REE_GCSM1_CTRL_LANE1,       0x0000},
	{RX_REE_ATTEN_THR_LANE1,        0x0c02},
	{RX_REE_SMGM_CTRL1_LANE1,       0x0330},
	{RX_REE_SMGM_CTRL2_LANE1,       0x0300},
	{XCVR_DIAG_PSC_OVRD_LANE1,      0x0003},
	{RX_DIAG_SIGDET_TUNE_LANE1,     0x1004},
	{RX_DIAG_NQST_CTRL_LANE1,       0x00f9},
	{RX_DIAG_DFE_AMP_TUNE_2_LANE1,  0x0c01},
	{RX_DIAG_DFE_AMP_TUNE_3_LANE1,  0x0002},
	{RX_DIAG_PI_CAP_LANE1,          0x0000},
	{RX_DIAG_PI_RATE_LANE1,         0x0031},
	{RX_DIAG_ACYA_LANE0,            0x0002},
	{RX_CDRLF_CNFG_LANE1,           0x018c},
	{RX_CDRLF_CNFG3_LANE1,          0x0003},
	/* usb adding to upspeed */
	{XCVR_DIAG_BIDI_CTRL_LANE0,     0x000f}, /* new add */
	{XCVR_DIAG_BIDI_CTRL_LANE1,     0x00f0}, /* new add */

	/* dp_part */
	{PHY_PMA_ISO_PLL_CTRL0,         0x000b},
	{PHY_PMA_ISO_PLL_CTRL1,         0x2224},

	{TX_PSC_A0_LANE2,              0x00fb},
	{TX_PSC_A0_LANE3,              0x00fb},
	{TX_PSC_A2_LANE2,              0x04aa},
	{TX_PSC_A2_LANE3,              0x04aa},
	{TX_PSC_A3_LANE2,              0x04aa},
	{TX_PSC_A3_LANE3,              0x04aa},
	{RX_PSC_A0_LANE2,              0x0000},
	{RX_PSC_A0_LANE3,              0x0000},
	{RX_PSC_A2_LANE2,              0x0000},
	{RX_PSC_A2_LANE3,              0x0000},
	{RX_PSC_A3_LANE2,              0x0000},
	{RX_PSC_A3_LANE3,              0x0000},
	{RX_PSC_CAL_LANE2,             0x0000},
	{RX_PSC_CAL_LANE3,             0x0000},
	{XCVR_DIAG_BIDI_CTRL_LANE2,    0x000f},
	{XCVR_DIAG_BIDI_CTRL_LANE3,    0x000f},
	{RX_REE_GCSM1_CTRL_LANE2,      0x0000},
	{RX_REE_GCSM1_CTRL_LANE3,      0x0000},
	{RX_REE_GCSM2_CTRL_LANE2,      0x0000},
	{RX_REE_GCSM2_CTRL_LANE3,      0x0000},
	{RX_REE_PERGCSM_CTRL_LANE2,    0x0000},
	{RX_REE_PERGCSM_CTRL_LANE3,    0x0000},

	{CMN_DIAG_GPANA_0,             0x0100},
};

/*
 * TYPEC_ALT_MODE_DP
 *   DP only
 */
static const struct reg_sequence sky1_udphy_dp_conf[] = {
	{CMN_SSM_BIAS_TMR,              0x0018},
	{CMN_PLLSM0_PLLPRE_TMR,         0x0030},
	{CMN_PLLSM0_PLLLOCK_TMR,        0x00f0},
	{CMN_PLLSM1_PLLPRE_TMR,         0x0030},
	{CMN_PLLSM1_PLLLOCK_TMR,        0x00f0},
	{CMN_BGCAL_INIT_TMR,            0x0078},
	{CMN_BGCAL_ITER_TMR,            0x0078},
	{CMN_IBCAL_INIT_TMR,            0x0018},
	{CMN_TXPUCAL_INIT_TMR,          0x001d},
	{CMN_TXPDCAL_INIT_TMR,          0x001d},
	{CMN_RXCAL_INIT_TMR,            0x02d0},
	{CMN_SD_CAL_PLLCNT_START,       0x0137},
	{RX_SDCAL0_INIT_TMR_LANE0,      0x0018},
	{RX_SDCAL0_INIT_TMR_LANE1,      0x0018},
	{RX_SDCAL0_INIT_TMR_LANE2,      0x0018},
	{RX_SDCAL0_INIT_TMR_LANE3,      0x0018},
	{RX_SDCAL0_ITER_TMR_LANE0,      0x0078},
	{RX_SDCAL0_ITER_TMR_LANE1,      0x0078},
	{RX_SDCAL0_ITER_TMR_LANE2,      0x0078},
	{RX_SDCAL0_ITER_TMR_LANE3,      0x0078},
	{RX_SDCAL1_INIT_TMR_LANE0,      0x0018},
	{RX_SDCAL1_INIT_TMR_LANE1,      0x0018},
	{RX_SDCAL1_INIT_TMR_LANE2,      0x0018},
	{RX_SDCAL1_INIT_TMR_LANE3,      0x0018},
	{RX_SDCAL1_ITER_TMR_LANE0,      0x0078},
	{RX_SDCAL1_ITER_TMR_LANE1,      0x0078},
	{RX_SDCAL1_ITER_TMR_LANE2,      0x0078},
	{RX_SDCAL1_ITER_TMR_LANE3,      0x0078},
	{TX_RCVDET_ST_TMR_LANE0,        0x0960},
	{TX_RCVDET_ST_TMR_LANE1,        0x0960},
	{TX_RCVDET_ST_TMR_LANE2,        0x0960},
	{TX_RCVDET_ST_TMR_LANE3,        0x0960},
	{CMN_PDIAG_PLL0_CLK_SEL_M0,     0x8600},
	{CMN_PDIAG_PLL1_CLK_SEL_M0,     0x0701},
	{XCVR_DIAG_HSCLK_SEL_LANE0,     0x0001},
	{XCVR_DIAG_HSCLK_SEL_LANE1,     0x0001},
	{XCVR_DIAG_HSCLK_SEL_LANE2,     0x0001},
	{XCVR_DIAG_HSCLK_SEL_LANE3,     0x0001},
	{XCVR_DIAG_HSCLK_DIV_LANE0,     0x0001},
	{XCVR_DIAG_HSCLK_DIV_LANE1,     0x0001},
	{XCVR_DIAG_HSCLK_DIV_LANE2,     0x0001},
	{XCVR_DIAG_HSCLK_DIV_LANE3,     0x0001},
	{XCVR_DIAG_PLLDRC_CTRL_LANE0,   0x0019},
	{XCVR_DIAG_PLLDRC_CTRL_LANE1,   0x0019},
	{XCVR_DIAG_PLLDRC_CTRL_LANE2,   0x0019},
	{XCVR_DIAG_PLLDRC_CTRL_LANE3,   0x0019},
	{CMN_PLL0_DSM_DIAG_M0,          0x0004},
	{CMN_PLL1_DSM_DIAG_M0,          0x8004},
	{CMN_PDIAG_PLL1_ITRIM_M0,       0x003f},

	{CMN_PDIAG_PLL0_CP_PADJ_M0,     0x0b17},
	{CMN_PDIAG_PLL1_CP_PADJ_M0,     0x0b17},
	{CMN_PDIAG_PLL0_CP_IADJ_M0,     0x0e01},
	{CMN_PDIAG_PLL1_CP_IADJ_M0,     0x0e01},
	{CMN_PDIAG_PLL0_FILT_PADJ_M0,   0x0d05},
	{CMN_PDIAG_PLL1_FILT_PADJ_M0,   0x0d05},
	{CMN_PLL0_INTDIV_M0,            0x01a0},
	{CMN_PLL1_INTDIV_M0,            0x01c2},
	{CMN_PLL0_FRACDIVL_M0,          0xaaab},
	{CMN_PLL1_FRACDIVL_M0,          0x0000},
	{CMN_PLL0_FRACDIVH_M0,          0x0002},
	{CMN_PLL1_FRACDIVH_M0,          0x0002},
	{CMN_PLL0_HIGH_THR_M0,          0x0116},
	{CMN_PLL1_HIGH_THR_M0,          0x012c},
	{CMN_PDIAG_PLL0_CTRL_M0,        0x1002},
	{CMN_PDIAG_PLL1_CTRL_M0,        0x1002},

	{CMN_PLL0_SS_CTRL1_M0,          0x0001},
	{CMN_PLL1_SS_CTRL1_M0,          0x0001},
	{CMN_PLL0_SS_CTRL2_M0,          0x0416},
	{CMN_PLL1_SS_CTRL2_M0,          0x044f},
	{CMN_PLL0_SS_CTRL3_M0,          0x007c},
	{CMN_PLL1_SS_CTRL3_M0,          0x007f},
	{CMN_PLL0_SS_CTRL4_M0,          0x0003},
	{CMN_PLL1_SS_CTRL4_M0,          0x0003},

	{CMN_PLL0_VCOCAL_INIT_TMR,      0x00f0},
	{CMN_PLL1_VCOCAL_INIT_TMR,      0x00f0},
	{CMN_PLL0_VCOCAL_ITER_TMR,      0x0004},
	{CMN_PLL1_VCOCAL_ITER_TMR,      0x0004},
	{CMN_PLL0_VCOCAL_REFTIM_START,  0x02f8},
	{CMN_PLL1_VCOCAL_REFTIM_START,  0x02f8},
	{CMN_PLL0_VCOCAL_PLLCNT_START,  0x02f6},
	{CMN_PLL1_VCOCAL_PLLCNT_START,  0x02f6},
	{CMN_PLL0_VCOCAL_TCTRL,         0x0003},
	{CMN_PLL1_VCOCAL_TCTRL,         0x0003},
	{CMN_PLL0_LOCK_REFCNT_START,    0x00bf},
	{CMN_PLL1_LOCK_REFCNT_START,    0x00bf},
	{CMN_PLL0_LOCK_PLLCNT_START,    0x00bf},
	{CMN_PLL1_LOCK_PLLCNT_START,    0x00bf},
	{CMN_PLL0_LOCK_PLLCNT_THR,      0x0005},
	{CMN_PLL1_LOCK_PLLCNT_THR,      0x0005},
	{PHY_PMA_LANE_MAP,              0x51d9},
	{PHY_LANE_OFF_CTRL,             0x0100},
	{PHY_PIPE_USB3_GEN2_PRE_CFG0,   0x0a0a},
	{PHY_PIPE_USB3_GEN2_POST_CFG0,  0x1000},
	{PHY_PIPE_USB3_GEN2_POST_CFG1,  0x0010},
	{CMN_CDIAG_CDB_PWRI_OVRD,       0x8200},
	{CMN_CDIAG_XCVRC_PWRI_OVRD,     0x8200},

	{PHY_PMA_ISO_PLL_CTRL0,         0x000b},
	{PHY_PMA_ISO_PLL_CTRL1,         0x2224},
	{TX_PSC_A0_LANE0,               0x00fb},
	{TX_PSC_A0_LANE1,               0x00fb},
	{TX_PSC_A0_LANE2,               0x00fb},
	{TX_PSC_A0_LANE3,               0x00fb},
	{TX_PSC_A2_LANE0,               0x04aa},
	{TX_PSC_A2_LANE1,               0x04aa},
	{TX_PSC_A2_LANE2,               0x04aa},
	{TX_PSC_A2_LANE3,               0x04aa},
	{TX_PSC_A3_LANE0,               0x04aa},
	{TX_PSC_A3_LANE1,               0x04aa},
	{TX_PSC_A3_LANE2,               0x04aa},
	{TX_PSC_A3_LANE3,               0x04aa},
	{RX_PSC_A0_LANE0,               0x0000},
	{RX_PSC_A0_LANE1,               0x0000},
	{RX_PSC_A0_LANE2,               0x0000},
	{RX_PSC_A0_LANE3,               0x0000},
	{RX_PSC_A2_LANE0,               0x0000},
	{RX_PSC_A2_LANE1,               0x0000},
	{RX_PSC_A2_LANE2,               0x0000},
	{RX_PSC_A2_LANE3,               0x0000},
	{RX_PSC_A3_LANE0,               0x0000},
	{RX_PSC_A3_LANE1,               0x0000},
	{RX_PSC_A3_LANE2,               0x0000},
	{RX_PSC_A3_LANE3,               0x0000},
	{RX_PSC_CAL_LANE0,              0x0000},
	{RX_PSC_CAL_LANE1,              0x0000},
	{RX_PSC_CAL_LANE2,              0x0000},
	{RX_PSC_CAL_LANE3,              0x0000},
	{XCVR_DIAG_BIDI_CTRL_LANE0,     0x000f},
	{XCVR_DIAG_BIDI_CTRL_LANE1,     0x000f},
	{XCVR_DIAG_BIDI_CTRL_LANE2,     0x000f},
	{XCVR_DIAG_BIDI_CTRL_LANE3,     0x000f},
	{RX_REE_GCSM1_CTRL_LANE0,       0x0000},
	{RX_REE_GCSM1_CTRL_LANE1,       0x0000},
	{RX_REE_GCSM1_CTRL_LANE2,       0x0000},
	{RX_REE_GCSM1_CTRL_LANE3,       0x0000},
	{RX_REE_GCSM2_CTRL_LANE0,       0x0000},
	{RX_REE_GCSM2_CTRL_LANE1,       0x0000},
	{RX_REE_GCSM2_CTRL_LANE2,       0x0000},
	{RX_REE_GCSM2_CTRL_LANE3,       0x0000},
	{RX_REE_PERGCSM_CTRL_LANE0,     0x0000},
	{RX_REE_PERGCSM_CTRL_LANE1,     0x0000},
	{RX_REE_PERGCSM_CTRL_LANE2,     0x0000},
	{RX_REE_PERGCSM_CTRL_LANE3,     0x0000},
	{CMN_DIAG_GPANA_0,              0x0100},
};

static const struct reg_sequence sky1_udphy_dp_8p1_conf[] = {
	{CMN_PDIAG_PLL1_ITRIM_M0,       0x007f},
	{CMN_PLL1_SS_CTRL2_M0,          0x0430},
	{CMN_PLL1_SS_CTRL3_M0,          0x0062},
	{CMN_PLL1_SS_CTRL4_M0,          0x0004},
};

static const struct reg_sequence sky1_udphy_dp_partial_conf[] = {
	{CMN_PDIAG_PLL1_ITRIM_M0,       0x003f},
	{CMN_PLL1_SS_CTRL2_M0,          0x044f},
	{CMN_PLL1_SS_CTRL3_M0,          0x007f},
	{CMN_PLL1_SS_CTRL4_M0,          0x0003},
};

static const struct reg_sequence sky1_udphy_usbdp_conf_flip[] = {
	/* common_part */
	{CMN_SSM_BIAS_TMR,             0x0018},
	{CMN_PLLSM0_PLLPRE_TMR,        0x0030},
	{CMN_PLLSM0_PLLLOCK_TMR,       0x00f0},
	{CMN_PLLSM1_PLLPRE_TMR,        0x0030},
	{CMN_PLLSM1_PLLLOCK_TMR,       0x00f0},
	{CMN_BGCAL_INIT_TMR,           0x0078},
	{CMN_BGCAL_ITER_TMR,           0x0078},
	{CMN_IBCAL_INIT_TMR,           0x0018},
	{CMN_TXPUCAL_INIT_TMR,         0x001d},
	{CMN_TXPDCAL_INIT_TMR,         0x001d},
	{CMN_RXCAL_INIT_TMR,           0x02d0},
	{CMN_SD_CAL_PLLCNT_START,      0x0137},
	{RX_SDCAL0_INIT_TMR_LANE0,     0x0018},
	{RX_SDCAL0_INIT_TMR_LANE1,     0x0018},
	{RX_SDCAL0_INIT_TMR_LANE2,     0x0018},
	{RX_SDCAL0_INIT_TMR_LANE3,     0x0018},
	{RX_SDCAL0_ITER_TMR_LANE0,     0x0078},
	{RX_SDCAL0_ITER_TMR_LANE1,     0x0078},
	{RX_SDCAL0_ITER_TMR_LANE2,     0x0078},
	{RX_SDCAL0_ITER_TMR_LANE3,     0x0078},
	{RX_SDCAL1_INIT_TMR_LANE0,     0x0018},
	{RX_SDCAL1_INIT_TMR_LANE1,     0x0018},
	{RX_SDCAL1_INIT_TMR_LANE2,     0x0018},
	{RX_SDCAL1_INIT_TMR_LANE3,     0x0018},
	{RX_SDCAL1_ITER_TMR_LANE0,     0x0078},
	{RX_SDCAL1_ITER_TMR_LANE1,     0x0078},
	{RX_SDCAL1_ITER_TMR_LANE2,     0x0078},
	{RX_SDCAL1_ITER_TMR_LANE3,     0x0078},
	{TX_RCVDET_ST_TMR_LANE0,       0x0960},
	{TX_RCVDET_ST_TMR_LANE1,       0x0960},
	{TX_RCVDET_ST_TMR_LANE2,       0x0960},
	{TX_RCVDET_ST_TMR_LANE3,       0x0960},
	{CMN_PDIAG_PLL0_CLK_SEL_M0,    0x8600},
	{CMN_PDIAG_PLL1_CLK_SEL_M0,    0x0601},
	{XCVR_DIAG_PLLDRC_CTRL_LANE2,  0x0041},
	{XCVR_DIAG_PLLDRC_CTRL_LANE3,  0x0041},
	{XCVR_DIAG_HSCLK_SEL_LANE0,    0x0001},
	{XCVR_DIAG_HSCLK_SEL_LANE1,    0x0001},
	{XCVR_DIAG_HSCLK_DIV_LANE0,    0x0000},
	{XCVR_DIAG_HSCLK_DIV_LANE1,    0x0000},
	{XCVR_DIAG_PLLDRC_CTRL_LANE0,  0x0019},
	{XCVR_DIAG_PLLDRC_CTRL_LANE1,  0x0019},
	{CMN_PLL0_DSM_DIAG_M0,         0x0004},
	{CMN_PLL1_DSM_DIAG_M0,         0x8004},
	{CMN_PDIAG_PLL1_ITRIM_M0,      0x003f},
	{CMN_PDIAG_PLL0_CP_PADJ_M0,    0x0b17},
	{CMN_PDIAG_PLL1_CP_PADJ_M0,    0x0b17},
	{CMN_PDIAG_PLL0_CP_IADJ_M0,    0x0e01},
	{CMN_PDIAG_PLL1_CP_IADJ_M0,    0x0e01},
	{CMN_PDIAG_PLL0_FILT_PADJ_M0,  0x0d05},
	{CMN_PDIAG_PLL1_FILT_PADJ_M0,  0x0d05},

	{CMN_PLL0_INTDIV_M0,           0x01a0},
	{CMN_PLL1_INTDIV_M0,           0x01c2},
	{CMN_PLL0_FRACDIVL_M0,         0xaaab},

	{CMN_PLL1_FRACDIVL_M0,         0x0000}, /* reset value */

	{CMN_PLL0_FRACDIVH_M0,         0x0002},
	{CMN_PLL1_FRACDIVH_M0,         0x0002},
	{CMN_PLL0_HIGH_THR_M0,         0x0116},
	{CMN_PLL1_HIGH_THR_M0,         0x012c},
	{CMN_PDIAG_PLL0_CTRL_M0,       0x1002},
	{CMN_PDIAG_PLL1_CTRL_M0,       0x1002},
	{CMN_PLL0_SS_CTRL1_M0,         0x0001},
	{CMN_PLL1_SS_CTRL1_M0,         0x0001},
	{CMN_PLL0_SS_CTRL2_M0,         0x0416},
	{CMN_PLL1_SS_CTRL2_M0,         0x044f},
	{CMN_PLL0_SS_CTRL3_M0,         0x007c},
	{CMN_PLL1_SS_CTRL3_M0,         0x007f},
	{CMN_PLL0_SS_CTRL4_M0,         0x0003},
	{CMN_PLL1_SS_CTRL4_M0,         0x0003},
	{CMN_PLL0_VCOCAL_INIT_TMR,     0x00f0},
	{CMN_PLL1_VCOCAL_INIT_TMR,     0x00f0},
	{CMN_PLL0_VCOCAL_ITER_TMR,     0x0004},
	{CMN_PLL1_VCOCAL_ITER_TMR,     0x0004},
	{CMN_PLL0_VCOCAL_REFTIM_START, 0x02f8},
	{CMN_PLL1_VCOCAL_REFTIM_START, 0x02f8},
	{CMN_PLL0_VCOCAL_PLLCNT_START, 0x02f6},
	{CMN_PLL1_VCOCAL_PLLCNT_START, 0x02f6},
	{CMN_PLL0_VCOCAL_TCTRL,        0x0003},
	{CMN_PLL1_VCOCAL_TCTRL,        0x0003},
	{CMN_PLL0_LOCK_REFCNT_START,   0x00bf},
	{CMN_PLL1_LOCK_REFCNT_START,   0x00bf},
	{CMN_PLL0_LOCK_PLLCNT_START,   0x00bf},
	{CMN_PLL1_LOCK_PLLCNT_START,   0x00bf},
	{CMN_PLL0_LOCK_PLLCNT_THR,     0x0005},
	{CMN_PLL1_LOCK_PLLCNT_THR,     0x0005},
	/* usb_part */
	{PHY_PMA_LANE_MAP,             0x5100},
	{PHY_LANE_OFF_CTRL,            0x0100},
	{PHY_PIPE_USB3_GEN2_PRE_CFG0,  0x0a0a},
	{PHY_PIPE_USB3_GEN2_POST_CFG0, 0x1000},
	{PHY_PIPE_USB3_GEN2_POST_CFG1, 0x0010},
	{CMN_CDIAG_CDB_PWRI_OVRD,      0x8200},
	{CMN_CDIAG_XCVRC_PWRI_OVRD,    0x8200},
	{TX_PSC_A0_LANE3,              0x02ff},
	{TX_PSC_A1_LANE3,              0x06af},
	{TX_PSC_A2_LANE3,              0x06ae},
	{TX_PSC_A3_LANE3,              0x06ae},
	{RX_PSC_A0_LANE2,              0x0d1d},
	{RX_PSC_A1_LANE2,              0x0d1d},
	{RX_PSC_A2_LANE2,              0x0d00},
	{RX_PSC_A3_LANE2,              0x0500},
	{TX_TXCC_CTRL_LANE3,           0x2a82},
	{TX_TXCC_CPOST_MULT_01_LANE3,  0x0014},
	{TX_TXCC_MGNFS_MULT_000_LANE3, 0x0007},
	{RX_SIGDET_HL_FILT_TMR_LANE2,  0x0013},
	{RX_REE_GCSM1_CTRL_LANE2,      0x0000},
	{RX_REE_ATTEN_THR_LANE2,       0x0c02},
	{RX_REE_SMGM_CTRL1_LANE2,      0x0330},
	{RX_REE_SMGM_CTRL2_LANE2,      0x0300},
	{XCVR_DIAG_PSC_OVRD_LANE2,     0x0003},
	{RX_DIAG_SIGDET_TUNE_LANE2,    0x1004},
	{RX_DIAG_NQST_CTRL_LANE2,      0x00f9},
	{RX_DIAG_DFE_AMP_TUNE_2_LANE2, 0x0c01},
	{RX_DIAG_DFE_AMP_TUNE_3_LANE2, 0x0002},
	{RX_DIAG_PI_CAP_LANE2,         0x0000},
	{RX_DIAG_PI_RATE_LANE2,        0x0031},
	{RX_DIAG_ACYA_LANE3,           0x0002},
	{RX_CDRLF_CNFG_LANE2,          0x018c},
	{RX_CDRLF_CNFG3_LANE2,         0x0003},
	/* usb adding to upspeed */
	{XCVR_DIAG_BIDI_CTRL_LANE2,    0x00f0},
	{XCVR_DIAG_BIDI_CTRL_LANE3,    0x000f},

	/* dp_part */
	{PHY_PMA_ISO_PLL_CTRL0,        0x000b},
	{PHY_PMA_ISO_PLL_CTRL1,        0x2224},

	/* lane0, lane1 */
	{TX_PSC_A0_LANE0,              0x00fb},
	{TX_PSC_A0_LANE1,              0x00fb},
	{TX_PSC_A2_LANE0,              0x04aa},
	{TX_PSC_A2_LANE1,              0x04aa},
	{TX_PSC_A3_LANE0,              0x04aa},
	{TX_PSC_A3_LANE1,              0x04aa},
	{RX_PSC_A0_LANE0,              0x0000},
	{RX_PSC_A0_LANE1,              0x0000},
	{RX_PSC_A2_LANE0,              0x0000},
	{RX_PSC_A2_LANE1,              0x0000},
	{RX_PSC_A3_LANE0,              0x0000},
	{RX_PSC_A3_LANE1,              0x0000},
	{RX_PSC_CAL_LANE0,             0x0000},
	{RX_PSC_CAL_LANE1,             0x0000},
	{XCVR_DIAG_BIDI_CTRL_LANE0,    0x000f},
	{XCVR_DIAG_BIDI_CTRL_LANE1,    0x000f},
	{RX_REE_GCSM1_CTRL_LANE0,      0x0000},
	{RX_REE_GCSM1_CTRL_LANE1,      0x0000},
	{RX_REE_GCSM2_CTRL_LANE0,      0x0000},
	{RX_REE_GCSM2_CTRL_LANE1,      0x0000},
	{RX_REE_PERGCSM_CTRL_LANE0,    0x0000},
	{RX_REE_PERGCSM_CTRL_LANE1,    0x0000},

	{CMN_DIAG_GPANA_0,             0x0100},
};

static const struct cix_udphy_con_dir sky1_udphy_con_dir[] = {
	{0x420, 0},
	{0x420, 1},
	{0x420, 2},
	{0x420, 3}
};

struct cix_udphy {
	struct device *dev;
	void __iomem *base;
	struct regmap *s5_syscon;
	struct reset_control *preset;
	struct reset_control *reset;
	struct clk *apb_clk;
	struct typec_switch_dev *sw;
	struct typec_mux_dev *mux;
	struct phy *u3_phy;
	struct phy *dp_phy;
	struct mutex mutex; /* mutex to protect access to individual PHYs */
	const struct cix_udphy_cfg *cfg;
	u32 id;
	u8 cur_mode;
	u8 next_mode;
	u8 cur_dplane;		/* DP lanes of the programmed register table */
	u8 dp_lanes;
	bool flip;
	bool active_flip;	/* orientation currently programmed */
	bool lanes_configured;	/* dp_lanes was configured for this mode */
	bool needs_reinit;
	bool u3_initialized;
	bool dp_powered;
};

static void udphy_update_bits(struct cix_udphy *udphy, u32 reg,
			      u32 mask, u32 val)
{
	void __iomem *addr = udphy->base + reg * 4;
	u32 tmp;

	tmp = readl(addr);
	writel((tmp & ~mask) | (val & mask), addr);
}

static void udphy_write_table(struct cix_udphy *udphy,
			      const struct reg_sequence *seq,
			      unsigned int num)
{
	unsigned int i;

	for (i = 0; i < num; i++)
		writel(seq[i].def, udphy->base + seq[i].reg * 4);
}

/* Link rate change */
struct phy_link_cfg {
	const struct reg_sequence *seq;
	unsigned int num_seq;
	u32 hsclk_div;
	u32 clk_sel;
	u32 pll_intdiv;
	u32 pll_fracdivl;
	u32 pll_high_thr;
};

static const struct phy_link_cfg link_cfg[] = {
	{ sky1_udphy_dp_partial_conf, ARRAY_SIZE(sky1_udphy_dp_partial_conf),
	  0x0002, 0x0f01, 0x0195, 0x0000, 0x010e },  /* 1.62 Gbps */
	{ sky1_udphy_dp_partial_conf, ARRAY_SIZE(sky1_udphy_dp_partial_conf),
	  0x0001, 0x0701, 0x01c2, 0x0000, 0x012c },  /* 2.70 Gbps */
	{ sky1_udphy_dp_partial_conf, ARRAY_SIZE(sky1_udphy_dp_partial_conf),
	  0x0000, 0x0301, 0x01c2, 0x0000, 0x012c },  /* 5.40 Gbps */
	{ sky1_udphy_dp_8p1_conf, ARRAY_SIZE(sky1_udphy_dp_8p1_conf),
	  0x0000, 0x0200, 0x0151, 0x8000, 0x00e2 },  /* 8.10 Gbps */
};

struct phy_voltage_conf {
	u32 tx_txcc_ctrl;
	u32 drv_diag_tx_drv;
	u32 tx_txcc_mgnfc_mult_000;
	u32 tx_txcc_cpost_mult_00;
};

static const struct phy_voltage_conf volt_cfg[] = {
	{ 0x08a4, 0x0003, 0x0028, 0x0000 }, /* swing level == 0 */
	{ 0x08a4, 0x0003, 0x001f, 0x0014 },
	{ 0x08a4, 0x0003, 0x0012, 0x0020 },
	{ 0x08a4, 0x0003, 0x0000, 0x0027 },
	{ 0x08a4, 0x0003, 0x001f, 0x0000 }, /* swing level == 1 */
	{ 0x08a4, 0x0003, 0x0013, 0x0012 },
	{ 0x08a4, 0x0003, 0x0000, 0x001f },
	{ 0x08a4, 0x0003, 0x0000, 0x001f },
	{ 0x08a4, 0x0003, 0x0013, 0x0000 }, /* swing level == 2 */
	{ 0x08a4, 0x0003, 0x0000, 0x0013 },
	{ 0x08a4, 0x0003, 0x0000, 0x0013 },
	{ 0x08a4, 0x0003, 0x0000, 0x0013 },
	{ 0x08a4, 0x0003, 0x0000, 0x0000 }, /* swing level == 3 */
	{ 0x08a4, 0x0003, 0x0000, 0x0000 },
	{ 0x08a4, 0x0003, 0x0000, 0x0000 },
	{ 0x08a4, 0x0003, 0x0000, 0x0000 },
};

static int udphy_dplane_get(struct cix_udphy *udphy)
{
	int dp_lanes;

	switch (udphy->next_mode) {
	case UDPHY_MODE_DP:
		dp_lanes = 4;
		break;
	case UDPHY_MODE_DP_USB:
		dp_lanes = 2;
		break;
	case UDPHY_MODE_USB:
		fallthrough;
	default:
		dp_lanes = 0;
		break;
	}

	return dp_lanes;
}

static int sky1_udphy_clk_enable(struct clk *clk)
{
	int i, ret;

	/*
	 * If the clock is not enabled after 10 attempts, consider it broken.
	 */
	for (i = 0; i < 10; i++) {
		ret = clk_prepare_enable(clk);
		if (!ret)
			return 0;

		usleep_range(5000, 6000);
	}

	return ret;
}

static int sky1_udphy_exit(struct cix_udphy *udphy)
{
	reset_control_assert(udphy->reset);
	reset_control_assert(udphy->preset);
	clk_disable_unprepare(udphy->apb_clk);
	return 0;
}

static void sky1_udphy_set_orientation(struct cix_udphy *udphy)
{
	const struct cix_udphy_con_dir *con_dir =
		&udphy->cfg->con_dir[udphy->id];

	regmap_update_bits(udphy->s5_syscon, con_dir->offset,
			   GENMASK(con_dir->bit, con_dir->bit),
			   (u32)udphy->active_flip << con_dir->bit);

	usleep_range(10, 20);
}

static void sky1_udphy_write_mode_table(struct cix_udphy *udphy)
{
	u8 dplane = 2;

	if (udphy->next_mode == UDPHY_MODE_DP) {
		udphy_write_table(udphy, sky1_udphy_dp_conf,
				  ARRAY_SIZE(sky1_udphy_dp_conf));
		dplane = 4;
	} else if (!udphy->active_flip) {
		udphy_write_table(udphy, sky1_udphy_usbdp_conf_normal,
				  ARRAY_SIZE(sky1_udphy_usbdp_conf_normal));
	} else {
		udphy_write_table(udphy, sky1_udphy_usbdp_conf_flip,
				  ARRAY_SIZE(sky1_udphy_usbdp_conf_flip));
	}

	/*
	 * The table writes are posted to Device memory, and the caller
	 * releases the core reset through the separate S5 system controller
	 * right after this, which does not order against them. Read a PMA
	 * status register back so that the table has reached the PHY before
	 * the block leaves reset.
	 */
	readl(udphy->base + PHY_PMA_CMN_CTRL1 * 4);

	/*
	 * Remember the lane count this register table assigns to
	 * DisplayPort. It is not necessarily the one of the requested mode:
	 * the usbdp table is also used for USB-only operation and always
	 * routes two lanes to DisplayPort.
	 */
	udphy->cur_dplane = dplane;
}

static int sky1_udphy_wait_common_ready(struct cix_udphy *udphy);

/* Reprogram the PHY after the mode or the plug orientation has changed. */
static int sky1_udphy_reinit(struct cix_udphy *udphy)
{
	int ret;

	udphy->active_flip = udphy->flip;

	sky1_udphy_set_orientation(udphy);

	/*
	 * The APB clock is still enabled, so the block can be reset without
	 * running the full power-on sequence again.
	 */
	reset_control_assert(udphy->reset);
	reset_control_assert(udphy->preset);
	reset_control_deassert(udphy->preset);

	sky1_udphy_write_mode_table(udphy);

	reset_control_deassert(udphy->reset);

	ret = sky1_udphy_wait_common_ready(udphy);
	if (ret)
		dev_err(udphy->dev, "PMA common block not ready\n");

	return ret;
}

static int sky1_udphy_init(struct cix_udphy *udphy)
{
	int ret;

	udphy->active_flip = udphy->flip;

	sky1_udphy_set_orientation(udphy);

	/* usb rcsu reset is default deassert */
	reset_control_assert(udphy->reset);
	reset_control_assert(udphy->preset);

	ret = sky1_udphy_clk_enable(udphy->apb_clk);
	if (ret) {
		dev_err(udphy->dev, "failed to enable APB clock\n");
		return ret;
	}

	reset_control_deassert(udphy->preset);

	sky1_udphy_write_mode_table(udphy);

	reset_control_deassert(udphy->reset);

	ret = sky1_udphy_wait_common_ready(udphy);
	if (ret) {
		dev_err(udphy->dev, "PMA common block not ready\n");
		sky1_udphy_exit(udphy);
	}

	return ret;
}

static const struct cix_udphy_cfg sky1_udphy_cfg = {
	.con_dir = sky1_udphy_con_dir,
	.udphy_init = sky1_udphy_init,
	.udphy_reinit = sky1_udphy_reinit,
	.udphy_exit = sky1_udphy_exit
};

static int cix_usbdp_phy_power_on(struct cix_udphy *udphy);
static int cix_usbdp_phy_power_off(struct cix_udphy *udphy);

/*
 * Power the PHY on for DisplayPort. The caller must hold udphy->mutex and
 * have verified that udphy->next_mode contains a DisplayPort mode.
 */
static int udphy_dp_phy_power_on_locked(struct cix_udphy *udphy)
{
	int ret;

	ret = cix_usbdp_phy_power_on(udphy);
	if (ret)
		return ret;

	/*
	 * Only commit the lane count once the power-on succeeded: on failure
	 * the register table has not been switched to the requested mode, and
	 * the lane count of that mode would let the voltage programming reach
	 * lanes that still belong to USB3.
	 */
	udphy->dp_lanes = udphy_dplane_get(udphy);
	udphy->lanes_configured = false;

	/*
	 * With 4-lane DisplayPort the DP PHY owns the PMA lanes, so the USB3
	 * function cannot be active anymore even if its consumer still holds
	 * phy_init(). Drop the USB bit here so that the combo PHY can really
	 * be powered off once the DP PHY releases the lanes.
	 */
	if (udphy->next_mode == UDPHY_MODE_DP)
		udphy->cur_mode &= ~UDPHY_MODE_USB;

	phy_set_bus_width(udphy->dp_phy, udphy->dp_lanes);
	udphy->cur_mode |= UDPHY_MODE_DP;

	/*
	 * In the USB+DP modes the USB3 controller keeps using its lanes, so
	 * keep the USB mode accounted for while its consumer is initialized.
	 */
	if ((udphy->next_mode & UDPHY_MODE_USB) && udphy->u3_initialized)
		udphy->cur_mode |= UDPHY_MODE_USB;

	return 0;
}

/*
 * The PHY registers are only accessible while the PHY is powered, and the
 * lanes must not be reprogrammed while the DP PHY is using them. Apply a
 * deferred mode or orientation change as soon as both conditions are met,
 * so that the next USB3 session cannot inherit a stale configuration.
 */
static int udphy_sync_mode(struct cix_udphy *udphy)
{
	int ret;

	if (!udphy->needs_reinit || udphy->cur_mode == UDPHY_MODE_NONE ||
	    (udphy->cur_mode & UDPHY_MODE_DP))
		return 0;

	/*
	 * The DP-only table takes the lanes away from USB3, so do not keep
	 * the PHY powered for a USB3 function that is disconnected from
	 * them. The DP PHY powers the block up again, with the DP-only
	 * table, when it is powered on.
	 */
	if (udphy->next_mode == UDPHY_MODE_DP) {
		udphy->needs_reinit = false;
		udphy->cur_mode &= ~UDPHY_MODE_USB;

		if (udphy->cur_mode == UDPHY_MODE_NONE)
			return cix_usbdp_phy_power_off(udphy);

		return 0;
	}

	ret = udphy->cfg->udphy_reinit(udphy);
	if (ret) {
		dev_err(udphy->dev, "failed to reconfigure udphy\n");
		return ret;
	}

	udphy->needs_reinit = false;

	return 0;
}

/*
 * The USB3 controller might keep the PHY initialized while a 4-lane DP
 * configuration owns the lanes, and is not necessarily initialized again
 * when the connector returns to USB. Power the PHY back up from the mux
 * notification so that the controller does not end up driving an
 * unpowered PHY.
 */
static int udphy_restore_usb(struct cix_udphy *udphy)
{
	int ret;

	if (!udphy->u3_initialized || udphy->cur_mode != UDPHY_MODE_NONE ||
	    !(udphy->next_mode & UDPHY_MODE_USB))
		return 0;

	ret = cix_usbdp_phy_power_on(udphy);
	if (ret)
		return ret;

	udphy->cur_mode |= UDPHY_MODE_USB;

	return 0;
}

static int udphy_orien_sw_set(struct typec_switch_dev *sw,
			      enum typec_orientation orien)
{
	struct cix_udphy *udphy = typec_switch_get_drvdata(sw);
	bool flip;

	guard(mutex)(&udphy->mutex);

	if (orien == TYPEC_ORIENTATION_NONE)
		return 0;

	flip = (orien == TYPEC_ORIENTATION_REVERSE);
	if (udphy->flip != flip) {
		dev_dbg(udphy->dev, "plug orientation changed, re-init required\n");
		udphy->needs_reinit = true;
	}

	udphy->flip = flip;

	return udphy_sync_mode(udphy);
}

static int udphy_setup_orien_switch(struct cix_udphy *udphy)
{
	struct typec_switch_desc sw_desc = { };

	sw_desc.drvdata = udphy;
	sw_desc.fwnode = dev_fwnode(udphy->dev);
	sw_desc.set = udphy_orien_sw_set;

	udphy->sw = typec_switch_register(udphy->dev, &sw_desc);
	if (IS_ERR(udphy->sw))
		return dev_err_probe(udphy->dev, PTR_ERR(udphy->sw),
				     "failed to register orientation switch\n");

	return 0;
}

static bool usbdp_typec_is_supported_mode(struct typec_mux_state *state)
{
	/* Handle Safe State and USB State */
	if (state->mode < TYPEC_STATE_MODAL)
		return true;

	/* Handle DisplayPort Alt Mode, other alt modes are not muxed here */
	if (state->alt && state->alt->svid == USB_TYPEC_DP_SID)
		return true;

	return false;
}

static int usbdp_typec_mux_set(struct typec_mux_dev *mux,
			       struct typec_mux_state *state)
{
	struct cix_udphy *udphy = typec_mux_get_drvdata(mux);
	u8 mode;
	int ret;

	/* Ignore mux events not involving USB or DisplayPort */
	if (!usbdp_typec_is_supported_mode(state)) {
		dev_dbg(udphy->dev, "ignore mux event with mode=%lu\n",
			state->mode);
		return 0;
	}

	if (state->mode < TYPEC_STATE_MODAL) {
		/*
		 * The DP altmode driver signals the safe and USB states
		 * around a mode switch. The USB and the USB+DP modes share
		 * one register table, so keep the DP lanes available for
		 * those notifications.
		 */
		if (state->alt && state->alt->svid == USB_TYPEC_DP_SID)
			mode = UDPHY_MODE_DP_USB;
		else
			mode = UDPHY_MODE_USB;
	} else {
		switch (state->mode) {
		case TYPEC_DP_STATE_A:
		case TYPEC_DP_STATE_C:
		case TYPEC_DP_STATE_E:
			mode = UDPHY_MODE_DP;
			break;
		case TYPEC_DP_STATE_B:
		case TYPEC_DP_STATE_D:
		case TYPEC_DP_STATE_F:
			mode = UDPHY_MODE_DP_USB;
			break;
		default:
			return 0;
		}
	}

	guard(mutex)(&udphy->mutex);

	if (udphy->next_mode != mode) {
		dev_dbg(udphy->dev, "new mode: %u\n", mode);

		/*
		 * The USB and the USB+DP modes share one register table, only
		 * the DP-only mode needs a different one.
		 */
		if (mode == UDPHY_MODE_DP || udphy->next_mode == UDPHY_MODE_DP)
			udphy->needs_reinit = true;

		/*
		 * A lane count configured by the caller belongs to the mode
		 * it was configured in, so let the lane count of the new mode
		 * apply from the deferred reprogramming on.
		 */
		udphy->lanes_configured = false;
	}

	udphy->next_mode = mode;

	/*
	 * The DP controller reads the bus width before it configures the
	 * link, so report the lane count of the new mode as soon as it is
	 * known instead of waiting for the deferred reprogramming that runs
	 * from phy_configure().
	 *
	 * Do not update udphy->dp_lanes here: the register table still
	 * belongs to the previous mode until that reprogramming runs, so the
	 * outer PMA lanes may still carry the USB3 signals. The lane count
	 * used to program the voltage levels changes together with the
	 * table, otherwise a voltage update arriving in between would write
	 * DisplayPort levels to the USB3 lanes.
	 */
	if ((udphy->cur_mode & UDPHY_MODE_DP) &&
	    (udphy->next_mode & UDPHY_MODE_DP))
		phy_set_bus_width(udphy->dp_phy, udphy_dplane_get(udphy));

	/*
	 * The DP controller may have powered the PHY on before the mux
	 * notification selecting the DisplayPort mode arrived. Complete that
	 * power-on now that the lanes are available. The PHY core already
	 * holds the power reference, so keep dp_powered set when this fails
	 * and retry on the next notification.
	 */
	if (udphy->dp_powered && (udphy->next_mode & UDPHY_MODE_DP) &&
	    !(udphy->cur_mode & UDPHY_MODE_DP)) {
		ret = udphy_dp_phy_power_on_locked(udphy);
		if (ret)
			return ret;
	}

	/*
	 * A previous 4-lane DP configuration may have powered the PHY down
	 * while the USB3 controller still holds it initialized. Power it back
	 * up as soon as any mux event asks for USB again.
	 */
	ret = udphy_restore_usb(udphy);
	if (ret)
		return ret;

	return udphy_sync_mode(udphy);
}

static void udphy_orien_switch_unregister(void *data)
{
	struct cix_udphy *udphy = data;

	typec_switch_unregister(udphy->sw);
}

static int udphy_setup_typec_mux(struct cix_udphy *udphy)
{
	struct typec_mux_desc mux_desc = {};

	mux_desc.drvdata = udphy;
	mux_desc.fwnode = dev_fwnode(udphy->dev);
	mux_desc.set = usbdp_typec_mux_set;

	udphy->mux = typec_mux_register(udphy->dev, &mux_desc);
	if (IS_ERR(udphy->mux))
		return dev_err_probe(udphy->dev, PTR_ERR(udphy->mux),
				     "failed to register typec mux\n");

	return 0;
}

static void udphy_typec_mux_unregister(void *data)
{
	struct cix_udphy *udphy = data;

	typec_mux_unregister(udphy->mux);
}

static int cix_usbdp_phy_power_on(struct cix_udphy *udphy)
{
	int ret;

	if (udphy->cur_mode == udphy->next_mode && !udphy->needs_reinit)
		return 0;

	if (udphy->cur_mode == UDPHY_MODE_NONE)
		ret = udphy->cfg->udphy_init(udphy);
	else if (udphy->needs_reinit && !(udphy->cur_mode & UDPHY_MODE_DP))
		ret = udphy->cfg->udphy_reinit(udphy);
	else
		return 0;

	if (ret) {
		dev_err(udphy->dev, "failed to bring up udphy\n");
		return ret;
	}

	udphy->needs_reinit = false;

	return 0;
}

static int cix_usbdp_phy_power_off(struct cix_udphy *udphy)
{
	int ret;

	ret = udphy->cfg->udphy_exit(udphy);
	if (ret) {
		dev_err(udphy->dev, "failed to exit udphy\n");
		return ret;
	}

	udphy->cur_mode = UDPHY_MODE_NONE;

	/*
	 * The block has been fully powered down, so the next
	 * sky1_udphy_init() programs the mode table for the requested mode and
	 * plug orientation from scratch. Any reprogramming that was deferred
	 * until the lanes were free is applied there as well; do not carry the
	 * request over into the next session.
	 */
	udphy->needs_reinit = false;

	return 0;
}

static int udphy_dp_phy_power_on(struct phy *phy)
{
	struct cix_udphy *udphy = phy_get_drvdata(phy);
	int ret;

	guard(mutex)(&udphy->mutex);

	/*
	 * The mux notification that selects the DisplayPort mode may not
	 * have arrived yet, in which case the lanes cannot be configured for
	 * DisplayPort now. Remember the request and complete the power-on
	 * from the mux notification: the PHY core has already taken the
	 * power reference, so it will not call this again.
	 */
	if (!(udphy->next_mode & UDPHY_MODE_DP)) {
		udphy->dp_powered = true;
		return 0;
	}

	ret = udphy_dp_phy_power_on_locked(udphy);
	if (ret)
		return ret;

	/*
	 * The PHY core only accounts the power reference when this callback
	 * succeeds, so only remember it here. On failure the consumer is told
	 * that the PHY is not powered and may retry, and the mux path must
	 * not power the block up behind its back.
	 */
	udphy->dp_powered = true;

	return 0;
}

static int udphy_dp_phy_power_off(struct phy *phy)
{
	struct cix_udphy *udphy = phy_get_drvdata(phy);

	guard(mutex)(&udphy->mutex);

	udphy->dp_powered = false;

	if (!(udphy->cur_mode & UDPHY_MODE_DP)) {
		/*
		 * A deferred DisplayPort power-on may have failed after the
		 * register table had already been reprogrammed. Apply the
		 * pending work now that DisplayPort gives up the lanes: a
		 * DisplayPort-only mode powers the block down, and a USB+DP
		 * mode retries the reprogramming that timed out.
		 */
		udphy_sync_mode(udphy);
		return 0;
	}

	udphy->cur_mode &= ~UDPHY_MODE_DP;
	phy_set_bus_width(phy, 0);

	/*
	 * phy_power_off() keeps the power reference when the callback fails,
	 * but the DisplayPort mode and the bus width have already been
	 * released here. Do not fail the callback after that point: the
	 * reprogramming stays pending and is retried from the next mux event
	 * or power-on instead of wedging the DP PHY.
	 */
	if (udphy->cur_mode != UDPHY_MODE_NONE) {
		udphy_sync_mode(udphy);
		return 0;
	}

	/*
	 * The DP PHY was the last user, but the USB3 controller may still hold
	 * the PHY initialized. The PHY is still powered here, so account the
	 * USB mode again and only apply a deferred reprogramming instead of
	 * running the power-on sequence a second time.
	 */
	if (udphy->u3_initialized && (udphy->next_mode & UDPHY_MODE_USB)) {
		udphy->cur_mode |= UDPHY_MODE_USB;
		udphy_sync_mode(udphy);
		return 0;
	}

	return cix_usbdp_phy_power_off(udphy);
}

/*
 * Return the PMA lane the given DP lane is routed to. The two inner lanes
 * of the Type-C connector are always used first, the outer lanes are only
 * used by 4-lane DisplayPort operation.
 */
static u32 udphy_dp_lane_to_pma(struct cix_udphy *udphy, u32 lane)
{
	if (udphy->active_flip)
		return lane ^ 1;

	return (lane + 2) & 3;
}

static int udphy_dp_phy_verify_link_rate(struct phy_configure_opts_dp *dp)
{
	switch (dp->link_rate) {
	case 1620:
	case 2700:
	case 5400:
	case 8100:
		return 0;
	default:
		return -EINVAL;
	}
}

static int udphy_dp_phy_verify_lanes(struct cix_udphy *udphy,
				     struct phy_configure_opts_dp *dp)
{
	if (dp->lanes > udphy_dplane_get(udphy))
		return -EINVAL;

	switch (dp->lanes) {
	case 1:
	case 2:
	case 4:
		return 0;
	default:
		return -EINVAL;
	}
}

/*
 * Lane count that applies once the deferred reprogramming has switched the
 * register table to the requested mode. A lane count configured by the
 * caller only applies to the mode it was configured in, so fall back to the
 * lanes the new mode assigns to DisplayPort when the mode has changed since.
 */
static u8 udphy_dp_lanes_after_reinit(struct cix_udphy *udphy)
{
	if (!udphy->lanes_configured)
		return udphy_dplane_get(udphy);

	return min_t(u8, udphy->dp_lanes, udphy_dplane_get(udphy));
}

/*
 * If changing voltages is required, check swing and pre-emphasis
 * levels, per-lane.
 */
static int udphy_dp_phy_verify_voltages(struct cix_udphy *udphy,
					struct phy_configure_opts_dp *dp)
{
	int lanes;
	int i;

	/*
	 * When the deferred reprogramming runs in this call, the lane count
	 * may change before the voltages are applied, so validate the lane
	 * count that will actually be used.
	 */
	if (dp->set_lanes)
		lanes = dp->lanes;
	else if (dp->set_rate && udphy->needs_reinit)
		lanes = udphy_dp_lanes_after_reinit(udphy);
	else
		lanes = udphy->dp_lanes;

	/*
	 * The deferred reprogramming runs from the rate-setting call, so as
	 * long as it is still pending after this call, the register table
	 * belongs to the previous mode and only the lanes that the table
	 * assigns to DisplayPort may be programmed.
	 */
	if (udphy->needs_reinit && !dp->set_rate)
		lanes = min(lanes, udphy->cur_dplane);

	for (i = 0; i < lanes; i++) {
		if (dp->voltage[i] > 3 || dp->pre[i] > 3)
			return -EINVAL;

		/*
		 * Sum of voltage swing and pre-emphasis levels cannot
		 * exceed 3.
		 */
		if (dp->voltage[i] + dp->pre[i] > 3)
			return -EINVAL;
	}

	return 0;
}

static int sky1_udphy_wait_common_ready(struct cix_udphy *udphy)
{
	u32 val;

	return readl_poll_timeout(udphy->base + PHY_PMA_CMN_CTRL1 * 4, val,
				  val & PHY_PMA_CMN_CTRL1_CMN_READY_BIT,
				  UDPHY_POLL_SLEEP_US, UDPHY_POLL_TIMEOUT_US);
}

static int sky1_udphy_wait_pll1(struct cix_udphy *udphy, u32 mask)
{
	u32 val;

	return readl_poll_timeout(udphy->base + PHY_PMA_CMN_CTRL2 * 4, val,
				  val & mask, UDPHY_POLL_SLEEP_US,
				  UDPHY_POLL_TIMEOUT_US);
}

static int udphy_dp_phy_set_rate(struct cix_udphy *udphy,
				 struct phy_configure_opts_dp *dp)
{
	const struct phy_link_cfg *conf;
	u32 i;
	int ret;

	switch (dp->link_rate) {
	case 1620:
		conf = &link_cfg[0];
		break;
	case 2700:
		conf = &link_cfg[1];
		break;
	case 5400:
		conf = &link_cfg[2];
		break;
	case 8100:
		conf = &link_cfg[3];
		break;
	default:
		return -EINVAL;
	}

	dev_dbg(udphy->dev, "lane %u, rate %u\n", udphy->dp_lanes,
		dp->link_rate);

	/*
	 * Disable PLL1 and wait until the request has been processed: the VCO
	 * calibration and lock timers of the mode tables take more than the
	 * short delay a reprogramming of a running PLL would leave.
	 */
	udphy_update_bits(udphy, PHY_PMA_PLL_CTRL, BIT(1), 0x0);
	ret = sky1_udphy_wait_pll1(udphy, PHY_PMA_CMN_CTRL2_PLL1_DISABLED_BIT);
	if (ret) {
		dev_err(udphy->dev, "failed to disable PLL1\n");
		return ret;
	}

	udphy_write_table(udphy, conf->seq, conf->num_seq);

	/*
	 * Program the divider of every lane assigned to DisplayPort, not just
	 * the lanes of the previous configuration: the caller may raise the
	 * lane count in a separate phy_configure() call, without repeating the
	 * rate update.
	 */
	for (i = 0; i < udphy_dplane_get(udphy); i++) {
		u32 lane = udphy_dp_lane_to_pma(udphy, i);
		u32 reg = XCVR_DIAG_HSCLK_DIV_LANE0 + lane * PHY_LANE_STRIDE;

		writel(conf->hsclk_div, udphy->base + reg * 4);
	}

	writel(conf->pll_intdiv, udphy->base + CMN_PLL1_INTDIV_M0 * 4);
	writel(conf->pll_fracdivl, udphy->base + CMN_PLL1_FRACDIVL_M0 * 4);
	writel(conf->pll_high_thr, udphy->base + CMN_PLL1_HIGH_THR_M0 * 4);
	writel(conf->clk_sel, udphy->base + CMN_PDIAG_PLL1_CLK_SEL_M0 * 4);

	/*
	 * The mode tables enable spread-spectrum modulation unconditionally;
	 * only use it when the sink supports downspread.
	 */
	writel(dp->ssc ? 0x0001 : 0x0000,
	       udphy->base + CMN_PLL1_SS_CTRL1_M0 * 4);

	udphy_update_bits(udphy, PHY_PMA_PLL_CTRL, BIT(1), BIT(1));
	ret = sky1_udphy_wait_pll1(udphy, PHY_PMA_CMN_CTRL2_PLL1_READY_BIT);
	if (ret) {
		dev_err(udphy->dev, "PLL1 failed to become ready\n");
		return ret;
	}

	return 0;
}

static void udphy_dp_phy_set_lane(struct cix_udphy *udphy, u32 lane,
				  const struct phy_voltage_conf *cfg)
{
	u32 base = lane * PHY_LANE_STRIDE;

	udphy_update_bits(udphy, TX_DIAG_ACYA_LANE0 + base, BIT(0), 0x1);
	writel(cfg->tx_txcc_ctrl,
	       udphy->base + (TX_TXCC_CTRL_LANE0 + base) * 4);
	writel(cfg->drv_diag_tx_drv,
	       udphy->base + (DRV_DIAG_TX_DRV_LANE0 + base) * 4);
	writel(cfg->tx_txcc_mgnfc_mult_000,
	       udphy->base + (TX_TXCC_MGNFS_MULT_000_LANE0 + base) * 4);
	writel(cfg->tx_txcc_cpost_mult_00,
	       udphy->base + (TX_TXCC_CPOST_MULT_00_LANE0 + base) * 4);
	udphy_update_bits(udphy, TX_DIAG_ACYA_LANE0 + base, BIT(0), 0x0);
}

static int udphy_dp_phy_set_voltages(struct cix_udphy *udphy,
				     struct phy_configure_opts_dp *dp)
{
	u32 i;
	u8 lanes = udphy->dp_lanes;

	/*
	 * The lane count may already be the one of the new mode, while the
	 * register table still belongs to the previous mode until the
	 * deferred reprogramming runs. Do not program DisplayPort levels
	 * onto lanes that still carry USB3 signals in that case.
	 */
	if (udphy->needs_reinit)
		lanes = min_t(u8, lanes, udphy->cur_dplane);

	for (i = 0; i < lanes; i++) {
		const struct phy_voltage_conf *cfg =
			&volt_cfg[dp->voltage[i] * 4 + dp->pre[i]];

		dev_dbg(udphy->dev, "lane %u, vs %u, pe %u\n", i,
			dp->voltage[i], dp->pre[i]);

		udphy_dp_phy_set_lane(udphy, udphy_dp_lane_to_pma(udphy, i),
				      cfg);
	}

	return 0;
}

static int udphy_dp_phy_configure(struct phy *phy,
				  union phy_configure_opts *opts)
{
	struct cix_udphy *udphy = phy_get_drvdata(phy);
	struct phy_configure_opts_dp *dp = &opts->dp;
	int ret;

	guard(mutex)(&udphy->mutex);

	/*
	 * The PHY registers are only clocked while the PHY is up, so there is
	 * nothing that can be programmed before the link has been powered on.
	 */
	if (!(udphy->cur_mode & UDPHY_MODE_DP)) {
		dev_dbg(udphy->dev, "PHY is down, ignoring configuration\n");
		return 0;
	}

	/*
	 * The connector may have left the DisplayPort alt mode while the DP
	 * controller still holds the PHY powered.  The lanes no longer belong
	 * to DisplayPort in that case, so ignore the stale configuration
	 * request and let udphy_dp_phy_power_off() apply the deferred reinit.
	 */
	if (!(udphy->next_mode & UDPHY_MODE_DP)) {
		dev_dbg(udphy->dev, "connector left DP mode, ignoring configuration\n");
		return 0;
	}

	if (dp->set_rate) {
		ret = udphy_dp_phy_verify_link_rate(dp);
		if (ret)
			return ret;
	}

	if (dp->set_lanes) {
		ret = udphy_dp_phy_verify_lanes(udphy, dp);
		if (ret)
			return ret;
	}

	if (dp->set_voltages) {
		ret = udphy_dp_phy_verify_voltages(udphy, dp);
		if (ret)
			return ret;
	}

	/*
	 * The mode or the plug orientation may have changed while the DP PHY
	 * was already powered with the previous configuration, in which case
	 * the reprogramming was deferred until the lanes are free. Reprogram
	 * the PHY from the rate-setting call, which starts every link
	 * training run, and not from the voltage updates that follow it:
	 * resetting the block there would wipe the training progress.
	 * Otherwise the link would be trained against the previous lane
	 * mapping.
	 */
	if (dp->set_rate && udphy->needs_reinit) {
		ret = udphy->cfg->udphy_reinit(udphy);
		if (ret) {
			dev_err(udphy->dev, "failed to reconfigure udphy\n");
			return ret;
		}

		udphy->needs_reinit = false;

		/*
		 * The lane count configured in the previous mode only applies
		 * to that mode, so let the new mode's lane count apply unless
		 * the caller configured one for this mode already. Keep the
		 * bus width in sync as udphy_dp_phy_power_on() does.
		 */
		udphy->dp_lanes = udphy_dp_lanes_after_reinit(udphy);

		phy_set_bus_width(phy, udphy_dplane_get(udphy));

		if (udphy->next_mode == UDPHY_MODE_DP)
			udphy->cur_mode &= ~UDPHY_MODE_USB;
		else if (udphy->u3_initialized)
			udphy->cur_mode |= UDPHY_MODE_USB;
	}

	/* All of the options are valid, so they can be applied now. */
	if (dp->set_lanes) {
		udphy->dp_lanes = dp->lanes;
		udphy->lanes_configured = true;
	}

	if (dp->set_rate) {
		ret = udphy_dp_phy_set_rate(udphy, dp);
		if (ret) {
			dev_err(udphy->dev, "failed to set DP link rate\n");
			return ret;
		}
	}

	if (dp->set_voltages) {
		ret = udphy_dp_phy_set_voltages(udphy, dp);
		if (ret) {
			dev_err(udphy->dev, "failed to set DP voltages\n");
			return ret;
		}
	}

	return 0;
}

static const struct phy_ops cix_dp_phy_ops = {
	.power_on	= udphy_dp_phy_power_on,
	.power_off	= udphy_dp_phy_power_off,
	.configure	= udphy_dp_phy_configure,
	.owner		= THIS_MODULE,
};

static int cix_u3phy_init(struct phy *phy)
{
	struct cix_udphy *udphy = phy_get_drvdata(phy);
	bool was_initialized;
	int ret;

	guard(mutex)(&udphy->mutex);

	/*
	 * Remember that the USB3 controller holds the PHY initialized even
	 * while the current mode does not allow USB3, so that the PHY can be
	 * powered back up when the connector returns to USB.
	 */
	was_initialized = udphy->u3_initialized;
	udphy->u3_initialized = true;

	if (!(udphy->next_mode & UDPHY_MODE_USB))
		return 0;

	ret = cix_usbdp_phy_power_on(udphy);
	if (ret) {
		/*
		 * set_mode() retries the pending reprogramming of an
		 * already initialized controller and cdns3 ignores its error
		 * and keeps using the PHY without calling phy_exit(), so only
		 * clear the flag when this call is the one that set it.
		 */
		udphy->u3_initialized = was_initialized;
		return ret;
	}

	udphy->cur_mode |= UDPHY_MODE_USB;

	return 0;
}

static int cix_u3phy_exit(struct phy *phy)
{
	struct cix_udphy *udphy = phy_get_drvdata(phy);

	guard(mutex)(&udphy->mutex);

	udphy->u3_initialized = false;

	if (!(udphy->cur_mode & UDPHY_MODE_USB))
		return 0;

	udphy->cur_mode &= ~UDPHY_MODE_USB;

	if (udphy->cur_mode == UDPHY_MODE_NONE)
		return cix_usbdp_phy_power_off(udphy);

	return 0;
}

static int cix_u3phy_set_mode(struct phy *phy, enum phy_mode mode, int submode)
{
	/*
	 * The USB3 controller calls set_mode() when the data role changes.
	 * The PHY does not distinguish host from device mode, so a valid mode
	 * only has to keep the block powered, while PHY_MODE_INVALID powers it
	 * down when the role goes away.
	 */
	if (mode == PHY_MODE_INVALID)
		return cix_u3phy_exit(phy);

	return cix_u3phy_init(phy);
}

static const struct phy_ops cix_u3phy_ops = {
	.init		= cix_u3phy_init,
	.set_mode	= cix_u3phy_set_mode,
	.exit		= cix_u3phy_exit,
	.owner		= THIS_MODULE,
};

/*
 * PHY lane to PMA lane mapping for a normal plug orientation
 *
 * PMA LANE     C       D                 E
 * 0          DP TX2   USB TX0          DP TX2
 * 1          DP TX3   USB RX0          DP TX3
 * 2          DP TX0   USB RX1/DP TX0   DP TX0
 * 3          DP TX1   USB TX1/DP TX1   DP TX1
 *
 * PHY lane to PMA lane mapping for a flipped plug orientation
 *
 * PMA LANE     C       D                 E
 * 0          DP TX1   USB TX1/DP TX1   DP TX1
 * 1          DP TX0   USB RX1/DP TX0   DP TX0
 * 2          DP TX3   USB RX0          DP TX3
 * 3          DP TX2   USB TX0          DP TX2
 */
static void udphy_set_default_mode(struct cix_udphy *udphy)
{
	udphy->cur_mode = UDPHY_MODE_NONE;

	/* Until the connector driver reports the alt mode, expose both. */
	udphy->next_mode = UDPHY_MODE_DP_USB;
}

static struct phy *cix_udphy_phy_xlate(struct device *dev,
				       const struct of_phandle_args *args)
{
	struct cix_udphy *udphy = dev_get_drvdata(dev);

	if (args->args_count != 1)
		return ERR_PTR(-EINVAL);

	switch (args->args[0]) {
	case PHY_TYPE_USB3:
		return udphy->u3_phy;
	case PHY_TYPE_DP:
		return udphy->dp_phy;
	}

	return ERR_PTR(-EINVAL);
}

/*
 * Power the block down when the driver goes away. This runs as a devres
 * action registered before the Type-C switch, the mux and the PHY provider,
 * so the reverse teardown order unregisters them first and the PHY is the
 * last thing to be touched: a Type-C notification racing with the unbind can
 * no longer re-enable the APB clock or release the resets afterwards.
 */
static void cix_udphy_exit_action(void *data)
{
	struct cix_udphy *udphy = data;

	guard(mutex)(&udphy->mutex);

	if (udphy->cur_mode != UDPHY_MODE_NONE) {
		udphy->cfg->udphy_exit(udphy);
		udphy->cur_mode = UDPHY_MODE_NONE;
	}
}

static int cix_udphy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct phy_provider *phy_provider;
	struct cix_udphy *udphy;
	u32 id;
	int ret;

	udphy = devm_kzalloc(dev, sizeof(*udphy), GFP_KERNEL);
	if (!udphy)
		return -ENOMEM;

	dev_set_drvdata(dev, udphy);
	udphy->dev = dev;
	udphy_set_default_mode(udphy);

	udphy->s5_syscon =
		syscon_regmap_lookup_by_phandle_args(np, "cix,s5-syscon", 1,
						     &id);
	if (IS_ERR(udphy->s5_syscon))
		return dev_err_probe(dev, PTR_ERR(udphy->s5_syscon),
				     "failed to get S5 syscon\n");

	if (id >= ARRAY_SIZE(sky1_udphy_con_dir))
		return dev_err_probe(dev, -EINVAL,
				     "invalid S5 syscon id\n");

	udphy->id = id;

	udphy->cfg = device_get_match_data(dev);
	if (!udphy->cfg)
		return dev_err_probe(dev, -EINVAL,
				     "failed to get match data\n");

	udphy->reset = devm_reset_control_get_exclusive(dev, "core");
	if (IS_ERR(udphy->reset))
		return dev_err_probe(dev, PTR_ERR(udphy->reset),
				     "failed to get reset\n");

	udphy->preset = devm_reset_control_get_exclusive(dev, "apb");
	if (IS_ERR(udphy->preset))
		return dev_err_probe(dev, PTR_ERR(udphy->preset),
				     "failed to get preset\n");

	udphy->apb_clk = devm_clk_get(dev, NULL);
	if (IS_ERR(udphy->apb_clk))
		return dev_err_probe(dev, PTR_ERR(udphy->apb_clk),
				     "failed to get APB clock\n");

	udphy->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(udphy->base))
		return dev_err_probe(dev, PTR_ERR(udphy->base),
				     "failed to remap registers\n");

	ret = devm_mutex_init(dev, &udphy->mutex);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize mutex\n");

	udphy->u3_phy = devm_phy_create(dev, NULL, &cix_u3phy_ops);
	if (IS_ERR(udphy->u3_phy))
		return dev_err_probe(dev, PTR_ERR(udphy->u3_phy),
				     "failed to create USB3 PHY\n");

	phy_set_drvdata(udphy->u3_phy, udphy);

	udphy->dp_phy = devm_phy_create(dev, NULL, &cix_dp_phy_ops);
	if (IS_ERR(udphy->dp_phy))
		return dev_err_probe(dev, PTR_ERR(udphy->dp_phy),
				     "failed to create DP PHY\n");

	phy_set_drvdata(udphy->dp_phy, udphy);
	udphy->dp_phy->attrs.max_link_rate = 8100;

	/*
	 * Register the power-down action before the Type-C switch, the mux and
	 * the PHY provider, so that the reverse devres teardown unregisters
	 * them before it powers the block down.
	 */
	ret = devm_add_action_or_reset(dev, cix_udphy_exit_action, udphy);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to add power-down action\n");

	/*
	 * Register with the Type-C class before publishing the PHY provider.
	 * The switch and mux callbacks only need the PHYs created above, and
	 * a consumer can obtain a PHY as soon as the provider is published, so
	 * nothing that can fail may follow the publication.
	 */
	if (device_property_present(dev, "orientation-switch")) {
		ret = udphy_setup_orien_switch(udphy);
		if (ret)
			return ret;

		ret = devm_add_action_or_reset(dev,
					       udphy_orien_switch_unregister,
					       udphy);
		if (ret)
			return ret;
	}

	if (device_property_present(dev, "mode-switch")) {
		ret = udphy_setup_typec_mux(udphy);
		if (ret)
			return ret;

		ret = devm_add_action_or_reset(dev, udphy_typec_mux_unregister,
					       udphy);
		if (ret)
			return ret;
	}

	phy_provider = devm_of_phy_provider_register(dev, cix_udphy_phy_xlate);
	if (IS_ERR(phy_provider))
		return dev_err_probe(dev, PTR_ERR(phy_provider),
				     "failed to register PHY provider\n");

	return 0;
}

static const struct of_device_id cix_udphy_dt_match[] = {
	{
		.compatible = "cix,sky1-usbdp-phy",
		.data = &sky1_udphy_cfg
	},
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, cix_udphy_dt_match);

static struct platform_driver cix_udphy_driver = {
	.probe		= cix_udphy_probe,
	.driver		= {
		.name	= "cix-usbdp-phy",
		.of_match_table = cix_udphy_dt_match,
		/*
		 * The Type-C switch, the mux and the PHYs outlive the driver
		 * state in the consumers, and the Type-C class dereferences the
		 * parent driver when the consumer releases its reference, so a
		 * sysfs unbind would free the state under them. Only let the
		 * driver core remove the device.
		 */
		.suppress_bind_attrs = true,
	},
};

module_platform_driver(cix_udphy_driver);

MODULE_AUTHOR("Chao Zeng <chao.zeng@cixtech.com>");
MODULE_DESCRIPTION("CIX Sky1 USB/DP combo PHY driver");
MODULE_LICENSE("GPL");
