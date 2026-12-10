// SPDX-License-Identifier: GPL-2.0-only
/*
 * MStar M7642 eMMC PLL clock.
 *
 * The PLL offers discrete frequencies, not a continuous divider: it is
 * programmed from a table of sixteen settings, each an integer part, a 16-bit
 * fractional part and a post divider.
 *
 * Byte offsets in the PLL bank: 0x10 feedback divider, 0x14 post divider,
 * 0x18 reset, 0x1c test, 0x60 fractional part, 0x64 integer part.
 *
 * The gate is in CLKGEN0, so it is a second register range.
 */

#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define M7642_PLL_FBDIV		0x10
#define M7642_PLL_PDIV		0x14
#define M7642_PLL_RESET		0x18
#define M7642_PLL_TEST		0x1c
#define M7642_PLL_DDFSET_LO	0x60
#define M7642_PLL_DDFSET_HI	0x64

#define M7642_PLL_FBDIV_VAL	6
#define M7642_PLL_PDIV_MASK	GENMASK(2, 0)
#define M7642_PLL_RESET_BIT	BIT(0)
#define M7642_PLL_TEST_BIT	BIT(10)
#define M7642_PLL_SETTLE_US	100

/*
 * Gate: CLKGEN0 register index 0x64, i.e. byte offset 0x190 in that window
 * (0x64 << 2).  Bit 6 selects the PLL as the eMMC clock source.
 */
#define M7642_CKG_EMMC_PLL	BIT(6)

struct m7642_pll_setting {
	unsigned long	rate;
	u8		ddfset_hi;
	u16		ddfset_lo;
	u8		pdiv;
};

/*
 * The 200 MHz row was read back from a running board; the others come from the
 * programming table and have not been checked against hardware.
 */
static const struct m7642_pll_setting m7642_pll_table[] = {
	{ 200000000, 0x24, 0x03d8, 1 },
	{ 160000000, 0x2b, 0x3333, 1 },
	{ 140000000, 0x31, 0x5f15, 1 },
	{ 120000000, 0x39, 0x9999, 1 },
	{ 100000000, 0x45, 0x1eb8, 1 },
	{  86000000, 0x28, 0x2fa0, 2 },
	{  80000000, 0x2b, 0x3333, 2 },
	{  72000000, 0x30, 0x0000, 2 },
	{  62000000, 0x37, 0xbdef, 2 },
	{  52000000, 0x42, 0x7627, 2 },
	{  48000000, 0x48, 0x0000, 2 },
	{  40000000, 0x2b, 0x3333, 4 },
	{  36000000, 0x30, 0x0000, 4 },
	{  32000000, 0x36, 0x0000, 4 },
	{  27000000, 0x40, 0x0000, 4 },
	{  20000000, 0x2b, 0x3333, 7 },
};

struct m7642_pll {
	void __iomem			*base;
	void __iomem			*gate;
	struct clk_hw			hw;
};

static inline struct m7642_pll *to_m7642_pll(struct clk_hw *hw)
{
	return container_of(hw, struct m7642_pll, hw);
}

/* NULL when the PLL cannot produce that rate. */
static const struct m7642_pll_setting *m7642_pll_find(unsigned long rate)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(m7642_pll_table); i++)
		if (m7642_pll_table[i].rate == rate)
			return &m7642_pll_table[i];
	return NULL;
}

/**
 * m7642_pll_recalc_rate - Report the rate the block is programmed to
 * @hw: clock whose rate is wanted
 * @parent_rate: crystal rate, reported back when the row is unknown
 *
 * The row is recovered from the fractional and post divider registers, so
 * this only reads the block.  A row the table does not describe -- the
 * bootloader may have left one -- is reported as @parent_rate; zero would
 * claim the clock runs at no frequency at all.
 *
 * Context: Any context.
 * Return: the rate in Hz.
 */
static unsigned long m7642_pll_recalc_rate(struct clk_hw *hw,
					   unsigned long parent_rate)
{
	struct m7642_pll *pll = to_m7642_pll(hw);
	u32 lo = readl(pll->base + M7642_PLL_DDFSET_LO);
	u32 hi = readl(pll->base + M7642_PLL_DDFSET_HI);
	u32 pdiv = readl(pll->base + M7642_PLL_PDIV) & M7642_PLL_PDIV_MASK;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(m7642_pll_table); i++) {
		const struct m7642_pll_setting *s = &m7642_pll_table[i];

		if (s->ddfset_hi == (hi & 0xff) && s->ddfset_lo == (lo & 0xffff) &&
		    s->pdiv == pdiv)
			return s->rate;
	}

	return parent_rate;
}

/**
 * m7642_pll_determine_rate - Confirm a rate is one the block can produce
 * @hw: clock being asked
 * @req: request whose rate is checked, left unchanged when accepted
 *
 * Only exact table matches are accepted.  Answering with the nearest supported
 * rate instead would change the timing of whoever asked, and this clock drives
 * an eMMC card.
 *
 * Return: 0 if @req->rate names a table row, -EINVAL otherwise.
 */
static int m7642_pll_determine_rate(struct clk_hw *hw,
				    struct clk_rate_request *req)
{
	const struct m7642_pll_setting *s = m7642_pll_find(req->rate);

	if (!s)
		return -EINVAL;

	req->rate = s->rate;
	return 0;
}

