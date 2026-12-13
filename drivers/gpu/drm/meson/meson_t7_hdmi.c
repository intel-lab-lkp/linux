// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/math.h>
#include <linux/mutex.h>
#include <linux/phy/phy.h>
#include <linux/regmap.h>

#include <drm/drm_edid.h>
#include <drm/drm_modes.h>
#include <drm/drm_print.h>

#include "meson_t7.h"

#define T7_TMDS_MIN_HZ		25000000ULL
#define T7_TMDS_MAX_HZ		165000000ULL
#define T7_VID_PLL_DIV		5

/*
 * The video path is 12 bits per component. VP_INPUT_MASK drops low bits
 * of each component: 2 drops 4 bits, for 8-bit input.
 */
#define VP_INPUT_MASK_CR		GENMASK(5, 4)
#define VP_INPUT_MASK_CB		GENMASK(3, 2)
#define VP_INPUT_MASK_Y			GENMASK(1, 0)
#define VP_INPUT_MASK_8BIT		2

/* VP_OUTPUT_MAPPING selects the input component of each output. */
#define VP_OUTPUT_MAP_CR		GENMASK(11, 9)
#define VP_OUTPUT_MAP_CB		GENMASK(8, 6)
#define VP_OUTPUT_MAP_Y			GENMASK(5, 3)
#define VP_MAP_Y			0
#define VP_MAP_CB			1
#define VP_MAP_CR			2

#define DDC_STATUS_BUSY			BIT(4)
#define LM_DDC_SEL_EDID			0x80
#define DDC_ADDR_EDID			0xa0
#define DDC_CMD_EDID_READ		0x04
#define DDC_CMD_CLEAR_FIFO		0x09

#define TPI_INFO_EN_ALL			0xe0
#define TEST_TXCTRL_HDMI		BIT(1)

/* All nine interrupt sources of HDMITX_TOP_INTR_STAT. */
#define HDMITX_TOP_INTR_ALL		GENMASK(8, 0)

/* Filter out HPD and RX sense glitches (vendor U-Boot values). */
#define T7_HPD_FILTER	(FIELD_PREP(HDMITX_TOP_HPD_FILTER_RXSENSE_GLITCH, 8) | \
			 FIELD_PREP(HDMITX_TOP_HPD_FILTER_HPD_GLITCH, 7))

/*
 * Most register values below come from the Amlogic vendor kernel. Their
 * fields are not documented beyond the register names.
 */

/* Only the TOP registers that the driver uses. */
static const struct regmap_range t7_top_ranges[] = {
	regmap_reg_range(HDMITX_TOP_SW_RESET, HDMITX_TOP_BIST_CNTL),
	regmap_reg_range(HDMITX_TOP_TMDS_CLK_PTTN_01,
			 HDMITX_TOP_TMDS_CLK_PTTN_CNTL),
	regmap_reg_range(HDMITX_TOP_STAT0, HDMITX_TOP_STAT0),
	regmap_reg_range(HDMITX_TOP_INFILTER, HDMITX_TOP_INFILTER),
	regmap_reg_range(HDMITX_TOP_HS_INTR_CNTL, HDMITX_TOP_HS_INTR_CNTL),
	regmap_reg_range(HDMITX_TOP_HV_ACTIVE, HDMITX_TOP_HV_ACTIVE),
	regmap_reg_range(HDMITX_TOP_I2C_BUSY_CNT_MAX,
			 HDMITX_TOP_I2C_BUSY_CNT_MAX),
	regmap_reg_range(HDMITX_TOP_SEC_VIDEO_OVR, HDMITX_TOP_HDCP22_MIN_SIZE),
};

static const struct regmap_access_table t7_top_access = {
	.yes_ranges = t7_top_ranges,
	.n_yes_ranges = ARRAY_SIZE(t7_top_ranges),
};

