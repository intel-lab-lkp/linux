// SPDX-License-Identifier: GPL-2.0
/*
 * Table front end for the sunxi-ng clock types.
 */

#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>

#include "ccu_common.h"
#include "ccu_div.h"
#include "ccu_gate.h"
#include "ccu_mp.h"
#include "ccu_mult.h"
#include "ccu_mux.h"
#include "ccu_nk.h"
#include "ccu_nkmp.h"
#include "ccu_nm.h"
#include "ccu_phase.h"
#include "ccu_table.h"

/*
 * A31 generation (A31, A23/A33, A83T, H3/H5, R40, V3s, A64, ...): a bus
 * gate's reset is the same bit of a paired register.
 */
static const struct ccu_tbl_rst_pair ccu_tbl_a31_rst_pairs[] = {
	{ 0x060, 0x2c0 },
	{ 0x064, 0x2c4 },
	{ 0x068, 0x2d0 },
	{ 0x06c, 0x2d8 },
};

static struct ccu_sdm_setting ccu_tbl_a31_audio_sdm_table[] = {
	{ .rate = 22579200, .pattern = 0xc0010d84, .m = 8, .n = 7 },
	{ .rate = 24576000, .pattern = 0xc000ac02, .m = 14, .n = 14 },
};

static const struct ccu_sdm_internal ccu_tbl_a31_audio_sdm =
	_SUNXI_CCU_SDM(ccu_tbl_a31_audio_sdm_table, BIT(24), 0x284, BIT(31));

/* AHB1 divides PLL_PERIPH0 by a pre-divider at [7:6] */
static const struct ccu_mux_var_prediv ccu_tbl_a31_ahb1_predivs[] = {
	{ .index = 3, .shift = 6, .width = 2 },
};

static struct clk_div_table ccu_tbl_a31_apb1_div_table[] = {
	{ .val = 0, .div = 2 },
	{ .val = 1, .div = 2 },
	{ .val = 2, .div = 4 },
	{ .val = 3, .div = 8 },
	{ /* Sentinel */ },
};

static const struct ccu_tbl_clk ccu_tbl_a31_std[CCU_TBL_STD_NUM] = {
	[CCU_TBL_STD_PLL_CPU] = {
		.type	= CCU_TBL_TYPE_PLL_NKMP,
		.reg	= 0x000,
		.n	= { 8, 5 },
		.k	= { 4, 2 },
		.m	= { 0, 2 },
		.p	= { 16, 2, 0, 4 },
	},
	[CCU_TBL_STD_PLL_AUDIO] = {
		.type	= CCU_TBL_TYPE_PLL_NM,
		.reg	= 0x008,
		.n	= { 8, 7 },
		.m	= { 0, 5 },
		.sdm	= &ccu_tbl_a31_audio_sdm,
		/* the sigma-delta table assumes the P divider is 1 */
		.init_clear = GENMASK(19, 16),
	},
	[CCU_TBL_STD_PLL_VIDEO] = {
		.type	= CCU_TBL_TYPE_PLL_NM,
		.n	= { 8, 7 },
		.m	= { 0, 4 },
		.frac	= true,
	},
	[CCU_TBL_STD_CPUX] = {
		.type	= CCU_TBL_TYPE_MUX,
		.reg	= 0x050,
		.mux	= { 16, 2 },
	},
	[CCU_TBL_STD_AXI] = {
		.type	= CCU_TBL_TYPE_DIV,
		.reg	= 0x050,
		.m	= { 0, 2 },
	},
	[CCU_TBL_STD_AHB1] = {
		.type		= CCU_TBL_TYPE_DIV,
		.reg		= 0x054,
		.m		= { 4, 2 },
		.m_flags	= CLK_DIVIDER_POWER_OF_TWO,
		.mux		= { 12, 2 },
		.var_predivs	= ccu_tbl_a31_ahb1_predivs,
		.n_var_predivs	= ARRAY_SIZE(ccu_tbl_a31_ahb1_predivs),
	},
	[CCU_TBL_STD_APB1] = {
		.type	= CCU_TBL_TYPE_DIV,
		.reg	= 0x054,
		.m	= { 8, 2 },
		.m_table = ccu_tbl_a31_apb1_div_table,
	},
	[CCU_TBL_STD_APB2] = {
		.type	= CCU_TBL_TYPE_MP,
		.reg	= 0x058,
		.m	= { 0, 5 },
		.p	= { 16, 2 },
		.mux	= { 24, 2 },
	},
};

