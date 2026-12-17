/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * ADT7316 digital temperature sensor driver supporting ADT7316/7/8 ADT7516/7/9
 *
 * Copyright 2010 Analog Devices Inc.
 */

#ifndef _ADT7316_H_
#define _ADT7316_H_

#include <linux/types.h>
#include <linux/pm.h>

struct device;
struct regmap;

extern const struct dev_pm_ops adt7316_pm_ops;

int adt7316_probe(struct device *dev, struct regmap *regmap,
		  int irq, const char *name);

#endif
