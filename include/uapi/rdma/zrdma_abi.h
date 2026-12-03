/* SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR Linux-OpenIB)
 *
 * ZTE DingHai Rdma driver
 * Copyright (c) 2022-2026, ZTE Corporation
 */

#ifndef ZRDMA_ABI_H
#define ZRDMA_ABI_H

#include <linux/types.h>

/* The version of the user space ABI that this driver implements. It is
 * reported to the core as the uverbs ABI version of the device.
 */
#define ZXDH_ABI_VER 5

/* The versions of the context that the user space can ask for with
 * struct zxdh_alloc_ucontext_req.userspace_ver. A version tells the
 * driver which features of the user space are available.
 */
#define ZXDH_CONTEXT_VER_V1 5
#define ZXDH_CONTEXT_VER_V2 6
#define ZXDH_CONTEXT_VER_V3 7

enum zxdh_rdma_tool_flags {
	ZXDH_QP_EXTEND_OP = 1 << 0,
	ZXDH_CAPTURE = 1 << 1,
	ZXDH_GET_HW_DATA = 1 << 2,
	ZXDH_GET_HW_OBJECT_DATA = 1 << 3,
	ZXDH_CHECK_HW_HEALTH = 1 << 4,
	ZXDH_RDMA_TOOL_CFG_DEV_PARAM = 1 << 5,
	ZXDH_RDMA_TOOL_READ_RAM = 1 << 6,
	ZXDH_RDMA_TOOL_DEVX_MODIFY_CQ = 1 << 7,
	ZXDH_RDMA_SET_CREDIT_CAP = 1 << 8,
	ZXDH_RDMA_SWITCH = 1 << 9,
	ZXDH_RDMA_TOOL_DEVX_EXT_MEM = 1 << 10,
	ZXDH_RDMA_TOOL_PRIV_EXT = 1 << 11,
	ZXDH_RDMA_TOOL_IOVA_CAP = 1 << 12,
};

enum zxdh_db_addr_type {
	ZXDH_DB_ADDR_PHY = 0,
	ZXDH_DB_ADDR_BAR = 1,
};

/* Request of the uverbs command INFINIBAND_UVERBS_CMD_ALLOC_CONTEXT. */
struct zxdh_alloc_ucontext_req {
	__u32 rsvd32;
	/* Version of the user space, one of the ZXDH_CONTEXT_VER_*. */
	__u8 userspace_ver;
	__u8 rsvd8[3];
};

/* Response of the uverbs command INFINIBAND_UVERBS_CMD_ALLOC_CONTEXT. */
struct zxdh_alloc_ucontext_resp {
	/* Number of protection domains that the user space can create. */
	__u32 max_pds;
	/* Number of queue pairs that the user space can create. */
	__u32 max_qps;
	/* Size of the work queues (SQ+RQ) in the mmaped area. */
	__u32 wq_size;
	/* Version of the driver that created the context. */
	__u8 kernel_ver;
	/* Type of the address that a doorbell is written to, one of the
	 * enum zxdh_db_addr_type.
	 */
	__u8 db_addr_type;
	/* The RDMA tool features that the driver supports, one of the
	 * enum zxdh_rdma_tool_flags.
	 */
	__u16 rdma_tool_flags;
	/* The features that the driver supports. */
	__aligned_u64 feature_flags;
	/* The keys of the mappings of the doorbell areas. The user space
	 * passes a key to mmap() to get the address of a doorbell.
	 */
	__aligned_u64 sq_db_mmap_key;
	__aligned_u64 cq_db_mmap_key;
	/* The limits of the work queue entries. */
	__u32 max_hw_wq_frags;
	__u32 max_hw_read_sges;
	__u32 max_hw_inline;
	__u32 max_hw_rq_quanta;
	__u32 max_hw_srq_quanta;
	__u32 max_hw_wq_quanta;
	__u32 max_hw_srq_wr;
	__u32 min_hw_cq_size;
	__u32 max_hw_cq_size;
	__u16 max_hw_sq_chunk;
	/* The revision of the hardware and of the chip. */
	__u8 hw_rev;
	__u8 chip_rev;
	__aligned_u64 srq_db_mmap_key;
	/* The offset of the doorbell area in the page that is mapped. */
	__aligned_u64 sq_db_bar_off;
	__aligned_u64 cq_db_bar_off;
	__aligned_u64 srq_db_bar_off;
	/*
	 * Size of the mapped SRQ doorbell area. The V1 and V2 contexts do
	 * not have this field, so only the first page of the area is mapped
	 * for them and they must not access beyond it.
	 */
	__u32 srq_db_mmap_size;
	__u16 rsv[6];
};

/* Response of the uverbs command INFINIBAND_UVERBS_CMD_ALLOC_PD. */
struct zxdh_alloc_pd_resp {
	/* The identifier of the protection domain. */
	__u32 pd_id;
	__u8 rsvd[4];
};

#endif /* ZRDMA_ABI_H */
