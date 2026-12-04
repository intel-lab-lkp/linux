/* SPDX-License-Identifier: GPL-2.0 */
// Copyright (c) 2025 Broadcom.

#ifndef __BNG_SP_H__
#define __BNG_SP_H__

#include <rdma/ib_umem.h>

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

/* Access flags */
#define BNG_RE_ACCESS_LOCAL_WRITE	BIT(0)
#define BNG_RE_ACCESS_REMOTE_READ	BIT(1)
#define BNG_RE_ACCESS_REMOTE_WRITE	BIT(2)
#define BNG_RE_ACCESS_REMOTE_ATOMIC	BIT(3)
#define BNG_RE_ACCESS_MW_BIND		BIT(4)
#define BNG_RE_ACCESS_ZERO_BASED	BIT(5)
#define BNG_RE_ACCESS_ON_DEMAND		BIT(6)

struct bng_re_mrw {
	struct bng_sp_pd		*pd;
	int				type;
	u32				access_flags;
#define BNG_RE_MR_ACCESS_MASK		0xFF
	u32				lkey;
	u32				rkey;
#define BNG_RE_RSVD_LKEY		0xFFFFFFFF
	u64				va;
	u64				total_size;
	u16				flags;
	struct bng_re_hwq		hwq;
};

struct bng_re_frpl {
	int				max_pg_ptrs;
	struct bng_re_hwq		hwq;
};

#define BNG_QUEUE_START_PERIOD	0x01
struct bng_sp_cq {
	struct bng_re_dpi		*dpi;
	struct bng_re_db_info		dbinfo;
	u32				max_wqe;
	u32				id;
	u16				period;
	struct bng_re_hwq		hwq;
	struct bng_re_hwq		resize_hwq;
	u32				cnq_hw_ring_id;
	struct bng_re_nq		*nq;
	struct bng_re_sg_info		sg_info;
	/* Index in nq->cq_xa; 0 once the CQ is untracked */
	u64				cq_handle;
	u8				toggle;
	/* comp_handler() calls in flight, see bng_sp_cq_untrack() */
	atomic_t			nq_users;
};

/* SRQ SP layer structure */
/* The firmware takes a 24-bit SRQ size and limit */
#define BNG_SP_SRQ_SIZE_MAX		0xFFFFFFU
/* The first-WQE offset is passed to firmware in 4K units */
#define BNG_SP_FWO_4K_SHIFT		12

struct bng_sp_srq {
	struct bng_sp_pd		*pd;
	struct bng_re_dpi		*dpi;
	struct bng_re_hwq		hwq;
	struct bng_re_db_info		dbinfo;
	struct bng_re_sg_info		sginfo;
	u32				id;
	u16				wqe_size;
	u32				max_wqe;
	u32				max_sge;
	u32				threshold;
	/* Offset of the ring inside the first pinned page, 4K multiple */
	u32				fwo_offset;
	u16				eventq_hw_ring_id;
};

struct bng_roce_stats {
	u64	to_retransmits;
	u64	seq_err_naks_rcvd;
	u64	max_retry_exceeded;
	u64	rnr_naks_rcvd;
	u64	missing_resp;
	u64	unrecoverable_err;
	u64	bad_resp_err;
	u64	local_qp_op_err;
	u64	local_protection_err;
	u64	mem_mgmt_op_err;
	u64	remote_invalid_req_err;
	u64	remote_access_err;
	u64	remote_op_err;
	u64	dup_req;
	u64	res_exceed_max;
	u64	res_length_mismatch;
	u64	res_exceeds_wqe;
	u64	res_opcode_err;
	u64	res_rx_invalid_rkey;
	u64	res_rx_domain_err;
	u64	res_rx_no_perm;
	u64	res_rx_range_err;
	u64	res_tx_invalid_rkey;
	u64	res_tx_domain_err;
	u64	res_tx_no_perm;
	u64	res_tx_range_err;
	u64	res_irrq_oflow;
	u64	res_unsup_opcode;
	u64	res_unaligned_atomic;
	u64	res_rem_inv_err;
	u64	res_mem_error;
	u64	res_srq_err;
	u64	res_cmp_err;
	u64	res_invalid_dup_rkey;
	u64	res_wqe_format_err;
	u64	res_cq_load_err;
	u64	res_srq_load_err;
	u64	res_tx_pci_err;
	u64	res_rx_pci_err;
	u64	res_oos_drop_count;
	u64	active_qp_count_p0;
	u64	active_qp_count_p1;
	u64	active_qp_count_p2;
	u64	active_qp_count_p3;
};

