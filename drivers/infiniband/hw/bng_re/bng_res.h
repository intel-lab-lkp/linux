/* SPDX-License-Identifier: GPL-2.0 */
// Copyright (c) 2025 Broadcom.

#ifndef __BNG_RES_H__
#define __BNG_RES_H__

#include <linux/bnge/hsi.h>
#include <linux/sizes.h>
#include <linux/idr.h>
#include "bng_roce_hsi.h"
#include "xid_allocator.h"

#define BNG_NQE_MAX_CNT		(128 * 1024)

#define BNG_ROCE_FW_MAX_TIMEOUT	60

#define PTR_CNT_PER_PG		(PAGE_SIZE / sizeof(void *))
#define PTR_MAX_IDX_PER_PG	(PTR_CNT_PER_PG - 1)
#define PTR_PG(x)		(((x) & ~PTR_MAX_IDX_PER_PG) / PTR_CNT_PER_PG)
#define PTR_IDX(x)		((x) & PTR_MAX_IDX_PER_PG)

#define HWQ_CMP(idx, hwq)	((idx) & ((hwq)->max_elements - 1))
#define HWQ_FREE_SLOTS(hwq)	(hwq->max_elements - \
				((HWQ_CMP(hwq->prod, hwq)\
				- HWQ_CMP(hwq->cons, hwq))\
				& (hwq->max_elements - 1)))

#define MAX_PBL_LVL_0_PGS		1
#define MAX_PBL_LVL_1_PGS		512
#define MAX_PBL_LVL_1_PGS_SHIFT		9
#define MAX_PBL_LVL_1_PGS_FOR_LVL_2	256
#define MAX_PBL_LVL_2_PGS		(256 * 512)
#define MAX_PDL_LVL_SHIFT               9

#define BNG_RE_DBR_VALID		(0x1UL << 26)
#define BNG_RE_DBR_EPOCH_SHIFT	24
#define BNG_RE_DBR_TOGGLE_SHIFT	25

#define BNG_MAX_TQM_ALLOC_REQ	48

#define RCFW_DBR_PCI_BAR_REGION		2

#define BNG_RE_FR_PMR		0x80000000
#define BNG_NQ_BUDGET_DEFAULT	8
#define BNG_RE_MAX_QPC_COUNT	(64 * 1024)

/*
 * Extra XIDs beyond max_qp that the QP XID pool may hand out, for the
 * fast-QP metadata entries.  The firmware reports the real count in
 * qpc_limit_info.qp_num_fast_qpmd_entries (observed 524); this is the default
 * OOB uses until the pool is sized from that value.
 */
#define BNG_RE_DEF_FAST_QPMD_ENTRIES	512

struct bng_re_gid {
	u8 data[16];
};

/* Per-slot GID context handed to ib_core in add_gid */
struct bng_re_gid_ctx {
	u32			idx;
	u32			refcnt;
};

struct bng_re_gid_info {
	struct bng_re_gid gid;
	u16 vlan_id;
};

struct bng_re_sgid_tbl {
	u16			active;
	u16			max;    /* number of entries */
	struct bng_re_gid_info	*tbl;   /* array gid entries */
	u16			*hw_id; /* array of hw gid indices */
	struct bng_re_gid_ctx	*ctx;   /* array of per-slot IB contexts */
};

struct bng_re_reg_desc {
	u8		bar_id;
	resource_size_t	bar_base;
	unsigned long	offset;
	void __iomem	*bar_reg;
	size_t		len;
};

struct bng_re_db_info {
	void __iomem		*db;
	void __iomem		*priv_db;
	void			*dbc; /* HDBR registration handle (optional) */
	struct bng_re_hwq	*hwq;
	u32			xid;
	u32			seed;
	u32			max_slot;
	u32                     flags;
	u8			toggle;
	spinlock_t		lock; /* protects concurrent doorbell ring updates */
	struct bng_re_res	*res;
	bool			is_l2;
};

