/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2012, 2014-2017, 2019-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __QCOM_DUMP_TABLE_H
#define __QCOM_DUMP_TABLE_H

#include <linux/types.h>

/**
 * QCOM_DUMP_MAKE_VERSION() - Encode a major/minor pair into a dump table version.
 * @ma: Major version number.
 * @mi: Minor version number.
 */
#define QCOM_DUMP_MAKE_VERSION(ma, mi)	(((ma) << 20) | (mi))

/**
 * enum qcom_dump_table_ids - dump table identifiers.
 * @QCOM_DUMP_TABLE_APPS: Applications processor dump table.
 */
enum qcom_dump_table_ids {
	QCOM_DUMP_TABLE_APPS,
};

/**
 * enum qcom_dump_entry_type - dump entry types.
 * @QCOM_DUMP_TYPE_DATA: Entry references dump data.
 * @QCOM_DUMP_TYPE_TABLE: Entry references dump table.
 */
enum qcom_dump_entry_type {
	QCOM_DUMP_TYPE_DATA,
	QCOM_DUMP_TYPE_TABLE,
};

/**
 * struct qcom_dump_data - dump data descriptor.
 * @version: Dump data version.
 * @magic: Magic value.
 * @name: Dump data name, the region name given in the "regions" parameter.
 * @addr: Physical address of the dump buffer.
 * @len: Dump buffer size in bytes.
 * @reserved: Padding.
 */
struct qcom_dump_data {
	u32 version;
	u32 magic;
	char name[32];
	u64 addr;
	u64 len;
	u32 reserved;
};

/**
 * struct qcom_dump_entry_48 - dump table entry, 48-byte layout.
 * @id: Dump data or table identifier.
 * @name: Entry name.
 * @type: Entry type, see &enum qcom_dump_entry_type.
 * @addr: Physical address of the referenced dump data or table.
 *
 * For the platforms whose firmware parses 48-byte entries.
 */
struct qcom_dump_entry_48 {
	u32 id;
	char name[32];
	u32 type;
	u64 addr;
};

/**
 * struct qcom_dump_entry_56 - dump table entry, 56-byte layout with an instance id.
 * @id: Dump data or table identifier.
 * @name: Entry name.
 * @type: Entry type, see &enum qcom_dump_entry_type.
 * @addr: Physical address of the referenced dump data or table.
 * @instance_id: Tells apart the entries that share one @id.
 *
 * For the platforms whose firmware parses 56-byte entries.
 */
struct qcom_dump_entry_56 {
	u32 id;
	char name[32];
	u32 type;
	u64 addr;
	u64 instance_id;
};

#endif
