// SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause

#include <linux/iopoll.h>
#include <linux/types.h>

#include "atc.h"

#define AUS_COMMON_SHIM_BLK_BIAS_REG 0x0a00
#define AUS_COMMON_SHIM_BLK_BIAS_REG_BGBIAS_OV BIT(1)

#define AUS_COMMON_DIG_RCAL1 0x804
#define AUS_COMMON_DIG_RCAL1_ALL_CODES_DONE BIT(0)

#define ATCPHY_EVT_USB2_CTL 0x0
#define ATCPHY_EVT_USB2_CTL_EVT_EN 0x1
#define ATCPHY_EVT_USB2_CTL_LOAD_CNT 0x8

#define ACIOPHY_BIST_MAC_USBPHY_STATUS2 0x17080
#define ACIOPHY_BIST_MAC_USBPHY_STATUS2_LN0_PHY_STATUS2 BIT(7)

#define ACIOPHY_BIST_CFG1 0x17000
#define ACIOPHY_BIST_CFG1_CLOCK_EN BIT(0)
#define ACIOPHY_BIST_CFG1_USB_EN BIT(2)

#define ACIOPHY_BIST_CFG2 0x17004
#define ACIOPHY_BIST_CFG2_LN0_PHY_STATUS_RE BIT(2)

#define ACIOPHY_BIST_MAC_USBPHY_CFG_OV1 0x17088
#define ACIOPHY_BIST_MAC_USBPHY_CFG_OV1_LN0_PIPE_RESET_N_OV 0x100000
#define ACIOPHY_BIST_MAC_USBPHY_CFG_OV1_LN0_PWR_DOWN_OV GENMASK(26, 25)

#define ACIOPHY_BIST_MAC_USBPHY_CFG_OV2 0x1708c
#define ACIOPHY_BIST_MAC_USBPHY_CFG_OV2_LN0_RESET_N_OV 0x200
#define ACIOPHY_BIST_MAC_USBPHY_CFG_OV2_LN0_PWR_DOWN_OV 0x20

/* LPDPTX registers */
#define LN_AUSPMA_TX_TOP_EQ1 0x0050
#define LN_AUSPMA_TX_TOP_EQ17 0x00d0
#define LN_AUSPMA_TX_TOP_EQ18 0x00d4
#define LN_AUSPMA_RX_TOP_EQ1 0x0210
#define LN_AUSPMA_RX_TOP_EQ17 0x0244
#define LN_AUSPMA_RX_TOP_EQ18 0x0248

#define LN_EQ_SWING GENMASK(3, 0)
#define LN_EQ_SWING_LSB GENMASK(15, 14)
#define LN_EQ_SWING_OV BIT(28)
#define LN_EQ_AUTO_CTRL_DP BIT(20)
/* Deemphasis and override bits; individual fields unknown */
#define LN_EQ_DEEMPH_FIELDS GENMASK(18, 0)

#define LN_AUSPMA_TX_SHM_MAIN2 0x0004
#define LN_MAIN2_BYTECLK_SYNC_SEL BIT(24)
#define LN_MAIN2_BYTECLK_SYNC_SEL_OV BIT(25)
#define LN_MAIN2_BYTECLK_SYNC_EN BIT(28)
#define LN_MAIN2_BYTECLK_SYNC_EN_OV BIT(29)

#define LN_AUSPMA_TX_SHM_MAIN4 0x000c
#define LN_MAIN4_DIV2_4_EN GENMASK(25, 24)
#define LN_MAIN4_DIV2_4_EN_OV BIT(26)

#define LN_AUSPMA_TX_SHM_MAIN5 0x0010
#define LN_MAIN5_CLK_EN BIT(9)
#define LN_MAIN5_CLK_EN_OV BIT(10)

#define LN_AUSPMA_TX_SHM_CLKMON1 0x001c
#define LN_CLKMON1_HIZ BIT(22)
#define LN_CLKMON1_HIZ_OV BIT(23)

#define LN_AUSPMA_RX_TOP_TXMODE 0x0160
#define LN_AUSPMA_RX_TOP_AFE1 0x01d4
#define LN_AFE1_DIV20_RESET_N_OV BIT(0)
#define LN_AFE1_DIV20_RESET_N BIT(1)
#define LN_AUSPMA_RX_TOP_DCO1 0x01dc
#define LN_DCO1_LPBKIN_RECOVERED_DATA GENMASK(16, 15)

#define LN_AUSPMA_RX_SHM_CTLE2 0x0030
#define LN_CTLE2_TX_CLK_EN BIT(10)
#define LN_CTLE2_TX_CLK_EN_OV BIT(11)

#define LN_AUSPMA_RX_SHM_DFE101 0x0064
#define LN_DFE101_DFEH1FB_EN BIT(2)
#define LN_DFE101_DFEH1FB_EN_OV BIT(3)
#define LN_DFE101_DTVREG_ADJUST_FIELDS GENMASK(15, 10)

#define LN_AUSPMA_RX_SHM_DFE111 0x0068
#define LN_DFE111_DTVREG_BIG_EN BIT(5)
#define LN_DFE111_DTVREG_BIG_EN_OV BIT(6)
#define LN_DFE111_DTVREG_SMALL_EN BIT(7)
#define LN_DFE111_DTVREG_SMALL_EN_OV BIT(8)

#define LN_AUSPMA_RX_SHM_DFE121 0x006c
#define LN_DFE121_TX_BYTECLK_SYNC_CLR BIT(9)
#define LN_DFE121_TX_BYTECLK_SYNC_CLR_OV BIT(10)
#define LN_DFE121_TX_BYTECLK_SYNC_EN BIT(11)
#define LN_DFE121_TX_HRCLK_SEL BIT(13)
#define LN_DFE121_TX_HRCLK_SEL_OV BIT(14)
#define LN_DFE121_TX_PBIAS_EN BIT(15)
#define LN_DFE121_TX_PBIAS_EN_OV BIT(16)

