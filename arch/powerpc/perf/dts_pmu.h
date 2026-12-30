/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Performance counter support for POWER processors.
 *
 * Copyright 2026 Shivani Nittor, IBM Corporation.
 */

#ifndef _DTS_PMU_H
#define _DTS_PMU_H

#include <linux/types.h>

#define MAX_FIELDS		17
#define MAX_MMCR		5
#define MAX_DTS_EVENTS		64
#define MAX_PMU_COUNTERS	6

struct dts_field_map {
	u32 bits_start;
	u32 bits_end;
	u32 target_field_base;
	u32 target_field_shift;
	u32 pgm_start;
	u32 mmcr;
	bool use_target_field_shift;
	char name[32];
	bool is_pmc;
};

extern struct dts_field_map dts_field_maps[MAX_FIELDS];
extern int dts_field_count;

extern struct dts_pmu_constraints dts_constraints;

#endif /* _DTS_PMU_H */
