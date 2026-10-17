/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Bus independent core of the EDT FT5x06 touchscreen driver
 *
 * Copyright (C) 2026 Luka Panio, <lukapanio@gmail.com>
 */
#ifndef _EDT_FT5X06_H
#define _EDT_FT5X06_H

#include <linux/types.h>

struct attribute_group;
struct dentry;
struct dev_pm_ops;
struct device;
struct gpio_desc;
struct regmap;

struct edt_ft5x06_chip_data {
	int max_support_points;
	u8 tdata_reg;
	int (*boot)(struct device *dev, struct gpio_desc *reset_gpio);
};

int edt_ft5x06_probe(struct device *dev, struct regmap *regmap, int irq,
		     const struct edt_ft5x06_chip_data *chip_data, u16 bustype,
		     struct dentry *debugfs);
void edt_ft5x06_remove(struct device *dev);

extern const struct dev_pm_ops edt_ft5x06_pm_ops;
extern const struct attribute_group *edt_ft5x06_groups[];

#endif