#define LN_AUSPMA_RX_SHM_SAVOS161 0x00a4
#define LN_SAVOS161_RXTERM_EN BIT(0)
#define LN_SAVOS161_RXTERM_EN_OV BIT(1)

#define LN_AUSPMA_RX_SHM_TERM191 0x00a8
#define LN_TERM191_TX_TEST_EN BIT(15)
#define LN_TERM191_TX_TEST_EN_OV BIT(16)
#define LN_TERM191_TX_EN BIT(17)
#define LN_TERM191_TX_EN_OV BIT(18)
#define LN_TERM191_TX_DIV2_EN GENMASK(20, 19)
#define LN_TERM191_TX_DIV2_EN_OV BIT(21)
#define LN_TERM191_TX_DIV2_RST BIT(22)
#define LN_TERM191_TX_DIV2_RST_OV BIT(23)

#define LN_AUSPMA_RX_SHM_VREF221 0x00d4
/* Adjust, filter and enable overrides; individual fields unknown */
#define LN_VREF221_INIT_FIELDS (GENMASK(20, 16) | GENMASK(12, 7))
#define LN_VREF221_BIAS_FIELDS GENMASK(15, 13)
#define LN_VREF221_EN BIT(16)
#define LN_VREF221_FILTER_ADJUST GENMASK(19, 18)

#define LN_AUSPMA_RX_SHM_VREF231 0x00d8
#define LN_VREF231_BOOST_CTRL GENMASK(1, 0)
#define LN_VREF231_BOOST_CTRL_OV BIT(2)

#define LN_AUSPMA_RX_SHM_VREG1 0x00dc
#define LN_VREG1_DTVREG_POWER_MODE GENMASK(4, 3)

#define LN_AUSPMA_TX_SHM_LDOCLK1 0x0044
#define LN_LDOCLK1_VREG_ADJ GENMASK(10, 6)
#define LN_LDOCLK1_VREF_EN BIT(12)
#define LN_LDOCLK1_VREF_FILTER_BOOST (GENMASK(18, 17) | GENMASK(15, 14))
#define LN_LDOCLK1_BYPASS_SMALL BIT(20)
#define LN_LDOCLK1_BYPASS_BIG BIT(22)
#define LN_LDOCLK1_EN_SMALL BIT(24)
#define LN_LDOCLK1_EN_BIG BIT(26)

#define ACIOPHY_CROSSBAR_T8122 0x64

#define ACIOPHY_LANE_MODE_T8122 0x60

/* T8122 DisplayPort registers; power bit names inferred from the sequences */
#define ACIOPHY_CFG1 0x000c
#define ACIOPHY_SLEEP_CTRL_T8122 0x010c
#define ACIOPHY_TX_SLEEP_BIG(lane) BIT(lane)
#define ACIOPHY_TX_SLEEP_BIG_OV(lane) BIT(2 + (lane))
#define ACIOPHY_TX_SLEEP_SMALL(lane) BIT(4 + (lane))
#define ACIOPHY_TX_SLEEP_SMALL_OV(lane) BIT(6 + (lane))
#define ACIOPHY_TX_CLAMP(lane) BIT(8 + (lane))
#define ACIOPHY_TX_CLAMP_OV(lane) BIT(10 + (lane))
#define ACIOPHY_RXTX_SLEEP_BIG(lane) BIT(lane)
#define ACIOPHY_RXTX_SLEEP_BIG_OV(lane) BIT(2 + (lane))
#define ACIOPHY_RXTX_SLEEP_SMALL(lane) BIT(4 + (lane))
#define ACIOPHY_RXTX_SLEEP_SMALL_OV(lane) BIT(6 + (lane))
#define ACIOPHY_RX_SLEEP_BIG(lane) BIT(6 + (lane))
#define ACIOPHY_RX_SLEEP_BIG_OV(lane) BIT(8 + (lane))
#define ACIOPHY_RX_SLEEP_SMALL(lane) BIT(10 + (lane))
#define ACIOPHY_RX_SLEEP_SMALL_OV(lane) BIT(12 + (lane))
#define ACIOPHY_RX_CLAMP(lane) BIT(14 + (lane))
#define ACIOPHY_RX_CLAMP_OV(lane) BIT(16 + (lane))

#define AUSPLL_BGR_T8122 0x2218
#define AUSPLL_FREQ_CFG_T8122 0x2234
#define AUSPLL_CLKOUT_MASTER_PCLK_DRVR_EN_T8122 BIT(3)
#define ACIOPHY_DP_PCLK_STAT_T8122 0x7034

/* T8122 AUX registers (core window) */
#define AUX_TOP_CTRL 0x16000
#define AUX_TOP_PWRDN BIT(0)
#define AUX_SHM_PWR 0x16400
#define AUX_SLEEP_SML_OV BIT(0)
#define AUX_SLEEP_SML BIT(1)
#define AUX_SLEEP_BIG_OV BIT(2)
#define AUX_SLEEP_BIG BIT(3)
#define AUX_CLAMP_OV BIT(8)
#define AUX_CLAMP BIT(9)

static const struct {
	u8 vclk_op_divn;
	bool vclk_pre_divn;
} dp_lr_config_t8122[] = {
	[ATCPHY_DP_LINK_RATE_RBR] = {
		.vclk_op_divn = 1,
		.vclk_pre_divn = false,
	},
	[ATCPHY_DP_LINK_RATE_HBR] = {
		.vclk_op_divn = 1,
		.vclk_pre_divn = false,
	},
	[ATCPHY_DP_LINK_RATE_HBR2] = {
		.vclk_op_divn = 1,
		.vclk_pre_divn = true,
	},
	[ATCPHY_DP_LINK_RATE_HBR3] = {
		.vclk_op_divn = 1,
		.vclk_pre_divn = true,
	},
};

