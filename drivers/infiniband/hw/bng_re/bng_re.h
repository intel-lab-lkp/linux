/* SPDX-License-Identifier: GPL-2.0 */
// Copyright (c) 2025 Broadcom.

#ifndef __BNG_RE_H__
#define __BNG_RE_H__

#include "bnge.h"
#include "bnge_auxr.h"
#include "bng_res.h"
#include "bng_fw.h"
#include "bng_sp.h"
#include "bng_hw_counters.h"
#include <linux/wait_bit.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <rdma/ib_verbs.h>

#define BNG_RE_XID_AVOID_REUSE		false

#define BNG_RE_ADEV_NAME		"bng_en"

#define BNG_RE_DESC	"Broadcom 800G RoCE Driver"

#define	rdev_to_dev(rdev)	((rdev) ? (&(rdev)->ibdev.dev) : NULL)

/* 2 reserved vectors (AEQ, MPC) + at least 1 fast-path NQ completion vector */
#define BNG_RE_MIN_MSIX		3
#define BNG_RE_MAX_MSIX		BNGE_MAX_ROCE_MSIX

#define BNG_RE_PAGE_SHIFT_1G	(30)
#define BNG_RE_MAX_MR_SIZE_LOW	BIT_ULL(BNG_RE_PAGE_SHIFT_1G)
#define BNG_RE_MAX_MR_SIZE_HIGH	BIT_ULL(39)
#define BNG_RE_MAX_MR_SIZE		BNG_RE_MAX_MR_SIZE_HIGH

#define BNG_RE_DEFAULT_ACK_DELAY	16
#define BNG_RE_PAGE_SIZE_SUPPORTED	0x7FFFF000 /* 4kb - 1G */

#define BNG_RE_CREQ_NQ_IDX	0

#define BNGE_INVALID_STATS_CTX_ID	-1

/* poll interval while polling for mpc roce creq response */
#define BNG_MPC_MIN_USLEEP_POLL (5)
#define BNG_MPC_MAX_USLEEP_POLL (15)
#define BNG_MPC_MAX_MESSAGES_PER_POLL  (32)

/* limit how long we wait for mpc to drain during uninit */
#define CHECK_MPC_PENDING_MAX_SECS (40)

enum {
	BNG_RE_AEQ_IDX = 0,
	BNG_RE_MPC_IRQ_IDX,
	BNG_RE_MAX_RSVD_IRQ,
};

/* MPC VF buffer specific information */
#define BNG_MPC_MAX_REQ_SIZE		512
#define BNG_MPC_MAX_NUM_REQ		1024
#define BNG_MPC_MAX_VF_CMD_FWD_PAGES	1
#define BNG_MPC_VF_BUF_PAGE_SLOTS	4

/* RoCE MPC diagnostics and knobs (mirrors bnge for compatibility) */
#define BNG_RE_MPC_MAX_LATENCY_SEC_SLAB_INDEX	201
#define BNG_RE_MPC_MAX_LATENCY_MSEC_SLAB_INDEX	3000
#define BNG_RE_MPC_MAX_STAT_INDEX		0x3FFFF

#define ROCE_MPC_MAX_STAT_INDEX			BNG_RE_MPC_MAX_STAT_INDEX
#define ROCE_MPC_MAX_LATENCY_SEC_SLAB_INDEX	BNG_RE_MPC_MAX_LATENCY_SEC_SLAB_INDEX
#define ROCE_MPC_MAX_LATENCY_MSEC_SLAB_INDEX	BNG_RE_MPC_MAX_LATENCY_MSEC_SLAB_INDEX

struct bng_re_mpc_poll_info {
	u64 bm_last_poll_work_poll_jiffies_start;
	u64 bm_last_poll_work_poll_jiffies_end;
	u64 bm_max_poll_work_poll_jiffies;
	u32 bm_current_cons_indx;
	u64 bm_start_time_on_current_cons_indx;
	u64 bm_curr_time_on_current_cons_indx;
};

struct bng_re_mpc_diag_counters {
	atomic_t bm_mpc_verb_try;
	atomic_t bm_mpc_sent_try;
	atomic_t bm_mpc_sent_started_ok;
	atomic_t bm_mpc_sent_started_ebusy;
	atomic_t bm_mpc_sent_started_misc_err;
	atomic_t bm_mpc_sent_response_ok;
	atomic_t bm_mpc_sent_response_err;
	atomic_t bm_mpc_fatal_ebusy;
	atomic_t bm_mpc_sent_timeout;
	atomic_t bm_mpc_misc_err;
	atomic_t bm_mpc_consecutive_sent_err;
	atomic_t bm_mpc_stalled_err;
};

