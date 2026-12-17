/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * AV1E HFI (host firmware interface) definitions.
 *
 * These are the firmware interface: every value and structure layout must
 * stay bit-exact with the firmware. Names follow the firmware interface
 * definitions; structures get an av1e_ prefix.
 */

#ifndef __AV1E_HFI_DEFINES_H__
#define __AV1E_HFI_DEFINES_H__

#include <linux/types.h>

/* Queue indexes in the queue table */
#define AV1E_IFACEQ_NUMQ				3
#define AV1E_IFACEQ_CMDQ				0
#define AV1E_IFACEQ_MSGQ				1
#define AV1E_IFACEQ_DBGQ				2

/* Queue directions */
#define AV1E_IFACEQ_HOST_TO_ENGINE			0
#define AV1E_IFACEQ_ENGINE_TO_HOST			1

#define AV1E_HFI_MAX_PKT_SIZE_PER_CMD			0x4000

/* Queue table header */
struct av1e_hfi_queue_table_header {
	u32 qtable_version;
	u32 qtable_size;
	u32 qtable_num_queues;
	u32 reserved[5];
};

/* Queue header */
struct av1e_hfi_queue_header {
	u32 qheader_version;
	u32 qheader_size;
	u32 qheader_qstart_addr;
	u32 qheader_q_size;
	u32 qheader_q_type;
	u32 reserved0[3];
	u32 qheader_read_idx;
	u32 reserved1[3];
	u32 qheader_write_idx;
	u32 reserved2[3];
	u32 qheader_tx_req;
	u32 reserved3[3];
	u32 qheader_rx_req;
	u32 reserved4[3];
};

/* Queue table size: table header and one header per queue */
#define AV1E_IFACEQ_TABLE_SIZE	(sizeof(struct av1e_hfi_queue_table_header) + \
				 sizeof(struct av1e_hfi_queue_header) * AV1E_IFACEQ_NUMQ)

#endif