static void atcphy_configure_pipehandler_usb3_host_t8122(struct apple_atcphy *atcphy)
{
	int ret;
	u32 reg;

	core_set32(atcphy, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_CLOCK_EN);
	/* This should be a mask, but unsure what bits should be cleared */
	writel(ACIOPHY_BIST_MAC_USBPHY_CFG_OV1_LN0_PIPE_RESET_N_OV |
	       FIELD_PREP(ACIOPHY_BIST_MAC_USBPHY_CFG_OV1_LN0_PWR_DOWN_OV, 2),
	       atcphy->regs.core + ACIOPHY_BIST_MAC_USBPHY_CFG_OV1);
	/* This should be a mask, but unsure what bits should be cleared */
	writel(ACIOPHY_BIST_MAC_USBPHY_CFG_OV2_LN0_RESET_N_OV |
	       ACIOPHY_BIST_MAC_USBPHY_CFG_OV2_LN0_PWR_DOWN_OV,
	       atcphy->regs.core + ACIOPHY_BIST_MAC_USBPHY_CFG_OV2);
	core_set32(atcphy, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
	ret = readl_poll_timeout(atcphy->regs.core + ACIOPHY_BIST_CFG1, reg,
				 (reg & ACIOPHY_BIST_CFG1_USB_EN), 10, 10000);
	if (ret)
		dev_warn(atcphy->dev,
			 "Timed out waiting for ACIOPHY_BIST_CFG1_USB_EN\n");
	core_clear32(atcphy, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
	ret = readl_poll_timeout(atcphy->regs.core + ACIOPHY_BIST_MAC_USBPHY_STATUS2, reg,
				 !(reg & ACIOPHY_BIST_MAC_USBPHY_STATUS2_LN0_PHY_STATUS2),
				 10, 10000);
	if (ret)
		dev_warn(atcphy->dev,
			 "Timed out waiting for ACIOPHY_BIST_MAC_USBPHY_STATUS2_LN0_PHY_STATUS2\n");

	core_set32(atcphy, ACIOPHY_BIST_CFG2, ACIOPHY_BIST_CFG2_LN0_PHY_STATUS_RE);
	udelay(10);
	core_clear32(atcphy, ACIOPHY_BIST_CFG2, ACIOPHY_BIST_CFG2_LN0_PHY_STATUS_RE);
	core_mask32(atcphy, ACIOPHY_BIST_MAC_USBPHY_CFG_OV1,
		    ACIOPHY_BIST_MAC_USBPHY_CFG_OV1_LN0_PWR_DOWN_OV,
		    FIELD_PREP(ACIOPHY_BIST_MAC_USBPHY_CFG_OV1_LN0_PWR_DOWN_OV, 3));

	/* there is a read and write of ACIOPHY_BIST_MAC_USBPHY_CFG_OV2 here with same values */
	udelay(10);
	core_set32(atcphy, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
	ret = readl_poll_timeout(atcphy->regs.core + ACIOPHY_BIST_CFG1, reg,
				 (reg & ACIOPHY_BIST_CFG1_USB_EN), 10, 10000);
	if (ret)
		dev_warn(atcphy->dev,
			 "Timed out waiting for ACIOPHY_BIST_CFG1_USB_EN 2nd toggle\n");
	core_clear32(atcphy, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
	ret = readl_poll_timeout(atcphy->regs.core + ACIOPHY_BIST_MAC_USBPHY_STATUS2, reg,
				 !(reg & ACIOPHY_BIST_MAC_USBPHY_STATUS2_LN0_PHY_STATUS2),
				 10, 10000);
	if (ret)
		dev_warn(atcphy->dev,
			 "Timed out waiting for ACIOPHY_BIST_MAC_USBPHY_STATUS2_LN0_PHY_STATUS2 2nd time\n");
	core_set32(atcphy, ACIOPHY_BIST_CFG2, ACIOPHY_BIST_CFG2_LN0_PHY_STATUS_RE);
	udelay(10);
	core_clear32(atcphy, ACIOPHY_BIST_CFG2, ACIOPHY_BIST_CFG2_LN0_PHY_STATUS_RE);

	atcphy_clear_nonselected_phy_reset(atcphy);

	core_clear32(atcphy, ACIOPHY_BIST_MAC_USBPHY_CFG_OV2,
		     ACIOPHY_BIST_MAC_USBPHY_CFG_OV2_LN0_RESET_N_OV |
		     ACIOPHY_BIST_MAC_USBPHY_CFG_OV2_LN0_PWR_DOWN_OV);
	core_set32(atcphy, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
	ret = readl_poll_timeout(atcphy->regs.core + ACIOPHY_BIST_CFG1, reg,
				 (reg & ACIOPHY_BIST_CFG1_USB_EN), 10, 10000);
	if (ret)
		dev_warn(atcphy->dev,
			 "Timed out waiting for ACIOPHY_BIST_CFG1_USB_EN 3rd toggle\n");
	core_clear32(atcphy, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
	core_clear32(atcphy, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_CLOCK_EN);
}

static int atcphy_dp_poll(struct apple_atcphy *atcphy, u32 reg, u32 mask, u32 expected)
{
	u32 value;
	int ret;

	lockdep_assert_held(&atcphy->lock);
	ret = readl_poll_timeout_atomic(atcphy->regs.core + reg, value,
					(value & mask) == expected, 1, 1000);
	if (ret)
		dev_err(atcphy->dev, "DP timeout reg=%#x mask=%#x want=%#x got=%#x\n",
			reg, mask, expected, value);
	return ret;
}

static int atcphy_auspll_set_command(struct apple_atcphy *atcphy, u32 command, bool request)
{
	core_mask32(atcphy, AUSPLL_APB_CMD_OVERRIDE,
		    AUSPLL_APB_CMD_OVERRIDE_REQ | AUSPLL_APB_CMD_OVERRIDE_CMD |
		    AUSPLL_APB_CMD_OVERRIDE_UNK28,
		    FIELD_PREP(AUSPLL_APB_CMD_OVERRIDE_CMD, command) |
		    AUSPLL_APB_CMD_OVERRIDE_UNK28 | (request ? AUSPLL_APB_CMD_OVERRIDE_REQ : 0));
	return atcphy_dp_poll(atcphy, AUSPLL_APB_CMD_OVERRIDE, AUSPLL_APB_CMD_OVERRIDE_ACK,
			     request ? AUSPLL_APB_CMD_OVERRIDE_ACK : 0);
}

static int atcphy_dp_start_pll_t8122(struct apple_atcphy *atcphy,
				  enum atcphy_dp_link_rate lr)
{
	const struct atcphy_dp_link_rate_configuration *cfg = &atcphy_dp_lr_config[lr];
	int ret;

	core_clear32(atcphy, AUSPLL_FREQ_CFG_T8122, AUSPLL_FREQ_REFCLK);
	core_mask32(atcphy, ACIOPHY_LANE_DP_CFG_BLK_TX_DP_CTRL0,
		    DPTX_PCLK1_SELECT | DPTX_PCLK2_SELECT | DPRX_PCLK_SELECT,
		    FIELD_PREP(DPTX_PCLK1_SELECT, 1) | FIELD_PREP(DPTX_PCLK2_SELECT, 1) |
		    FIELD_PREP(DPRX_PCLK_SELECT, 1));
	core_mask32(atcphy, AUSPLL_FREQ_DESC_A, U32_MAX,
		    FIELD_PREP(AUSPLL_FD_FREQ_COUNT_TARGET, cfg->freqinit_count_target) |
		    FIELD_PREP(AUSPLL_FD_KI_MAN, 8) | FIELD_PREP(AUSPLL_FD_KI_EXP, 3) |
		    FIELD_PREP(AUSPLL_FD_KP_MAN, 8) | FIELD_PREP(AUSPLL_FD_KP_EXP, 7));
	core_mask32(atcphy, AUSPLL_FREQ_DESC_B, U32_MAX,
		    FIELD_PREP(AUSPLL_FD_FBDIVN_FRAC_DEN, cfg->fbdivn_frac_den) |
		    FIELD_PREP(AUSPLL_FD_FBDIVN_FRAC_NUM, cfg->fbdivn_frac_num));
	core_mask32(atcphy, AUSPLL_FREQ_DESC_C, U32_MAX,
		    FIELD_PREP(AUSPLL_FD_PCLK_DIV_SEL, cfg->pclk_div_sel) |
		    FIELD_PREP(AUSPLL_FD_LFSDM_DIV, 1) |
		    FIELD_PREP(AUSPLL_FD_LFCLK_CTRL, cfg->lfclk_ctrl) |
		    FIELD_PREP(AUSPLL_FD_VCLK_OP_DIVN, dp_lr_config_t8122[lr].vclk_op_divn) |
		    (dp_lr_config_t8122[lr].vclk_pre_divn ? AUSPLL_FD_VCLK_PRE_DIVN : 0));
	core_mask32(atcphy, AUSPLL_CLKOUT_DIV, AUSPLL_CLKOUT_PLLA_REFBUFCLK_DI,
		    FIELD_PREP(AUSPLL_CLKOUT_PLLA_REFBUFCLK_DI, 7));
	core_set32(atcphy, AUSPLL_BGR_T8122, AUSPLL_BGR_CTRL_AVAIL);
	core_set32(atcphy, AUSPLL_CLKOUT_MASTER, AUSPLL_CLKOUT_MASTER_PCLK_DRVR_EN_T8122);
	ret = atcphy_auspll_set_command(atcphy, 0, true);
	if (ret)
		return ret;
	ret = atcphy_dp_poll(atcphy, ACIOPHY_DP_PCLK_STAT_T8122, ACIOPHY_AUSPLL_LOCK,
			     ACIOPHY_AUSPLL_LOCK);
	if (ret)
		return ret;
	return atcphy_auspll_set_command(atcphy, 0x2800, false);
}

static void atcphy_dp_power_on_tx_t8122(struct apple_atcphy *atcphy, unsigned int lane)
{
	core_set32(atcphy, ACIOPHY_SLEEP_CTRL_T8122, ACIOPHY_TX_SLEEP_SMALL(lane));
	core_set32(atcphy, ACIOPHY_SLEEP_CTRL_T8122, ACIOPHY_TX_SLEEP_SMALL_OV(lane));
	udelay(1);
	core_set32(atcphy, ACIOPHY_SLEEP_CTRL_T8122, ACIOPHY_TX_SLEEP_BIG(lane));
	core_set32(atcphy, ACIOPHY_SLEEP_CTRL_T8122, ACIOPHY_TX_SLEEP_BIG_OV(lane));
	udelay(1);
	core_clear32(atcphy, ACIOPHY_SLEEP_CTRL_T8122, ACIOPHY_TX_CLAMP(lane));
	core_set32(atcphy, ACIOPHY_SLEEP_CTRL_T8122, ACIOPHY_TX_CLAMP_OV(lane));
	udelay(1);
}

static void atcphy_dp_power_on_rxtx_t8122(struct apple_atcphy *atcphy, unsigned int lane)
{
	core_set32(atcphy, ACIOPHY_CFG1, ACIOPHY_RXTX_SLEEP_SMALL(lane));
	core_set32(atcphy, ACIOPHY_CFG1, ACIOPHY_RXTX_SLEEP_SMALL_OV(lane));
	udelay(1);
	core_set32(atcphy, ACIOPHY_CFG1, ACIOPHY_RXTX_SLEEP_BIG(lane));
	core_set32(atcphy, ACIOPHY_CFG1, ACIOPHY_RXTX_SLEEP_BIG_OV(lane));
	udelay(1);
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_RX_SLEEP_SMALL(lane));
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_RX_SLEEP_SMALL_OV(lane));
	udelay(1);
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_RX_SLEEP_BIG(lane));
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_RX_SLEEP_BIG_OV(lane));
	udelay(1);
	core_clear32(atcphy, ACIOPHY_CFG0, ACIOPHY_RX_CLAMP(lane));
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_RX_CLAMP_OV(lane));
	udelay(1);
}

static void atcphy_dp_configure_tx_t8122(struct apple_atcphy *atcphy, unsigned int lane,
					 const struct atcphy_dp_link_rate_configuration *cfg)
{
	void __iomem *shm = atcphy_lane_reg(atcphy, lane, LN0_AUSPMA_TX_SHM);
	void __iomem *top = atcphy_lane_reg(atcphy, lane, LN0_AUSPMA_TX_TOP);

	atcphy_dp_power_on_tx_t8122(atcphy, lane);
	/* Fixed LDO initialization value, not a calibration tunable. */
	mask32(shm + LN_AUSPMA_TX_SHM_LDOCLK1, U32_MAX, 0x0aafb800);
	udelay(1);
	set32(shm + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_EN_SMALL);
	udelay(1);
	set32(shm + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_EN_BIG);
	udelay(1);
	mask32(shm + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_VREG_ADJ,
	       FIELD_PREP(LN_LDOCLK1_VREG_ADJ, 12));
	udelay(1);
	clear32(shm + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_VREF_FILTER_BOOST);
	udelay(1);
	set32(top + LN_AUSPMA_TX_TOP_EQ17, LN_EQ_AUTO_CTRL_DP);
	clear32(top + LN_AUSPMA_TX_TOP_EQ1, LN_EQ_SWING | LN_EQ_SWING_LSB);
	set32(top + LN_AUSPMA_TX_TOP_EQ18, LN_EQ_SWING_OV);
	mask32(top + LN_AUSPMA_TX_TOP_EQ17, LN_EQ_DEEMPH_FIELDS, 1);
	if (cfg->txa_ldoclk_bypass) {
		set32(shm + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_BYPASS_SMALL);
		udelay(1);
		set32(shm + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_BYPASS_BIG);
		udelay(1);
	}
	mask32(shm + LN_AUSPMA_TX_SHM_MAIN2,
	       LN_MAIN2_BYTECLK_SYNC_SEL | LN_MAIN2_BYTECLK_SYNC_SEL_OV,
	       LN_MAIN2_BYTECLK_SYNC_SEL_OV);
	set32(shm + LN_AUSPMA_TX_SHM_MAIN2, LN_MAIN2_BYTECLK_SYNC_EN | LN_MAIN2_BYTECLK_SYNC_EN_OV);
	mask32(shm + LN_AUSPMA_TX_SHM_MAIN4, LN_MAIN4_DIV2_4_EN | LN_MAIN4_DIV2_4_EN_OV,
	       FIELD_PREP(LN_MAIN4_DIV2_4_EN, cfg->txa_div2_en) | LN_MAIN4_DIV2_4_EN_OV);
	set32(shm + LN_AUSPMA_TX_SHM_MAIN5, LN_MAIN5_CLK_EN | LN_MAIN5_CLK_EN_OV);
	mask32(shm + LN_AUSPMA_TX_SHM_CLKMON1, LN_CLKMON1_HIZ | LN_CLKMON1_HIZ_OV,
	       LN_CLKMON1_HIZ_OV);
}

static void atcphy_dp_configure_rxtx_t8122(struct apple_atcphy *atcphy, unsigned int lane,
					   const struct atcphy_dp_link_rate_configuration *cfg)
{
	void __iomem *shm = atcphy_lane_reg(atcphy, lane, LN0_AUSPMA_RX_SHM);
	void __iomem *top = atcphy_lane_reg(atcphy, lane, LN0_AUSPMA_RX_TOP);

	set32(top + LN_AUSPMA_RX_TOP_TXMODE, LN_RX_TXMODE);
	set32(top + LN_AUSPMA_RX_TOP_DCO1, LN_DCO1_LPBKIN_RECOVERED_DATA);
	mask32(shm + LN_AUSPMA_RX_SHM_SAVOS161, LN_SAVOS161_RXTERM_EN | LN_SAVOS161_RXTERM_EN_OV,
	       LN_SAVOS161_RXTERM_EN_OV);
	mask32(shm + LN_AUSPMA_RX_SHM_TERM191, LN_TERM191_TX_TEST_EN | LN_TERM191_TX_TEST_EN_OV,
	       LN_TERM191_TX_TEST_EN_OV);
	mask32(shm + LN_AUSPMA_RX_SHM_DFE121, LN_DFE121_TX_PBIAS_EN | LN_DFE121_TX_PBIAS_EN_OV,
	       LN_DFE121_TX_PBIAS_EN_OV);
	mask32(shm + LN_AUSPMA_RX_SHM_VREF221, LN_VREF221_INIT_FIELDS, 0x121180);
	mask32(shm + LN_AUSPMA_RX_SHM_DFE101, LN_DFE101_DTVREG_ADJUST_FIELDS, 0xb800);
	mask32(shm + LN_AUSPMA_RX_SHM_VREF231,
	       LN_VREF231_BOOST_CTRL | LN_VREF231_BOOST_CTRL_OV,
	       LN_VREF231_BOOST_CTRL_OV);
	clear32(shm + LN_AUSPMA_RX_SHM_VREG1, LN_VREG1_DTVREG_POWER_MODE);
	mask32(shm + LN_AUSPMA_RX_SHM_VREF221, LN_VREF221_BIAS_FIELDS, 0xc000);
	udelay(1);
	atcphy_dp_power_on_rxtx_t8122(atcphy, lane);
	set32(shm + LN_AUSPMA_RX_SHM_DFE121, LN_DFE121_TX_BYTECLK_SYNC_EN);
	mask32(top + LN_AUSPMA_RX_TOP_AFE1, LN_AFE1_DIV20_RESET_N | LN_AFE1_DIV20_RESET_N_OV,
	       LN_AFE1_DIV20_RESET_N_OV);
	udelay(1);
	set32(top + LN_AUSPMA_RX_TOP_AFE1, LN_AFE1_DIV20_RESET_N);
	mask32(shm + LN_AUSPMA_RX_SHM_DFE121,
	       LN_DFE121_TX_BYTECLK_SYNC_CLR | LN_DFE121_TX_BYTECLK_SYNC_CLR_OV,
	       LN_DFE121_TX_BYTECLK_SYNC_CLR_OV);
	udelay(1);
	mask32(shm + LN_AUSPMA_RX_SHM_VREF221, LN_VREF221_EN | LN_VREF221_FILTER_ADJUST,
	       LN_VREF221_EN | FIELD_PREP(LN_VREF221_FILTER_ADJUST, 1));
	mask32(shm + LN_AUSPMA_RX_SHM_VREF231, LN_VREF231_BOOST_CTRL,
	       FIELD_PREP(LN_VREF231_BOOST_CTRL, 1));
	udelay(1);
	clear32(shm + LN_AUSPMA_RX_SHM_VREF221, LN_VREF221_FILTER_ADJUST);
	udelay(1);
	set32(shm + LN_AUSPMA_RX_SHM_DFE111,
	      LN_DFE111_DTVREG_SMALL_EN | LN_DFE111_DTVREG_SMALL_EN_OV);
	udelay(1);
	set32(shm + LN_AUSPMA_RX_SHM_DFE111, LN_DFE111_DTVREG_BIG_EN | LN_DFE111_DTVREG_BIG_EN_OV);
	udelay(1);
	mask32(shm + LN_AUSPMA_RX_SHM_VREF231, LN_VREF231_BOOST_CTRL,
	       FIELD_PREP(LN_VREF231_BOOST_CTRL, 3));
	udelay(1);
	mask32(shm + LN_AUSPMA_RX_SHM_VREF231, LN_VREF231_BOOST_CTRL,
	       FIELD_PREP(LN_VREF231_BOOST_CTRL, 2));
	udelay(1);
	clear32(shm + LN_AUSPMA_RX_SHM_VREF231, LN_VREF231_BOOST_CTRL);
	udelay(1);
	set32(shm + LN_AUSPMA_RX_SHM_TERM191, LN_TERM191_TX_EN | LN_TERM191_TX_EN_OV);
	udelay(1);
	mask32(shm + LN_AUSPMA_RX_SHM_DFE121, LN_DFE121_TX_HRCLK_SEL | LN_DFE121_TX_HRCLK_SEL_OV,
	       LN_DFE121_TX_HRCLK_SEL_OV);
	clear32(top + LN_AUSPMA_RX_TOP_EQ1, LN_EQ_SWING | LN_EQ_SWING_LSB);
	set32(top + LN_AUSPMA_RX_TOP_EQ18, LN_EQ_SWING_OV);
	mask32(top + LN_AUSPMA_RX_TOP_EQ17, LN_EQ_DEEMPH_FIELDS, 0x1f81);
	mask32(shm + LN_AUSPMA_RX_SHM_TERM191, LN_TERM191_TX_DIV2_EN | LN_TERM191_TX_DIV2_EN_OV,
	       FIELD_PREP(LN_TERM191_TX_DIV2_EN, cfg->txa_div2_en) | LN_TERM191_TX_DIV2_EN_OV);
	mask32(shm + LN_AUSPMA_RX_SHM_TERM191, LN_TERM191_TX_DIV2_RST | LN_TERM191_TX_DIV2_RST_OV,
	       LN_TERM191_TX_DIV2_RST_OV);
	udelay(1);
	set32(shm + LN_AUSPMA_RX_SHM_CTLE2, LN_CTLE2_TX_CLK_EN | LN_CTLE2_TX_CLK_EN_OV);
	udelay(1);
}

static void atcphy_dp_stop_lane_t8122(struct apple_atcphy *atcphy, unsigned int lane)
{
	void __iomem *tx = atcphy_lane_reg(atcphy, lane, LN0_AUSPMA_TX_SHM);
	void __iomem *rx = atcphy_lane_reg(atcphy, lane, LN0_AUSPMA_RX_SHM);
	void __iomem *top = atcphy_lane_reg(atcphy, lane, LN0_AUSPMA_RX_TOP);

	set32(tx + LN_AUSPMA_TX_SHM_CLKMON1, LN_CLKMON1_HIZ | LN_CLKMON1_HIZ_OV);
	mask32(tx + LN_AUSPMA_TX_SHM_MAIN5, LN_MAIN5_CLK_EN | LN_MAIN5_CLK_EN_OV,
	       LN_MAIN5_CLK_EN_OV);
	mask32(tx + LN_AUSPMA_TX_SHM_MAIN2, LN_MAIN2_BYTECLK_SYNC_EN | LN_MAIN2_BYTECLK_SYNC_EN_OV,
	       LN_MAIN2_BYTECLK_SYNC_EN_OV);
	udelay(1);
	clear32(tx + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_BYPASS_SMALL);
	udelay(1);
	clear32(tx + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_BYPASS_BIG);
	udelay(1);
	clear32(tx + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_EN_BIG);
	udelay(1);
	clear32(tx + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_EN_SMALL);
	udelay(1);
	clear32(tx + LN_AUSPMA_TX_SHM_LDOCLK1, LN_LDOCLK1_VREF_EN);
	core_set32(atcphy, ACIOPHY_SLEEP_CTRL_T8122, ACIOPHY_TX_CLAMP(lane));
	udelay(1);
	core_clear32(atcphy, ACIOPHY_SLEEP_CTRL_T8122, ACIOPHY_TX_SLEEP_BIG(lane));
	udelay(1);
	core_clear32(atcphy, ACIOPHY_SLEEP_CTRL_T8122, ACIOPHY_TX_SLEEP_SMALL(lane));
	udelay(1);

	mask32(rx + LN_AUSPMA_RX_SHM_CTLE2, LN_CTLE2_TX_CLK_EN | LN_CTLE2_TX_CLK_EN_OV,
	       LN_CTLE2_TX_CLK_EN_OV);
	udelay(1);
	set32(rx + LN_AUSPMA_RX_SHM_TERM191, LN_TERM191_TX_DIV2_RST | LN_TERM191_TX_DIV2_RST_OV);
	udelay(1);
	mask32(rx + LN_AUSPMA_RX_SHM_TERM191, LN_TERM191_TX_EN | LN_TERM191_TX_EN_OV,
	       LN_TERM191_TX_EN_OV);
	mask32(rx + LN_AUSPMA_RX_SHM_DFE111, LN_DFE111_DTVREG_BIG_EN | LN_DFE111_DTVREG_BIG_EN_OV,
	       LN_DFE111_DTVREG_BIG_EN_OV);
	udelay(1);
	mask32(rx + LN_AUSPMA_RX_SHM_DFE111,
	       LN_DFE111_DTVREG_SMALL_EN | LN_DFE111_DTVREG_SMALL_EN_OV,
	       LN_DFE111_DTVREG_SMALL_EN_OV);
	udelay(1);
	clear32(rx + LN_AUSPMA_RX_SHM_VREF221, LN_VREF221_EN);
	udelay(1);
	set32(rx + LN_AUSPMA_RX_SHM_DFE121,
	      LN_DFE121_TX_BYTECLK_SYNC_CLR | LN_DFE121_TX_BYTECLK_SYNC_CLR_OV);
	mask32(top + LN_AUSPMA_RX_TOP_AFE1, LN_AFE1_DIV20_RESET_N | LN_AFE1_DIV20_RESET_N_OV,
	       LN_AFE1_DIV20_RESET_N_OV);
	clear32(rx + LN_AUSPMA_RX_SHM_DFE121, LN_DFE121_TX_BYTECLK_SYNC_EN);
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_RX_CLAMP(lane));
	udelay(1);
	core_clear32(atcphy, ACIOPHY_CFG0, ACIOPHY_RX_SLEEP_BIG(lane));
	udelay(1);
	core_clear32(atcphy, ACIOPHY_CFG0, ACIOPHY_RX_SLEEP_SMALL(lane));
	udelay(1);
	core_clear32(atcphy, ACIOPHY_CFG1, ACIOPHY_RXTX_SLEEP_BIG(lane));
	udelay(1);
	core_clear32(atcphy, ACIOPHY_CFG1, ACIOPHY_RXTX_SLEEP_SMALL(lane));
	udelay(1);
}

