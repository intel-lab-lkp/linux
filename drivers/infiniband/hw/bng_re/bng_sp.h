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

#define BNG_RE_MAX_NQE_ENTRY_SIZE	sizeof(struct nq_base)
#define NQE_MAX_IDX_PER_PG	(NQE_CNT_PER_PG - 1)
#define NQE_CNT_PER_PG		(PAGE_SIZE / BNG_RE_MAX_NQE_ENTRY_SIZE)
#define NQE_PG(x)		(((x) & ~NQE_MAX_IDX_PER_PG) / NQE_CNT_PER_PG)
#define NQE_IDX(x)		((x) & NQE_MAX_IDX_PER_PG)

#define BNG_RE_MAX_SQSZ 0xffffu

#define BNG_VAR_MAX_SLOT_ALIGN		256
#define IRD_LIMIT_TO_IRRQ_SLOTS(x)	(2 * (x) + 2)
#define ORD_LIMIT_TO_ORRQ_SLOTS(x)	((x) + 1)
#define SQ_MAX_NUM_WQES_DEFAULT		16
#define IB_DEFAULT_PKEY_FULL		0xFFFF

#define BNG_RE_IQM_INVALID_IDX                  (0xFFFFFFFFU)
#define BNG_RE_IQM_ROUND_UP_BYTE_SIZE           128

#define BNG_RE_MAX_ORRQE_ENTRY_SIZE           sizeof(struct xrrq_orrq)
#define BNG_RE_MAX_IRRQE_ENTRY_SIZE           sizeof(struct xrrq_irrq)
#define BNG_RE_IQM_IRRQ_OVERFLOW_COMP                                   \
	((1) * (BNG_RE_IQM_ROUND_UP_BYTE_SIZE / BNG_RE_MAX_IRRQE_ENTRY_SIZE))
#define IRRQ_CACHELINE_TO_ENTRIES(x)    ((x) * (BNG_RE_IQM_ROUND_UP_BYTE_SIZE / \
						BNG_RE_MAX_IRRQE_ENTRY_SIZE))
#define ORRQ_CACHELINE_TO_ENTRIES(x)    ((x) * (BNG_RE_IQM_ROUND_UP_BYTE_SIZE / \
						BNG_RE_MAX_ORRQE_ENTRY_SIZE))

struct bng_re_qp;

/* MPC slowpath software bits in sp_qp.flags */
enum {
	BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT = 0,
	BNG_SP_QP_FLAG_MPC_QP_FREE = 1,
	BNG_SP_QP_FLAG_MPC_ALLOW_QP_DESTROY = 2,
};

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
	u32				max_rq_wqes;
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
	u16				dev_cap_ext_flags;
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
	/* Kernel QPs in the error state, linked by sq_flush/rq_flush */
	struct list_head		sqf_head, rqf_head;
	/* Protects sqf_head/rqf_head and the QPs' sq/rq.flushed */
	spinlock_t			flush_lock;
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

struct bng_sp_qp {
	struct bng_sp_pd		*pd;
	struct bng_re_dpi		*dpi;
	struct bng_re_chip_ctx		*cctx;
	u64				qp_handle;
	u32				id;
	u8				is_user;
	u8				type;
	u8				sig_type;
	u8				state;
	u8				cur_qp_state;
	u16				dev_cap_ext_flags2;
	u64				modify_flags;
	unsigned long			flags;
	u32				mtu;
	u8				path_mtu;
	bool				en_sqd_async_notify;
	u16				pkey_index;
	u32				qkey;
	u32				dest_qp_id;
	u8				access;
	u8				timeout;
	u8				retry_cnt;
	u8				rnr_retry;
	u32				min_rnr_timer;
	u32				max_rd_atomic;
	u32				max_dest_rd_atomic;
	u32				dest_qpn;
	u32				roce_stat_ext_xid;
	u8				smac[6];
	u16				vlan_id;
	u16				port_id;
	u16				udp_sport;
	u8				nw_type;
	struct bng_sp_ah		ah;