static const struct regmap_config t7_top_regmap_config = {
	.name = "hdmitx_top",
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.rd_table = &t7_top_access,
	.wr_table = &t7_top_access,
	.max_register = HDMITX_TOP_HDCP22_MIN_SIZE,
};

static const struct regmap_range t7_cor_ranges[] = {
	regmap_reg_range(INTR3_MASK_IVCTX, INTR3_MASK_IVCTX),
	regmap_reg_range(DDC_ADDR_IVCTX, DDC_DATA_AON_IVCTX),
	regmap_reg_range(AON_CYP_CTL_IVCTX, AON_CYP_CTL_IVCTX),
	regmap_reg_range(SOC_FUNC_SEL_IVCTX, SOC_FUNC_SEL_IVCTX),
	regmap_reg_range(CLKPWD_IVCTX, CLKPWD_IVCTX),
	regmap_reg_range(PWD_SRST_IVCTX, PWD_SRST_IVCTX),
	regmap_reg_range(PCLK2TMDS_MISC0_IVCTX, PCLK2TMDS_MISC1_IVCTX),
	regmap_reg_range(CLK_DIV_CNTRL_IVCTX, CLK_DIV_CNTRL_IVCTX),
	regmap_reg_range(HDCP_CTRL_IVCTX, HDCP_CTRL_IVCTX),
	regmap_reg_range(CLKRATIO_IVCTX, P2T_CTRL_IVCTX),
	regmap_reg_range(HBLANK_REKEY_CONTROL_IVCTX, HBLANK_REKEY_CONTROL_IVCTX),
	regmap_reg_range(FRL_LINK_RATE_CONFIG_IVCTX, FRL_LINK_RATE_CONFIG_IVCTX),
	regmap_reg_range(LM_DDC_IVCTX, LM_DDC_IVCTX),
	regmap_reg_range(TEST_TXCTRL_IVCTX, TEST_TXCTRL_IVCTX),
	regmap_reg_range(SW_RST_IVCTX, SW_RST_IVCTX),
	regmap_reg_range(TPI_SC_IVCTX, TPI_SC_IVCTX),
	regmap_reg_range(TPI_INFO_FSEL_IVCTX, TPI_INFO_EN_IVCTX),
	regmap_reg_range(GCP_CNTL_IVCTX, GCP_CNTL_IVCTX),
	regmap_reg_range(GCP_AUTO_GEN_IVCTX, GCP_AUTO_GEN_IVCTX),
	regmap_reg_range(VTEM_CTRL_IVCTX, VTEM_CTRL_IVCTX),
	regmap_reg_range(HDCP2X_TX_SRST_IVCTX, HDCP2X_TX_SRST_IVCTX),
	regmap_reg_range(SCRCTL_IVCTX, SCRCTL_IVCTX),
	regmap_reg_range(VP_INPUT_MASK_IVCTX, VP_INPUT_MASK_IVCTX),
	regmap_reg_range(VP_OUTPUT_MAPPING_IVCTX, VP_OUTPUT_MASK_IVCTX),
	regmap_reg_range(VP_CMS_CSC0_MULTI_CSC_CONFIG_IVCTX,
			 VP_CMS_CSC0_MULTI_CSC_CONFIG_IVCTX + 1),
	regmap_reg_range(VP_CMS_CSC1_MULTI_CSC_CONFIG_IVCTX,
			 VP_CMS_CSC1_MULTI_CSC_CONFIG_IVCTX + 1),
};

static const struct regmap_access_table t7_cor_access = {
	.yes_ranges = t7_cor_ranges,
	.n_yes_ranges = ARRAY_SIZE(t7_cor_ranges),
};

static const struct regmap_config t7_cor_regmap_config = {
	.name = "hdmitx_cor",
	.reg_bits = 32,
	.val_bits = 8,
	.reg_stride = 1,
	.rd_table = &t7_cor_access,
	.wr_table = &t7_cor_access,
	.max_register = VP_CMS_CSC1_MULTI_CSC_CONFIG_IVCTX + 1,
};

