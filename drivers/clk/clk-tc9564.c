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
#include <linux/reset-controller.h>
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

/* This struct just allows two structures to be allocated/freed together */
struct reset_aux {
	struct auxiliary_device adev;
	struct tc9564_aux_data aux_data;
};

/*
 * A PLL driven by a 25 MHz input oscillator provides a clock source to
 * the chip.  A set of fixed rate clocks is derived from the PLL, and a
 * set of gate clocks are children of the fixed rate clocks.
 */
struct tc9564_clock {
	void __iomem *ioaddr;	/* Mapped clock/reset registers */
	spinlock_t lock;	/* Protects reset register updates */
	struct clk_hw *pll_hw;
	struct clk_hw_onecell_data *fixed_data;
	struct clk_hw_onecell_data *gate_data;
};

/* Indexes into the fixed_init[] array */
enum fixed_clock {
	TC9564_CLK_62_5M,
	TC9564_CLK_125M,
	TC9564_CLK_250M,
	TC9564_CLK_312_5M,
};

struct fixed_init {
	const char *name;
	unsigned int div;	/* Rate is PLL rate divided by this */
};

struct gate_init {
	const char *name;
	enum fixed_clock parent;
	u8 offset;		/* Control register offset (0x0 or 0x8) */
	u8 bit;			/* Bit in the control register (0-31) */
	bool critical;
};

static const struct fixed_init fixed_init[] = {
	[TC9564_CLK_312_5M] = {
		.name = "312.5MHz",
		.div = 4,
	},
	[TC9564_CLK_250M] = {
		.name = "250MHz",
		.div = 5,
	},
	[TC9564_CLK_125M] = {
		.name = "125MHz",
		.div = 10,
	},
	[TC9564_CLK_62_5M] = {
		.name = "62.5MHz",
		.div = 20,
	},
};
#define FIXED_COUNT	ARRAY_SIZE(fixed_init)

static const struct gate_init gate_init[] = {
	[TC9564_CLK_MAC0_TX] = {
		.name = "MAC0-TX",
		.parent = TC9564_CLK_312_5M,
		.offset = CLOCK0_OFFSET,
		.bit = 7,
	},
	[TC9564_CLK_PCIE] = {
		.name = "PCIe",
		.parent = TC9564_CLK_250M,
		.offset = CLOCK0_OFFSET,
		.bit = 9,
		.critical = true,
	},
	[TC9564_CLK_I2C] = {
		.name = "i2c",
		.parent = TC9564_CLK_62_5M,
		.offset = CLOCK0_OFFSET,
		.bit = 12,
		.critical = true,
	},
	[TC9564_CLK_MAC0_RX] = {
		.name = "MAC0-RX",
		.parent = TC9564_CLK_312_5M,
		.offset = CLOCK0_OFFSET,
		.bit = 14,
	},
	[TC9564_CLK_MSIGEN] = {
		.name = "msigen",
		.parent = TC9564_CLK_125M,
		.offset = CLOCK0_OFFSET,
		.bit = 18,
	},
	[TC9564_CLK_MAC0_125M] = {
		.name = "MAC0-125MHz",
		.parent = TC9564_CLK_125M,
		.offset = CLOCK0_OFFSET,
		.bit = 29,
	},
	[TC9564_CLK_MAC0_ALL] = {
		.name = "MAC0-ALL",
		.parent = TC9564_CLK_250M,
		.offset = CLOCK0_OFFSET,
		.bit = 31,
	},
	[TC9564_CLK_MAC1_TX] = {
		.name = "MAC1-TX",
		.parent = TC9564_CLK_312_5M,
		.offset = CLOCK1_OFFSET,
		.bit = 7,
	},
	[TC9564_CLK_MAC1_RX] = {
		.name = "MAC1-RX",
		.parent = TC9564_CLK_312_5M,
		.offset = CLOCK1_OFFSET,
		.bit = 14,
	},
	[TC9564_CLK_MAC1_125M] = {
		.name = "MAC1-125MHz",
		.parent = TC9564_CLK_125M,
		.offset = CLOCK1_OFFSET,
		.bit = 29,
	},
	[TC9564_CLK_MAC1_ALL] = {
		.name = "MAC1-ALL",
		.parent = TC9564_CLK_250M,
		.offset = CLOCK1_OFFSET,
		.bit = 31,
	},
};
#define GATE_COUNT	ARRAY_SIZE(gate_init)

/* Caller must free the returned pointer if non-null */
static const char *clock_name_alloc(struct device *dev, const char *name)
{
	return kasprintf(GFP_KERNEL, "%s-%s", dev_name(dev), name);
}

/* Initialize the PLL (parent is the input oscillator); called from probe */
static int pll_setup(struct device *dev)
{
	const char *name __free(kfree) = clock_name_alloc(dev, "pll");
	struct tc9564_clock *clock = dev_get_drvdata(dev);
	struct clk_hw *hw;
	int ret;

	if (!name)
		return -ENOMEM;

	hw = devm_clk_hw_register_fixed_factor_index(dev, name, 0, 0, 50, 1);
	if (IS_ERR(hw))
		return dev_err_probe(dev, PTR_ERR(hw),
				     "failed to register pll\n");

	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, hw);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add pll provider\n");

	clock->pll_hw = hw;

	return 0;
}