struct bng_re_mpc_tune_params {
	u32 short_timeout;
	u32 long_timeout;
	u16 max_retries;
	u16 retry_sleep;
};

struct bng_re_mpc_roce_stats_info {
	bool bms_stats_enabled;
	u32 bms_qp_modify_stats_id;
	u32 bms_ah_modify_stats_id;
	u32 bms_other_stats_id;
	u64 *bms_qp_modify_stats;
	u64 *bms_ah_modify_stats;
	u64 *bms_other_stats;
	u32 *bms_lat_slab_sec;
	u32 *bms_lat_slab_msec;
};

struct bng_re_mpc_roce_creq_info {
	u32			 bm_lr_index;
	u16			 bm_nq_ring_id;
	u32			 bm_stat_index;
	struct bng_re_db_info tx_db_info;
	struct bng_re_db_info cq_db_info;
	struct rdma_user_mmap_entry      *tx_hdbr_mmap;
	struct rdma_user_mmap_entry      *cq_hdbr_mmap;

	/* Transmit and completion rings (roce-style HWQ) */
	struct bng_re_hwq		tx_hwq;
	struct bng_re_hwq		cq_hwq;
	u32				tx_ring_id;
	u16				cq_ring_id;

	/* SW ring for tx: maps prod index to (handle, inline_bds, last_cons) */
	struct {
		unsigned long handle;
		u8 inline_bds;
		unsigned long last_cons;   /* BNG_RE_MPC_INV_HDL when completion received */
	} *tx_sw_ring;
	u32				tx_prod;
	u32				tx_cons;
	u16				tx_napi_idx;	/* for opaque */
	u32				tx_ring_mask;	/* tx_hwq.max_elements - 1 */
	u32				cq_ring_mask;	/* cq_hwq.max_elements - 1 */
	u32				cq_cp_bit;	/* for CMP valid toggle */

	/* lock access to the transmit ring */
	spinlock_t			tx_lock;
	/* lock access to the mpc context */
	spinlock_t			mpc_ctx_lock;
	/* lock access to receive buffer processing */
	spinlock_t			bm_lock;

	/* Diagnostics and poll info (from bnge) */
	/*
	 * Poll timing info.  Nothing updates or reads the timing fields yet;
	 * same as the OOB driver.
	 */
	struct bng_re_mpc_poll_info	*bm_poll_info;
	struct bng_re_mpc_diag_counters	*bm_diag_counters;
	struct bng_re_mpc_tune_params	*mpc_tune_params;
	struct bng_re_mpc_roce_stats_info *bm_stats_info;

	/* Pending/context tracking (from bnge mpc_roce_info) */
	atomic_t			pending;
	atomic_t			max_pending;
	u32				avail_buffer;
	u32				min_avail_buffer;
	bool				bm_mpc_stall;
	u8				bm_mpc_uninstall_pending;
};

struct bng_mpc_stats {
	u32	num_irq_started;
	u32	num_irq_stopped;
	u64	num_tasklet_resched;
	u64	num_nq_rearm;
	u64	num_irq_received;
	u64	num_cq_pending;
};

struct bng_mpc_db {
	struct bng_re_reg_desc	reg;
	void __iomem			*db;
	struct bng_re_db_info	dbinfo;
};

enum bng_re_mmap_flag {
	BNG_RE_MMAP_UC_DB,
};

static inline char *bng_re_mmap_str(enum bng_re_mmap_flag mmap_flag)
{
	switch (mmap_flag) {
	case BNG_RE_MMAP_UC_DB:
		return "BNG_RE_MMAP_UC_DB";
	default:
		return "Unknown";
	}
}

/* NQ specific structures  */
struct bng_re_nq_db {
	struct bng_re_reg_desc	reg;
	struct bng_re_db_info	dbinfo;
};

struct bng_mpc_ctx {
	struct bng_re_dev		*rdev;
	struct bng_re_hwq		hwq;
	struct bng_re_nq_db		nq_db;
	struct bng_mpc_stats	stats;
	struct tasklet_struct		mpc_tasklet;
	char				*irq_name;
	int				msix_vec;
	u16				ring_id;
	bool				requested; /*irq handler installed */
	bool				cq_pending;
};

struct bng_re_nq {
	struct pci_dev			*pdev;
	struct bng_re_res		*res;
	char				*name;
	struct bng_re_hwq		hwq;
	struct bng_re_nq_db		nq_db;
	u16				ring_id;
	int				msix_vec;
	cpumask_t			mask;
	/* Services the NQ in softirq context, on system_bh_wq */
	struct work_struct		nq_work;
	bool				requested;
	int				budget;
	u32				load;
	/* CQ notification handle -> struct bng_sp_cq */
	struct xarray			cq_xa;
	u32				cq_xa_next;
};

