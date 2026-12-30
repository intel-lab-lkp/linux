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
#define MAX_CONSTRAINT_MAPS	16
#define MAX_RESTRICTED		8

#define DTS_CNST_ALWAYS		0
#define DTS_CNST_MARKED		1
#define DTS_CNST_THRESHOLD	2
#define DTS_CNST_L1		3
#define DTS_CNST_BHRB		4
#define DTS_CNST_RADIX		6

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

struct dts_constraint_field {
	u64 event_mask;
	u32 event_shift;
	u64 constraint_mask;
	u32 constraint_shift;
	u32 constraint_type;
};

struct dts_constraint_map {
	struct dts_constraint_field field;
};

struct restricted_counter {
	u32 pmc;
	u64 event;
};

struct dts_threshold_constraints {
	bool supported;
	struct dts_constraint_field thresh_sel;
	struct dts_constraint_field thresh_cmp;
	struct dts_constraint_field thresh_ctl;
};

struct dts_nc_constraints {
	u64 mask;
	u32 shift;
	u32 increment;
};

struct dts_privilege_constraints {
	bool user;
	bool kernel;
	bool hv;
};

struct dts_pmu_constraints {
	u32 max_counter;

	struct restricted_counter restricted[MAX_RESTRICTED];
	int num_restricted;

	bool require_cache_selector_zero;
	u32 cache_selector_mask;

	bool require_pmc_for_ebb;
	bool bhrb_requires_ebb;

	struct dts_constraint_field sample;
	struct dts_constraint_field ebb;
	struct dts_constraint_field bhrb;
	struct dts_constraint_field l1_qualifier;
	struct dts_constraint_field radix_scope;
	struct dts_constraint_field cache_group;
	struct dts_constraint_field cache_pmc4;
	struct dts_constraint_field l2l3_group;

	struct dts_threshold_constraints threshold;
	struct dts_nc_constraints nc;
	struct dts_privilege_constraints privilege;
};

extern struct dts_field_map dts_field_maps[MAX_FIELDS];
extern int dts_field_count;

extern struct dts_constraint_map *constraint_maps;
extern int constraint_map_count;

extern struct dts_pmu_constraints dts_constraints;

#endif /* _DTS_PMU_H */