const struct ccu_tbl_gen ccu_tbl_gen_a31 = {
	.rst_pairs	= ccu_tbl_a31_rst_pairs,
	.num_rst_pairs	= ARRAY_SIZE(ccu_tbl_a31_rst_pairs),
	.mod_m		= { 0, 4 },
	.mod_p		= { 16, 2 },
	.mod_mux	= { 24, 2 },
	.mod_gate	= BIT(31),
	.pll_enable	= BIT(31),
	.pll_lock	= BIT(28),
	.pll_frac	= _SUNXI_CCU_FRAC(BIT(24), BIT(25), 270000000, 297000000),
	.std		= ccu_tbl_a31_std,
};
EXPORT_SYMBOL_NS_GPL(ccu_tbl_gen_a31, "SUNXI_CCU");

static struct ccu_mult_internal ccu_tbl_mult(const struct ccu_tbl_field *f)
{
	return (struct ccu_mult_internal)
		_SUNXI_CCU_MULT_OFFSET_MIN_MAX(f->shift, f->width, 1,
					       f->min ?: 1, 0);
}

static struct ccu_div_internal ccu_tbl_div(const struct ccu_tbl_field *f)
{
	return (struct ccu_div_internal)
		_SUNXI_CCU_DIV_MAX(f->shift, f->width, f->max);
}

static struct ccu_mux_internal ccu_tbl_mux(const struct ccu_tbl_field *f)
{
	return (struct ccu_mux_internal)_SUNXI_CCU_MUX(f->shift, f->width);
}

/* Expand a template entry into a full one */
static const struct ccu_tbl_clk *ccu_tbl_resolve(const struct ccu_tbl_gen *gen,
						 const struct ccu_tbl_clk *c,
						 struct ccu_tbl_clk *buf)
{
	if (c->type != CCU_TBL_TYPE_STD)
		return c;

	if (c->std >= CCU_TBL_STD_NUM || !gen->std || !gen->std[c->std].type)
		return NULL;

	*buf = gen->std[c->std];
	buf->name = c->name;
	buf->parents = c->parents;
	buf->parent = c->parent;
	buf->flags = c->flags;
	if (c->reg_set)
		buf->reg = c->reg;

	return buf;
}