/* Initialize the fixed rate clocks (PLL is parent); called from probe */
static int fixed_clock_setup(struct device *dev)
{
	struct tc9564_clock *clock = dev_get_drvdata(dev);
	const struct fixed_init *init = &fixed_init[0];
	struct clk_hw_onecell_data *fixed_data;
	struct clk_hw *pll_hw = clock->pll_hw;
	int ret;

	fixed_data = devm_kzalloc_flex(dev, *fixed_data, hws, FIXED_COUNT);
	if (!fixed_data)
		return -ENOMEM;
	fixed_data->num = FIXED_COUNT;

	for (u32 i = 0; i < FIXED_COUNT; i++, init++) {
		const char *name __free(kfree) = clock_name_alloc(dev, init->name);
		struct clk_hw *hw;

		if (!name)
			return -ENOMEM;

		hw = devm_clk_hw_register_fixed_factor_parent_hw(dev, name,
								 pll_hw, 0,
								 1, init->div);
		if (IS_ERR(hw))
			return dev_err_probe(dev, PTR_ERR(hw),
					     "failed to register fixed %s\n",
					     init->name);

		fixed_data->hws[i] = hw;
	}

	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get,
					  fixed_data);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to add fixed clock provider\n");

	clock->fixed_data = fixed_data;

	return 0;
}

/* Initialize the gate clocks; called from probe */
static int gate_clock_setup(struct device *dev)
{
	struct tc9564_clock *clock = dev_get_drvdata(dev);
	const struct gate_init *init = &gate_init[0];
	struct clk_hw_onecell_data *fixed_data;
	struct clk_hw_onecell_data *gate_data;
	int ret;

	gate_data = devm_kzalloc_flex(dev, *gate_data, hws, GATE_COUNT);
	if (!gate_data)
		return -ENOMEM;
	gate_data->num = GATE_COUNT;

	fixed_data = clock->fixed_data;
	for (u32 i = 0; i < GATE_COUNT; i++, init++) {
		const char *name __free(kfree) = clock_name_alloc(dev, init->name);
		unsigned long flags = init->critical ? CLK_IS_CRITICAL : 0;
		void __iomem *reg = clock->ioaddr + init->offset;
		struct clk_hw *parent_hw;
		struct clk_hw *hw;

		if (!name)
			return -ENOMEM;

		/* Each gate clock's parent is a fixed rate clock */
		parent_hw = fixed_data->hws[init->parent];

		hw = devm_clk_hw_register_gate_parent_hw(dev, name, parent_hw,
							 flags, reg, init->bit,
							 0, NULL);
		if (IS_ERR(hw))
			return dev_err_probe(dev, PTR_ERR(hw),
					     "failed to register gate %s\n",
					     init->name);

		gate_data->hws[i] = hw;
	}

	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get,
					  gate_data);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to add gate clock provider\n");

	clock->gate_data = gate_data;

	return 0;
}


static void reset_dev_release(struct device *dev)
{
	of_node_put(dev->of_node);
}

static struct reset_aux *adev_to_reset_aux(struct auxiliary_device *adev)
{
	return container_of(adev, struct reset_aux, adev);
}

static void reset_adev_remove(void *data)
{
	struct auxiliary_device *adev = data;

	auxiliary_device_delete(adev);
	auxiliary_device_uninit(adev);
	kfree(adev_to_reset_aux(adev));
}

/* Create the TC9564 reset auxiliary device */
static int devm_reset_setup(struct device *dev)
{
	struct tc9564_clock *clock = dev_get_drvdata(dev);
	struct tc9564_aux_data *aux_data;
	struct auxiliary_device *adev;
	struct reset_aux *reset_aux;
	int ret;

	reset_aux = kzalloc_obj(*reset_aux);
	if (!reset_aux)
		return -ENOMEM;
	adev = &reset_aux->adev;

	aux_data = &reset_aux->aux_data;
	aux_data->reg = clock->ioaddr;

	adev->id = 0;
	adev->name = TC9564_RESET_DEV_NAME;
	adev->dev.parent = dev;
	adev->dev.platform_data = aux_data;
	adev->dev.release = reset_dev_release;
	device_set_of_node_from_dev(&adev->dev, dev);

	ret = auxiliary_device_init(adev);
	if (ret) {
		of_node_put(adev->dev.of_node);
		kfree(reset_aux);
		return ret;
	}

	ret = auxiliary_device_add(adev);
	if (ret) {
		auxiliary_device_uninit(adev);
		kfree(reset_aux);

		return ret;
	}

	return devm_add_action_or_reset(dev, reset_adev_remove, adev);
}

static int tc9564_clk_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct tc9564_clock *clock;
	struct device_node *np;
	int ret;

	/* Make sure the reset driver uses the proper module name */
	BUILD_BUG_ON(__builtin_strcmp(KBUILD_MODNAME, TC9564_CLK_MODNAME));

	np = dev_of_node(dev);
	if (!np)
		return dev_err_probe(dev, -EINVAL, "no devicetree node\n");

	clock = devm_kzalloc_obj(dev, *clock);
	if (!clock)
		return -ENOMEM;

	clock->ioaddr = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(clock->ioaddr))
		return dev_err_probe(dev, PTR_ERR(clock->ioaddr),
				     "failed to map registers\n");

	dev_set_drvdata(dev, clock);

	ret = pll_setup(dev);
	if (ret)
		return ret;

	ret = fixed_clock_setup(dev);
	if (ret)
		return ret;

	ret = gate_clock_setup(dev);
	if (ret)
		return ret;

	return devm_reset_setup(dev);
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
