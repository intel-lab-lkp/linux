// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) STMicroelectronics 2026 - All Rights Reserved
 * Author: Gabriel Fernandez <gabriel.fernandez@foss.st.com> for STMicroelectronics.
 */

#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/limits.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/regmap.h>

#define SYSCFG_DISPLAYCLKCR		0x5000
#define DISPLAYCLKCR_DPIVSLVDS		GENMASK(1, 0)

/*
 * The LTDC pixel clock source is selected in SYSCFG_DISPLAYCLKCR among
 * the DSI byte lane clock, the LVDS PHY pixel clock (reset value) and
 * the LTDC kernel clock, which is used with the RGB (DPI) output.
 *
 * The parents are listed in the DPIVSLVDS field order, while .index refers
 * to the "clocks" property of the SYSCFG node, ordered "ltdc", "lvds", "dsi"
 * so that the inputs missing on a SoC can be omitted at the end of the list.
 */
static const struct clk_parent_data clk_pix_ltdc_parents[] = {
	{ .index = 2 },	/* dsi */
	{ .index = 1 },	/* lvds */
	{ .index = 0 },	/* ltdc */
};

struct stm32mp25_syscfg_mux {
	struct clk_hw hw;
	struct regmap *regmap;
};

static inline struct stm32mp25_syscfg_mux *to_syscfg_mux(struct clk_hw *hw)
{
	return container_of(hw, struct stm32mp25_syscfg_mux, hw);
}

static u8 stm32mp25_syscfg_mux_get_parent(struct clk_hw *hw)
{
	struct stm32mp25_syscfg_mux *mux = to_syscfg_mux(hw);
	unsigned int val;
	int ret;

	ret = regmap_read(mux->regmap, SYSCFG_DISPLAYCLKCR, &val);
	if (ret) {
		pr_err("%s: failed to read the parent: %pe\n",
		       clk_hw_get_name(hw), ERR_PTR(ret));
		/* An out of range index leaves the clock orphan */
		return U8_MAX;
	}

	return FIELD_GET(DISPLAYCLKCR_DPIVSLVDS, val);
}

static int stm32mp25_syscfg_mux_set_parent(struct clk_hw *hw, u8 index)
{
	struct stm32mp25_syscfg_mux *mux = to_syscfg_mux(hw);

	return regmap_update_bits(mux->regmap, SYSCFG_DISPLAYCLKCR,
				  DISPLAYCLKCR_DPIVSLVDS,
				  FIELD_PREP(DISPLAYCLKCR_DPIVSLVDS, index));
}

static const struct clk_ops stm32mp25_syscfg_mux_ops = {
	.get_parent = stm32mp25_syscfg_mux_get_parent,
	.set_parent = stm32mp25_syscfg_mux_set_parent,
	.determine_rate = clk_hw_determine_rate_no_reparent,
};

static int stm32mp25_syscfg_clk_probe(struct auxiliary_device *adev,
				      const struct auxiliary_device_id *id)
{
	struct stm32mp25_syscfg_mux *mux;
	struct device *dev = &adev->dev;
	struct clk_init_data init = { };
	int ret;

	mux = devm_kzalloc_obj(dev, *mux);
	if (!mux)
		return -ENOMEM;

	/* The auxiliary device shares the node of the SYSCFG */
	mux->regmap = syscon_node_to_regmap(dev->of_node);
	if (IS_ERR(mux->regmap))
		return dev_err_probe(dev, PTR_ERR(mux->regmap),
				     "failed to get the SYSCFG regmap\n");

	init.name = "clk_pix_ltdc";
	init.ops = &stm32mp25_syscfg_mux_ops;
	init.parent_data = clk_pix_ltdc_parents;
	init.num_parents = ARRAY_SIZE(clk_pix_ltdc_parents);
	init.flags = CLK_SET_RATE_PARENT;
	mux->hw.init = &init;

	ret = devm_clk_hw_register(dev, &mux->hw);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register %s\n",
				     init.name);

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, &mux->hw);
}

static const struct auxiliary_device_id stm32mp25_syscfg_clk_ids[] = {
	{ .name = "stm32mp2_syscfg.clk" },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, stm32mp25_syscfg_clk_ids);

static struct auxiliary_driver stm32mp25_syscfg_clk_driver = {
	.probe = stm32mp25_syscfg_clk_probe,
	.id_table = stm32mp25_syscfg_clk_ids,
};
module_auxiliary_driver(stm32mp25_syscfg_clk_driver);

MODULE_AUTHOR("Gabriel Fernandez <gabriel.fernandez@foss.st.com>");
MODULE_DESCRIPTION("STM32MP25 SYSCFG clock driver");
MODULE_LICENSE("GPL");