static int atcphy_dp_start_link_t8122(struct apple_atcphy *atcphy, u8 pmas,
				   enum atcphy_dp_link_rate lr)
{
	const struct atcphy_dp_link_rate_configuration *cfg = &atcphy_dp_lr_config[lr];
	int ret;

	lockdep_assert_held(&atcphy->lock);
	if (!pmas || pmas > 3)
		return -EINVAL;
	ret = atcphy_dp_start_pll_t8122(atcphy, lr);
	if (ret)
		return ret;
	/* Set both feedback overrides before releasing the shared lane reset. */
	for (unsigned int lane = 0; lane < 2; lane++) {
		void __iomem *shm = atcphy_lane_reg(atcphy, lane, LN0_AUSPMA_RX_SHM);

		if (pmas & BIT(lane))
			mask32(shm + LN_AUSPMA_RX_SHM_DFE101,
			       LN_DFE101_DFEH1FB_EN | LN_DFE101_DFEH1FB_EN_OV,
			       LN_DFE101_DFEH1FB_EN_OV);
	}
	core_set32(atcphy, ACIOPHY_LANE_DP_CFG_BLK_TX_DP_CTRL0,
		   DPTXPHY_PMA_LANE_RESET_N | DPTXPHY_PMA_LANE_RESET_N_OV);
	udelay(1);
	for (unsigned int lane = 0; lane < 2; lane++) {
		if (!(pmas & BIT(lane)))
			continue;
		atcphy_dp_configure_tx_t8122(atcphy, lane, cfg);
		atcphy_dp_configure_rxtx_t8122(atcphy, lane, cfg);
	}
	core_clear32(atcphy, ACIOPHY_LANE_DP_CFG_BLK_TX_DP_CTRL0, DP_PMA_BYTECLK_RESET);
	return 0;
}

