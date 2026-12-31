/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_PLATFORM_DATA_PCF8525_H
#define _LINUX_PLATFORM_DATA_PCF8525_H

#include <linux/bits.h>

struct mutex;
struct regmap;

#define PCF8525_REG_CTRL5		0x04
#define PCF8525_REG_CLKOUT		0x15
#define PCF8525_REG_TEMP		0x2E
#define PCF8525_CTRL5_TEMP_RD_EN	BIT(2)
#define PCF8525_CLKOUT_TCR_MASK		GENMASK(7, 5)

/* All chip I/O, including temperature reads, must hold the same lock. */
struct pcf8525_hwmon_data {
	struct regmap *regmap;
	struct mutex *io_lock;	/* protects the shared regmap */
};

#endif