enum bng_re_db_info_flags_mask {
	BNG_RE_FLAG_EPOCH_CONS_SHIFT        = 0x0UL,
	BNG_RE_FLAG_EPOCH_PROD_SHIFT        = 0x1UL,
	BNG_RE_FLAG_EPOCH_CONS_MASK         = 0x1UL,
	BNG_RE_FLAG_EPOCH_PROD_MASK         = 0x2UL,
};

#define BNG_QP_FLAG_EPOCH_CONS_MASK	BNG_RE_FLAG_EPOCH_CONS_MASK

enum bng_re_db_epoch_flag_shift {
	BNG_RE_DB_EPOCH_CONS_SHIFT  = BNG_RE_DBR_EPOCH_SHIFT,
	BNG_RE_DB_EPOCH_PROD_SHIFT  = (BNG_RE_DBR_EPOCH_SHIFT - 1),
};

struct bng_re_drv_modes {
	bool				db_push;
	bool				dbr_pacing;
	u8				roce_mirror;
	u8				dbr_primary_pf;
	bool				st_tag_supported;
	u8                              driver_alloc_xid_supported;
	u8                              init_fw_state_rtr;
	u8                              te_bypass;
};

struct bng_re_chip_ctx {
	u16	chip_num;
	u16	hw_stats_size;
	u64	hwrm_intf_ver;
	u16	hwrm_cmd_max_timeout;
	struct bng_re_drv_modes modes;
	u8	chip_rev;
	u8	chip_metal;
};

struct bng_re_pbl {
	u32		pg_count;
	u32		pg_size;
	void		**pg_arr;
	dma_addr_t	*pg_map_arr;
};

enum bng_re_pbl_lvl {
	BNG_PBL_LVL_0,
	BNG_PBL_LVL_1,
	BNG_PBL_LVL_2,
	BNG_PBL_LVL_MAX
};

enum bng_re_hwq_type {
	BNG_HWQ_TYPE_CTX,
	BNG_HWQ_TYPE_QUEUE,
	BNG_HWQ_TYPE_MR
};

struct bng_re_sg_info {
	u32			npages;
	u32			pgshft;
	u32			pgsize;
	bool			nopte;
	struct ib_umem		*umem;
};

struct bng_re_hwq_attr {
	struct bng_re_res		*res;
	struct bng_re_sg_info		*sginfo;
	enum bng_re_hwq_type		type;
	u32				depth;
	u32				stride;
	u32				aux_stride;
	u32				aux_depth;
};

struct bng_re_hwq {
	/* lock to protect hwq */
	spinlock_t			lock;
	/* The ring itself: everything but the lock, so it can be moved */
	struct_group(ring,
		struct pci_dev			*pdev;
		struct bng_re_pbl		pbl[BNG_PBL_LVL_MAX + 1];
		/* Valid values: 0, 1, 2 */
		enum bng_re_pbl_lvl		level;
		/* PBL entries */
		void				**pbl_ptr;
		/* PBL  dma_addr */
		dma_addr_t			*pbl_dma_ptr;
		u32				max_elements;
		/* Leaf level is backed by pinned user memory */
		bool				is_user;
		u32				depth;
		u16				element_size;
		u32				prod;
		u32				cons;
		/* queue entry per page */
		u32				qe_ppg;
	);
};

struct bng_re_stats {
	dma_addr_t			dma_map;
	void				*dma;
	u32				size;
	u32				fw_id;
};

/* DPI types */
enum bng_re_dpi_type {
	BNG_RE_DPI_TYPE_KERNEL	= 0,
	BNG_RE_DPI_TYPE_UC	= 1,
	BNG_RE_DPI_TYPE_WC	= 2
};

/* DPI structure */
struct bng_re_dpi {
	u32			dpi;
	u32			bit;
	u64			umdbr;
	void __iomem		*dbr;
	enum bng_re_dpi_type	type;
};

/*
 * HW doorbell page size. bnge does not program db_page_size through
 * HWRM_FUNC_CFG, so firmware uses its 4KB default. DPI numbers are in
 * units of this size, independent of the CPU PAGE_SIZE; each DPI handed
 * to user space still owns a full CPU page so mappings never overlap.
 */
