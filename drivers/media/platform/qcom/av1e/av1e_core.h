/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_CORE_H__
#define __AV1E_CORE_H__

struct device;

/*
 * struct av1e_core - AV1E core
 *
 * @reg_base: wrapper TOP + NOC registers (DT "top-noc", wrapper offset 0)
 * @ubwc_base: UBWC_RD block (DT "ubwc-rd", wrapper offset 0x40000)
 * @ps_base: Wave6 PS block (DT "ps", wrapper offset 0x100000). The register
 *	offsets are all relative to the wrapper.
 */
struct av1e_core {
	struct device *dev;
	void __iomem *reg_base;
	void __iomem *ubwc_base;
	void __iomem *ps_base;
};

#endif
