// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (c) 2025, The Linux Foundation. All rights reserved.
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/reset.h>
#include <linux/units.h>

#define PCIE_RST_ASSERT_DELAY_MIN_US	100
#define PCIE_RST_ASSERT_DELAY_MAX_US	150
#define PCIE_PIPE_CLK_DELAY_MIN_US	5000
#define PCIE_PIPE_CLK_DELAY_MAX_US	5100
#define PCIE_CLK_EN_DELAY_MIN_US	30
#define PCIE_CLK_EN_DELAY_MAX_US	50

#define USB3_RST_ASSERT_DELAY_MIN_US	1
#define USB3_RST_ASSERT_DELAY_MAX_US	5
#define USB3_CLK_EN_DELAY_MIN_US	35
#define USB3_CLK_EN_DELAY_MAX_US	40

#define CDR_CTRL_REG_1		0x80
#define CDR_CTRL_REG_2		0x84
#define CDR_CTRL_REG_3		0x88
#define CDR_CTRL_REG_4		0x8c
#define CDR_CTRL_REG_5		0x90
#define CDR_CTRL_REG_6		0x94
#define CDR_CTRL_REG_7		0x98
#define SSCG_CTRL_REG_1		0x9c
#define SSCG_CTRL_REG_2		0xa0
#define SSCG_CTRL_REG_3		0xa4
#define SSCG_CTRL_REG_4		0xa8
#define SSCG_CTRL_REG_5		0xac
#define SSCG_CTRL_REG_6		0xb0
#define PCS_INTERNAL_CONTROL_2	0x2d8

#define PHY_CFG_PLLCFG				0x220
#define PHY_CFG_EIOS_DTCT_REG			0x3e4
#define PHY_CFG_GEN3_ALIGN_HOLDOFF_TIME		0x3e8

#define TCSR_USB_MUX_SEL		BIT(0)

#define PHY_IS_USB3(phy)	((phy)->data->phy_type == PHY_TYPE_USB3)

struct qcom_uniphy_regs {
	u32 offset;
	u32 val;
};

struct qcom_uniphy_data {
	int lane_offset; /* offset between the lane register bases */
	u32 phy_type;
	const struct qcom_uniphy_regs *init_seq;
	u32 init_seq_num;
	u32 pipe_clk_rate;
};

struct qcom_uniphy {
	struct phy phy;
	struct device *dev;
	const struct qcom_uniphy_data *data;
	struct clk_bulk_data *clks;
	int num_clks;
	struct reset_control_bulk_data *resets;
	int num_resets;
	void __iomem *base;
	int lanes;
	struct regulator *vreg;
	struct regmap *tcsr;
	unsigned int mux_offset;
};

#define PHY_INIT_CFG(o, v)		\
	{				\
		.offset = o,		\
		.val = v,		\
	}

static const struct qcom_uniphy_regs ipq5018_pcie_regs[] = {
	PHY_INIT_CFG(SSCG_CTRL_REG_4, 0x1cb9),
	PHY_INIT_CFG(SSCG_CTRL_REG_5, 0x023a),
	PHY_INIT_CFG(SSCG_CTRL_REG_3, 0xd360),
	PHY_INIT_CFG(SSCG_CTRL_REG_1, 0x1),
	PHY_INIT_CFG(SSCG_CTRL_REG_2, 0xeb),
	PHY_INIT_CFG(CDR_CTRL_REG_4, 0x3f9),
	PHY_INIT_CFG(CDR_CTRL_REG_5, 0x1c9),
	PHY_INIT_CFG(CDR_CTRL_REG_2, 0x419),
	PHY_INIT_CFG(CDR_CTRL_REG_1, 0x200),
	PHY_INIT_CFG(PCS_INTERNAL_CONTROL_2, 0xf101),
};

static const struct qcom_uniphy_regs ipq5018_usb3_regs[] = {
	PHY_INIT_CFG(SSCG_CTRL_REG_4, 0x1cb9),
	PHY_INIT_CFG(SSCG_CTRL_REG_5, 0x023a),
	PHY_INIT_CFG(SSCG_CTRL_REG_3, 0xd360),
	PHY_INIT_CFG(SSCG_CTRL_REG_1, 0x1),
	PHY_INIT_CFG(SSCG_CTRL_REG_2, 0xeb),
};

