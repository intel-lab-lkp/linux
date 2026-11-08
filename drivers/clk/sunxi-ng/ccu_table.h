/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Table front end for the sunxi-ng clock types: a SoC lists its clocks
 * as one table indexed by DT clock ID, and the core builds the usual
 * ccu_* structures from it at probe time. Clocks that are the same on a
 * whole SoC generation come from the generation's templates.
 */

#ifndef _CCU_TABLE_H_
#define _CCU_TABLE_H_

#include <linux/clk-provider.h>

#include "ccu_common.h"
#include "ccu_frac.h"
#include "ccu_mux.h"
#include "ccu_reset.h"
#include "ccu_sdm.h"

struct platform_device;

/* Parent IDs naming the CCU inputs from the device tree */
#define CCU_TBL_HOSC		0xfff0
#define CCU_TBL_LOSC		0xfff1
#define CCU_TBL_IOSC		0xfff2

#define CCU_TBL_NO_RST		0xffff

struct ccu_tbl_parents {
	const u16	*ids;
	u8		num;
};

#define CCU_TBL_PARENTS(_name, ...)					\
	static const u16 _name##_ids[] = { __VA_ARGS__ };		\
	static const struct ccu_tbl_parents _name = {			\
		.ids	= _name##_ids,					\
		.num	= ARRAY_SIZE(_name##_ids),			\
	}

/* A register field; min and max only apply to some of them */
struct ccu_tbl_field {
	u8	shift;
	u8	width;
	u8	min;
	u8	max;
};

enum ccu_tbl_type {
	CCU_TBL_TYPE_FIXED_RATE = 1,
	CCU_TBL_TYPE_FIXED_FACTOR,
	CCU_TBL_TYPE_GATE,		/* ccu_gate, reset from the generation rule */
	CCU_TBL_TYPE_DIV,		/* ccu_div: M, optional mux and gate */
	CCU_TBL_TYPE_MUX,		/* ccu_mux: mux, optional gate */
	CCU_TBL_TYPE_MP,		/* ccu_mp: M and P, mux, optional gate */
	CCU_TBL_TYPE_MOD,		/* ccu_mp with the generation's layout */
	CCU_TBL_TYPE_PHASE,		/* ccu_phase */
	CCU_TBL_TYPE_PLL_NK,		/* ccu_nk */
	CCU_TBL_TYPE_PLL_NM,		/* ccu_nm, optional frac or sdm */
	CCU_TBL_TYPE_PLL_NKMP,		/* ccu_nkmp */
	CCU_TBL_TYPE_STD,		/* one of the generation's templates */
};

/* Templates every generation may provide */
enum ccu_tbl_std {
	CCU_TBL_STD_PLL_CPU,
	CCU_TBL_STD_PLL_AUDIO,
	CCU_TBL_STD_PLL_VIDEO,
	CCU_TBL_STD_CPUX,
	CCU_TBL_STD_AXI,
	CCU_TBL_STD_AHB1,
	CCU_TBL_STD_APB1,
	CCU_TBL_STD_APB2,
	CCU_TBL_STD_NUM
};

struct ccu_tbl_clk {
	const char			*name;
	u8				type;
	unsigned long			flags;

	/* Either a set of parents, or a single parent ID */
	const struct ccu_tbl_parents	*parents;
	u16				parent;

	u16				reg;
	bool				reg_set;	/* overrides a template's */
	u8				std;
	u32				gate;
	u16				rst;

	struct ccu_tbl_field		n;
	struct ccu_tbl_field		k;
	struct ccu_tbl_field		m;
	struct ccu_tbl_field		p;
	struct ccu_tbl_field		mux;
	u32				m_flags;
	struct clk_div_table		*m_table;
	const struct ccu_mux_var_prediv	*var_predivs;
	u8				n_var_predivs;
	u8				postdiv;

	bool				frac;
	const struct ccu_sdm_internal	*sdm;

	/* Bits of reg cleared before the clock is registered */
	u32				init_clear;

	unsigned long			rate;
	unsigned int			mult;
	unsigned int			div;
};

/*
 * Layout shared by a SoC generation: where a bus gate's reset lives, the
 * standard module clock register, the PLL control bits, and the clocks
 * that are the same on all of its SoCs.
 */
struct ccu_tbl_rst_pair {
	u16	gate_reg;
	u16	rst_reg;
};

struct ccu_tbl_gen {
	const struct ccu_tbl_rst_pair	*rst_pairs;
	u8				num_rst_pairs;

	struct ccu_tbl_field		mod_m;
	struct ccu_tbl_field		mod_p;
	struct ccu_tbl_field		mod_mux;
	u32				mod_gate;

	u32				pll_enable;
	u32				pll_lock;
	struct ccu_frac_internal	pll_frac;

	const struct ccu_tbl_clk	*std;
};

extern const struct ccu_tbl_gen ccu_tbl_gen_a31;

struct sunxi_ccu_table {
	const struct ccu_tbl_gen	*gen;

	const struct ccu_tbl_clk	*clks;
	unsigned int			num_clks;

	/* Resets without a bus gate, indexed by reset ID */
	const struct ccu_reset_map	*resets;
	unsigned int			num_resets;
};

int devm_sunxi_ccu_table_probe(struct device *dev, void __iomem *reg,
			       const struct sunxi_ccu_table *tbl);
int sunxi_ccu_table_platform_probe(struct platform_device *pdev);

/* Table entries */

#define CCU_TBL_FIXED_RATE(_id, _name, _parent, _rate)			\
	[_id] = { .type = CCU_TBL_TYPE_FIXED_RATE, .name = _name,	\
		  .parent = _parent, .rate = _rate }

#define CCU_TBL_FIXED_FACTOR(_id, _name, _parent, _mult, _div)		\
	[_id] = { .type = CCU_TBL_TYPE_FIXED_FACTOR, .name = _name,	\
		  .parent = _parent, .mult = _mult, .div = _div }

#define CCU_TBL_GATE(_id, _name, _parent, _reg, _bit, _rst)		\
	[_id] = { .type = CCU_TBL_TYPE_GATE, .name = _name,		\
		  .parent = _parent, .reg = _reg, .gate = BIT(_bit),	\
		  .rst = _rst }

#define CCU_TBL_DIV(_id, _name, _parent, _reg, _ms, _mw, _flags)	\
	[_id] = { .type = CCU_TBL_TYPE_DIV, .name = _name,		\
		  .parent = _parent, .reg = _reg,			\
		  .m = { _ms, _mw }, .flags = _flags }

#define CCU_TBL_DIV_MUX_GATE(_id, _name, _parents, _reg, _ms, _mw,	\
			     _xs, _xw, _gate, _flags)			\
	[_id] = { .type = CCU_TBL_TYPE_DIV, .name = _name,		\
		  .parents = &(_parents), .reg = _reg,			\
		  .m = { _ms, _mw }, .mux = { _xs, _xw },		\
		  .gate = _gate, .flags = _flags }

