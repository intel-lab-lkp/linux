// SPDX-License-Identifier: GPL-2.0-only
/*
 * Metanoia MT2824 PLL clock driver
 *
 * Copyright (C) 2026 Metanoia Communications Inc.
 */

#include <linux/bitfield.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/platform_device.h>

#include <dt-bindings/clock/metanoia,mt2824-pll.h>

/* PLL registers */
#define MT2824_PLL_RSCTL	0x00
#define MT2824_PLL_ST0		0x04
#define MT2824_PLL_ST1		0x08
#define MT2824_PLL_CR0		0x0c
#define MT2824_PLL_CR1		0x10
#define MT2824_PLL_CR2		0x14

/* PLL register fields */
#define MT2824_PLL_REFDIV_MASK		GENMASK(17, 12)
#define MT2824_PLL_FOUTEN_MASK		GENMASK(11, 8)
#define MT2824_PLL_FBDIV_MON_MASK	GENMASK(11, 0)
#define MT2824_PLL_POSTDIV2A_MASK	GENMASK(20, 18)
#define MT2824_PLL_POSTDIV2B_MASK	GENMASK(23, 21)
#define MT2824_PLL_POSTDIV3A_MASK	GENMASK(26, 24)
#define MT2824_PLL_POSTDIV3B_MASK	GENMASK(29, 27)

#define MT2824_PLL_DSMEN		BIT(1)
#define MT2824_PLL_FRAC_MASK		GENMASK(31, 8)

#define MT2824_PLL_LOCK			BIT(0)
#define MT2824_PLL_FOUT2_EN		BIT(2)
#define MT2824_PLL_FOUT3_EN		BIT(3)

#define MT2824_PLL_NR_CLKS		(MT2824_PLL_OUT3 + 1)

struct mt2824_pll {
	struct clk_hw hw;
	void __iomem *base;
	u8 out;
};

#define to_mt2824_pll(_hw)	container_of(_hw, struct mt2824_pll, hw)

static unsigned long mt2824_pll_recalc_rate(struct clk_hw *hw,
					    unsigned long parent_rate)
{
	struct mt2824_pll *pll = to_mt2824_pll(hw);
	u32 rsctl, st1, cr1, cr2;
	u32 refdiv, fbdiv, postdiv_a, postdiv_b, fouten, rem;
	u64 fvco;

	if (!parent_rate)
		return 0;

	rsctl = readl(pll->base + MT2824_PLL_RSCTL);
	fouten = FIELD_GET(MT2824_PLL_FOUTEN_MASK, rsctl);
	if (pll->out == 2 && !(fouten & MT2824_PLL_FOUT2_EN))
		return 0;
	if (pll->out == 3 && !(fouten & MT2824_PLL_FOUT3_EN))
		return 0;

	/* BYPASS[n] drives the undivided reference clock to FOUTn. */
	if (rsctl & BIT(4 + pll->out))
		return parent_rate;

	st1 = readl(pll->base + MT2824_PLL_ST1);
	cr1 = readl(pll->base + MT2824_PLL_CR1);
	cr2 = readl(pll->base + MT2824_PLL_CR2);

	refdiv = FIELD_GET(MT2824_PLL_REFDIV_MASK, rsctl);
	if (!refdiv)
		refdiv = 1;

	fbdiv = FIELD_GET(MT2824_PLL_FBDIV_MON_MASK, st1);
	if (!fbdiv)
		return 0;

	fvco = div_u64_rem((u64)parent_rate * fbdiv, refdiv, &rem);

	if (FIELD_GET(MT2824_PLL_DSMEN, cr1)) {
		u32 frac = FIELD_GET(MT2824_PLL_FRAC_MASK, cr2);

		fvco += div_u64((u64)parent_rate * frac + ((u64)rem << 24),
				refdiv << 24);
	}

	if (pll->out == 2) {
		postdiv_a = FIELD_GET(MT2824_PLL_POSTDIV2A_MASK, st1);
		postdiv_b = FIELD_GET(MT2824_PLL_POSTDIV2B_MASK, st1);
	} else {
		postdiv_a = FIELD_GET(MT2824_PLL_POSTDIV3A_MASK, st1);
		postdiv_b = FIELD_GET(MT2824_PLL_POSTDIV3B_MASK, st1);
	}

	fvco = div_u64(fvco, 4);
	fvco = div_u64(fvco, postdiv_a + 1);
	fvco = div_u64(fvco, postdiv_b + 1);

	return fvco;
}

static const struct clk_ops mt2824_pll_ops = {
	.recalc_rate = mt2824_pll_recalc_rate,
};

static struct clk_hw *mt2824_pll_register(struct device *dev, const char *name,
					  void __iomem *base, u8 out,
					  unsigned long flags)
{
	const struct clk_parent_data parent_data = { .index = 0 };
	struct clk_init_data init = { };
	struct mt2824_pll *pll;
	int ret;

	pll = devm_kzalloc(dev, sizeof(*pll), GFP_KERNEL);
	if (!pll)
		return ERR_PTR(-ENOMEM);

	init.name = name;
	init.ops = &mt2824_pll_ops;
	init.parent_data = &parent_data;
	init.num_parents = 1;
	init.flags = flags;

	pll->hw.init = &init;
	pll->base = base;
	pll->out = out;

	ret = devm_clk_hw_register(dev, &pll->hw);
	if (ret)
		return ERR_PTR(ret);

	return &pll->hw;
}

static int mt2824_pll_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *data;
	struct clk_hw *pclk_hw, *out3_hw, *div2_hw, *div4_hw;
	void __iomem *base;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	data = devm_kzalloc(dev, struct_size(data, hws, MT2824_PLL_NR_CLKS),
			    GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->num = MT2824_PLL_NR_CLKS;

	pclk_hw = mt2824_pll_register(dev, "pclk", base, 2, CLK_IS_CRITICAL);
	if (IS_ERR(pclk_hw))
		return PTR_ERR(pclk_hw);
	data->hws[MT2824_PLL_PCLK] = pclk_hw;

	out3_hw = mt2824_pll_register(dev, "pll-out3", base, 3, 0);
	if (IS_ERR(out3_hw))
		return PTR_ERR(out3_hw);
	data->hws[MT2824_PLL_OUT3] = out3_hw;

	div2_hw = devm_clk_hw_register_fixed_factor_parent_hw(dev, "pclk-div2",
							      pclk_hw,
							      CLK_IS_CRITICAL,
							      1, 2);
	if (IS_ERR(div2_hw))
		return PTR_ERR(div2_hw);
	data->hws[MT2824_PLL_PCLK_DIV2] = div2_hw;

	div4_hw = devm_clk_hw_register_fixed_factor_parent_hw(dev, "pclk-div4",
							      pclk_hw,
							      CLK_IS_CRITICAL,
							      1, 4);
	if (IS_ERR(div4_hw))
		return PTR_ERR(div4_hw);
	data->hws[MT2824_PLL_PCLK_DIV4] = div4_hw;

	if (!(readl(base + MT2824_PLL_ST0) & MT2824_PLL_LOCK))
		dev_warn(dev, "PLL is not locked\n");

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

static const struct of_device_id mt2824_pll_of_match[] = {
	{ .compatible = "metanoia,mt2824-pll" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mt2824_pll_of_match);

static struct platform_driver mt2824_pll_driver = {
	.probe = mt2824_pll_probe,
	.driver = {
		.name = "clk-mt2824-pll",
		.of_match_table = mt2824_pll_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(mt2824_pll_driver);

MODULE_DESCRIPTION("Metanoia MT2824 PLL clock driver");
MODULE_LICENSE("GPL");
