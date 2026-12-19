// SPDX-License-Identifier: GPL-2.0-only
/*
 * Intel LPSS quirks.
 *
 * Copyright (C) 2026 Intel Corporation
 * Author: Andy Shevchenko <andriy.shevchenko@linux.intel.com>
 */

#include <linux/dev_printk.h>
#include <linux/interrupt.h>
#include <linux/printk.h>

#include "intel-lpss.h"

static irqreturn_t intel_lpss_dummy_irq_handler(int irq, void *data)
{
	return IRQ_HANDLED;
}

int intel_lpss_register_dummy_irq_handler(struct device *dev,
					  const struct intel_lpss_platform_info *info)
{
	int ret;

	ret = devm_request_irq(dev, info->irq, intel_lpss_dummy_irq_handler, IRQF_SHARED,
			       "intel_lpss_i2c_dummy_handler", dev);
	if (ret)
		return ret;

	dev_info(dev, FW_WARN "GPIO might be configured in Direct IRQ mode, apply dummy handler\n");
	return 0;
}