#define BNG_RE_DB_PAGE_SIZE	SZ_4K

/* DPI table */
struct bng_re_dpi_tbl {
	void			**app_tbl;
	unsigned long		*tbl;
	u32			max;
	struct bng_re_reg_desc	ucreg; /* Hold entire DB bar. */
	struct bng_re_reg_desc	wcreg;
	void __iomem		*priv_db;
};

/* Reference record structure with MPC support */
struct bng_re_refrec {
	void *handle;
	u32 xid;
	u8 initial_mpc_sent; /* indicates xid has been sent at least 1x to fw */
};

/* Reference table structure */
struct bng_re_reftbl {
	struct bng_re_refrec *rec;
	u32 max;
	spinlock_t lock; /* reftbl lock */
};

/* Collection of reference tables */
struct bng_re_reftbls {
	struct bng_re_reftbl qpref;
};

struct bng_re_res {
	struct pci_dev			*pdev;
	struct bng_re_chip_ctx		*cctx;
	struct bng_re_dev_attr		*dattr;
	struct bng_re_dpi_tbl		dpi_tbl;
	/* Serialize access to DPI table */
	struct mutex			dpi_tbl_lock;
	struct xid_manager		*qp_xids;
	struct xid_manager		*ah_xids;
	struct bng_re_sgid_tbl		sgid_tbl;
	/* PD ids, 0 .. dattr->max_pd - 1 */
	struct ida			pd_ida;
	struct bng_re_reftbls		reftbl;
	struct bng_re_rcfw		*rcfw;
};

struct bng_re_ctx {
	u32				qpc_count;
	u32				mrw_count;
	u32				srqc_count;
	u32				cq_count;
	struct bng_re_stats		stats;
};

struct bng_re_q {
	struct bng_re_hwq		hwq;
	struct bng_re_swq		*swq;
	struct bng_re_db_info		dbinfo;
	struct bng_re_sg_info		sg_info;
	u32				max_wqe;
	u32				max_sw_wqe;
	u16				wqe_size;
	u16				q_full_delta;
	u16				max_sge;
	u32				psn;
	bool				condition;
	bool				single;
	bool				send_phantom;
	u32				phantom_wqe_cnt;
	u32				phantom_cqe_cnt;
	u32				next_cq_cons;
	bool				flushed;
	u32				swq_start;
	u32				swq_last;
};

#define to_bng_re_res(ptr, member)	container_of(ptr, struct bng_re_res, member)

static inline void *bng_re_get_qe(struct bng_re_hwq *hwq,
				  u32 indx, u64 *pg)
{
	u32 pg_num, pg_idx;

	pg_num = (indx / hwq->qe_ppg);
	pg_idx = (indx % hwq->qe_ppg);
	if (pg)
		*pg = (u64)&hwq->pbl_ptr[pg_num];
	return (void *)(hwq->pbl_ptr[pg_num] + hwq->element_size * pg_idx);
}

#define BNG_RE_INIT_DBHDR(xid, type, indx, toggle) \
	(((u64)(((xid) & DBC_DBC_XID_MASK) | DBC_DBC_PATH_ROCE |  \
		(type) | BNG_RE_DBR_VALID) << 32) | (indx) |  \
	 (((u32)(toggle)) << (BNG_RE_DBR_TOGGLE_SHIFT)))

static inline void bng_re_armen_db(struct bng_re_db_info *info, u32 type)
{
	u64 key = 0;
	u8 toggle = 0;

	if (type == DBC_DBC_TYPE_CQ_ARMENA || type == DBC_DBC_TYPE_SRQ_ARMENA)
		toggle = info->toggle;
	/* Index always at 0 */
	key = BNG_RE_INIT_DBHDR(info->xid, type, 0, toggle);
	writeq(key, info->priv_db);
}

