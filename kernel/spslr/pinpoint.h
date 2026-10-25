/* SPDX-License-Identifier: GPL-2.0 */

#ifndef SPSLR_PINPOINT_H
#define SPSLR_PINPOINT_H

#include "spslr_env.h"

struct spslr_target;
struct spslr_target_ref;
struct spslr_target_layout;
struct spslr_target_field;

typedef int (*spslr_offset_getter)(const void *target_ref,
				   spslr_u64 field_index, spslr_u64 *offset);

typedef int (*spslr_ipin_calculator)(spslr_offset_getter get_offset,
				     spslr_u64 *result);

typedef int (*spslr_rpin_refresher)(spslr_offset_getter get_offset);

struct spslr_ipin {
	void *addr;
	spslr_u64 size;
	spslr_ipin_calculator calculate;
} __packed;

struct spslr_dpin {
	void *addr;
	const struct spslr_target_ref *target_ref;
} __packed;

struct spslr_rpin {
	void *addr;
	spslr_u64 size;
	spslr_rpin_refresher refresh;
} __packed;

struct spslr_target {
	const char *hash; /* hex cstr */
	const char *name;
	const struct spslr_target_layout *layout;
} __packed;

struct spslr_target_ref {
	const struct spslr_target *target;
} __packed;

/* Physical layout of a target type. */
struct spslr_target_layout {
	spslr_u64 size;
	spslr_u64 field_cnt;
	const struct spslr_target_field *fields;
} __packed;

struct spslr_target_field {
	const char *name;
	spslr_u64 size;
	spslr_u64 offset;
	spslr_u64 alignment;
} __packed;

#endif