	struct bng_re_q			sq;
	struct bng_re_q			rq;
	struct bng_sp_srq		*srq;
	struct bng_sp_cq		*scq;
	struct bng_sp_cq		*rcq;
	struct bng_re_hwq		irrq;
	struct bng_re_hwq		orrq;
	int				sq_hdr_buf_size;
	int				rq_hdr_buf_size;
	void				*sq_hdr_buf;
	dma_addr_t			sq_hdr_buf_map;
	void				*rq_hdr_buf;
	dma_addr_t			rq_hdr_buf_map;
	struct list_head		sq_flush;
	struct list_head		rq_flush;
	/* 4-byte scrambled MAC received from FW on RTR transition */
	u32				lag_src_mac;
	u32				msn;
	/* indicates buffers avail for rq; at transition to rtr */
	u32				req_buffer_count;
	u8				rtr_transition_pending;
	u8				dev_cap_ext_flags;
	bool				udcc_exclude;
#define INVALID_VF_IDX 0xFFFFFFFF
	u32				vf_idx;
};

/* SWQ */
struct bng_re_swq {
	u64			wr_id;
	int			next_idx;
	u8			type;
	u8			flags;
	u32			slot_idx;
	u8			slots;
};

static inline u32 bng_re_get_depth(struct bng_re_q *que, bool is_sq)
{
	u32 slots;

	slots = (que->wqe_size * que->max_wqe) / sizeof(struct sq_sge);
	if (is_sq)
		slots = ALIGN(slots, BNG_VAR_MAX_SLOT_ALIGN);
	return slots;
}

static inline u32 bng_re_set_sq_size(struct bng_re_q *que)
{
	return bng_re_get_depth(que, true);
}

static inline u32 bng_re_set_rq_max_slot(u32 wqe_size)
{
	return (wqe_size / sizeof(struct sq_sge));
}

static inline const char  *__to_qp_state_str(u8 state)
{
	switch (state) {
	case CMDQ_MODIFY_QP_NEW_STATE_RESET:
		return "RESET";
	case CMDQ_MODIFY_QP_NEW_STATE_INIT:
		return "INIT";
	case CMDQ_MODIFY_QP_NEW_STATE_RTR:
		return "RTR";
	case CMDQ_MODIFY_QP_NEW_STATE_RTS:
		return "RTS";
	case CMDQ_MODIFY_QP_NEW_STATE_SQD:
		return "SQD";
	case CMDQ_MODIFY_QP_NEW_STATE_SQE:
		return "SQE";
	case CMDQ_MODIFY_QP_NEW_STATE_ERR:
		return "ERR";
	default:
		return "NotSupp";
	}
}

int bng_re_alloc_init_swq(struct bng_re_q *que);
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
int bng_sp_query_qp(struct bng_re_res *res, struct bng_sp_qp *qp);
int bng_sp_query_srq(struct bng_re_res *res, struct bng_sp_srq *srq);
int bng_sp_destroy_srq(struct bng_re_res *res, struct bng_sp_srq *srq);
int bng_re_qext_stat(struct bng_re_rcfw *rcfw, u32 fid,
		     struct bng_re_ext_stat *estat);
int bng_re_get_roce_stats(struct bng_re_rcfw *rcfw, struct bng_roce_stats *stats);
int bng_sp_fill_and_send_mpc_ah_modify(struct bng_re_res *res,
				       struct bng_sp_ah **ahs,
				       int num_ahs, bool for_destroy, bool block);
void bng_re_free_qp_res(struct bng_re_res *res, struct bng_sp_qp *qp);
void bng_re_clean_qp(struct bng_sp_qp *qp);
int bng_sp_fill_and_send_mpc_qp_modify(struct bng_re_res *res,
				       struct bng_re_qp *qp);
void bng_re_add_flush_qp(struct bng_sp_qp *qp);
int bng_sp_mpc_modify_qp(struct bng_re_res *res, struct bng_sp_qp *sp_qp);
#endif