static int atcphy_dp_stop_link_t8122(struct apple_atcphy *atcphy)
{
	const struct atcphy_mode_configuration *cfg;
	int ret;

	lockdep_assert_held(&atcphy->lock);
	if (atcphy->dp_link_rate == ATCPHY_DP_LINK_RATE_IDLE)
		return 0;
	cfg = atcphy_get_mode_config(atcphy, atcphy->mode);
	atcphy->dp_link_rate = ATCPHY_DP_LINK_RATE_PENDING;
	core_set32(atcphy, ACIOPHY_LANE_DP_CFG_BLK_TX_DP_CTRL0, DP_PMA_BYTECLK_RESET);
	for (unsigned int lane = 0; lane < 2; lane++) {
		if (cfg->dp_lane[lane])
			atcphy_dp_stop_lane_t8122(atcphy, lane);
	}
	core_mask32(atcphy, ACIOPHY_LANE_DP_CFG_BLK_TX_DP_CTRL0,
		    DPTXPHY_PMA_LANE_RESET_N | DPTXPHY_PMA_LANE_RESET_N_OV,
		    DPTXPHY_PMA_LANE_RESET_N_OV);
	ret = atcphy_auspll_set_command(atcphy, 0, true);
	if (ret)
		return ret;
	ret = atcphy_auspll_set_command(atcphy, 3, false);
	if (ret)
		return ret;
	ret = atcphy_dp_poll(atcphy, ACIOPHY_DP_PCLK_STAT_T8122, ACIOPHY_AUSPLL_LOCK, 0);
	if (ret)
		return ret;
	core_clear32(atcphy, AUSPLL_CLKOUT_MASTER, AUSPLL_CLKOUT_MASTER_PCLK_DRVR_EN_T8122);
	atcphy->dp_link_rate = ATCPHY_DP_LINK_RATE_IDLE;
	return 0;
}