int meson_t7_hdmi_regmaps_init(struct meson_t7_drm *t7, void __iomem *top,
			       void __iomem *cor)
{
	t7->top = devm_regmap_init_mmio(t7->dev, top, &t7_top_regmap_config);
	if (IS_ERR(t7->top))
		return PTR_ERR(t7->top);

	t7->cor = devm_regmap_init_mmio(t7->dev, cor, &t7_cor_regmap_config);
	return PTR_ERR_OR_ZERO(t7->cor);
}

static u32 top_rd(struct meson_t7_drm *t7, u32 reg)
{
	unsigned int val = 0;

	regmap_read(t7->top, reg, &val);
	return val;
}

static void top_wr(struct meson_t7_drm *t7, u32 reg, u32 val)
{
	regmap_write(t7->top, reg, val);
}

static u8 cor_rd(struct meson_t7_drm *t7, u32 reg)
{
	unsigned int val = 0;

	regmap_read(t7->cor, reg, &val);
	return val;
}

static void cor_wr(struct meson_t7_drm *t7, u32 reg, u8 val)
{
	regmap_write(t7->cor, reg, val);
}

static void cor_bits(struct meson_t7_drm *t7, u32 reg, u8 val, u32 shift,
		     u32 width)
{
	u8 mask = GENMASK(shift + width - 1, shift);

	regmap_write_bits(t7->cor, reg, mask, (val << shift) & mask);
}

static void t7_hdmi_hwp_init(struct meson_t7_drm *t7)
{
	top_wr(t7, HDMITX_TOP_SW_RESET, 0);
	cor_wr(t7, INTR3_MASK_IVCTX, 0xff);
	top_wr(t7, HDMITX_TOP_CLK_CNTL,
	       HDMITX_TOP_CLK_AUD_MCLK_SPDIF | HDMITX_TOP_CLK_I2S_EN |
	       HDMITX_TOP_CLK_TMDS_EN | HDMITX_TOP_CLK_PIXEL_EN);
	top_wr(t7, HDMITX_TOP_INTR_MASKN,
	       HDMITX_TOP_INTR_HPD_RISE | HDMITX_TOP_INTR_HPD_FALL);
	top_wr(t7, HDMITX_TOP_INFILTER,
	       FIELD_PREP(HDMITX_TOP_INFILTER_DDC_CLK_DIV, 1));

	cor_wr(t7, AON_CYP_CTL_IVCTX, 2);
	cor_bits(t7, PCLK2TMDS_MISC0_IVCTX, 0, 0, 2);
	cor_bits(t7, HBLANK_REKEY_CONTROL_IVCTX, 1, 6, 1);
	cor_bits(t7, GCP_CNTL_IVCTX, 1, 0, 1);
	cor_bits(t7, GCP_AUTO_GEN_IVCTX, 2, 2, 2);
	cor_bits(t7, TPI_SC_IVCTX, 0, 3, 1);
	cor_bits(t7, TPI_SC_IVCTX, 1, 7, 1);
}

int meson_t7_hdmi_set_clk(struct meson_t7_drm *t7,
			  const struct drm_display_mode *mode,
			  unsigned long long tmds_rate)
{
	unsigned long pixel = mode->clock * 1000UL;
	unsigned long pll = tmds_rate * T7_VID_PLL_DIV;
	int ret;

	mutex_lock(&t7->tx_lock);
	t7_hdmi_hwp_init(t7);
	mutex_unlock(&t7->tx_lock);

	if (t7->vid_clks_on) {
		clk_bulk_disable_unprepare(T7_NUM_VID_CLKS, t7->vid_clks);
		t7->vid_clks_on = false;
	}

	ret = clk_set_rate(t7->hdmi_pll, pll);
	if (ret)
		return ret;

	ret = clk_set_rate(t7->vclk, pixel);
	if (ret)
		return ret;

	ret = clk_bulk_prepare_enable(T7_NUM_VID_CLKS, t7->vid_clks);
	if (ret)
		return ret;
	t7->vid_clks_on = true;

	drm_dbg(&t7->drm, "HDMI PLL %lu Hz, video clock %lu Hz\n",
		clk_get_rate(t7->hdmi_pll), clk_get_rate(t7->vclk));
	return 0;
}

