// SPDX-License-Identifier: GPL-2.0-only

/*
 * Copyright (C) 2026 by RISCstar Solutions Corporation.  All rights reserved.
 */

#include <linux/auxiliary_bus.h>
#include <linux/bits.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/soc/qcom/tc9563.h>

#include <dt-bindings/clock/toshiba,tc9564.h>

/*
 * Two registers implement the bits that control whether our clocks are
 * enabled.  These offsets are relative to the address space defined in
 * devicetree.
 */
#define CLOCK0_OFFSET	0x0
#define CLOCK1_OFFSET	0x8

/*
 * A PLL driven by a 25 MHz input oscillator provides a clock source to
 * the chip.  A set of fixed rate clocks is derived from the PLL, and a
 * set of gate clocks are children of the fixed rate clocks.
 */
#define CLOCK_COUNT	(1 + FIXED_COUNT + GATE_COUNT)

struct fixed_init {
	const char *name;
	unsigned int div;	/* Rate is PLL rate divided by this */
};

struct gate_init {
	const char *name;
	unsigned long parent_rate;
	u8 offset;		/* Control register offset (0x0 or 0x8) */
	u8 bit;			/* Bit in the control register (0-31) */
	bool critical;
};

/* Device IDs used for auxiliary bus reset devices */
static DEFINE_IDA(reset_ids);

static const struct fixed_init fixed_init[] = {
	{ .name = "312.5MHz", .div = 4, },
	{ .name = "250MHz", .div = 5, },
	{ .name = "125MHz", .div = 10, },
	{ .name = "62.5MHz", .div = 20, },
};
#define FIXED_COUNT	ARRAY_SIZE(fixed_init)

static const struct gate_init gate_init[] = {
	[TC9564_CLK_MAC0_TX] = {
		.name = "MAC0-TX",
		.parent_rate = 312500000,
		.offset = CLOCK0_OFFSET,
		.bit = 7,
	},
	[TC9564_CLK_PCIE] = {
		.name = "PCIe",
		.parent_rate = 250000000,
		.offset = CLOCK0_OFFSET,
		.bit = 9,
		.critical = true,
	},
	[TC9564_CLK_I2C] = {
		.name = "i2c",
		.parent_rate = 62500000,
		.offset = CLOCK0_OFFSET,
		.bit = 12,
		.critical = true,
	},
	[TC9564_CLK_MAC0_RX] = {
		.name = "MAC0-RX",
		.parent_rate = 312500000,
		.offset = CLOCK0_OFFSET,
		.bit = 14,
	},
	[TC9564_CLK_MSIGEN] = {
		.name = "msigen",
		.parent_rate = 125000000,
		.offset = CLOCK0_OFFSET,
		.bit = 18,
	},
	[TC9564_CLK_MAC0_125M] = {
		.name = "MAC0-125MHz",
		.parent_rate = 125000000,
		.offset = CLOCK0_OFFSET,
		.bit = 29,
	},
	[TC9564_CLK_MAC0_ALL] = {
		.name = "MAC0-ALL",
		.parent_rate = 250000000,
		.offset = CLOCK0_OFFSET,
		.bit = 31,
	},
	[TC9564_CLK_MAC1_TX] = {
		.name = "MAC1-TX",
		.parent_rate = 312500000,
		.offset = CLOCK1_OFFSET,
		.bit = 7,
	},
	[TC9564_CLK_MAC1_RX] = {
		.name = "MAC1-RX",
		.parent_rate = 312500000,
		.offset = CLOCK1_OFFSET,
		.bit = 14,
	},
	[TC9564_CLK_MAC1_125M] = {
		.name = "MAC1-125MHz",
		.parent_rate = 125000000,
		.offset = CLOCK1_OFFSET,
		.bit = 29,
	},
	[TC9564_CLK_MAC1_ALL] = {
		.name = "MAC1-ALL",
		.parent_rate = 250000000,
		.offset = CLOCK1_OFFSET,
		.bit = 31,
	},
};
#define GATE_COUNT	ARRAY_SIZE(gate_init)

/* Caller must free the returned pointer */
static const char *clock_name_alloc(struct device *dev, const char *name)
{
	return kasprintf(GFP_KERNEL, "%s-%s", dev_name(dev), name);
}

/* Initialize the PLL (parent is the input oscillator) */
static struct clk_hw *pll_register(struct device *dev)
{
	const char *name __free(kfree) = clock_name_alloc(dev, "pll");

	if (!name)
		return ERR_PTR(-ENOMEM);

	return devm_clk_hw_register_fixed_factor_index(dev, name, 0, 0, 50, 1);
}

static struct clk_hw *fixed_clock_register(struct device *dev,
					   struct clk_hw *pll_hw,
					   const struct fixed_init *finit)
{
	const char *name __free(kfree) = clock_name_alloc(dev, finit->name);

	if (!name)
		return ERR_PTR(-ENOMEM);

	return devm_clk_hw_register_fixed_factor_parent_hw(dev, name, pll_hw,
							   0, 1, finit->div);
}

/* Return the clk_hw pointer for a fixed clock having the given rate */
static struct clk_hw *fixed_hw_find_by_rate(struct clk_hw **fixed_hws,
					    unsigned long rate)
{
	for (u32 i = 0; i < FIXED_COUNT; i++)
		if (clk_hw_get_rate(fixed_hws[i]) == rate)
			return fixed_hws[i];

	return NULL;
}