struct bng_re_nq_record {
	struct bnge_msix_info	msix_entries[BNG_RE_MAX_MSIX];
	struct bng_re_nq	nq[BNG_RE_MAX_MSIX];
	int			num_msix;
	/* serialize NQ access */
	struct mutex		load_lock;
};

struct bng_re_en_dev_info {
	struct bng_re_dev *rdev;
	struct bnge_auxr_dev *auxr_dev;
};

struct bng_re_ring_attr {
	dma_addr_t	*dma_arr;
	int		pages;
	int		type;
	u32		depth;
	u32		lrid; /* Logical ring id */
	u8		mode;
};

/* QP context split reported by the firmware backing-store QCAPS (host order) */
struct bng_re_qpc_limit_info {
	u32	qp_num_l2_entries;
	u32	qp_num_qp1_entries;
	u32	qp_num_fast_qpmd_entries;
};

struct bng_re_gsi_context {
	struct	bng_re_qp *gsi_qp;
	u8	gsi_qp_mode;
};

struct bng_re_dscp2pri {
	u8 dscp;
	u8 mask;
	u8 pri;
};

struct bng_re_tc_rec {
	u8 cos_id_roce;
	u8 tc_roce;
	u8 cos_id_cnp;
	u8 tc_cnp;
	u8 tc_def;
	u8 cos_id_def;
	u8 max_tc;
	u8 roce_prio;
	u8 cnp_prio;
	u8 roce_dscp;
	u8 cnp_dscp;
	u8 prio_valid;
	u8 dscp_valid;
	bool ecn_enabled;
	bool serv_type_enabled;
	u64 cnp_dscp_bv;
	u64 roce_dscp_bv;
};

struct bng_re_dev {
	struct ib_device		ibdev;
	unsigned long			flags;
#define BNG_RE_FLAG_NETDEV_REGISTERED		0
#define BNG_RE_FLAG_RCFW_CHANNEL_EN		1
#define BNG_RE_FLAG_TBLS_ALLOC_INITED		2
#define BNG_RE_FLAG_ISSUE_ROCE_STATS		29
#define BNG_RE_FLAG_MPC_FW_CHANNEL_EN		31
#define BNG_RE_FLAG_MPC_FW_THREAD_EN		32
#define BNG_RE_FLAG_MPC_DB_PAGE_EN		34
/*
 * Set by the device error handling added in later patches; it is checked here
 * so MPC commands fail fast on a detached device instead of waiting out the
 * full timeout.
 */
#define BNG_RE_FLAG_ERR_DEVICE_DETACHED		36

#define BNG_RE_STEERING_TO_HOST			0
	struct net_device		*netdev;
	struct auxiliary_device         *adev;
	struct bnge_auxr_dev		*aux_dev;
	struct bng_re_chip_ctx		*chip_ctx;
	int				fn_id;
	struct bng_re_res		bng_res;
	struct bng_re_rcfw		rcfw;
	struct bng_re_nq_record		*nqr;
	/* Device Resources */
	struct bng_re_dev_attr		*dev_attr;
	struct dentry			*dbg_root;
	struct bng_re_stats		stats_ctx;
	struct bng_re_mpc_roce_creq_info mpc_roce_creq;
	struct bng_mpc_ctx	*mpc;
	struct bng_re_qpc_limit_info	qpc_limit_info;
	struct bng_re_dpi		dpi_privileged;
	struct bng_re_hw_stats		stats;
	struct workqueue_struct		*dest_ah_wq;
	struct bng_re_gsi_context	gsi_ctx;
	struct mutex				qp_lock;	/* protect qp list */
	struct list_head			qp_list;
	u8					d2p_count;
	struct bng_re_dscp2pri			*d2p;
	u8					p2cos[IEEE_8021QAZ_MAX_TCS];
	u8					lossless_q_count;
	u8					*lossless_qid;
	union ib_gid				ugid;
	u32					min_tx_depth;
	struct bng_re_tc_rec			tc_rec[2];
};

#define to_bng_re_dev(ptr, member)	\
	container_of((ptr), struct bng_re_dev, member)

int bng_re_net_ring_alloc(struct bng_re_dev *rdev,
			  struct bng_re_ring_attr *ring_attr,
			  u16 *fw_ring_id);
int bng_re_net_ring_free(struct bng_re_dev *rdev,
			 u32 fw_ring_id, int type);

#endif