static struct ccu_common *ccu_tbl_alloc_ccu(struct device *dev,
					    const struct ccu_tbl_gen *gen,
					    const struct ccu_tbl_clk *c,
					    const struct clk_ops **ops)
{
	struct ccu_phase *phase;
	struct ccu_nkmp *nkmp;
	struct ccu_gate *gate;
	struct ccu_div *div;
	struct ccu_mux *mux;
	struct ccu_mp *mp;
	struct ccu_nk *nk;
	struct ccu_nm *nm;

	switch (c->type) {
	case CCU_TBL_TYPE_GATE:
		gate = devm_kzalloc(dev, sizeof(*gate), GFP_KERNEL);
		if (!gate)
			return ERR_PTR(-ENOMEM);
		gate->enable = c->gate;
		*ops = &ccu_gate_ops;
		return &gate->common;

	case CCU_TBL_TYPE_DIV:
		div = devm_kzalloc(dev, sizeof(*div), GFP_KERNEL);
		if (!div)
			return ERR_PTR(-ENOMEM);
		div->enable = c->gate;
		if (c->m_table)
			div->div = (struct ccu_div_internal)
				_SUNXI_CCU_DIV_TABLE_FLAGS(c->m.shift, c->m.width,
							   c->m_table,
							   c->m_flags);
		else
			div->div = (struct ccu_div_internal)
				_SUNXI_CCU_DIV_FLAGS(c->m.shift, c->m.width,
						     c->m_flags);
		div->mux = ccu_tbl_mux(&c->mux);
		if (c->n_var_predivs) {
			div->mux.var_predivs = c->var_predivs;
			div->mux.n_var_predivs = c->n_var_predivs;
			div->common.features = CCU_FEATURE_VARIABLE_PREDIV;
		}
		*ops = &ccu_div_ops;
		return &div->common;

	case CCU_TBL_TYPE_MUX:
		mux = devm_kzalloc(dev, sizeof(*mux), GFP_KERNEL);
		if (!mux)
			return ERR_PTR(-ENOMEM);
		mux->enable = c->gate;
		mux->mux = ccu_tbl_mux(&c->mux);
		*ops = &ccu_mux_ops;
		return &mux->common;

	case CCU_TBL_TYPE_MP:
	case CCU_TBL_TYPE_MOD: {
		bool std = c->type == CCU_TBL_TYPE_MOD;

		mp = devm_kzalloc(dev, sizeof(*mp), GFP_KERNEL);
		if (!mp)
			return ERR_PTR(-ENOMEM);
		mp->enable = std ? gen->mod_gate : c->gate;
		mp->m = ccu_tbl_div(std ? &gen->mod_m : &c->m);
		mp->p = ccu_tbl_div(std ? &gen->mod_p : &c->p);
		mp->mux = ccu_tbl_mux(std ? &gen->mod_mux : &c->mux);
		if (c->postdiv) {
			mp->fixed_post_div = c->postdiv;
			mp->common.features = CCU_FEATURE_FIXED_POSTDIV;
		}
		*ops = &ccu_mp_ops;
		return &mp->common;
	}

	case CCU_TBL_TYPE_PHASE:
		phase = devm_kzalloc(dev, sizeof(*phase), GFP_KERNEL);
		if (!phase)
			return ERR_PTR(-ENOMEM);
		phase->shift = c->m.shift;
		phase->width = c->m.width;
		*ops = &ccu_phase_ops;
		return &phase->common;

	case CCU_TBL_TYPE_PLL_NK:
		nk = devm_kzalloc(dev, sizeof(*nk), GFP_KERNEL);
		if (!nk)
			return ERR_PTR(-ENOMEM);
		nk->enable = gen->pll_enable;
		nk->lock = gen->pll_lock;
		nk->n = ccu_tbl_mult(&c->n);
		nk->k = ccu_tbl_mult(&c->k);
		if (c->postdiv) {
			nk->fixed_post_div = c->postdiv;
			nk->common.features = CCU_FEATURE_FIXED_POSTDIV;
		}
		*ops = &ccu_nk_ops;
		return &nk->common;

	case CCU_TBL_TYPE_PLL_NM:
		nm = devm_kzalloc(dev, sizeof(*nm), GFP_KERNEL);
		if (!nm)
			return ERR_PTR(-ENOMEM);
		nm->enable = gen->pll_enable;
		nm->lock = gen->pll_lock;
		nm->n = ccu_tbl_mult(&c->n);
		nm->m = ccu_tbl_div(&c->m);
		if (c->frac) {
			nm->frac = gen->pll_frac;
			nm->common.features = CCU_FEATURE_FRACTIONAL;
		}
		if (c->sdm) {
			nm->sdm = *c->sdm;
			nm->common.features = CCU_FEATURE_SIGMA_DELTA_MOD;
		}
		*ops = &ccu_nm_ops;
		return &nm->common;

	case CCU_TBL_TYPE_PLL_NKMP:
		nkmp = devm_kzalloc(dev, sizeof(*nkmp), GFP_KERNEL);
		if (!nkmp)
			return ERR_PTR(-ENOMEM);
		nkmp->enable = gen->pll_enable;
		nkmp->lock = gen->pll_lock;
		nkmp->n = ccu_tbl_mult(&c->n);
		nkmp->k = ccu_tbl_mult(&c->k);
		nkmp->m = ccu_tbl_div(&c->m);
		nkmp->p = ccu_tbl_div(&c->p);
		*ops = &ccu_nkmp_ops;
		return &nkmp->common;
	}

	return ERR_PTR(-EINVAL);
}