static void t7_cor_pulse(struct meson_t7_drm *t7, u32 reg, u32 bit)
{
	cor_bits(t7, reg, 1, bit, 1);
	cor_bits(t7, reg, 0, bit, 1);
}

/*
 * The order and the values of this sequence follow the T7 HDMI TX code of
 * the Amlogic vendor U-Boot (hdmitx21), for RGB 4:4:4 at 8 bpc.
 */
void meson_t7_hdmi_config(struct meson_t7_drm *t7,
			  const struct drm_display_mode *mode, bool is_hdmi)
{
	u32 map = FIELD_PREP(VP_OUTPUT_MAP_CR, VP_MAP_CR) |
		  FIELD_PREP(VP_OUTPUT_MAP_CB, VP_MAP_CB) |
		  FIELD_PREP(VP_OUTPUT_MAP_Y, VP_MAP_Y);

	mutex_lock(&t7->tx_lock);

	cor_bits(t7, GCP_CNTL_IVCTX, 0, 0, 1);

	top_wr(t7, HDMITX_TOP_I2C_BUSY_CNT_MAX, 30);
	top_wr(t7, HDMITX_TOP_HDCP14_MIN_SIZE,
	       BIT(31) | (240 << 16) | BIT(15) | 640);
	top_wr(t7, HDMITX_TOP_HDCP22_MIN_SIZE,
	       BIT(31) | (1080 << 16) | BIT(15) | 1920);

	t7_cor_pulse(t7, PWD_SRST_IVCTX, 0);
	t7_cor_pulse(t7, HDCP_CTRL_IVCTX, 2);
	t7_cor_pulse(t7, AON_CYP_CTL_IVCTX, 3);
	t7_cor_pulse(t7, HDCP2X_TX_SRST_IVCTX, 5);
	cor_bits(t7, PCLK2TMDS_MISC1_IVCTX, 0, 4, 1);

	top_wr(t7, HDMITX_TOP_SW_RESET, 0);
	top_wr(t7, HDMITX_TOP_TMDS_CLK_PTTN_01, 0x001f001f);
	top_wr(t7, HDMITX_TOP_TMDS_CLK_PTTN_23, 0x001f001f);
	top_wr(t7, HDMITX_TOP_TMDS_CLK_PTTN_CNTL, 1);
	top_wr(t7, HDMITX_TOP_BIST_CNTL, BIT(12));
	top_wr(t7, HDMITX_TOP_HPD_FILTER, T7_HPD_FILTER);

	cor_wr(t7, P2T_CTRL_IVCTX, 0);
	cor_wr(t7, SCRCTL_IVCTX, BIT(5));
	cor_bits(t7, FRL_LINK_RATE_CONFIG_IVCTX, 0, 0, 4);
	cor_wr(t7, SW_RST_IVCTX, 0);
	cor_wr(t7, CLK_DIV_CNTRL_IVCTX, 1);
	cor_wr(t7, CLKPWD_IVCTX, 0xf4);
	cor_wr(t7, SOC_FUNC_SEL_IVCTX, 1);
	cor_wr(t7, TEST_TXCTRL_IVCTX, TEST_TXCTRL_HDMI);
	cor_wr(t7, CLKRATIO_IVCTX, 0x8a);

	cor_wr(t7, VP_CMS_CSC0_MULTI_CSC_CONFIG_IVCTX, 0x00);
	cor_wr(t7, VP_CMS_CSC0_MULTI_CSC_CONFIG_IVCTX + 1, 0x08);
	cor_wr(t7, VP_CMS_CSC1_MULTI_CSC_CONFIG_IVCTX, 0x00);
	cor_wr(t7, VP_CMS_CSC1_MULTI_CSC_CONFIG_IVCTX + 1, 0x08);

	cor_wr(t7, VP_INPUT_MASK_IVCTX,
	       FIELD_PREP(VP_INPUT_MASK_CR, VP_INPUT_MASK_8BIT) |
	       FIELD_PREP(VP_INPUT_MASK_CB, VP_INPUT_MASK_8BIT) |
	       FIELD_PREP(VP_INPUT_MASK_Y, VP_INPUT_MASK_8BIT));
	cor_wr(t7, VP_OUTPUT_MAPPING_IVCTX, map & 0xff);
	cor_wr(t7, VP_OUTPUT_MAPPING_IVCTX + 1, map >> 8);
	cor_wr(t7, VP_OUTPUT_MASK_IVCTX, 0);
	cor_wr(t7, VTEM_CTRL_IVCTX, 0x04);

	top_wr(t7, HDMITX_TOP_HS_INTR_CNTL, 0x10);
	top_wr(t7, HDMITX_TOP_SEC_VIDEO_OVR,
	       (0xef << 22) | (0xcd << 12) | (0xab << 2));
	top_wr(t7, HDMITX_TOP_HDCP14_MIN_SIZE, 0);
	top_wr(t7, HDMITX_TOP_HDCP22_MIN_SIZE, 0);
	top_wr(t7, HDMITX_TOP_HV_ACTIVE,
	       (mode->vdisplay << 16) | mode->hdisplay);

	cor_bits(t7, PWD_SRST_IVCTX, 3, 1, 2);
	cor_bits(t7, PWD_SRST_IVCTX, 0, 1, 2);

	cor_bits(t7, TPI_SC_IVCTX, is_hdmi, 0, 1);

	mutex_unlock(&t7->tx_lock);
}