static const struct qcom_uniphy_regs ipq5332_pcie_regs[] = {
	PHY_INIT_CFG(PHY_CFG_PLLCFG, 0x30),
	PHY_INIT_CFG(PHY_CFG_EIOS_DTCT_REG, 0x53ef),
	PHY_INIT_CFG(PHY_CFG_GEN3_ALIGN_HOLDOFF_TIME, 0xcf),
};

static const struct qcom_uniphy_data ipq5018_pcie_data = {
	.lane_offset	= 0x800,
	.phy_type	= PHY_TYPE_PCIE,
	.init_seq	= ipq5018_pcie_regs,
	.init_seq_num	= ARRAY_SIZE(ipq5018_pcie_regs),
	.pipe_clk_rate	= 125 * MEGA,
};

static const struct qcom_uniphy_data ipq5018_usb3_data = {
	.lane_offset	= 0x800,
	.phy_type	= PHY_TYPE_USB3,
	.init_seq	= ipq5018_usb3_regs,
	.init_seq_num	= ARRAY_SIZE(ipq5018_usb3_regs),
	.pipe_clk_rate	= 250 * MEGA,
};

static const struct qcom_uniphy_data ipq5332_pcie_data = {
	.lane_offset	= 0x800,
	.phy_type	= PHY_TYPE_PCIE,
	.init_seq	= ipq5332_pcie_regs,
	.init_seq_num	= ARRAY_SIZE(ipq5332_pcie_regs),
	.pipe_clk_rate	= 250 * MEGA,
};

static void qcom_uniphy_pcie_usb3_init(struct qcom_uniphy *phy)
{
	const struct qcom_uniphy_data *data = phy->data;
	const struct qcom_uniphy_regs *init_seq;
	void __iomem *base = phy->base;
	int lane, i;

	for (lane = 0; lane < phy->lanes; lane++) {
		init_seq = data->init_seq;

		for (i = 0; i < data->init_seq_num; i++)
			writel(init_seq[i].val, base + init_seq[i].offset);

		base += data->lane_offset;
	}
}

static int qcom_uniphy_pcie_power_off(struct phy *x)
{
	struct qcom_uniphy *phy = phy_get_drvdata(x);

	clk_bulk_disable_unprepare(phy->num_clks, phy->clks);

	return reset_control_bulk_assert(phy->num_resets, phy->resets);
}

static int qcom_uniphy_pcie_power_on(struct phy *x)
{
	struct qcom_uniphy *phy = phy_get_drvdata(x);
	int ret;

	ret = reset_control_bulk_assert(phy->num_resets, phy->resets);
	if (ret) {
		dev_err(phy->dev, "reset assert failed (%d)\n", ret);
		return ret;
	}

	usleep_range(PCIE_RST_ASSERT_DELAY_MIN_US, PCIE_RST_ASSERT_DELAY_MAX_US);

	ret = reset_control_bulk_deassert(phy->num_resets, phy->resets);
	if (ret) {
		dev_err(phy->dev, "reset deassert failed (%d)\n", ret);
		return ret;
	}

	usleep_range(PCIE_PIPE_CLK_DELAY_MIN_US, PCIE_PIPE_CLK_DELAY_MAX_US);

	ret = clk_bulk_prepare_enable(phy->num_clks, phy->clks);
	if (ret) {
		dev_err(phy->dev, "clk prepare and enable failed %d\n", ret);
		reset_control_bulk_assert(phy->num_resets, phy->resets);
		return ret;
	}

	usleep_range(PCIE_CLK_EN_DELAY_MIN_US, PCIE_CLK_EN_DELAY_MAX_US);

	qcom_uniphy_pcie_usb3_init(phy);

	return 0;
}

static int qcom_uniphy_usb3_power_off(struct phy *x)
{
	struct qcom_uniphy *phy = phy_get_drvdata(x);

	clk_bulk_disable_unprepare(phy->num_clks, phy->clks);

	reset_control_bulk_assert(phy->num_resets, phy->resets);

	regulator_disable(phy->vreg);

	return 0;
}

