/* SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR BSD-2-Clause) */
/* Copyright (c) 2025 Broadcom */

#ifndef __BNG_RE_UVERBS_ABI_H__
#define __BNG_RE_UVERBS_ABI_H__

#include <linux/types.h>
#include <rdma/ib_user_ioctl_cmds.h>

#define BNG_RE_ABI_VERSION	1

#define BNG_RE_CHIP_REV_SFT		0x10
#define BNG_RE_CHIP_MET_SFT		0x18

enum {
	BNG_RE_UCNTX_CMASK_HAVE_CCTX = 0x1,
	BNG_RE_UCNTX_CMASK_POW2_DISABLED = 0x02,
	BNG_RE_UCNTX_CMASK_RSVD_WQE_DISABLED = 0x04,
	BNG_RE_UCNTX_CMASK_INTERNAL_QUEUE_MEMORY = 0x08,
	BNG_RE_UCNTX_CMASK_MQP_EX_SUPPORTED = 0x10,
};

enum {
	BNG_RE_COMP_MASK_REQ_UCNTX_POW2_SUPPORT = 0x01,
	BNG_RE_COMP_MASK_REQ_UCNTX_RSVD_WQE = 0x02,
};

/* comp_mask bits of struct bng_re_modify_qp_ex_req */
enum bng_re_modify_ex_mask {
	BNG_RE_MQP_REQ_BUFF_CNT           = 0x1UL,
};

struct bng_re_uctx_req {
	__aligned_u64 comp_mask;
};

struct bng_re_uctx_resp {
	__u32 dev_id;
	__u32 max_qp;
	__u32 cqe_sz;
	__u32 max_cqd;
	__aligned_u64 comp_mask;
	__u32 chip_id;
	__u32 dpi;
	__aligned_u64 uc_db_mmap_key;
};

struct bng_re_pd_resp {
	__u32 pdid;
	__u32 comp_mask;
};

struct bng_re_cq_req {
	__aligned_u64 cq_va;
	/* Not used yet; will be used in a future series */
	__aligned_u64 cq_handle;
};

struct bng_re_cq_resp {
	__u32 cqid;
	__u32 tail;
	__u32 phase;
	__u32 rsvd;
	__aligned_u64 comp_mask;
};

struct bng_re_resize_cq_req {
	__aligned_u64 cq_va;
};

struct bng_re_srq_req {
	__aligned_u64 srqva;
	__aligned_u64 srq_handle;
};

struct bng_re_srq_resp {
	__u32 srqid;
	__u32 reserved;
	__aligned_u64 comp_mask;
};

struct bng_re_ah_resp {
	__u32 ah_id;
	__u32 comp_mask;
};

struct bng_re_qp_req {
	__aligned_u64 qpsva;
	__aligned_u64 qprva;
	__aligned_u64 qp_handle;
	__aligned_u64 comp_mask;
};

struct bng_re_qp_resp {
	__u32 qpid;
	__u32 rsvd;
	__aligned_u64 comp_mask;
};

struct bng_re_modify_qp_ex_req {
	__aligned_u64 comp_mask;
	__u32 req_buffer_count;
	__u32 rsvd;
};

struct bng_re_modify_qp_ex_resp {
	__aligned_u64 comp_mask;
};

#endif /* __BNG_RE_UVERBS_ABI_H__*/