void meson_t7_hdmi_write_infoframe(struct meson_t7_drm *t7, u8 bank,
				   const u8 *buf, size_t len)
{
	unsigned int i;

	mutex_lock(&t7->tx_lock);
	cor_wr(t7, TPI_INFO_FSEL_IVCTX, bank);
	for (i = 0; i < 31; i++)
		cor_wr(t7, TPI_INFO_B0_IVCTX + i, i < len ? buf[i] : 0);
	cor_wr(t7, TPI_INFO_EN_IVCTX, TPI_INFO_EN_ALL);
	mutex_unlock(&t7->tx_lock);
}

void meson_t7_hdmi_clear_infoframe(struct meson_t7_drm *t7, u8 bank)
{
	mutex_lock(&t7->tx_lock);
	cor_wr(t7, TPI_INFO_FSEL_IVCTX, bank);
	cor_wr(t7, TPI_INFO_EN_IVCTX, 0);
	mutex_unlock(&t7->tx_lock);
}

int meson_t7_hdmi_phy_on(struct meson_t7_drm *t7)
{
	return phy_power_on(t7->phy);
}

void meson_t7_hdmi_disable(struct meson_t7_drm *t7)
{
	phy_power_off(t7->phy);
	if (t7->vid_clks_on) {
		clk_bulk_disable_unprepare(T7_NUM_VID_CLKS, t7->vid_clks);
		t7->vid_clks_on = false;
	}
}

enum drm_mode_status meson_t7_hdmi_clock_valid(struct meson_t7_drm *t7,
					       unsigned long long tmds_rate)
{
	unsigned long pll;
	long rate;

	if (tmds_rate < T7_TMDS_MIN_HZ || tmds_rate > T7_TMDS_MAX_HZ)
		return MODE_CLOCK_RANGE;

	/* The HDMI PLL must make the rate within 0.5%. */
	pll = tmds_rate * T7_VID_PLL_DIV;
	rate = clk_round_rate(t7->hdmi_pll, pll);
	if (rate <= 0 || abs_diff((unsigned long)rate, pll) > pll / 200)
		return MODE_CLOCK_RANGE;

	return MODE_OK;
}