static inline void bng_re_ring_db(struct bng_re_db_info *info,
				  u32 type)
{
	u64 key = 0;
	u32 indx;
	u8 toggle = 0;

	if (type == DBC_DBC_TYPE_CQ_ARMALL ||
	    type == DBC_DBC_TYPE_CQ_ARMSE)
		toggle = info->toggle;

	indx = (info->hwq->cons & DBC_DBC_INDEX_MASK) |
	       ((info->flags & BNG_RE_FLAG_EPOCH_CONS_MASK) <<
		 BNG_RE_DB_EPOCH_CONS_SHIFT);

	key =  BNG_RE_INIT_DBHDR(info->xid, type, indx, toggle);

	if (info->is_l2)
		key |= DBC_DBC64_PATH_L2;

	writeq(key, info->db);
}

static inline void bng_re_ring_nq_db(struct bng_re_db_info *info,
				     struct bng_re_chip_ctx *cctx,
				     bool arm)
{
	u32 type;

	type = arm ? DBC_DBC_TYPE_NQ_ARM : DBC_DBC_TYPE_NQ;
	bng_re_ring_db(info, type);
}

static inline void bng_re_srq_arm_db(struct bng_re_db_info *info, u32 th)
{
	u64 key = 0;

	key = BNG_RE_INIT_DBHDR(info->xid, DBC_DBC_TYPE_SRQ_ARM, th, info->toggle);
	writeq(key, info->priv_db);
}

static inline void bng_re_hwq_incr_cons(u32 max_elements, u32 *cons, u32 cnt,
					u32 *dbinfo_flags)
{
	/* move cons and update toggle/epoch if wrap around */
	*cons += cnt;
	if (*cons >= max_elements) {
		*cons %= max_elements;
		*dbinfo_flags ^= 1UL << BNG_RE_FLAG_EPOCH_CONS_SHIFT;
	}
}

static inline void bng_hwq_incr_prod(struct bng_re_db_info *dbinfo,
				     struct bng_re_hwq *hwq, u32 cnt)
{
	/* move prod and update toggle/epoch if wrap around */
	hwq->prod += cnt;
	if (hwq->prod >= hwq->depth) {
		hwq->prod %= hwq->depth;
		dbinfo->flags ^= 1UL << BNG_RE_FLAG_EPOCH_PROD_SHIFT;
	}
}

static inline void bng_ring_prod_db(struct bng_re_db_info *info, u32 type)
{
	u64 key = 0;
	u32 indx;

	indx = (((info->hwq->prod / info->max_slot) & DBC_DBC_INDEX_MASK) |
		((info->flags & BNG_RE_FLAG_EPOCH_PROD_MASK) <<
		 BNG_RE_DB_EPOCH_PROD_SHIFT));

	key = BNG_RE_INIT_DBHDR(info->xid, type, indx, 0);

	if (info->is_l2)
		key |= DBC_DBC64_PATH_L2;

	writeq(key, info->db);
}

static inline bool _is_max_srq_ext_supported(u16 dev_cap_ext_flags_2)
{
	return !!(dev_cap_ext_flags_2 & CREQ_QUERY_FUNC_RESP_SB_MAX_SRQ_EXTENDED);
}

#define ROCE_PG_SIZE_4K		(4 * 1024)
#define ROCE_PG_SIZE_8K		(8 * 1024)
#define ROCE_PG_SIZE_64K	(64 * 1024)
#define ROCE_PG_SIZE_2M		(2 * 1024 * 1024)
#define ROCE_PG_SIZE_8M		(8 * 1024 * 1024)
#define ROCE_PG_SIZE_1G		(1024 * 1024 * 1024)

enum bng_re_hwrm_pg_size {
	BNG_RE_HWRM_PG_SIZE_4K	= 0,
	BNG_RE_HWRM_PG_SIZE_8K	= 1,
	BNG_RE_HWRM_PG_SIZE_64K	= 2,
	BNG_RE_HWRM_PG_SIZE_2M	= 3,
	BNG_RE_HWRM_PG_SIZE_8M	= 4,
	BNG_RE_HWRM_PG_SIZE_1G	= 5,
};

