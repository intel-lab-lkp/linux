// SPDX-License-Identifier: GPL-2.0-only
/*
 * SigmaStar SSD20xD clock generator (CLKGEN)
 *
 * Each clock is a gate and a mux in a 16-bit register. The mux selects
 * one of the MPLL outputs or the 12 MHz reference, some of them divided
 * by a fixed factor inside the block.
 *
 * Copyright (C) 2026 Angelo Compagnucci <angelo.compagnucci@gmail.com>
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

#include <dt-bindings/clock/sstar,ssd20xd-clkgen.h>

/* Input clocks, in the order of the binding */
enum {
	SSD20XD_IN_XTAL,
	SSD20XD_IN_MPLL_432,
	SSD20XD_IN_MPLL_288,
	SSD20XD_IN_MPLL_216,
	SSD20XD_IN_MPLL_172,
	SSD20XD_IN_MPLL_144,
	SSD20XD_IN_MPLL_123,
	SSD20XD_IN_MPLL_86,
};

/* Fixed dividers of the block */
enum {
	SSD20XD_DIV_MPLL_288_2,
	SSD20XD_DIV_MPLL_288_4,
	SSD20XD_DIV_MPLL_216_2,
	SSD20XD_DIV_MPLL_216_4,
	SSD20XD_NUM_DIVS
};

struct ssd20xd_div {
	const char *name;
	u8 parent;
	u8 div;
};

static const struct ssd20xd_div ssd20xd_divs[SSD20XD_NUM_DIVS] = {
	[SSD20XD_DIV_MPLL_288_2] = { "clkgen_mpll_288_div2", SSD20XD_IN_MPLL_288, 2 },
	[SSD20XD_DIV_MPLL_288_4] = { "clkgen_mpll_288_div4", SSD20XD_IN_MPLL_288, 4 },
	[SSD20XD_DIV_MPLL_216_2] = { "clkgen_mpll_216_div2", SSD20XD_IN_MPLL_216, 2 },
	[SSD20XD_DIV_MPLL_216_4] = { "clkgen_mpll_216_div4", SSD20XD_IN_MPLL_216, 4 },
};

/* A mux parent: an input clock, a fixed divider or a clock not registered */
#define SSD20XD_IN(n)		(SSD20XD_IN_##n)
#define SSD20XD_DIV(n)		(0x80 | SSD20XD_DIV_##n)
#define SSD20XD_NONE		0x7f
#define SSD20XD_IS_DIV(p)	((p) & 0x80)
#define SSD20XD_IDX(p)		((p) & 0x7f)

#define SSD20XD_MAX_PARENTS	5

/* When bit 5 is clear, the SPI clock runs from the 12 MHz reference */
#define SSD20XD_SPI_REG		0xc8
#define SSD20XD_SPI_MUX_EN	BIT(5)

struct ssd20xd_clk {
	const char *name;
	u16 reg;
	u8 gate_bit;
	u8 mux_shift;
	u8 mux_width;
	u8 num_parents;
	/* in mux value order; the values after the last parent are unused */
	u8 parents[SSD20XD_MAX_PARENTS];
	unsigned long flags;
};

#define SSD20XD_CLK(_id, _name, _reg, _gate, _shift, _width, _parents, _flags)	\
	[_id] = {							\
		.name = _name,						\
		.reg = _reg,						\
		.gate_bit = _gate,					\
		.mux_shift = _shift,					\
		.mux_width = _width,					\
		.num_parents = sizeof((const u8[])_parents),		\
		.parents = _parents,					\
		.flags = _flags,					\
	}

#define SSD20XD_UART_PARENTS \
	{ SSD20XD_IN(MPLL_172), SSD20XD_DIV(MPLL_288_2), SSD20XD_IN(XTAL) }
#define SSD20XD_MSPI_PARENTS \
	{ SSD20XD_DIV(MPLL_216_2), SSD20XD_DIV(MPLL_216_4), SSD20XD_IN(XTAL), \
	  SSD20XD_DIV(MPLL_288_2) }
#define SSD20XD_MIIC_PARENTS \
	{ SSD20XD_DIV(MPLL_288_4), SSD20XD_DIV(MPLL_216_4), SSD20XD_IN(XTAL) }
#define SSD20XD_EMAC_AHB_PARENTS \
	{ SSD20XD_DIV(MPLL_288_2), SSD20XD_IN(MPLL_123), SSD20XD_IN(MPLL_86) }
/* The last one is the memory clock, not described in Linux */
#define SSD20XD_SPI_PARENTS \
	{ SSD20XD_IN(MPLL_216), SSD20XD_DIV(MPLL_216_2), SSD20XD_IN(MPLL_86), \
	  SSD20XD_DIV(MPLL_288_4), SSD20XD_NONE }

