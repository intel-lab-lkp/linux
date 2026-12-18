/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2013-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2019 Linaro Limited
 * Copyright (c) 2021, AngeloGioacchino Del Regno
 *                     <angelogioacchino.delregno@somainline.org>
 */

#ifndef __CPR_H__
#define __CPR_H__

#include <linux/device.h>

/**
 * struct cpr_ext_data - CPR data exported to the performance state consumer
 * @mem_acc_threshold_uV: MEM-ACC threshold voltage, negative when unused
 * @apm_threshold_uV:     Array Power Mux threshold voltage, negative when unused
 *
 * On CPR-Hardened the driver adjusts the voltages of the consumer's operating
 * points, which it can only do once that table has been populated. The OPP
 * core requires the table to be populated after the power domain has been
 * attached, so the consumer calls cprh_init_corners() once it has added its
 * table.
 */
struct cpr_ext_data {
	int mem_acc_threshold_uV;
	int apm_threshold_uV;
};

int cprh_init_corners(struct device *pd_dev, struct device *cpu_dev,
		      struct cpr_ext_data *ext_data);

#endif /* __CPR_H__ */
