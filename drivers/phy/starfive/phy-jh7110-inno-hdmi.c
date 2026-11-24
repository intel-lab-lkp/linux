// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2017 Rockchip Electronics Co. Ltd.
 * Copyright (c) 2025 Samsung Electronics Co., Ltd.
 *
 * Author: Zheng Yang <zhengyang@rock-chips.com>
 * Author: Michal Wilczynski <m.wilczynski@samsung.com>
 *
 * The register layout and programming sequence derive from
 * drivers/phy/rockchip/phy-rockchip-inno-hdmi.c; the JH7110 places the
 * same Innosilicon PHY block at a 0x100 register offset.
 *
 * This driver handles the PHY portion of the StarFive Innosilicon HDMI IP,
 * which is part of a monolithic HDMI block. It provides the variable pixel
 * clock (from the Pre-PLL) and the PHY operations (for the Post-PLL/analog).
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/phy/inno-hdmi-phy.h>
#include <linux/phy/phy.h>
#include <linux/slab.h>

/*
 * StarFive (JH7110) Innosilicon HDMI PHY Register Definitions
 */

/* REG: 0x1aa */
#define STF_INNO_POST_PLL_DIV_1		0x1aa
#define STF_INNO_POST_PLL_POST_DIV_ENABLE	GENMASK(3, 2)
#define STF_INNO_POST_PLL_REFCLK_SEL_TMDS	BIT(1)
#define STF_INNO_POST_PLL_POWER_DOWN		BIT(0)

/* REG: 0x1ab */
#define STF_INNO_POST_PLL_DIV_2		0x1ab
#define STF_INNO_POST_PLL_PRE_DIV(x)		FIELD_PREP(GENMASK(5, 0), x)
#define STF_INNO_POST_PLL_FB_DIV_8(x)		FIELD_PREP(BIT(7), (x) >> 8)

/* REG: 0x1ac */
#define STF_INNO_POST_PLL_DIV_3		0x1ac
#define STF_INNO_POST_PLL_FB_DIV_7_0(x)	FIELD_PREP(GENMASK(7, 0), x)

/* REG: 0x1ad */
#define STF_INNO_POST_PLL_DIV_4		0x1ad

/* REG: 0x1af */
#define STF_INNO_POST_PLL_LOCK_STATUS		0x1af
#define STF_INNO_POST_PLL_LOCK		BIT(0)

/* REG: 0x1b0 */
#define STF_INNO_BIAS_CONTROL			0x1b0
#define STF_INNO_BIAS_ENABLE			BIT(2)

/* REG: 0x1b2 */
#define STF_INNO_TMDS_CONTROL			0x1b2
#define STF_INNO_TMDS_CLK_DRIVER_EN		BIT(3)
#define STF_INNO_TMDS_D2_DRIVER_EN		BIT(2)
#define STF_INNO_TMDS_D1_DRIVER_EN		BIT(1)
#define STF_INNO_TMDS_D0_DRIVER_EN		BIT(0)
#define STF_INNO_TMDS_DRIVER_ENABLE		(STF_INNO_TMDS_CLK_DRIVER_EN | \
						 STF_INNO_TMDS_D2_DRIVER_EN | \
						 STF_INNO_TMDS_D1_DRIVER_EN | \
						 STF_INNO_TMDS_D0_DRIVER_EN)

/* REG: 0x1b4 */
#define STF_INNO_LDO_CONTROL			0x1b4
#define STF_INNO_LDO_ENABLE			(BIT(2) | BIT(1) | BIT(0))

/* REG: 0x1be */
#define STF_INNO_SERIALIER_CONTROL		0x1be
#define STF_INNO_SERIALIER_ENABLE		(BIT(6) | BIT(5) | BIT(4) | BIT(0))

/* REG: 0x1cc */
#define STF_INNO_RX_CONTROL			0x1cc
#define STF_INNO_RX_ENABLE			(BIT(3) | BIT(2) | BIT(1) | BIT(0))

