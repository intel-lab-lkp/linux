/* SPDX-License-Identifier: GPL-2.0 */
// Copyright (c) 2025 Broadcom.

#ifndef __BNG_SP_H__
#define __BNG_SP_H__

#include "bng_fw.h"

#define BNG_VAR_MAX_WQE		4352
#define BNG_VAR_MAX_SGE		13

#define NQE_CMP_VALID(hdr, pass)                        \
	(!!(le32_to_cpu((hdr)->info63_v[0]) & NQ_BASE_V) ==   \
	   !((pass) & BNG_RE_FLAG_EPOCH_CONS_MASK))

struct bng_re_dev_attr {
#define FW_VER_ARR_LEN			4
	u8				fw_ver[FW_VER_ARR_LEN];
#define BNG_RE_NUM_GIDS_SUPPORTED	256
	u16				max_sgid;
	u16				max_mrw;
	u32				max_qp;
#define BNG_RE_MAX_OUT_RD_ATOM		126
	u32				max_qp_rd_atom;
	u32				max_qp_init_rd_atom;
	u32				max_sq_wqes;
	u32				max_qp_sges;
	u32				max_cq;
	u32				max_cq_wqes;
	u32				max_cq_sges;
	u32				max_mr;
	u64				max_mr_size;
	u32				max_pd;
	u32				max_mw;
	u32				max_raw_ethy_qp;
	u32				max_ah;
	u32				max_srq;
	u32				max_srq_wqes;
	u32				max_srq_sges;
	u32				max_pkey;
	u32				max_inline_data;
	u32				l2_db_size;
	u8				tqm_alloc_reqs[BNG_MAX_TQM_ALLOC_REQ];
	bool				is_atomic;
	u16                             dev_cap_flags;
	u16                             dev_cap_flags2;
	u32                             max_dpi;
};

static inline bool bng_re_is_internal_queue_memory(u16 dev_cap_flags)
{
	return dev_cap_flags & CREQ_QUERY_FUNC_RESP_SB_INTERNAL_QUEUE_MEMORY;
}

struct bng_sp_pd {
	u32	id;
};

int bng_re_get_dev_attr(struct bng_re_rcfw *rcfw);

int bng_sp_alloc_sgid_tbl(struct bng_re_sgid_tbl *sgid_tbl, u16 size);

void bng_sp_free_sgid_tbl(struct bng_re_sgid_tbl *sgid_tbl);

void bng_sp_cleanup_sgid_tbl(struct bng_re_sgid_tbl *sgid_tbl);

int bng_sp_add_sgid(struct bng_re_sgid_tbl *sgid_tbl,
		    struct bng_re_gid *gid, const u8 *smac, u16 vlan_id,
		    bool update, u32 *index, bool is_ugid, u32 stats_ctx_id);

int bng_sp_del_sgid(struct bng_re_sgid_tbl *sgid_tbl, u32 index, bool update);

int bng_sp_alloc_pd(struct bng_re_res *res, struct bng_sp_pd *pd);

void bng_sp_dealloc_pd(struct bng_re_res *res, struct bng_sp_pd *pd);

#endif