static int qcom_uniphy_usb3_power_on(struct phy *x)
{
	struct qcom_uniphy *phy = phy_get_drvdata(x);
	int ret;

	ret = regulator_enable(phy->vreg);
	if (ret) {
		dev_err(phy->dev, "failed to enable regulator: %d\n", ret);
		return ret;
	}

	ret = reset_control_bulk_assert(phy->num_resets, phy->resets);
	if (ret) {
		dev_err(phy->dev, "reset assert failed (%d)\n", ret);
		goto err_disable_regulator;
	}

	usleep_range(USB3_RST_ASSERT_DELAY_MIN_US, USB3_RST_ASSERT_DELAY_MAX_US);

	ret = reset_control_bulk_deassert(phy->num_resets, phy->resets);
	if (ret) {
		dev_err(phy->dev, "reset deassert failed (%d)\n", ret);
		goto err_disable_regulator;
	}

	ret = clk_bulk_prepare_enable(phy->num_clks, phy->clks);
	if (ret) {
		dev_err(phy->dev, "clk prepare and enable failed %d\n", ret);
		reset_control_bulk_assert(phy->num_resets, phy->resets);
		goto err_disable_regulator;
	}

	usleep_range(USB3_CLK_EN_DELAY_MIN_US, USB3_CLK_EN_DELAY_MAX_US);

	qcom_uniphy_pcie_usb3_init(phy);

	return 0;

err_disable_regulator:
	regulator_disable(phy->vreg);

	return ret;
}

static int qcom_uniphy_usb3_get_resources(struct platform_device *pdev,
					  struct qcom_uniphy *phy)
{
	struct device *dev = phy->dev;

	phy->vreg = devm_regulator_get(dev, "vdd");
	if (IS_ERR(phy->vreg))
		return dev_err_probe(dev, PTR_ERR(phy->vreg), "failed to get regulator\n");

	phy->tcsr = syscon_regmap_lookup_by_phandle_args(dev->of_node,
							 "qcom,phy-usb-mux-sel",
							 1, &phy->mux_offset);
	if (IS_ERR(phy->tcsr))
		return dev_err_probe(dev, PTR_ERR(phy->tcsr), "failed to get regmap\n");

	phy->lanes = 1;

	return 0;
}

static int qcom_uniphy_pcie_usb3_get_resources(struct platform_device *pdev,
					       struct qcom_uniphy *phy)
{
	struct device *dev = phy->dev;
	struct resource *res;
	int i, count, ret;

	phy->base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(phy->base))
		return PTR_ERR(phy->base);

	phy->num_clks = devm_clk_bulk_get_all(dev, &phy->clks);
	if (phy->num_clks < 0)
		return phy->num_clks;

	count = of_count_phandle_with_args(dev->of_node, "resets", "#reset-cells");
	if (count < 0)
		return count;

	phy->resets = devm_kcalloc(dev, count, sizeof(*phy->resets), GFP_KERNEL);
	if (!phy->resets)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		phy->resets[i].rstc = devm_reset_control_get_exclusive_by_index(dev, i);
		if (IS_ERR(phy->resets[i].rstc))
			return PTR_ERR(phy->resets[i].rstc);
	}

	phy->num_resets = count;

	if (PHY_IS_USB3(phy))
		return qcom_uniphy_usb3_get_resources(pdev, phy);

	ret = of_property_read_u32(dev_of_node(dev), "num-lanes", &phy->lanes);
	if (ret)
		return dev_err_probe(dev, ret, "Couldn't read num-lanes\n");

	return 0;
}

/*
 * Register a fixed rate pipe clock.
 *
 * The <s>_pipe_clksrc generated by PHY goes to the GCC that gate
 * controls it. The <s>_pipe_clk coming out of the GCC is requested
 * by the PHY driver for its operations.
 * We register the <s>_pipe_clksrc here. The gcc driver takes care
 * of assigning this <s>_pipe_clksrc as parent to <s>_pipe_clk.
 * Below picture shows this relationship.
 *
 *         +---------------+
 *         |   PHY block   |<<---------------------------------------+
 *         |               |                                         |
 *         |   +-------+   |                   +-----+               |
 *   I/P---^-->|  PLL  |---^--->pipe_clksrc--->| GCC |--->pipe_clk---+
 *    clk  |   +-------+   |                   +-----+
 *         +---------------+
 */
