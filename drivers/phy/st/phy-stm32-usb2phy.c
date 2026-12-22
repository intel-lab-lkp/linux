// SPDX-License-Identifier: GPL-2.0-only
/*
 * STMicroelectronics STM32 USB2 PHY Controller driver
 * Currently Only supported for STM32MP25
 *
 * Copyright (C) 2022-2026 STMicroelectronics
 * Author(s): Pankaj Dev <pankaj.dev@st.com>.
 */
#include <linux/bitfield.h>
#include <linux/clk-provider.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/usb/role.h>

#define SYSCFG_USB2PHY2CR_USB2PHY2CMN		BIT(2)
#define SYSCFG_USB2PHY2CR_VBUSVALID		BIT(4)
#define SYSCFG_USB2PHY2CR_VBUSVLDEXTSEL		BIT(5)
#define SYSCFG_USB2PHY2CR_VBUSVLDEXT		BIT(6)

#define USBH_NUM_CLK				2

struct stm32_usb2phy {
	struct phy				*phy;
	struct regmap				*regmap;
	struct device				*dev;
	struct reset_control			*rstc;
	struct clk				*phyref;
	struct regulator			*vdd33;
	const struct stm32mp2_usb2phy_hw_data	*hw_data;
	/* Synchronize en_refcnt */
	struct mutex				phy_lock;
	enum phy_mode				mode;
	unsigned int				en_refcnt;
	int					submode;
	u32					cr_offset;
	struct clk_hw				clkpll_hw;
	struct clk_hw				clkcmn_hw;
	/* Must be last */
	struct clk_hw_onecell_data		onecell;
};

struct stm32mp2_usb2phy_hw_data {
	u32			phyrefsel_mask;
	const struct phy_ops	*phy_ops;
};

static int stm32_usb2phy_enable(struct stm32_usb2phy *phy_dev)
{
	const struct stm32mp2_usb2phy_hw_data *phy_data = phy_dev->hw_data;
	unsigned int refsel;
	unsigned long rate;
	int ret;

	mutex_lock(&phy_dev->phy_lock);

	/* Check if a phy is already init or clkpll in use */
	phy_dev->en_refcnt++;
	if (phy_dev->en_refcnt > 1) {
		mutex_unlock(&phy_dev->phy_lock);
		return 0;
	}

	rate = clk_get_rate(phy_dev->phyref);
	if (rate == 19200000) {
		refsel = 0;
	} else if (rate == 20000000) {
		refsel = 1;
	} else if (rate == 24000000) {
		refsel = 2;
	} else {
		ret = -EINVAL;
		goto error_refcnt;
	}

	ret = regmap_update_bits(phy_dev->regmap,
				 phy_dev->cr_offset,
				 phy_data->phyrefsel_mask,
				 field_prep(phy_data->phyrefsel_mask, refsel));
	if (ret)
		goto error_refcnt;

	ret = regulator_enable(phy_dev->vdd33);
	if (ret)
		goto error_refcnt;

	ret = clk_prepare_enable(phy_dev->phyref);
	if (ret)
		goto error_regdis;

	ret = reset_control_reset(phy_dev->rstc);
	if (ret)
		goto error_clkdis;

	mutex_unlock(&phy_dev->phy_lock);

	return 0;

error_clkdis:
	clk_disable_unprepare(phy_dev->phyref);
error_regdis:
	regulator_disable(phy_dev->vdd33);
error_refcnt:
	phy_dev->en_refcnt--;
	mutex_unlock(&phy_dev->phy_lock);

	return ret;
}

static int stm32_usb2phy_disable(struct stm32_usb2phy *phy_dev)
{
	int ret;

	mutex_lock(&phy_dev->phy_lock);

	/* Enable count underflow */
	if (!phy_dev->en_refcnt) {
		mutex_unlock(&phy_dev->phy_lock);
		return -EINVAL;
	}

	/* Check if a phy is still init or clkpll in use */
	phy_dev->en_refcnt--;
	if (phy_dev->en_refcnt) {
		mutex_unlock(&phy_dev->phy_lock);
		return 0;
	}

	ret = reset_control_assert(phy_dev->rstc);
	if (ret)
		goto error_refcnt;

	clk_disable_unprepare(phy_dev->phyref);

	ret = regulator_disable(phy_dev->vdd33);
	if (ret)
		goto error_reg;

	mutex_unlock(&phy_dev->phy_lock);

	return 0;

error_reg:
	clk_prepare_enable(phy_dev->phyref);
	reset_control_deassert(phy_dev->rstc);
error_refcnt:
	phy_dev->en_refcnt++;
	mutex_unlock(&phy_dev->phy_lock);

	return ret;
}