bool meson_t7_hdmi_hpd(struct meson_t7_drm *t7)
{
	return top_rd(t7, HDMITX_TOP_STAT0) & HDMITX_TOP_STAT0_HPD;
}

/* Wait for the DDC engine to start, then to finish the transfer. */
static int t7_ddc_wait(struct meson_t7_drm *t7)
{
	unsigned int st;

	/*
	 * A short transfer can end before the first read, so a timeout
	 * while waiting for the start is not an error.
	 */
	regmap_read_poll_timeout(t7->cor, DDC_STATUS_IVCTX, st,
				 st & DDC_STATUS_BUSY, 20, 4000);
	return regmap_read_poll_timeout(t7->cor, DDC_STATUS_IVCTX, st,
					!(st & DDC_STATUS_BUSY), 50, 100000);
}

static int t7_read_edid_block(void *data, u8 *buf, unsigned int block,
			      size_t len)
{
	struct meson_t7_drm *t7 = data;
	unsigned int start = block * EDID_LENGTH;
	unsigned int off, i;
	int ret = 0;

	mutex_lock(&t7->tx_lock);

	cor_wr(t7, LM_DDC_IVCTX, LM_DDC_SEL_EDID);
	cor_wr(t7, DDC_CMD_IVCTX, DDC_CMD_CLEAR_FIFO);
	cor_wr(t7, DDC_ADDR_IVCTX, DDC_ADDR_EDID);
	cor_wr(t7, DDC_SEGM_IVCTX, start >> 8);

	for (off = 0; off < len; off += 8) {
		unsigned int pos = start + off;

		cor_wr(t7, DDC_OFFSET_IVCTX, pos & 0xff);
		cor_wr(t7, DDC_DIN_CNT1_IVCTX, 8);
		cor_wr(t7, DDC_DIN_CNT2_IVCTX, 0);
		cor_wr(t7, DDC_CMD_IVCTX, DDC_CMD_EDID_READ);

		ret = t7_ddc_wait(t7);
		if (ret)
			break;

		for (i = 0; i < 8 && off + i < len; i++)
			buf[off + i] = cor_rd(t7, DDC_DATA_AON_IVCTX);
	}

	mutex_unlock(&t7->tx_lock);
	return ret;
}

const struct drm_edid *meson_t7_hdmi_read_edid(struct meson_t7_drm *t7,
					       struct drm_connector *connector)
{
	return drm_edid_read_custom(connector, t7_read_edid_block, t7);
}

void meson_t7_hdmi_init(struct meson_t7_drm *t7)
{
	mutex_lock(&t7->tx_lock);
	t7_hdmi_hwp_init(t7);
	top_wr(t7, HDMITX_TOP_HPD_FILTER, T7_HPD_FILTER);
	/*
	 * Clear stale interrupts only here: a modeset must not drop a hot
	 * plug event that is still pending.
	 */
	top_wr(t7, HDMITX_TOP_INTR_STAT_CLR, HDMITX_TOP_INTR_ALL);
	mutex_unlock(&t7->tx_lock);
}

u32 meson_t7_hdmi_hpd_irq_status(struct meson_t7_drm *t7)
{
	u32 st;

	mutex_lock(&t7->tx_lock);
	st = top_rd(t7, HDMITX_TOP_INTR_STAT) &
	     (HDMITX_TOP_INTR_HPD_RISE | HDMITX_TOP_INTR_HPD_FALL);
	if (st)
		top_wr(t7, HDMITX_TOP_INTR_STAT_CLR, st);
	mutex_unlock(&t7->tx_lock);

	return st;
}