static int atcphy_dp_set_rate_t8122(struct apple_atcphy *atcphy, enum atcphy_dp_link_rate lr)
{
	const struct atcphy_mode_configuration *cfg;
	u8 pmas;
	int ret;

	guard(mutex)(&atcphy->lock);
	if (!atcphy_modes[atcphy->mode].enable_dp_aux)
		return -ENOLINK;
	cfg = atcphy_get_mode_config(atcphy, atcphy->mode);
	pmas = cfg->dp_lane[0] | (cfg->dp_lane[1] << 1);
	if (!pmas)
		return -EINVAL;
	if (atcphy->dp_link_rate == lr)
		return 0;
	ret = atcphy_dp_stop_link_t8122(atcphy);
	if (ret)
		return ret;
	atcphy->dp_link_rate = ATCPHY_DP_LINK_RATE_PENDING;
	ret = atcphy_dp_start_link_t8122(atcphy, pmas, lr);
	if (ret) {
		atcphy_dp_stop_link_t8122(atcphy);
		return ret;
	}
	atcphy->dp_link_rate = lr;
	return 0;
}

static void atcphy_enable_dp_aux_t8122(struct apple_atcphy *atcphy)
{
	core_set32(atcphy, AUX_SHM_PWR, AUX_SLEEP_SML_OV | AUX_SLEEP_SML);
	udelay(1);
	core_set32(atcphy, AUX_SHM_PWR, AUX_SLEEP_BIG_OV | AUX_SLEEP_BIG);
	udelay(1);
	core_mask32(atcphy, AUX_SHM_PWR, AUX_CLAMP_OV | AUX_CLAMP,
		    AUX_CLAMP_OV);
	udelay(1);
	core_clear32(atcphy, AUX_TOP_CTRL, AUX_TOP_PWRDN);
	udelay(1);
	atcphy->dp_link_rate = ATCPHY_DP_LINK_RATE_IDLE;
}