static struct clk_hw *ccu_tbl_alloc(struct device *dev,
				    const struct ccu_tbl_gen *gen,
				    const struct ccu_tbl_clk *c,
				    struct ccu_common **common,
				    const struct clk_ops **ops)
{
	struct clk_fixed_factor *ff;
	struct clk_fixed_rate *fr;

	*common = NULL;

	switch (c->type) {
	case CCU_TBL_TYPE_FIXED_RATE:
		fr = devm_kzalloc(dev, sizeof(*fr), GFP_KERNEL);
		if (!fr)
			return ERR_PTR(-ENOMEM);
		fr->fixed_rate = c->rate;
		*ops = &clk_fixed_rate_ops;
		return &fr->hw;

	case CCU_TBL_TYPE_FIXED_FACTOR:
		ff = devm_kzalloc(dev, sizeof(*ff), GFP_KERNEL);
		if (!ff)
			return ERR_PTR(-ENOMEM);
		ff->mult = c->mult;
		ff->div = c->div;
		*ops = &clk_fixed_factor_ops;
		return &ff->hw;
	}

	*common = ccu_tbl_alloc_ccu(dev, gen, c, ops);
	if (IS_ERR(*common))
		return ERR_CAST(*common);

	(*common)->reg = c->reg;

	return &(*common)->hw;
}

static int ccu_tbl_set_parents(struct device *dev,
			       const struct sunxi_ccu_table *tbl,
			       const struct ccu_tbl_clk *c,
			       struct clk_hw **hws, struct clk_init_data *init)
{
	const u16 *ids = c->parents ? c->parents->ids : &c->parent;
	unsigned int i, num = c->parents ? c->parents->num : 1;
	struct clk_parent_data *pd;

	pd = devm_kcalloc(dev, num, sizeof(*pd), GFP_KERNEL);
	if (!pd)
		return -ENOMEM;

	for (i = 0; i < num; i++) {
		switch (ids[i]) {
		case CCU_TBL_HOSC:
			pd[i].fw_name = "hosc";
			break;
		case CCU_TBL_LOSC:
			pd[i].fw_name = "losc";
			break;
		case CCU_TBL_IOSC:
			pd[i].fw_name = "iosc";
			break;
		default:
			if (ids[i] >= tbl->num_clks || !hws[ids[i]]) {
				dev_err(dev, "%s: invalid parent %u\n",
					c->name, ids[i]);
				return -EINVAL;
			}
			pd[i].hw = hws[ids[i]];
		}
	}

	init->parent_data = pd;
	init->num_parents = num;

	return 0;
}

static struct ccu_reset_map *ccu_tbl_resets(struct device *dev,
					    const struct sunxi_ccu_table *tbl)
{
	const struct ccu_tbl_gen *gen = tbl->gen;
	struct ccu_reset_map *map;
	unsigned int i, j;

	map = devm_kcalloc(dev, tbl->num_resets, sizeof(*map), GFP_KERNEL);
	if (!map)
		return ERR_PTR(-ENOMEM);
	if (tbl->resets)
		memcpy(map, tbl->resets, tbl->num_resets * sizeof(*map));

	for (i = 0; i < tbl->num_clks; i++) {
		const struct ccu_tbl_clk *c = &tbl->clks[i];

		if (c->type != CCU_TBL_TYPE_GATE || c->rst == CCU_TBL_NO_RST)
			continue;

		for (j = 0; j < gen->num_rst_pairs; j++)
			if (gen->rst_pairs[j].gate_reg == c->reg)
				break;

		if (c->rst >= tbl->num_resets || j == gen->num_rst_pairs ||
		    map[c->rst].bit) {
			dev_err(dev, "%s: invalid reset %u\n", c->name, c->rst);
			return ERR_PTR(-EINVAL);
		}

		map[c->rst].reg = gen->rst_pairs[j].rst_reg;
		map[c->rst].bit = c->gate;
	}

	return map;
}

