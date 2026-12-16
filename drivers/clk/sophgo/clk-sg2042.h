/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _CLK_SOPHGO_SG2042_H_
#define _CLK_SOPHGO_SG2042_H_

#include <linux/io.h>
#include <linux/spinlock.h>
#include <linux/clk-provider.h>

/**
 * struct sg2042_clk_data - Common data of clock-controller
 * @iobase: base address of clock-controller
 * @lock: protects the registers of the controller
 * @onecell_data: used for adding providers.
 */
struct sg2042_clk_data {
	void __iomem *iobase;
	spinlock_t lock;	/* protects the controller registers */
	struct clk_hw_onecell_data onecell_data;
};

#endif /* _CLK_SOPHGO_SG2042_H_ */