static void atcphy_disable_dp_aux_t8122(struct apple_atcphy *atcphy)
{
	core_set32(atcphy, AUX_TOP_CTRL, AUX_TOP_PWRDN);
	udelay(1);
	core_set32(atcphy, AUX_SHM_PWR, AUX_CLAMP);
	udelay(1);
	core_clear32(atcphy, AUX_SHM_PWR, AUX_SLEEP_BIG);
	udelay(1);
	core_clear32(atcphy, AUX_SHM_PWR, AUX_SLEEP_SML);
	udelay(1);
}

static void atcphy_configure_usb2_evt_ctl_t8122(struct apple_atcphy *atcphy)
{
	core_set32(atcphy, ATCPHY_EVT_USB2_CTL, ATCPHY_EVT_USB2_CTL_LOAD_CNT |
		ATCPHY_EVT_USB2_CTL_EVT_EN);
	udelay(10);
}

static void atcphy_power_on_common_t8122(struct apple_atcphy *atcphy)
{
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_SMALL);
	udelay(10);
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_SMALL_OV);
	udelay(10);
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_BIG);
	udelay(10);
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_BIG_OV);
	udelay(10);
	core_clear32(atcphy, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_CLAMP);
	udelay(10);
	core_set32(atcphy, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_CLAMP_OV);
	udelay(10);
	core_set32(atcphy, AUS_COMMON_SHIM_BLK_BIAS_REG, AUS_COMMON_SHIM_BLK_BIAS_REG_BGBIAS_OV);
	udelay(10);
}

