/* SPDX-License-Identifier: GPL-2.0-only */
/* Maxim MAX17135 E-paper display PMIC */

#ifndef __LINUX_REGULATOR_MAX17135_H
#define __LINUX_REGULATOR_MAX17135_H

struct device;

enum max17135_temp_channel {
	MAX17135_TEMP_INTERNAL,
	MAX17135_TEMP_EXTERNAL,
};

int max17135_read_temp(struct device *dev,
		       enum max17135_temp_channel channel,
		       long *millicelsius);

#endif