static const struct ssd20xd_clk ssd20xd_clks[] = {
	SSD20XD_CLK(SSD20XD_CLK_UART0, "clkgen_uart0", 0xc4, 0, 2, 2, SSD20XD_UART_PARENTS, 0),
	SSD20XD_CLK(SSD20XD_CLK_UART1, "clkgen_uart1", 0xc4, 8, 10, 2, SSD20XD_UART_PARENTS, 0),
	SSD20XD_CLK(SSD20XD_CLK_UART2, "clkgen_uart2", 0xc4, 12, 14, 2, SSD20XD_UART_PARENTS, 0),
	SSD20XD_CLK(SSD20XD_CLK_FUART, "clkgen_fuart", 0xd0, 0, 2, 2, SSD20XD_UART_PARENTS, 0),
	SSD20XD_CLK(SSD20XD_CLK_MSPI0, "clkgen_mspi0", 0xcc, 0, 2, 2, SSD20XD_MSPI_PARENTS, 0),
	SSD20XD_CLK(SSD20XD_CLK_MSPI1, "clkgen_mspi1", 0xcc, 8, 10, 2, SSD20XD_MSPI_PARENTS, 0),
	SSD20XD_CLK(SSD20XD_CLK_MIIC0, "clkgen_miic0", 0xdc, 0, 2, 2, SSD20XD_MIIC_PARENTS, 0),
	SSD20XD_CLK(SSD20XD_CLK_MIIC1, "clkgen_miic1", 0xdc, 8, 10, 2, SSD20XD_MIIC_PARENTS, 0),
	SSD20XD_CLK(SSD20XD_CLK_EMAC_AHB, "clkgen_emac_ahb", 0x108, 0, 2, 2,
		    SSD20XD_EMAC_AHB_PARENTS, 0),
	/*
	 * Memory-mapped window of the SPI flash controller. The boot loader
	 * selects the memory clock, the fastest one: keep it on rate changes.
	 */
	SSD20XD_CLK(SSD20XD_CLK_SPI, "clkgen_spi", SSD20XD_SPI_REG, 0, 2, 3,
		    SSD20XD_SPI_PARENTS, CLK_SET_RATE_NO_REPARENT),
};

/* Several clocks share one register */
static DEFINE_SPINLOCK(ssd20xd_clkgen_lock);

static int ssd20xd_clkgen_probe(struct platform_device *pdev)
{
	struct clk_hw *div_hws[SSD20XD_NUM_DIVS];
	struct clk_hw_onecell_data *data;
	struct device *dev = &pdev->dev;
	void __iomem *base;
	unsigned int i, j;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	for (i = 0; i < SSD20XD_NUM_DIVS; i++) {
		const struct ssd20xd_div *d = &ssd20xd_divs[i];

		div_hws[i] = devm_clk_hw_register_fixed_factor_index(dev, d->name, d->parent,
								     0, 1, d->div);
		if (IS_ERR(div_hws[i]))
			return dev_err_probe(dev, PTR_ERR(div_hws[i]),
					     "failed to register %s\n", d->name);
	}

	/* Let the mux drive the SPI clock, as the register layout assumes */
	writel(readl(base + SSD20XD_SPI_REG) | SSD20XD_SPI_MUX_EN, base + SSD20XD_SPI_REG);

	data = devm_kzalloc_flex(dev, *data, hws, ARRAY_SIZE(ssd20xd_clks));
	if (!data)
		return -ENOMEM;
	data->num = ARRAY_SIZE(ssd20xd_clks);

	for (i = 0; i < ARRAY_SIZE(ssd20xd_clks); i++) {
		const struct ssd20xd_clk *c = &ssd20xd_clks[i];
		struct clk_parent_data pdata[SSD20XD_MAX_PARENTS] = {};
		struct clk_gate *gate;
		struct clk_mux *mux;
		struct clk_hw *hw;

		mux = devm_kzalloc_obj(dev, *mux);
		gate = devm_kzalloc_obj(dev, *gate);
		if (!mux || !gate)
			return -ENOMEM;

		for (j = 0; j < c->num_parents; j++) {
			u8 p = c->parents[j];

			if (p == SSD20XD_NONE)
				pdata[j].index = -1;
			else if (SSD20XD_IS_DIV(p))
				pdata[j].hw = div_hws[SSD20XD_IDX(p)];
			else
				pdata[j].index = SSD20XD_IDX(p);
		}

		mux->reg = base + c->reg;
		mux->shift = c->mux_shift;
		mux->mask = GENMASK(c->mux_width - 1, 0);
		mux->lock = &ssd20xd_clkgen_lock;

		gate->reg = base + c->reg;
		gate->bit_idx = c->gate_bit;
		gate->flags = CLK_GATE_SET_TO_DISABLE;
		gate->lock = &ssd20xd_clkgen_lock;

		hw = devm_clk_hw_register_composite_pdata(dev, c->name, pdata, c->num_parents,
							  &mux->hw, &clk_mux_ops, NULL, NULL,
							  &gate->hw, &clk_gate_ops, c->flags);
		if (IS_ERR(hw))
			return dev_err_probe(dev, PTR_ERR(hw), "failed to register %s\n",
					     c->name);
		data->hws[i] = hw;
	}

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

static const struct of_device_id ssd20xd_clkgen_of_match[] = {
	{ .compatible = "sstar,ssd20xd-clkgen" },
	{ }
};
MODULE_DEVICE_TABLE(of, ssd20xd_clkgen_of_match);

static struct platform_driver ssd20xd_clkgen_driver = {
	.driver = {
		.name = "ssd20xd-clkgen",
		.of_match_table = ssd20xd_clkgen_of_match,
	},
	.probe = ssd20xd_clkgen_probe,
};
module_platform_driver(ssd20xd_clkgen_driver);

MODULE_DESCRIPTION("SigmaStar SSD20xD clock generator driver");
MODULE_LICENSE("GPL");
