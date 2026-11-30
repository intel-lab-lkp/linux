// SPDX-License-Identifier: GPL-2.0
/*
 * Cadence SD0803 USB3 PHY driver for the CIX Sky1 SoC.
 *
 * The block provides the two SuperSpeed lanes of the Type-A ports. Both
 * lanes belong to one PHY instance and share the APB clock, the reference
 * clock and the reset pair, so they are always brought up together.
 *
 * Author: Hongliang Yang <hongliang.yang@cixtech.com>
 */

#include <linux/array_size.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include "phy-cix-usb3.h"

/*
 * Cadence SD0803 Type-A USB3 PHY initialization sequence for the CIX
 * Sky1 SoC, taken from the vendor-provided PHY register programming
 * sequence for this SoC.
 */
static const struct reg_sequence sky1_u3phy_conf[] = {
	{CMN_SSM_BIAS_TMR,                  0x0018},
	{CMN_PLLSM0_PLLPRE_TMR,             0x0030},
	{CMN_PLLSM0_PLLLOCK_TMR,            0x00f0},
	{CMN_PLLSM1_PLLPRE_TMR,             0x0030},
	{CMN_PLLSM1_PLLLOCK_TMR,            0x00f0},
	{CMN_BGCAL_INIT_TMR,                0x0078},
	{CMN_BGCAL_ITER_TMR,                0x0078},
	{CMN_IBCAL_INIT_TMR,                0x0018},
	{CMN_TXPUCAL_INIT_TMR,              0x001d},
	{CMN_TXPDCAL_INIT_TMR,              0x001d},
	{CMN_RXCAL_INIT_TMR,                0x02d0},
	{CMN_SD_CAL_PLLCNT_START,           0x0137},
	{RX_SDCAL0_INIT_TMR_LANE0,          0x0018},
	{RX_SDCAL0_INIT_TMR_LANE1,          0x0018},
	{RX_SDCAL0_ITER_TMR_LANE0,          0x0078},
	{RX_SDCAL0_ITER_TMR_LANE1,          0x0078},
	{RX_SDCAL1_INIT_TMR_LANE0,          0x0018},
	{RX_SDCAL1_INIT_TMR_LANE1,          0x0018},
	{RX_SDCAL1_ITER_TMR_LANE0,          0x0078},
	{RX_SDCAL1_ITER_TMR_LANE1,          0x0078},
	{TX_RCVDET_ST_TMR_LANE0,            0x0960},
	{TX_RCVDET_ST_TMR_LANE1,            0x0960},

	{PHY_PLL_CFG_0803,                  0x0000},
	{CMN_PDIAG_PLL0_CLK_SEL_M0,         0x8600},
	{XCVR_DIAG_HSCLK_SEL_LANE0,         0x0000},
	{XCVR_DIAG_HSCLK_SEL_LANE1,         0x0000},
	{XCVR_DIAG_HSCLK_DIV_LANE0,         0x0001},
	{XCVR_DIAG_HSCLK_DIV_LANE1,         0x0001},
	{XCVR_DIAG_PLLDRC_CTRL_LANE0,       0x0041},
	{XCVR_DIAG_PLLDRC_CTRL_LANE1,       0x0041},
	{CMN_PLL0_DSM_DIAG_M0,              0x0004},
	{CMN_PLL1_DSM_DIAG_M0,              0x0004},
	{CMN_PDIAG_PLL1_ITRIM_M0,           0x003f},
	{CMN_PDIAG_PLL0_CP_PADJ_M0,         0x0b17},
	{CMN_PDIAG_PLL1_CP_PADJ_M0,         0x0b17},
	{CMN_PDIAG_PLL0_CP_IADJ_M0,         0x0e01},
	{CMN_PDIAG_PLL1_CP_IADJ_M0,         0x0e01},
	{CMN_PDIAG_PLL0_FILT_PADJ_M0,       0x0d05},
	{CMN_PDIAG_PLL1_FILT_PADJ_M0,       0x0d05},
	{CMN_PLL0_INTDIV_M0,                0x01a0},
	{CMN_PLL1_INTDIV_M0,                0x01a0},
	{CMN_PLL0_FRACDIVL_M0,              0xaaab},
	{CMN_PLL1_FRACDIVL_M0,              0xaaab},
	{CMN_PLL0_FRACDIVH_M0,              0x0002},
	{CMN_PLL1_FRACDIVH_M0,              0x0002},
	{CMN_PLL0_HIGH_THR_M0,              0x0116},
	{CMN_PLL1_HIGH_THR_M0,              0x0116},
	{CMN_PDIAG_PLL0_CTRL_M0,            0x1002},
	{CMN_PDIAG_PLL1_CTRL_M0,            0x1002},
	{CMN_PLL0_SS_CTRL1_M0,		    0x0001}, /* SSC enabled */
	{CMN_PLL0_VCOCAL_INIT_TMR,          0x00f0},
	{CMN_PLL1_VCOCAL_INIT_TMR,          0x00f0},
	{CMN_PLL0_VCOCAL_ITER_TMR,          0x0004},
	{CMN_PLL1_VCOCAL_ITER_TMR,          0x0004},
	{CMN_PLL0_VCOCAL_REFTIM_START,      0x02f8},
	{CMN_PLL1_VCOCAL_REFTIM_START,      0x02f8},
	{CMN_PLL0_VCOCAL_PLLCNT_START,      0x02f8},
	{CMN_PLL1_VCOCAL_PLLCNT_START,      0x02f8},
	{CMN_PLL0_VCOCAL_TCTRL,             0x0003},
	{CMN_PLL1_VCOCAL_TCTRL,             0x0003},
	{CMN_PLL0_LOCK_REFCNT_START,        0x00bf},
	{CMN_PLL1_LOCK_REFCNT_START,        0x00bf},
	{CMN_PLL0_LOCK_PLLCNT_START,        0x00bf},
	{CMN_PLL1_LOCK_PLLCNT_START,        0x00bf},
	{CMN_PLL0_LOCK_PLLCNT_THR,          0x0003},
	{CMN_PLL1_LOCK_PLLCNT_THR,          0x0003},
	{PHY_PIPE_USB3_GEN2_PRE_CFG0_0803,  0x0a0a},
	{PHY_PIPE_USB3_GEN2_POST_CFG0_0803, 0x1000},
	{PHY_PIPE_USB3_GEN2_POST_CFG1_0803, 0x0010},
	{CMN_CDIAG_CDB_PWRI_OVRD,           0x8200},
	{CMN_CDIAG_XCVRC_PWRI_OVRD,         0x8200},
	{TX_PSC_A0_LANE0,                   0x02ff},
	{TX_PSC_A0_LANE1,                   0x02ff},
	{TX_PSC_A1_LANE0,                   0x06af},
	{TX_PSC_A1_LANE1,                   0x06af},
	{TX_PSC_A2_LANE0,                   0x06ae},
	{TX_PSC_A2_LANE1,                   0x06ae},
	{TX_PSC_A3_LANE0,                   0x06ae},
	{TX_PSC_A3_LANE1,                   0x06ae},
	{RX_PSC_A0_LANE0,                   0x0d1d},
	{RX_PSC_A0_LANE1,                   0x0d1d},
	{RX_PSC_A1_LANE0,                   0x0d1d},
	{RX_PSC_A1_LANE1,                   0x0d1d},
	{RX_PSC_A2_LANE0,                   0x0d00},
	{RX_PSC_A2_LANE1,                   0x0d00},
	{RX_PSC_A3_LANE0,                   0x0500},
	{RX_PSC_A3_LANE1,                   0x0500},
	{TX_TXCC_CTRL_LANE0,                0x2a82},
	{TX_TXCC_CTRL_LANE1,                0x2a82},
	{TX_TXCC_CPOST_MULT_01_LANE0,       0x0014},
	{TX_TXCC_CPOST_MULT_01_LANE1,       0x0014},
	{TX_TXCC_MGNFS_MULT_000_LANE0,      0x0002},
	{TX_TXCC_MGNFS_MULT_000_LANE1,      0x0002},
	{RX_SIGDET_HL_FILT_TMR_LANE0,       0x0013},
	{RX_SIGDET_HL_FILT_TMR_LANE1,       0x0013},
	{RX_REE_GCSM1_CTRL_LANE0,           0x0000},
	{RX_REE_GCSM1_CTRL_LANE1,           0x0000},
	{RX_REE_ATTEN_THR_LANE0,            0x0c02},
	{RX_REE_ATTEN_THR_LANE1,            0x0c02},
	{RX_REE_SMGM_CTRL1_LANE0,           0x0330},
	{RX_REE_SMGM_CTRL1_LANE1,           0x0330},
	{RX_REE_SMGM_CTRL2_LANE0,           0x0300},
	{RX_REE_SMGM_CTRL2_LANE1,           0x0300},
	{XCVR_DIAG_PSC_OVRD_LANE0,          0x0003},
	{XCVR_DIAG_PSC_OVRD_LANE1,          0x0003},
	{RX_DIAG_SIGDET_TUNE_LANE0,         0x1004},
	{RX_DIAG_SIGDET_TUNE_LANE1,         0x1004},
	{RX_DIAG_NQST_CTRL_LANE0,           0x00f9},
	{RX_DIAG_NQST_CTRL_LANE1,           0x00f9},
	{RX_DIAG_DFE_AMP_TUNE_2_LANE0,      0x0c01},
	{RX_DIAG_DFE_AMP_TUNE_2_LANE1,      0x0c01},
	{RX_DIAG_DFE_AMP_TUNE_3_LANE0,      0x0002},
	{RX_DIAG_DFE_AMP_TUNE_3_LANE1,      0x0002},
	{RX_DIAG_PI_CAP_LANE0,              0x0000},
	{RX_DIAG_PI_CAP_LANE1,              0x0000},
	{RX_DIAG_PI_RATE_LANE0,             0x0031},
	{RX_DIAG_PI_RATE_LANE1,             0x0031},
	{RX_CDRLF_CNFG_LANE0,               0x018c},
	{RX_CDRLF_CNFG_LANE1,               0x018c},
	{RX_CDRLF_CNFG3_LANE0,              0x0003},
	{RX_CDRLF_CNFG3_LANE1,              0x0003}
};

