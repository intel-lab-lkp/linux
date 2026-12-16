/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _CLK_SOPHGO_SG2042_H_
#define _CLK_SOPHGO_SG2042_H_

#include <linux/bits.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/spinlock.h>

/*
 * An SG2042 system has at most two sockets. The registers of the second
 * socket are in the upper half of the 40-bit physical address space.
 */
#define SG2042_SOCKET1_BASE	BIT_ULL(39)

/**
 * struct sg2042_clk_data - Common data of clock-controller
 * @iobase: base address of clock-controller
 * @socket1: the controller belongs to the second socket
 * @lock: protects the registers of the controller
 * @onecell_data: used for adding providers.
 */
struct sg2042_clk_data {
	void __iomem *iobase;
	bool socket1;
	spinlock_t lock;	/* protects the controller registers */
	struct clk_hw_onecell_data onecell_data;
};

/*
 * Clock names must be unique, so prefix the names of the second socket.
 * If the allocation fails, the NULL name makes the registration fail.
 */
static inline const char *sg2042_clk_name(struct device *dev,
					  const struct sg2042_clk_data *data,
					  const char *name)
{
	if (!data->socket1)
		return name;

	return devm_kasprintf(dev, GFP_KERNEL, "s1-%s", name);
}

#endif /* _CLK_SOPHGO_SG2042_H_ */