/*
 * These tables are copied from the monolithic driver.
 * They match the Rockchip PHY driver tables.
 */

struct post_pll_config {
	unsigned long tmdsclock;
	u8 prediv;
	u16 fbdiv;
	u8 postdiv;
	u8 post_div_en;
};

static const struct inno_hdmi_phy_pre_pll_config pre_pll_cfg_table[] = {
	{ 25175000, 25175000, 1, 100, 2, 3, 3, 12, 3, 3, 4, 0, 0xb33333 },
	{ 25200000, 25200000, 1, 100, 2, 3, 3, 12, 3, 3, 4, 0, 0xcccccc },
	{ 27000000, 27000000, 1, 90, 3, 2, 2, 10, 3, 3, 4, 0, 0 },
	{ 27027000, 27027000, 1, 90, 3, 2, 2, 10, 3, 3, 4, 0, 0x170a3d },
	{ 28320000, 28320000, 1, 28, 2, 1, 1, 3, 0, 3, 4, 0, 0x51eb85 },
	{ 30240000, 30240000, 1, 30, 2, 1, 1, 3, 0, 3, 4, 0, 0x3d70a3 },
	{ 31500000, 31500000, 1, 31, 2, 1, 1, 3, 0, 3, 4, 0, 0x7fffff },
	{ 33750000, 33750000, 1, 33, 2, 1, 1, 3, 0, 3, 4, 0, 0xc00000 },
	{ 36000000, 36000000, 1, 36, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 40000000, 40000000, 1, 80, 2, 2, 2, 12, 2, 2, 2, 0, 0 },
	{ 46970000, 46970000, 1, 46, 2, 1, 1, 3, 0, 3, 4, 0, 0xf851eb },
	{ 49500000, 49500000, 1, 49, 2, 1, 1, 3, 0, 3, 4, 0, 0x7fffff },
	{ 49000000, 49000000, 1, 49, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 50000000, 50000000, 1, 50, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 54000000, 54000000, 1, 54, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 54054000, 54054000, 1, 54, 2, 1, 1, 3, 0, 3, 4, 0, 0x0dd2f1 },
	{ 57284000, 57284000, 1, 57, 2, 1, 1, 3, 0, 3, 4, 0, 0x48b439 },
	{ 58230000, 58230000, 1, 58, 2, 1, 1, 3, 0, 3, 4, 0, 0x3ae147 },
	{ 59341000, 59341000, 1, 59, 2, 1, 1, 3, 0, 3, 4, 0, 0x574bc6 },
	{ 59400000, 59400000, 1, 99, 3, 1, 1, 1, 3, 3, 4, 0, 0 },
	{ 65000000, 65000000, 1, 130, 2, 2, 2, 12, 0, 2, 2, 0, 0 },
	{ 68250000, 68250000, 1, 68, 2, 1, 1, 3, 0, 3, 4, 0, 0x3fffff },
	{ 71000000, 71000000, 1, 71, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 74176000, 74176000, 1, 98, 1, 2, 2, 1, 2, 3, 4, 0, 0xe6ae6b },
	{ 74250000, 74250000, 1, 99, 1, 2, 2, 1, 2, 3, 4, 0, 0 },
	{ 75000000, 75000000, 1, 75, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 78750000, 78750000, 1, 78, 2, 1, 1, 3, 0, 3, 4, 0, 0xc00000 },
	{ 79500000, 79500000, 1, 79, 2, 1, 1, 3, 0, 3, 4, 0, 0x7fffff },
	{ 83500000, 83500000, 2, 167, 2, 1, 1, 1, 0, 0, 6, 0, 0 },
	{ 83500000, 104375000, 1, 104, 2, 1, 1, 1, 1, 0, 5, 0, 0x600000 },
	{ 85500000, 85500000, 1, 85, 2, 1, 1, 3, 0, 3, 4, 0, 0x7fffff },
	{ 85750000, 85750000, 1, 85, 2, 1, 1, 3, 0, 3, 4, 0, 0xc00000 },
	{ 85800000, 85800000, 1, 85, 2, 1, 1, 3, 0, 3, 4, 0, 0xcccccc },
	{ 88750000, 88750000, 1, 88, 2, 1, 1, 3, 0, 3, 4, 0, 0xc00000 },
	{ 89910000, 89910000, 1, 89, 2, 1, 1, 3, 0, 3, 4, 0, 0xe8f5c1 },
	{ 90000000, 90000000, 1, 90, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 101000000, 101000000, 1, 101, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 102250000, 102250000, 1, 102, 2, 1, 1, 3, 0, 3, 4, 0, 0x3fffff },
	{ 106500000, 106500000, 1, 106, 2, 1, 1, 3, 0, 3, 4, 0, 0x7fffff },
	{ 108000000, 108000000, 1, 90, 3, 0, 0, 5, 0, 2, 2, 0, 0 },
	{ 119000000, 119000000, 1, 119, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 131481000, 131481000, 1, 131, 2, 1, 1, 3, 0, 3, 4, 0, 0x7b22d1 },
	{ 135000000, 135000000, 1, 135, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 136750000, 136750000, 1, 136, 2, 1, 1, 3, 0, 3, 4, 0, 0xc00000 },
	{ 147180000, 147180000, 1, 147, 2, 1, 1, 3, 0, 3, 4, 0, 0x2e147a },
	{ 148352000, 148352000, 1, 98, 1, 1, 1, 1, 2, 2, 2, 0, 0xe6ae6b },
	{ 148500000, 148500000, 1, 99, 1, 1, 1, 1, 2, 2, 2, 0, 0 },
	{ 154000000, 154000000, 1, 154, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 156000000, 156000000, 1, 156, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 157000000, 157000000, 1, 157, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 162000000, 162000000, 1, 162, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 174250000, 174250000, 1, 145, 3, 0, 0, 5, 0, 2, 2, 0, 0x355555 },
	{ 174500000, 174500000, 1, 174, 2, 1, 1, 3, 0, 3, 4, 0, 0x7fffff },
	{ 174570000, 174570000, 1, 174, 2, 1, 1, 3, 0, 3, 4, 0, 0x91eb84 },
	{ 175500000, 175500000, 1, 175, 2, 1, 1, 3, 0, 3, 4, 0, 0x7fffff },
	{ 185590000, 185590000, 1, 185, 2, 1, 1, 3, 0, 3, 4, 0, 0x970a3c },
	{ 187000000, 187000000, 1, 187, 2, 1, 1, 3, 0, 3, 4, 0, 0 },
	{ 201000000, 201000000, 1, 134, 1, 1, 1, 1, 2, 2, 2, 0, 0 },
	{ 235690000, 235690000, 1, 235, 2, 1, 1, 3, 0, 3, 4, 0, 0xb0a3d6 },
	{ 241500000, 241500000, 1, 161, 1, 1, 1, 4, 0, 2, 2, 0, 0 },
	{ 241700000, 241700000, 1, 241, 2, 1, 1, 3, 0, 3, 4, 0, 0xb33332 },
	{ 262750000, 262750000, 1, 262, 2, 1, 1, 3, 0, 3, 4, 0, 0xc00000 },
	{ 296500000, 296500000, 1, 296, 2, 1, 1, 3, 0, 3, 4, 0, 0x7fffff },
	{ 296703000, 296703000, 1, 98, 0, 1, 1, 1, 0, 2, 2, 0, 0xe6ae6b },
	{ 297000000, 297000000, 1, 99, 0, 1, 1, 1, 0, 2, 2, 0, 0 },
	{ 594000000, 594000000, 1, 99, 0, 2, 0, 1, 0, 1, 1, 0, 0 },
	{ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
};

static const struct post_pll_config post_pll_cfg_table[] = {
	{ 25200000, 1, 80, 13, 3 },
	{ 27000000, 1, 40, 11, 3 },
	{ 27027000, 1, 40, 11, 3 },
	{ 33750000, 1, 40, 11, 3 },
	{ 49000000, 1, 20, 1, 3 },
	{ 65000000, 1, 20, 1, 3 },
	{ 74250000, 1, 20, 1, 3 },
	{ 88750000, 1, 20, 1, 3 },
	{ 108000000, 1, 20, 1, 3 },
	{ 148500000, 1, 20, 1, 3 },
	{ 162000000, 1, 20, 1, 3 },
	{ 174250000, 1, 20, 1, 3 },
	{ 187000000, 1, 20, 1, 3 },
	{ 241700000, 1, 20, 1, 3 },
	{ 297000000, 4, 20, 0, 0 },
	{ 594000000, 4, 20, 0, 0 }, /* postpll_postdiv_en = 0 */
};

struct starfive_hdmi_phy {
	struct device *dev;
	struct regmap *regmap;
	struct phy *phy;
	struct clk *refoclk;

	struct inno_hdmi_phy_pre_pll pre_pll;

	struct clk_hw hw;
	/* Last rate programmed into the pre-PLL, protected by the clk core. */
	unsigned long pixclock;
};

static inline void inno_write(struct starfive_hdmi_phy *inno, u32 reg, u8 val)
{
	regmap_write(inno->regmap, reg * 4, val);
}

static inline void inno_update_bits(struct starfive_hdmi_phy *inno, u16 reg,
				    u8 mask, u8 val)
{
	regmap_update_bits(inno->regmap, reg * 4, mask, val);
}

#define inno_poll(inno, reg, val, cond, sleep_us, timeout_us) \
	regmap_read_poll_timeout((inno)->regmap, (reg) * 4, val, cond, \
				 sleep_us, timeout_us)

static inline struct starfive_hdmi_phy *to_starfive_hdmi_phy(struct clk_hw *hw)
{
	return container_of(hw, struct starfive_hdmi_phy, hw);
}

static int starfive_hdmi_phy_pre_pll_power_up(struct starfive_hdmi_phy *inno)
{
	int ret;

	inno_hdmi_phy_pre_pll_power_down(&inno->pre_pll, false);

	if (inno_hdmi_phy_pre_pll_is_locked(&inno->pre_pll))
		return 0;

	ret = inno_hdmi_phy_pre_pll_wait_locked(&inno->pre_pll, 100000);
	if (ret) {
		dev_err(inno->dev, "Timeout waiting for pre-PLL lock\n");
		inno_hdmi_phy_pre_pll_power_down(&inno->pre_pll, true);
	}

	return ret;
}

/*
 * The bias and RX blocks feed the pre-PLL, so they follow the prepare state
 * of the pixel clock rather than the PHY power state: the clock can stay
 * prepared across a PHY power cycle, and the clk core skips .set_rate when
 * the rate does not change.
 */
static int starfive_hdmi_phy_clk_prepare(struct clk_hw *hw)
{
	struct starfive_hdmi_phy *inno = to_starfive_hdmi_phy(hw);
	int ret;

	inno_update_bits(inno, STF_INNO_BIAS_CONTROL,
			 STF_INNO_BIAS_ENABLE, STF_INNO_BIAS_ENABLE);
	inno_write(inno, STF_INNO_RX_CONTROL, STF_INNO_RX_ENABLE);

	ret = starfive_hdmi_phy_pre_pll_power_up(inno);
	if (ret) {
		inno_write(inno, STF_INNO_RX_CONTROL, 0x00);
		inno_update_bits(inno, STF_INNO_BIAS_CONTROL,
				 STF_INNO_BIAS_ENABLE, 0x00);
	}

	return ret;
}

static void starfive_hdmi_phy_clk_unprepare(struct clk_hw *hw)
{
	struct starfive_hdmi_phy *inno = to_starfive_hdmi_phy(hw);

	inno_hdmi_phy_pre_pll_power_down(&inno->pre_pll, true);
	inno_write(inno, STF_INNO_RX_CONTROL, 0x00);
	inno_update_bits(inno, STF_INNO_BIAS_CONTROL, STF_INNO_BIAS_ENABLE, 0x00);
}

static unsigned long starfive_hdmi_phy_clk_recalc_rate(struct clk_hw *hw,
						       unsigned long parent_rate)
{
	struct starfive_hdmi_phy *inno = to_starfive_hdmi_phy(hw);

	/*
	 * Reading the PLL back requires the HDMI controller's system clock,
	 * which the sibling controller driver holds and this driver cannot
	 * request without creating a probe cycle with voutcrg. The clock
	 * framework walks every registered clock regardless of which drivers
	 * have bound, so fall back to the cached rate whenever this clock is
	 * not prepared; an unclocked access to the shared register window
	 * wedges the bus hard enough that the CPU stops taking NMIs.
	 */
	if (!clk_hw_is_prepared(hw))
		return inno->pixclock;

	inno->pixclock = inno_hdmi_phy_pre_pll_recalc_rate(&inno->pre_pll,
							   parent_rate);

	return inno->pixclock;
}

static int starfive_hdmi_phy_clk_determine_rate(struct clk_hw *hw,
						struct clk_rate_request *req)
{
	struct starfive_hdmi_phy *inno = to_starfive_hdmi_phy(hw);

	return inno_hdmi_phy_pre_pll_determine_rate(&inno->pre_pll, req);
}

static int starfive_hdmi_phy_clk_set_rate(struct clk_hw *hw, unsigned long rate,
					  unsigned long parent_rate)
{
	struct starfive_hdmi_phy *inno = to_starfive_hdmi_phy(hw);
	const struct inno_hdmi_phy_pre_pll_config *cfg;

	/*
	 * The JH7110 only drives 8bpc, so the TMDS clock always matches the
	 * pixel clock.
	 */
	cfg = inno_hdmi_phy_pre_pll_lookup(&inno->pre_pll, rate, rate);
	if (IS_ERR(cfg))
		return PTR_ERR(cfg);

	dev_dbg(inno->dev, "%s rate %lu tmdsclk %lu\n",
		__func__, rate, cfg->tmdsclock);

	inno_hdmi_phy_pre_pll_power_down(&inno->pre_pll, true);
	inno_hdmi_phy_pre_pll_configure(&inno->pre_pll, cfg);
	inno->pixclock = rate;

	/* An unprepared clock stays powered down until .prepare. */
	if (!clk_hw_is_prepared(hw))
		return 0;

	return starfive_hdmi_phy_pre_pll_power_up(inno);
}

static const struct clk_ops starfive_hdmi_phy_clk_ops = {
	.prepare = starfive_hdmi_phy_clk_prepare,
	.unprepare = starfive_hdmi_phy_clk_unprepare,
	.recalc_rate = starfive_hdmi_phy_clk_recalc_rate,
	.determine_rate = starfive_hdmi_phy_clk_determine_rate,
	.set_rate = starfive_hdmi_phy_clk_set_rate,
};

static void starfive_hdmi_phy_power_down(struct starfive_hdmi_phy *inno)
{
	inno_write(inno, STF_INNO_TMDS_CONTROL, 0x00);
	inno_write(inno, STF_INNO_SERIALIER_CONTROL, 0x00);
	inno_write(inno, STF_INNO_LDO_CONTROL, 0x00);

	/* Power down Post-PLL */
	inno_update_bits(inno, STF_INNO_POST_PLL_DIV_1,
			 STF_INNO_POST_PLL_POWER_DOWN,
			 STF_INNO_POST_PLL_POWER_DOWN);
}

static int starfive_hdmi_phy_power_on(struct phy *phy)
{
	struct starfive_hdmi_phy *inno = phy_get_drvdata(phy);
	const struct post_pll_config *cfg = NULL;
	const struct inno_hdmi_phy_pre_pll_config *pre_cfg;
	unsigned long tmdsclock;
	u8 reg_1ad_value;
	u8 reg_1aa_value;
	unsigned int i;

	u32 v;
	int ret;

	tmdsclock = clk_hw_get_rate(&inno->hw);
	pre_cfg = inno_hdmi_phy_pre_pll_lookup(&inno->pre_pll, tmdsclock,
					       tmdsclock);
	if (IS_ERR(pre_cfg)) {
		dev_err(inno->dev, "no pre-PLL config for current pixel clock\n");
		return PTR_ERR(pre_cfg);
	}
	tmdsclock = pre_cfg->tmdsclock;

	/* Find Post-PLL config */
	for (i = 0; i < ARRAY_SIZE(post_pll_cfg_table); i++) {
		if (tmdsclock <= post_pll_cfg_table[i].tmdsclock) {
			cfg = &post_pll_cfg_table[i];
			break;
		}
	}

	if (!cfg) {
		dev_err(inno->dev, "Failed to find Post-PLL config\n");
		ret = -EINVAL;
		goto err_power_down;
	}
	dev_dbg(inno->dev, "Inno HDMI PHY Power On: tmdsclk %lu\n", tmdsclock);

	/* The post divider value is written to the register as-is. */
	reg_1ad_value = cfg->post_div_en ? cfg->postdiv : 0x00;
	reg_1aa_value = STF_INNO_POST_PLL_REFCLK_SEL_TMDS;
	if (cfg->post_div_en)
		reg_1aa_value |= STF_INNO_POST_PLL_POST_DIV_ENABLE;

	/*
	 * Pre-PLL is already prepared and running via the clk_set_rate and
	 * prepare calls from the controller/bridge. Now, configure and enable
	 * the Post-PLL and TMDS outputs, keeping the Post-PLL powered down
	 * while its dividers change.
	 */
	inno_update_bits(inno, STF_INNO_POST_PLL_DIV_1,
			 STF_INNO_POST_PLL_POWER_DOWN,
			 STF_INNO_POST_PLL_POWER_DOWN);

	inno_write(inno, STF_INNO_POST_PLL_DIV_2,
		   STF_INNO_POST_PLL_FB_DIV_8(cfg->fbdiv) |
		   STF_INNO_POST_PLL_PRE_DIV(cfg->prediv));
	inno_write(inno, STF_INNO_POST_PLL_DIV_3,
		   STF_INNO_POST_PLL_FB_DIV_7_0(cfg->fbdiv));
	inno_write(inno, STF_INNO_POST_PLL_DIV_4, reg_1ad_value);

	/* Power up Post-PLL */
	inno_write(inno, STF_INNO_POST_PLL_DIV_1, reg_1aa_value);

	/* Wait for post PLL lock */
	ret = inno_poll(inno, STF_INNO_POST_PLL_LOCK_STATUS, v,
			v & STF_INNO_POST_PLL_LOCK, 1000, 100000);
	if (ret) {
		dev_err(inno->dev, "Post-PLL locking failed\n");
		goto err_power_down;
	}

	inno_write(inno, STF_INNO_LDO_CONTROL, STF_INNO_LDO_ENABLE);
	inno_write(inno, STF_INNO_SERIALIER_CONTROL,
		   STF_INNO_SERIALIER_ENABLE);
	/* Bit 7 is undocumented but set by the vendor sequence. */
	inno_write(inno, STF_INNO_TMDS_CONTROL,
		   BIT(7) | STF_INNO_TMDS_DRIVER_ENABLE);

	return 0;

	/*
	 * The PHY core leaves power_count at zero when .power_on fails and
	 * never calls .power_off, so undo the blocks enabled above here.
	 */
err_power_down:
	starfive_hdmi_phy_power_down(inno);
	return ret;
}

static int starfive_hdmi_phy_power_off(struct phy *phy)
{
	struct starfive_hdmi_phy *inno = phy_get_drvdata(phy);

	dev_dbg(inno->dev, "Inno HDMI PHY Power Off\n");

	starfive_hdmi_phy_power_down(inno);

	return 0;
}

static const struct phy_ops starfive_hdmi_phy_ops = {
	.owner = THIS_MODULE,
	.power_on = starfive_hdmi_phy_power_on,
	.power_off = starfive_hdmi_phy_power_off,
};

static int starfive_hdmi_phy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device *parent = dev->parent;
	struct starfive_hdmi_phy *inno;
	struct phy_provider *phy_provider;
	struct regmap *regmap;
	struct clk_init_data init = {};
	const char *refoclk_name;
	int ret;

	inno = devm_kzalloc(dev, sizeof(*inno), GFP_KERNEL);
	if (!inno)
		return -ENOMEM;

	inno->dev = dev;

	/* Get the regmap from the parent device */
	regmap = dev_get_regmap(parent, NULL);
	if (!regmap) {
		dev_err(dev, "Failed to get parent regmap\n");
		return -ENODEV;
	}
	inno->regmap = regmap;

	/*
	 * The PHY block sits behind the HDMI controller in the shared register
	 * space, so the common pre-PLL helpers need a 0x100 register offset.
	 */
	inno->pre_pll.dev = dev;
	inno->pre_pll.regmap = regmap;
	inno->pre_pll.offset = 0x100;
	inno->pre_pll.table = pre_pll_cfg_table;
	inno->pre_pll.table_size = ARRAY_SIZE(pre_pll_cfg_table);

	/*
	 * The reference clock must run for .set_rate/.recalc_rate to work. Get
	 * it enabled through devres so it is released after everything below.
	 */
	inno->refoclk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(inno->refoclk))
		return dev_err_probe(dev, PTR_ERR(inno->refoclk),
				     "failed to get oscillator-ref clock\n");

	/* Initialize and register the clock provider */
	refoclk_name = __clk_get_name(inno->refoclk);
	init.parent_names = &refoclk_name;
	init.num_parents = 1;
	init.flags = 0;
	init.name = "hdmi_pclk";
	init.ops = &starfive_hdmi_phy_clk_ops;

	inno->hw.init = &init;
	ret = devm_clk_hw_register(dev, &inno->hw);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to register clock provider\n");

	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, &inno->hw);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add clock provider\n");

	/*
	 * Do not program a default rate here. The PHY registers live in the
	 * window gated by the controller's system clock, which this driver
	 * cannot hold without creating a probe cycle with voutcrg, and
	 * .set_rate writes to them. Leave the hardware alone until the
	 * controller drives it from its .enable hook.
	 */

	/* Create and register the PHY provider */
	inno->phy = devm_phy_create(inno->dev, NULL, &starfive_hdmi_phy_ops);
	if (IS_ERR(inno->phy))
		return dev_err_probe(dev, PTR_ERR(inno->phy),
				     "failed to create HDMI PHY\n");

	phy_set_drvdata(inno->phy, inno);

	phy_provider = devm_of_phy_provider_register(inno->dev,
						     of_phy_simple_xlate);

	return PTR_ERR_OR_ZERO(phy_provider);
}

static const struct of_device_id starfive_hdmi_phy_of_match[] = {
	{ .compatible = "starfive,jh7110-inno-hdmi-phy", },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, starfive_hdmi_phy_of_match);

static struct platform_driver starfive_hdmi_phy_driver = {
	.probe = starfive_hdmi_phy_probe,
	.driver = {
		.name = "starfive-inno-hdmi-phy",
		.of_match_table = starfive_hdmi_phy_of_match,
	},
};
module_platform_driver(starfive_hdmi_phy_driver);

MODULE_AUTHOR("Michal Wilczynski <m.wilczynski@samsung.com>");
MODULE_DESCRIPTION("StarFive JH7110 Innosilicon HDMI PHY Driver");
MODULE_LICENSE("GPL");
