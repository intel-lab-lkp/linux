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
#include <linux/mod_devicetable.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

#include <dt-bindings/clock/sstar,ssd20xd-clkgen.h>

/* Input clocks, in the order of the binding */
enum {
	IN_XTAL,
	IN_MPLL_432,
	IN_MPLL_288,
	IN_MPLL_216,
	IN_MPLL_172,
	IN_MPLL_144,
	IN_MPLL_123,
	IN_MPLL_86,
};

/* Fixed dividers of the block */
enum {
	DIV_MPLL_288_2,
	DIV_MPLL_288_4,
	DIV_MPLL_216_2,
	DIV_MPLL_216_4,
	DIV_NUM
};

struct ssd20xd_div {
	const char *name;
	u8 parent;
	u8 div;
};

static const struct ssd20xd_div ssd20xd_divs[DIV_NUM] = {
	[DIV_MPLL_288_2] = { "mpll_288_div2", IN_MPLL_288, 2 },
	[DIV_MPLL_288_4] = { "mpll_288_div4", IN_MPLL_288, 4 },
	[DIV_MPLL_216_2] = { "mpll_216_div2", IN_MPLL_216, 2 },
	[DIV_MPLL_216_4] = { "mpll_216_div4", IN_MPLL_216, 4 },
};

/* A mux parent: an input clock or a fixed divider */
#define P_IN(n)		(n)
#define P_DIV(n)	(0x80 | (n))
#define P_IS_DIV(p)	((p) & 0x80)
#define P_IDX(p)	((p) & 0x7f)

#define SSD20XD_MAX_PARENTS	4

struct ssd20xd_clk {
	const char *name;
	u16 reg;
	u8 gate_bit;
	u8 mux_shift;
	u8 mux_width;
	u8 num_parents;
	/* in mux value order; the values after the last parent are unused */
	u8 parents[SSD20XD_MAX_PARENTS];
};

#define SSD20XD_CLK(_id, _name, _reg, _gate, _shift, _width, _parents)	\
	[_id] = {							\
		.name = _name,						\
		.reg = _reg,						\
		.gate_bit = _gate,					\
		.mux_shift = _shift,					\
		.mux_width = _width,					\
		.num_parents = sizeof((const u8[])_parents),		\
		.parents = _parents,					\
	}

#define UART_PARENTS	{ P_IN(IN_MPLL_172), P_DIV(DIV_MPLL_288_2), P_IN(IN_XTAL) }
#define MSPI_PARENTS	{ P_DIV(DIV_MPLL_216_2), P_DIV(DIV_MPLL_216_4), P_IN(IN_XTAL), \
			  P_DIV(DIV_MPLL_288_2) }
#define MIIC_PARENTS	{ P_DIV(DIV_MPLL_288_4), P_DIV(DIV_MPLL_216_4), P_IN(IN_XTAL) }
#define EMAC_AHB_PARENTS { P_DIV(DIV_MPLL_288_2), P_IN(IN_MPLL_123), P_IN(IN_MPLL_86) }

static const struct ssd20xd_clk ssd20xd_clks[] = {
	SSD20XD_CLK(SSD20XD_CLK_UART0, "uart0", 0xc4, 0, 2, 2, UART_PARENTS),
	SSD20XD_CLK(SSD20XD_CLK_UART1, "uart1", 0xc4, 8, 10, 2, UART_PARENTS),
	SSD20XD_CLK(SSD20XD_CLK_UART2, "uart2", 0xc4, 12, 14, 2, UART_PARENTS),
	SSD20XD_CLK(SSD20XD_CLK_FUART, "fuart", 0xd0, 0, 2, 2, UART_PARENTS),
	SSD20XD_CLK(SSD20XD_CLK_MSPI0, "mspi0", 0xcc, 0, 2, 2, MSPI_PARENTS),
	SSD20XD_CLK(SSD20XD_CLK_MSPI1, "mspi1", 0xcc, 8, 10, 2, MSPI_PARENTS),
	SSD20XD_CLK(SSD20XD_CLK_MIIC0, "miic0", 0xdc, 0, 2, 2, MIIC_PARENTS),
	SSD20XD_CLK(SSD20XD_CLK_MIIC1, "miic1", 0xdc, 8, 10, 2, MIIC_PARENTS),
	SSD20XD_CLK(SSD20XD_CLK_EMAC_AHB, "emac_ahb", 0x108, 0, 2, 2, EMAC_AHB_PARENTS),
};

/* Several clocks share one register */
static DEFINE_SPINLOCK(ssd20xd_clkgen_lock);

static int ssd20xd_clkgen_probe(struct platform_device *pdev)
{
	struct clk_hw *div_hws[DIV_NUM];
	struct clk_hw_onecell_data *data;
	struct device *dev = &pdev->dev;
	void __iomem *base;
	unsigned int i, j;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	for (i = 0; i < DIV_NUM; i++) {
		const struct ssd20xd_div *d = &ssd20xd_divs[i];

		div_hws[i] = devm_clk_hw_register_fixed_factor_index(dev, d->name, d->parent,
								     0, 1, d->div);
		if (IS_ERR(div_hws[i]))
			return PTR_ERR(div_hws[i]);
	}

	data = devm_kzalloc(dev, struct_size(data, hws, ARRAY_SIZE(ssd20xd_clks)), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->num = ARRAY_SIZE(ssd20xd_clks);

	for (i = 0; i < ARRAY_SIZE(ssd20xd_clks); i++) {
		const struct ssd20xd_clk *c = &ssd20xd_clks[i];
		struct clk_parent_data pdata[SSD20XD_MAX_PARENTS] = {};
		struct clk_gate *gate;
		struct clk_mux *mux;
		struct clk_hw *hw;

		mux = devm_kzalloc(dev, sizeof(*mux), GFP_KERNEL);
		gate = devm_kzalloc(dev, sizeof(*gate), GFP_KERNEL);
		if (!mux || !gate)
			return -ENOMEM;

		for (j = 0; j < c->num_parents; j++) {
			u8 p = c->parents[j];

			if (P_IS_DIV(p))
				pdata[j].hw = div_hws[P_IDX(p)];
			else
				pdata[j].index = P_IDX(p);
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
							  &gate->hw, &clk_gate_ops, 0);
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

static struct platform_driver ssd20xd_clkgen_driver = {
	.driver = {
		.name = "ssd20xd-clkgen",
		.of_match_table = ssd20xd_clkgen_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = ssd20xd_clkgen_probe,
};
builtin_platform_driver(ssd20xd_clkgen_driver);