struct bng_re_ext_stat {
	u64	tx_atomic_req;
	u64	tx_read_req;
	u64	tx_read_res;
	u64	tx_write_req;
	u64	tx_send_req;
	u64	tx_roce_pkts;
	u64	tx_roce_bytes;
	u64	rx_atomic_req;
	u64	rx_read_req;
	u64	rx_read_res;
	u64	rx_write_req;
	u64	rx_send_req;
	u64	rx_roce_pkts;
	u64	rx_roce_bytes;
	u64	rx_roce_good_pkts;
	u64	rx_roce_good_bytes;
	u64	rx_out_of_buffer;
	u64	rx_out_of_sequence;
	u64	tx_cnp;
	u64	rx_cnp;
	u64	rx_ecn_marked;
};

struct bng_re_rstat {
	struct bng_roce_stats	errs;
	struct bng_re_ext_stat	ext_stat;
};

struct bng_re_hw_stats {
	struct bng_re_rstat            rstat;
};

struct bng_sp_ah {
	struct bng_re_gid			dgid;
	struct bng_sp_pd			*pd;
	u32				id;
	u8				sgid_index;
	/* For Query AH if the hw table and SW table are different */
	u8				host_sgid_index;
	u8				traffic_class;
	u32				flow_label;
	u8				hop_limit;
	u8				sl;
	u8				dmac[6];
	u16				vlan_id;
	u8				nw_type;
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

int bng_sp_alloc_mrw(struct bng_re_res *res, struct bng_re_mrw *mrw);
int bng_sp_alloc_fast_reg_page_list(struct bng_re_res *res,
				    struct bng_re_frpl *frpl,
				    int max_pg_ptrs);
void bng_sp_free_fast_reg_page_list(struct bng_re_res *res,
				    struct bng_re_frpl *frpl);
int bng_sp_free_mrw(struct bng_re_res *res, struct bng_re_mrw *mrw);
int bng_sp_reg_mr(struct bng_re_res *res, struct bng_re_mrw *mr,
		  struct ib_umem *umem, u32 num_pbls, u32 buf_pg_size,
		  bool unified_mr);
int bng_sp_create_cq(struct bng_re_res *res, struct bng_sp_cq *cq);
void bng_sp_resize_cq_complete(struct bng_sp_cq *cq,
			       struct bng_re_hwq *old_hwq);
int bng_sp_resize_cq(struct bng_re_res *res, struct bng_sp_cq *cq,
		     int new_cqes);
void bng_sp_cq_untrack(struct bng_sp_cq *cq);
int bng_sp_destroy_cq(struct bng_re_res *res, struct bng_sp_cq *cq);

int bng_sp_create_srq(struct bng_re_res *res, struct bng_sp_srq *srq);
int bng_sp_query_srq(struct bng_re_res *res, struct bng_sp_srq *srq);
int bng_sp_destroy_srq(struct bng_re_res *res, struct bng_sp_srq *srq);
int bng_re_qext_stat(struct bng_re_rcfw *rcfw, u32 fid,
		     struct bng_re_ext_stat *estat);
int bng_re_get_roce_stats(struct bng_re_rcfw *rcfw, struct bng_roce_stats *stats);
int bng_sp_fill_and_send_mpc_ah_modify(struct bng_re_res *res,
				       struct bng_sp_ah **ahs,
				       int num_ahs, bool for_destroy, bool block);

#endif