int devm_sunxi_ccu_table_probe(struct device *dev, void __iomem *reg,
			       const struct sunxi_ccu_table *tbl)
{
	struct clk_hw_onecell_data *hw_clks;
	struct ccu_common **ccu_clks;
	struct clk_init_data *inits;
	struct sunxi_ccu_desc *desc;
	struct ccu_reset_map *resets;
	unsigned int i, n = 0;
	int ret;

	desc = devm_kzalloc(dev, sizeof(*desc), GFP_KERNEL);
	hw_clks = devm_kzalloc(dev, struct_size(hw_clks, hws, tbl->num_clks),
			       GFP_KERNEL);
	ccu_clks = devm_kcalloc(dev, tbl->num_clks, sizeof(*ccu_clks),
				GFP_KERNEL);
	inits = devm_kcalloc(dev, tbl->num_clks, sizeof(*inits), GFP_KERNEL);
	if (!desc || !hw_clks || !ccu_clks || !inits)
		return -ENOMEM;

	hw_clks->num = tbl->num_clks;

	/* Create all clocks first, so that parents can be looked up by ID */
	for (i = 0; i < tbl->num_clks; i++) {
		struct ccu_common *common;
		const struct ccu_tbl_clk *c;
		struct ccu_tbl_clk buf;
		struct clk_hw *hw;

		if (!tbl->clks[i].type)
			continue;

		c = ccu_tbl_resolve(tbl->gen, &tbl->clks[i], &buf);
		if (!c) {
			dev_err(dev, "%s: no such template\n",
				tbl->clks[i].name);
			return -EINVAL;
		}

		hw = ccu_tbl_alloc(dev, tbl->gen, c, &common, &inits[i].ops);
		if (IS_ERR(hw))
			return PTR_ERR(hw);

		if (c->init_clear)
			writel(readl(reg + c->reg) & ~c->init_clear,
			       reg + c->reg);

		inits[i].name = c->name;
		inits[i].flags = c->flags;
		hw->init = &inits[i];

		hw_clks->hws[i] = hw;
		if (common)
			ccu_clks[n++] = common;
	}

	for (i = 0; i < tbl->num_clks; i++) {
		if (!hw_clks->hws[i])
			continue;

		ret = ccu_tbl_set_parents(dev, tbl, &tbl->clks[i],
					  hw_clks->hws, &inits[i]);
		if (ret)
			return ret;
	}

	resets = ccu_tbl_resets(dev, tbl);
	if (IS_ERR(resets))
		return PTR_ERR(resets);

	desc->ccu_clks = ccu_clks;
	desc->num_ccu_clks = n;
	desc->hw_clks = hw_clks;
	desc->resets = resets;
	desc->num_resets = tbl->num_resets;

	return devm_sunxi_ccu_probe(dev, reg, desc);
}
EXPORT_SYMBOL_NS_GPL(devm_sunxi_ccu_table_probe, "SUNXI_CCU");

/* Probe for a CCU platform device whose match data is its table */
int sunxi_ccu_table_platform_probe(struct platform_device *pdev)
{
	void __iomem *reg;

	reg = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(reg))
		return PTR_ERR(reg);

	return devm_sunxi_ccu_table_probe(&pdev->dev, reg,
					  device_get_match_data(&pdev->dev));
}
EXPORT_SYMBOL_NS_GPL(sunxi_ccu_table_platform_probe, "SUNXI_CCU");