static int stm32_usb2phy_set_mode(struct phy *phy, enum phy_mode mode, int submode)
{
	struct stm32_usb2phy *phy_dev = phy_get_drvdata(phy);
	u32 mask = SYSCFG_USB2PHY2CR_USB2PHY2CMN |
		   SYSCFG_USB2PHY2CR_VBUSVALID |
		   SYSCFG_USB2PHY2CR_VBUSVLDEXT |
		   SYSCFG_USB2PHY2CR_VBUSVLDEXTSEL;
	u32 val;
	int ret;

	if (mode == PHY_MODE_USB_HOST) {
		val = SYSCFG_USB2PHY2CR_VBUSVALID;
	} else if (mode == PHY_MODE_USB_DEVICE) {
		val = SYSCFG_USB2PHY2CR_USB2PHY2CMN |
		      SYSCFG_USB2PHY2CR_VBUSVLDEXTSEL |
		      SYSCFG_USB2PHY2CR_VBUSVLDEXT;
	} else {
		return -EINVAL;
	}

	ret = regmap_update_bits(phy_dev->regmap, phy_dev->cr_offset, mask, val);
	if (ret)
		return ret;

	phy_dev->mode = mode;
	phy_dev->submode = submode;

	return 0;
}

static int stm32_usb2phy1_init(struct phy *phy)
{
	struct stm32_usb2phy *phy_dev = phy_get_drvdata(phy);

	return stm32_usb2phy_enable(phy_dev);
}

static int stm32_usb2phy2_init(struct phy *phy)
{
	struct stm32_usb2phy *phy_dev = phy_get_drvdata(phy);
	int ret;

	ret = stm32_usb2phy_enable(phy_dev);
	if (ret)
		return ret;

	if (phy_dev->mode != PHY_MODE_INVALID) {
		ret = stm32_usb2phy_set_mode(phy, phy_dev->mode, phy_dev->submode);
		if (ret) {
			stm32_usb2phy_disable(phy_dev);
			return ret;
		}
	}

	return 0;
}

static int stm32_usb2phy_exit(struct phy *phy)
{
	struct stm32_usb2phy *phy_dev = phy_get_drvdata(phy);

	return stm32_usb2phy_disable(phy_dev);
}

static const struct phy_ops stm32_usb2phy1_data = {
	.init = stm32_usb2phy1_init,
	.exit = stm32_usb2phy_exit,
	.owner = THIS_MODULE,
};

static const struct phy_ops stm32_usb2phy2_data = {
	.init = stm32_usb2phy2_init,
	.exit = stm32_usb2phy_exit,
	.set_mode = stm32_usb2phy_set_mode,
	.owner = THIS_MODULE,
};

static int stm32_usb2phy_clkpll_prepare(struct clk_hw *hw)
{
	struct stm32_usb2phy *phy_dev = container_of(hw, struct stm32_usb2phy,
						     clkpll_hw);

	return stm32_usb2phy_enable(phy_dev);
}

static void stm32_usb2phy_clkpll_unprepare(struct clk_hw *hw)
{
	struct stm32_usb2phy *phy_dev = container_of(hw, struct stm32_usb2phy,
						     clkpll_hw);

	stm32_usb2phy_disable(phy_dev);
}

static unsigned long stm32_usb2phy_clkpll_recalc_rate(struct clk_hw *hw,
						      unsigned long parent_rate)
{
	return 480000000;
}

static const struct clk_ops stm32_usb2phy_clkpll_ops = {
	.prepare = stm32_usb2phy_clkpll_prepare,
	.unprepare = stm32_usb2phy_clkpll_unprepare,
	.recalc_rate = stm32_usb2phy_clkpll_recalc_rate,
};

static int stm32_usb2phy_clkcmn_prepare(struct clk_hw *hw)
{
	struct stm32_usb2phy *phy_dev = container_of(hw, struct stm32_usb2phy,
						     clkcmn_hw);

	return regmap_clear_bits(phy_dev->regmap, phy_dev->cr_offset,
				 SYSCFG_USB2PHY2CR_USB2PHY2CMN);
}

static void stm32_usb2phy_clkcmn_unprepare(struct clk_hw *hw)
{
	struct stm32_usb2phy *phy_dev = container_of(hw, struct stm32_usb2phy,
						     clkcmn_hw);

	regmap_set_bits(phy_dev->regmap, phy_dev->cr_offset,
			SYSCFG_USB2PHY2CR_USB2PHY2CMN);
}

static const struct clk_ops stm32_usb2phy_clkcmn_ops = {
	.prepare = stm32_usb2phy_clkcmn_prepare,
	.unprepare = stm32_usb2phy_clkcmn_unprepare,
};