static inline u8 bng_re_base_pg_size(struct bng_re_hwq *hwq)
{
	u8 pg_size = BNG_RE_HWRM_PG_SIZE_4K;
	struct bng_re_pbl *pbl;

	pbl = &hwq->pbl[BNG_PBL_LVL_0];
	switch (pbl->pg_size) {
	case ROCE_PG_SIZE_4K:
		pg_size = BNG_RE_HWRM_PG_SIZE_4K;
		break;
	case ROCE_PG_SIZE_8K:
		pg_size = BNG_RE_HWRM_PG_SIZE_8K;
		break;
	case ROCE_PG_SIZE_64K:
		pg_size = BNG_RE_HWRM_PG_SIZE_64K;
		break;
	case ROCE_PG_SIZE_2M:
		pg_size = BNG_RE_HWRM_PG_SIZE_2M;
		break;
	case ROCE_PG_SIZE_8M:
		pg_size = BNG_RE_HWRM_PG_SIZE_8M;
		break;
	case ROCE_PG_SIZE_1G:
		pg_size = BNG_RE_HWRM_PG_SIZE_1G;
		break;
	default:
		break;
	}

	return pg_size;
}

static inline bool _is_ext_stats_supported(u16 dev_cap_flags)
{
	return dev_cap_flags & CREQ_QUERY_FUNC_RESP_SB_EXT_STATS;
}

static inline int bng_ext_stats_supported(struct bng_re_chip_ctx *ctx, u16 flags)
{
	return _is_ext_stats_supported(flags);
}

static inline bool _is_optimize_modify_qp_supported(u16 dev_cap_ext_flags2)
{
	return dev_cap_ext_flags2 &
	       CREQ_QUERY_FUNC_RESP_SB_OPTIMIZE_MODIFY_QP_SUPPORTED;
}

static inline bool _is_min_rnr_in_rtr_rts_mandatory(u16 dev_cap_ext_flags2)
{
	return !!(dev_cap_ext_flags2 &
		  CREQ_QUERY_FUNC_RESP_SB_MIN_RNR_RTR_RTS_OPT_SUPPORTED);
}

#define GET_REFTBL_INDEX(id, tbl) ((id) % (((tbl)->max) - 1))
static inline u32 map_qp_id_to_reftbl_indx(u32 qid, struct bng_re_reftbl *tbl)
{
	return (qid == 1) ? tbl->max : GET_REFTBL_INDEX(qid, tbl);
}

static inline bool _is_change_udp_src_port_wqe_supported(u16 flags)
{
	return !!(flags &
			CREQ_QUERY_FUNC_RESP_SB_CHANGE_UDP_SRC_PORT_WQE_SUPPORTED);
}

#define BNG_RE_UDP_SP_WQE(a) _is_change_udp_src_port_wqe_supported((a))

void bng_re_free_hwq(struct bng_re_res *res,
		     struct bng_re_hwq *hwq);

int bng_re_alloc_init_hwq(struct bng_re_hwq *hwq,
			  struct bng_re_hwq_attr *hwq_attr);

void bng_re_free_stats_ctx_mem(struct pci_dev *pdev,
			       struct bng_re_stats *stats);

int bng_re_alloc_stats_ctx_mem(struct pci_dev *pdev,
			       struct bng_re_chip_ctx *cctx,
			       struct bng_re_stats *stats);

void bng_res_unmap_db_bar(struct bng_re_res *res);
int bng_res_map_db_bar(struct bng_re_res *res);
void bng_res_free_tbls(struct bng_re_res *res);
int bng_res_alloc_init_tbls(struct bng_re_res *res);
int bng_re_alloc_dpi(struct bng_re_res *res,
		     struct bng_re_dpi *dpi,
		     void *app, enum bng_re_dpi_type type);
int bng_re_dealloc_dpi(struct bng_re_res *res,
		       struct bng_re_dpi *dpi);
bool bng_re_init_fw_state_rtr_enabled(struct bng_re_chip_ctx *chip_ctx);
#endif