struct cix_u3phy {
	struct device *dev;
	void __iomem *base;
	struct regmap *phy_regmap;
	struct reset_control *preset;
	struct reset_control *reset;
	struct clk_bulk_data *clks;
	int num_clks;
};

static int cix_u3phy_exit(struct phy *phy)
{
	struct cix_u3phy *u3phy = phy_get_drvdata(phy);

	reset_control_assert(u3phy->reset);
	reset_control_assert(u3phy->preset);
	clk_bulk_disable_unprepare(u3phy->num_clks, u3phy->clks);

	return 0;
}

static int cix_u3phy_init(struct phy *phy)
{
	struct cix_u3phy *u3phy = phy_get_drvdata(phy);
	int ret;

	/* usb rcsu reset is default deassert */
	reset_control_assert(u3phy->reset);
	reset_control_assert(u3phy->preset);

	ret = clk_bulk_prepare_enable(u3phy->num_clks, u3phy->clks);
	if (ret) {
		dev_err(u3phy->dev, "failed to enable the PHY clocks\n");
		return ret;
	}

	reset_control_deassert(u3phy->preset);
	ret = regmap_multi_reg_write(u3phy->phy_regmap, sky1_u3phy_conf,
				     ARRAY_SIZE(sky1_u3phy_conf));
	if (ret) {
		dev_err(u3phy->dev, "failed to write the PHY register sequence\n");
		goto assert_resets;
	}

	reset_control_deassert(u3phy->reset);

	return 0;

assert_resets:
	reset_control_assert(u3phy->preset);
	reset_control_assert(u3phy->reset);
	clk_bulk_disable_unprepare(u3phy->num_clks, u3phy->clks);

	return ret;
}

