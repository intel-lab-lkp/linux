/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_CORE_H__
#define __AV1E_CORE_H__

#include <linux/reset.h>

struct dev_pm_domain_list;
struct device;

/* Clocks, named in av1e_clk_names[] */
#define AV1E_NUM_CLKS				10

/* Block resets, named in av1e_reset_names[] */
#define AV1E_NUM_RESETS				5

/*
 * struct av1e_core - AV1E core
 *
 * @reg_base: wrapper TOP + NOC registers (DT "top-noc", wrapper offset 0)
 * @ubwc_base: UBWC_RD block (DT "ubwc-rd", wrapper offset 0x40000)
 * @ps_base: Wave6 PS block (DT "ps", wrapper offset 0x100000). The register
 *	offsets are all relative to the wrapper.
 * @clock_tbl/@clk_count: clocks named in av1e_clk_names[]
 * @resets: block resets named in av1e_reset_names[]
 * @pmdomain_tbl/@pd_dev: AV1ECC core GDSC, switched by hand.
 */
struct av1e_core {
	struct device *dev;
	void __iomem *reg_base;
	void __iomem *ubwc_base;
	void __iomem *ps_base;
	struct clk_bulk_data *clock_tbl;
	u32 clk_count;
	struct reset_control_bulk_data *resets;
	struct dev_pm_domain_list *pmdomain_tbl;
	struct device *pd_dev;
};

#endif