/**
 * m7642_pll_set_rate - Program one table row into the PLL
 * @hw: clock being changed
 * @rate: row to program, must be one m7642_pll_find() accepts
 * @parent_rate: crystal rate, unused because the rows are absolute
 *
 * Reprogramming the PLL while it drives the card corrupts the eMMC clock, so
 * the clock is registered with CLK_SET_RATE_GATE and clk_set_rate() returns
 * -EBUSY while it is enabled.  The gate itself is not touched here: the caller
 * owns the disable / set / enable sequence.  The reset and settle delay are
 * part of the row change.
 *
 * Context: Any context, but the caller must have disabled the clock.
 * Return: 0 on success, -EINVAL if @rate is not a table row.
 */
static int m7642_pll_set_rate(struct clk_hw *hw, unsigned long rate,
			      unsigned long parent_rate)
{
	struct m7642_pll *pll = to_m7642_pll(hw);
	const struct m7642_pll_setting *s = m7642_pll_find(rate);

	if (!s)
		return -EINVAL;

	/* Reset first: a write into a running PLL does not latch. */
	writel(M7642_PLL_RESET_BIT, pll->base + M7642_PLL_RESET);
	writel(0, pll->base + M7642_PLL_RESET);

	writel(s->ddfset_hi, pll->base + M7642_PLL_DDFSET_HI);
	writel(s->ddfset_lo, pll->base + M7642_PLL_DDFSET_LO);

	writel(M7642_PLL_FBDIV_VAL, pll->base + M7642_PLL_FBDIV);

	writel((readl(pll->base + M7642_PLL_PDIV) & ~M7642_PLL_PDIV_MASK) |
	       (s->pdiv & M7642_PLL_PDIV_MASK),
	       pll->base + M7642_PLL_PDIV);

	/*
	 * Only the 20 MHz row needs the test bit; every other row clears it, so
	 * the bit is derived from the row rather than remembered in the table.
	 */
	if (s->rate == 20000000)
		writel(readl(pll->base + M7642_PLL_TEST) | M7642_PLL_TEST_BIT,
		       pll->base + M7642_PLL_TEST);
	else
		writel(readl(pll->base + M7642_PLL_TEST) & ~M7642_PLL_TEST_BIT,
		       pll->base + M7642_PLL_TEST);

	udelay(M7642_PLL_SETTLE_US);

	return 0;
}

/*
 * The gate lives in CLKGEN0, not in the PLL block: bit 6 selects the PLL as
 * the eMMC clock source.  Reprogramming the PLL while it drives the card is
 * not safe, so callers disable, set the rate and enable again.  Without an
 * enable op clk_prepare_enable() would do nothing and the controller would keep
 * running on whatever clock source the bootloader picked.
 */
static int m7642_pll_enable(struct clk_hw *hw)
{
	struct m7642_pll *pll = to_m7642_pll(hw);

	writel(readl(pll->gate) | M7642_CKG_EMMC_PLL, pll->gate);
	return 0;
}

static void m7642_pll_disable(struct clk_hw *hw)
{
	struct m7642_pll *pll = to_m7642_pll(hw);

	writel(readl(pll->gate) & ~M7642_CKG_EMMC_PLL, pll->gate);
}

static int m7642_pll_is_enabled(struct clk_hw *hw)
{
	struct m7642_pll *pll = to_m7642_pll(hw);

	return !!(readl(pll->gate) & M7642_CKG_EMMC_PLL);
}

/* The crystal the rows are derived from, resolved from the clocks property. */
static const struct clk_parent_data m7642_pll_parent = { .index = 0 };

static const struct clk_ops m7642_pll_ops = {
	.recalc_rate	= m7642_pll_recalc_rate,
	.determine_rate	= m7642_pll_determine_rate,
	.set_rate	= m7642_pll_set_rate,
	.enable		= m7642_pll_enable,
	.disable	= m7642_pll_disable,
	.is_enabled	= m7642_pll_is_enabled,
};

static int m7642_pll_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_init_data init = { };
	struct m7642_pll *pll;
	const char *name;
	int ret;

	pll = devm_kzalloc(dev, sizeof(*pll), GFP_KERNEL);
	if (!pll)
		return -ENOMEM;

	pll->base = devm_platform_ioremap_resource_byname(pdev, "pll");
	if (IS_ERR(pll->base))
		return PTR_ERR(pll->base);

	pll->gate = devm_platform_ioremap_resource_byname(pdev, "gate");
	if (IS_ERR(pll->gate))
		return PTR_ERR(pll->gate);

	name = devm_kstrdup(dev, dev_name(dev), GFP_KERNEL);
	if (!name)
		return -ENOMEM;

	init.name = name;
	init.ops = &m7642_pll_ops;
	/*
	 * The PLL must not be reprogrammed while it is driving the card: refuse
	 * clk_set_rate() while the clock is enabled instead of trusting callers to
	 * disable it first.
	 */
	init.flags = CLK_SET_RATE_GATE;
	init.parent_data = &m7642_pll_parent;
	init.num_parents = 1;
	pll->hw.init = &init;

	ret = devm_clk_hw_register(dev, &pll->hw);
	if (ret)
		return ret;

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, &pll->hw);
}

static const struct of_device_id m7642_pll_of_match[] = {
	{ .compatible = "mstar,m7642-emmc-pll" },
	{ }
};
MODULE_DEVICE_TABLE(of, m7642_pll_of_match);

static struct platform_driver m7642_pll_driver = {
	.probe	= m7642_pll_probe,
	.driver	= {
		.name		= "mstar-m7642-emmc-pll",
		.of_match_table	= m7642_pll_of_match,
	},
};
module_platform_driver(m7642_pll_driver);

MODULE_AUTHOR("Emfox Zhou <emfox@debian.org>");
MODULE_DESCRIPTION("MStar M7642 eMMC PLL clock");
MODULE_LICENSE("GPL");