static int u3phy_regmap_write(void *context, unsigned int reg, unsigned int val)
{
	struct cix_u3phy *u3phy = context;
	u32 offset = reg << 2;

	writel(val, u3phy->base + offset);

	return 0;
}

static int u3phy_regmap_read(void *context, unsigned int reg, unsigned int *val)
{
	struct cix_u3phy *u3phy = context;
	u32 offset = reg << 2;

	*val = readl(u3phy->base + offset);

	return 0;
}

static const struct regmap_config cix_u3phy_regmap_cfg = {
	.reg_bits = 32,
	.reg_stride = 1,
	.val_bits = 16,
	.fast_io = true,
	.reg_write = u3phy_regmap_write,
	.reg_read = u3phy_regmap_read,
};

static const struct phy_ops cix_u3phy_ops = {
	.init		= cix_u3phy_init,
	.exit		= cix_u3phy_exit,
	.owner		= THIS_MODULE,
};

static int cix_u3phy_probe(struct platform_device *pdev)
{
	struct cix_u3phy *u3phy;
	struct device *dev = &pdev->dev;
	struct phy_provider *phy_provider;
	struct phy *phy;

	u3phy = devm_kzalloc(dev, sizeof(*u3phy), GFP_KERNEL);
	if (!u3phy)
		return -ENOMEM;
	u3phy->dev = dev;
	u3phy->reset = devm_reset_control_get_exclusive(dev, "core");
	if (IS_ERR(u3phy->reset))
		return dev_err_probe(dev, PTR_ERR(u3phy->reset),
				     "failed to get core reset\n");
	u3phy->preset = devm_reset_control_get_exclusive(dev, "apb");
	if (IS_ERR(u3phy->preset))
		return dev_err_probe(dev, PTR_ERR(u3phy->preset),
				     "failed to get APB reset\n");
	u3phy->num_clks = devm_clk_bulk_get_all(dev, &u3phy->clks);
	if (u3phy->num_clks < 0)
		return dev_err_probe(dev, u3phy->num_clks,
				     "failed to get the PHY clocks\n");
	if (u3phy->num_clks != 2)
		return dev_err_probe(dev, -EINVAL, "expected 2 PHY clocks, got %d\n",
				     u3phy->num_clks);
	u3phy->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(u3phy->base))
		return PTR_ERR(u3phy->base);
	u3phy->phy_regmap = devm_regmap_init(dev, NULL, u3phy, &cix_u3phy_regmap_cfg);
	if (IS_ERR(u3phy->phy_regmap))
		return dev_err_probe(dev, PTR_ERR(u3phy->phy_regmap),
				     "failed to init PHY regmap\n");
	/*
	 * The PHY block drives both USB3 lanes, so a single PHY instance is
	 * exported for the two controllers that share it. The PHY core
	 * serializes and reference counts the init and exit calls.
	 */
	phy = devm_phy_create(dev, NULL, &cix_u3phy_ops);
	if (IS_ERR(phy))
		return dev_err_probe(dev, PTR_ERR(phy), "failed to create phy\n");
	phy_set_drvdata(phy, u3phy);

	/* keep the PHY in reset until a consumer calls phy_init() */
	reset_control_assert(u3phy->reset);
	reset_control_assert(u3phy->preset);

	phy_provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	if (IS_ERR(phy_provider))
		return dev_err_probe(dev, PTR_ERR(phy_provider),
				     "failed to register phy provider\n");

	return 0;
}

static const struct of_device_id cix_u3phy_dt_match[] = {
	{ .compatible = "cix,sky1-usb3-phy" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, cix_u3phy_dt_match);

static struct platform_driver cix_usb3_phy_driver = {
	.probe		= cix_u3phy_probe,
	.driver		= {
		.name	= "cix-usb3-phy",
		.of_match_table = cix_u3phy_dt_match,
	},
};

module_platform_driver(cix_usb3_phy_driver);

MODULE_AUTHOR("Hongliang Yang <hongliang.yang@cixtech.com>");
MODULE_DESCRIPTION("CIX Sky1 USB3 PHY driver");
MODULE_LICENSE("GPL");