static inline int phy_pipe_clk_register(struct qcom_uniphy *phy, int id)
{
	const struct qcom_uniphy_data *data = phy->data;
	struct clk_hw *hw;
	char name[64];

	snprintf(name, sizeof(name), "%sphy%d_pipe_clk_src",
		 (PHY_IS_USB3(phy)) ? "usb" : "", id);
	hw = devm_clk_hw_register_fixed_rate(phy->dev, name, NULL, 0,
					     data->pipe_clk_rate);
	if (IS_ERR(hw))
		return dev_err_probe(phy->dev, PTR_ERR(hw),
				     "Unable to register %s\n", name);

	return devm_of_clk_add_hw_provider(phy->dev, of_clk_hw_simple_get, hw);
}

static int qcom_uniphy_usb_mux_select(struct qcom_uniphy *phy, bool enable)
{
	return regmap_assign_bits(phy->tcsr, phy->mux_offset,
				  TCSR_USB_MUX_SEL, enable);
}

static const struct of_device_id qcom_uniphy_pcie_usb3_id_table[] = {
	{
		.compatible = "qcom,ipq5018-uniphy-pcie-phy",
		.data = &ipq5018_pcie_data,
	}, {
		.compatible = "qcom,ipq5018-uniphy-usb3-phy",
		.data = &ipq5018_usb3_data,
	}, {
		.compatible = "qcom,ipq5332-uniphy-pcie-phy",
		.data = &ipq5332_pcie_data,
	}, {
		/* Sentinel */
	},
};
MODULE_DEVICE_TABLE(of, qcom_uniphy_pcie_usb3_id_table);

static const struct phy_ops qcom_uniphy_pcie_ops = {
	.power_on	= qcom_uniphy_pcie_power_on,
	.power_off	= qcom_uniphy_pcie_power_off,
	.owner          = THIS_MODULE,
};

static const struct phy_ops qcom_uniphy_usb3_ops = {
	.power_on	= qcom_uniphy_usb3_power_on,
	.power_off	= qcom_uniphy_usb3_power_off,
	.owner          = THIS_MODULE,
};

static int qcom_uniphy_pcie_usb3_probe(struct platform_device *pdev)
{
	struct phy_provider *phy_provider;
	struct device *dev = &pdev->dev;
	struct qcom_uniphy *phy;
	struct phy *generic_phy;
	int ret;

	phy = devm_kzalloc_obj(&pdev->dev, *phy);
	if (!phy)
		return -ENOMEM;

	platform_set_drvdata(pdev, phy);
	phy->dev = &pdev->dev;

	phy->data = of_device_get_match_data(dev);
	if (!phy->data)
		return -EINVAL;

	ret = qcom_uniphy_pcie_usb3_get_resources(pdev, phy);
	if (ret < 0)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to get resources: %d\n", ret);

	if (PHY_IS_USB3(phy))
		generic_phy = devm_phy_create(phy->dev, NULL, &qcom_uniphy_usb3_ops);
	else
		generic_phy = devm_phy_create(phy->dev, NULL, &qcom_uniphy_pcie_ops);
	if (IS_ERR(generic_phy))
		return PTR_ERR(generic_phy);

	phy_set_drvdata(generic_phy, phy);

	ret = phy_pipe_clk_register(phy, generic_phy->id);
	if (ret)
		dev_err(&pdev->dev, "failed to register phy pipe clk\n");

	phy_provider = devm_of_phy_provider_register(phy->dev,
						     of_phy_simple_xlate);
	if (IS_ERR(phy_provider))
		return PTR_ERR(phy_provider);

	/*
	 * Select USB mux before the controller comes out of reset. Selecting it
	 * later in .power_on leaves the SuperSpeed pads muxed away while the
	 * controller resets, and the SS link training remains in Rx.Detect
	 */
	if (PHY_IS_USB3(phy)) {
		ret = qcom_uniphy_usb_mux_select(phy, true);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "failed to select usb mux\n");
	}

	return 0;
}

static struct platform_driver qcom_uniphy_pcie_usb3_driver = {
	.probe		= qcom_uniphy_pcie_usb3_probe,
	.driver		= {
		.name	= "qcom-uniphy-pcie-usb3-28lp",
		.of_match_table = qcom_uniphy_pcie_usb3_id_table,
	},
};

module_platform_driver(qcom_uniphy_pcie_usb3_driver);

MODULE_DESCRIPTION("Qualcomm IPQ5332 UNIPHY PCIe USB3 28LP PHY driver");
MODULE_LICENSE("GPL");