static struct clk_hw *gate_clock_register(struct device *dev,
					  struct clk_hw **fixed_hws,
					  const struct gate_init *ginit,
					  void __iomem *regs)
{
	const char *name __free(kfree) = clock_name_alloc(dev, ginit->name);
	unsigned long flags = ginit->critical ? CLK_IS_CRITICAL : 0;
	void __iomem *reg = regs + ginit->offset;
	struct clk_hw *parent_hw;

	if (!name)
		return ERR_PTR(-ENOMEM);

	/* Each gate clock's parent is one of the fixed rate clocks */
	parent_hw = fixed_hw_find_by_rate(fixed_hws, ginit->parent_rate);
	if (!parent_hw) {
		dev_err(dev, "failed to find %lu parent\n", ginit->parent_rate);

		return ERR_PTR(-EINVAL);
	}

	return devm_clk_hw_register_gate_parent_hw(dev, name, parent_hw, flags,
						   reg, ginit->bit, 0, NULL);
}

static struct clk_hw *
gate_of_clk_hw_onecell_get(struct of_phandle_args *clkspec, void *data)
{
	struct clk_hw **gate_hws = data;
	u32 id = clkspec->args[0];

	if (id < GATE_COUNT)
		return gate_hws[id];

	pr_err("%s: invalid clock ID %u\n", __func__, id);

	return ERR_PTR(-EINVAL);
}

static void reset_adev_free(void *data)
{
	struct auxiliary_device *adev = data;

	ida_free(&reset_ids, adev->id);
	kfree(dev_get_platdata(&adev->dev));
}

/* Create the TC9564 reset auxiliary device; called by probe */
static int devm_reset_register(struct device *dev, void __iomem *regs)
{
	struct tc9564_aux_data *aux_data;
	struct auxiliary_device *adev;
	int id;

	aux_data = kzalloc_obj(*aux_data);
	if (!aux_data)
		return -ENOMEM;
	aux_data->regs = regs;

	id = ida_alloc(&reset_ids, GFP_KERNEL);
	if (id < 0)
		return dev_err_probe(dev, id, "failed to get reset id\n");

	adev = __devm_auxiliary_device_create(dev, TC9564_CLK_MODNAME,
					      TC9564_RESET_DEV_NAME,
					      aux_data, id);
	if (!adev) {
		ida_free(&reset_ids, id);
		kfree(aux_data);
		return -ENOMEM;
	}

	return devm_add_action_or_reset(dev, reset_adev_free, adev);
}

static int tc9564_clk_probe(struct platform_device *pdev)
{
	struct clk_hw_onecell_data *clock_data;
	struct device *dev = &pdev->dev;
	const struct fixed_init *finit;
	const struct gate_init *ginit;
	struct clk_hw **fixed_hws;
	struct clk_hw **gate_hws;
	struct clk_hw **clk_hws;
	struct clk_hw *pll_hw;
	void __iomem *regs;
	struct clk_hw *hw;
	int ret;
	u32 i;

	if (!dev_of_node(dev))
		return dev_err_probe(dev, -EINVAL, "no devicetree node\n");

	regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(regs))
		return dev_err_probe(dev, PTR_ERR(regs),
				     "failed to map registers\n");

	clock_data = devm_kzalloc_flex(dev, *clock_data, hws, CLOCK_COUNT);
	if (!clock_data)
		return -ENOMEM;
	clock_data->num = CLOCK_COUNT;

	clk_hws = &clock_data->hws[0];

	pll_hw = pll_register(dev);
	if (IS_ERR(pll_hw))
		return dev_err_probe(dev, PTR_ERR(pll_hw),
				     "failed to register PLL\n");
	*clk_hws++ = pll_hw;

	fixed_hws = clk_hws;
	for (i = 0, finit = &fixed_init[0]; i < FIXED_COUNT; i++, finit++) {
		hw = fixed_clock_register(dev, pll_hw, finit);
		if (IS_ERR(hw))
			return dev_err_probe(dev, PTR_ERR(hw),
					     "failed to register fixed %s\n",
					     finit->name);
		*clk_hws++ = hw;
	}

	gate_hws = clk_hws;
	for (i = 0, ginit = &gate_init[0]; i < GATE_COUNT; i++, ginit++) {
		hw = gate_clock_register(dev, fixed_hws, ginit, regs);
		if (IS_ERR(hw))
			return dev_err_probe(dev, PTR_ERR(hw),
					     "failed to register gate %s\n",
					     ginit->name);
		*clk_hws++ = hw;
	}

	ret = devm_of_clk_add_hw_provider(dev, gate_of_clk_hw_onecell_get,
					  gate_hws);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to add clock provider\n");

	return devm_reset_register(dev, regs);
}

static const struct of_device_id tc9564_clock_match[] = {
	{ .compatible = "toshiba,tc9564-clock", },
	{ }
};
MODULE_DEVICE_TABLE(of, tc9564_clock_match);

static struct platform_driver tc9564_clk_driver = {
	.probe = tc9564_clk_probe,
	.driver = {
		.name = KBUILD_MODNAME,
		.of_match_table = tc9564_clock_match,
	},
};
module_platform_driver(tc9564_clk_driver);

MODULE_DESCRIPTION("Toshiba TC9564 Clock Driver");
MODULE_LICENSE("GPL");