static int stm32_usb2phy_probe(struct platform_device *pdev)
{
	struct phy_provider *phy_provider;
	struct device *dev = &pdev->dev;
	struct stm32_usb2phy *phy_dev;
	char *pllname, *cmnname;
	const __be32 *offset;
	struct phy *phy;
	int ret;

	if (!dev->of_node)
		return -EINVAL;

	phy_dev = devm_kzalloc(dev, struct_size(phy_dev, onecell.hws, USBH_NUM_CLK), GFP_KERNEL);
	if (!phy_dev)
		return -ENOMEM;

	phy_dev->dev = dev;
	phy_dev->submode = USB_ROLE_NONE;
	phy_dev->hw_data = device_get_match_data(dev);
	if (!phy_dev->hw_data)
		return -EINVAL;

	dev_set_drvdata(dev, phy_dev);
	mutex_init(&phy_dev->phy_lock);

	phy_dev->rstc = devm_reset_control_get(dev, NULL);
	if (IS_ERR(phy_dev->rstc))
		return dev_err_probe(dev, PTR_ERR(phy_dev->rstc), "Failed to get USB2PHY reset\n");

	phy_dev->phyref = devm_clk_get(dev, NULL);
	if (IS_ERR(phy_dev->phyref))
		return dev_err_probe(dev, PTR_ERR(phy_dev->phyref), "Failed to get phyref clk\n");

	phy_dev->vdd33 = devm_regulator_get(dev, "vdd33");
	if (IS_ERR(phy_dev->vdd33))
		return dev_err_probe(dev, PTR_ERR(phy_dev->vdd33), "Failed to get vdd3v3 supply\n");

	phy_dev->regmap = syscon_node_to_regmap(dev->of_node->parent);
	if (IS_ERR(phy_dev->regmap))
		return dev_err_probe(dev, PTR_ERR(phy_dev->regmap), "Failed to get regmap\n");

	offset = of_get_address(dev->of_node, 0, NULL, NULL);
	if (!offset)
		return dev_err_probe(dev, -EINVAL, "Failed to get regmap offset\n");

	phy_dev->cr_offset = be32_to_cpu(*offset);

	phy = devm_phy_create(dev, NULL, phy_dev->hw_data->phy_ops);
	if (IS_ERR(phy))
		return dev_err_probe(dev, PTR_ERR(phy), "Failed to create PHY\n");

	phy_dev->phy = phy;
	phy_set_drvdata(phy, phy_dev);

	pllname = devm_kasprintf(dev, GFP_KERNEL, "clk_%s_480m",
				 of_node_full_name(dev->of_node));
	if (!pllname)
		return -ENOMEM;

	cmnname = devm_kasprintf(dev, GFP_KERNEL, "clk_%s_cmn",
				 of_node_full_name(dev->of_node));
	if (!cmnname)
		return -ENOMEM;

	phy_dev->onecell.num = USBH_NUM_CLK;
	phy_dev->onecell.hws[0] = &phy_dev->clkpll_hw;
	phy_dev->onecell.hws[1] = &phy_dev->clkcmn_hw;

	phy_dev->clkpll_hw.init = CLK_HW_INIT_NO_PARENT(pllname, &stm32_usb2phy_clkpll_ops, 0);
	ret = devm_clk_hw_register(phy_dev->dev, &phy_dev->clkpll_hw);
	if (ret)
		return dev_err_probe(phy_dev->dev, ret, "Failed to register PLL clock\n");

	phy_dev->clkcmn_hw.init = CLK_HW_INIT_HW(cmnname, &phy_dev->clkpll_hw,
						 &stm32_usb2phy_clkcmn_ops, 0);
	ret = devm_clk_hw_register(phy_dev->dev, &phy_dev->clkcmn_hw);
	if (ret)
		return dev_err_probe(phy_dev->dev, ret, "Failed to register CMN clock\n");

	ret = devm_of_clk_add_hw_provider(phy_dev->dev, of_clk_hw_onecell_get, &phy_dev->onecell);
	if (ret)
		return dev_err_probe(phy_dev->dev, ret, "Failed to add clock provider\n");

	phy_provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	if (IS_ERR(phy_provider))
		return PTR_ERR(phy_provider);

	return 0;
}

/* STM32MP25xx USB 2.0 PHY attached to USB 2.0 Host controller */
static const struct stm32mp2_usb2phy_hw_data stm32mp25_usb2phy1_hwdata = {
	.phyrefsel_mask = GENMASK(6, 4),
	.phy_ops = &stm32_usb2phy1_data,
};

/* STM32MP25xx USB 2.0 PHY attached to USB 2.0 part of DWC3 controller */
static const struct stm32mp2_usb2phy_hw_data stm32mp25_usb2phy2_hwdata = {
	.phyrefsel_mask = GENMASK(14, 12),
	.phy_ops = &stm32_usb2phy2_data,
};

static const struct of_device_id stm32_usb2phy_of_match[] = {
	{ .compatible = "st,stm32mp25-usb2phy1", .data = &stm32mp25_usb2phy1_hwdata },
	{ .compatible = "st,stm32mp25-usb2phy2", .data = &stm32mp25_usb2phy2_hwdata },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, stm32_usb2phy_of_match);

static struct platform_driver stm32_usb2phy_driver = {
	.probe = stm32_usb2phy_probe,
	.driver = {
		.name = "stm32-usb2phy",
		.of_match_table = stm32_usb2phy_of_match,
	}
};

module_platform_driver(stm32_usb2phy_driver);

MODULE_AUTHOR("Pankaj Dev <pankaj.dev@st.com>");
MODULE_DESCRIPTION("STMicroelectronics Generic USB2PHY driver for stm32");
MODULE_LICENSE("GPL");
