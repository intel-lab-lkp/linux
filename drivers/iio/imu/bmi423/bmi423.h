/* SPDX-License-Identifier: GPL-2.0 */

#ifndef _BMI423_H_
#define _BMI423_H_

#include <linux/regmap.h>
#include <linux/iio/iio.h>

extern const struct regmap_config bmi423_regmap_config;

struct device;
int bmi423_core_probe(struct device *dev, struct regmap *regmap);

#endif  /* _BMI423_H_ */