#define CCU_TBL_MUX_GATE(_id, _name, _parents, _reg, _xs, _xw, _gate,	\
			 _flags)					\
	[_id] = { .type = CCU_TBL_TYPE_MUX, .name = _name,		\
		  .parents = &(_parents), .reg = _reg,			\
		  .mux = { _xs, _xw }, .gate = _gate, .flags = _flags }

#define CCU_TBL_MOD(_id, _name, _parents, _reg, _flags)		\
	[_id] = { .type = CCU_TBL_TYPE_MOD, .name = _name,		\
		  .parents = &(_parents), .reg = _reg, .flags = _flags }

#define CCU_TBL_MOD_POSTDIV(_id, _name, _parents, _reg, _postdiv,	\
			    _flags)					\
	[_id] = { .type = CCU_TBL_TYPE_MOD, .name = _name,		\
		  .parents = &(_parents), .reg = _reg,			\
		  .postdiv = _postdiv, .flags = _flags }

#define CCU_TBL_PHASE(_id, _name, _parent, _reg, _shift, _width)	\
	[_id] = { .type = CCU_TBL_TYPE_PHASE, .name = _name,		\
		  .parent = _parent, .reg = _reg,			\
		  .m = { _shift, _width } }

/* PLLs; the enable and lock bits come from the generation */
#define CCU_TBL_PLL_NK(_id, _name, _parent, _reg, _ns, _nw, _ks, _kw,	\
		       _kmin, _postdiv, _flags)				\
	[_id] = { .type = CCU_TBL_TYPE_PLL_NK, .name = _name,		\
		  .parent = _parent, .reg = _reg,			\
		  .n = { _ns, _nw }, .k = { _ks, _kw, _kmin },		\
		  .postdiv = _postdiv, .flags = _flags }

#define CCU_TBL_PLL_NM(_id, _name, _parent, _reg, _ns, _nw, _ms, _mw,	\
		       _flags)						\
	[_id] = { .type = CCU_TBL_TYPE_PLL_NM, .name = _name,		\
		  .parent = _parent, .reg = _reg,			\
		  .n = { _ns, _nw }, .m = { _ms, _mw }, .flags = _flags }

/* Generation templates: at their usual register, or at _reg */
#define CCU_TBL_STD(_id, _name, _std, _parents, _flags)		\
	[_id] = { .type = CCU_TBL_TYPE_STD, .std = CCU_TBL_STD_##_std,	\
		  .name = _name, .parents = &(_parents), .flags = _flags }

#define CCU_TBL_STD1(_id, _name, _std, _parent, _flags)		\
	[_id] = { .type = CCU_TBL_TYPE_STD, .std = CCU_TBL_STD_##_std,	\
		  .name = _name, .parent = _parent, .flags = _flags }

#define CCU_TBL_STD_AT(_id, _name, _std, _reg, _parent, _flags)	\
	[_id] = { .type = CCU_TBL_TYPE_STD, .std = CCU_TBL_STD_##_std,	\
		  .name = _name, .parent = _parent, .reg = _reg,	\
		  .reg_set = true, .flags = _flags }

#endif /* _CCU_TABLE_H_ */