static void atcphy_configure_post_tunable_t8122(struct apple_atcphy *atcphy, enum atcphy_mode mode)
{
	if (atcphy_modes[mode].pipehandler_state == ATCPHY_PIPEHANDLER_STATE_USB3 ||
	    (atcphy->hw->dp_enable_aux && atcphy_modes[mode].enable_dp_aux))
		atcphy_power_on_common_t8122(atcphy);
}

static int atcphy_wait_rcal1_done_t8122(struct apple_atcphy *atcphy, enum atcphy_mode mode)
{
	int ret = 0;
	u32 reg;

	if (atcphy_modes[mode].pipehandler_state == ATCPHY_PIPEHANDLER_STATE_USB3) {
		ret = readl_poll_timeout(atcphy->regs.core + AUS_COMMON_DIG_RCAL1, reg,
					 (reg & AUS_COMMON_DIG_RCAL1_ALL_CODES_DONE), 10, 100000);
		if (ret) {
			atcphy_power_off(atcphy);
			dev_err(atcphy->dev, "Failed to wait for RCAL1 done\n");
			return ret;
		}
	}
	return ret;
}

const struct atcphy_hw atcphy_hw_t8122 = {
	.need_dp_tunables = false,
	.aciophy_lane_mode = ACIOPHY_LANE_MODE_T8122,
	.aciophy_crossbar = ACIOPHY_CROSSBAR_T8122,
	.configure_post_tunable = atcphy_configure_post_tunable_t8122,
	.configure_pipehandler_usb3_host = atcphy_configure_pipehandler_usb3_host_t8122,
	.configure_usb2_evt_ctl = atcphy_configure_usb2_evt_ctl_t8122,
	.wait_rcal1_done = atcphy_wait_rcal1_done_t8122,
	.dp_enable_aux = atcphy_enable_dp_aux_t8122,
	.dp_disable_aux = atcphy_disable_dp_aux_t8122,
	.dp_set_rate = atcphy_dp_set_rate_t8122,
	.dp_stop = atcphy_dp_stop_link_t8122,
};
