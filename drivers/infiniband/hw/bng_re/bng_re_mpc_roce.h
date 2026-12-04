/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2025 Broadcom. */

#ifndef __BNG_RE_MPC_ROCE_H__
#define __BNG_RE_MPC_ROCE_H__

#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/refcount.h>

#include "bng_roce_hsi.h"
#include "bng_re.h"
#include "bng_res.h"

#define BNG_RE_MPC_ROCE_TMO_MSECS_SHORT	8000  /* for nonblocking context */
#define BNG_RE_MPC_ROCE_TMO_MSECS_LONG	40000  /* for normal context */
#define BNG_RE_MPC_ROCE_RETRY_SLEEP	200  /* ms */
#define BNG_RE_MPC_ROCE_MAX_RETRIES	32
#define BNG_RE_MPC_ROCE_ERR_THRESHOLD     10

/* bng_re_mpc_poll_info, bng_re_mpc_diag_counters, bng_re_mpc_tune_params,
 * bng_re_mpc_roce_stats_info are defined in bng_re.h — include that instead.
 */
#define MPC_ROCE_COMPL_MAX_SIZE 32

/*
 * Single work item for all PF→VF forwarded MPC completions.
 * bng_re_mpc_process_vf_completion() dispatches on req_subtype internally,
 * so no per-operation struct is needed.
 */
struct bng_re_vf_pfvf_cmpl_work {
	struct work_struct work;
	struct bng_re_dev *rdev;
	u8  roce_cmp[MPC_ROCE_COMPL_MAX_SIZE];
};

struct bng_re_cmpl_entry {
	void *cmpl;
	u32 len;
};

struct bng_re_mpc_cmp {
	__le32 mpc_cmp_client_subtype_type;
	#define MPC_CMP_TYPE					(0x3f << 0)
	 #define MPC_CMP_TYPE_MID_PATH_SHORT			 0x1e
	 #define MPC_CMP_TYPE_MID_PATH_LONG			 0x1f
	#define MPC_CMP_SUBTYPE					0xf00
	#define MPC_CMP_SUBTYPE_SFT				 8
	 #define MPC_CMP_SUBTYPE_SOLICITED			 (0x0 << 8)
	 #define MPC_CMP_SUBTYPE_ERR				 (0x1 << 8)
	 #define MPC_CMP_SUBTYPE_RESYNC				 (0x2 << 8)
	#define MPC_CMP_CLIENT					(0xf << 12)
	 #define MPC_CMP_CLIENT_SFT				 12
	 #define MPC_CMP_CLIENT_TCE				 (0x0 << 12)
	 #define MPC_CMP_CLIENT_RCE				 (0x1 << 12)
	 #define MPC_CMP_CLIENT_TE_CFA				 (0x2 << 12)
	 #define MPC_CMP_CLIENT_RE_CFA				 (0x3 << 12)
	 #define MPC_CMP_CLIENT_PRIMATE				 (0x4 << 12)
	u32 mpc_cmp_opaque;
	__le32 mpc_cmp_v;
	#define MPC_CMP_V					BIT(0)
	__le32 mpc_cmp_filler;
};

struct bng_re_roce_cmd_ctx {
	struct completion cmp;
	u8		  roce_cmp[MPC_ROCE_COMPL_MAX_SIZE];
	bool	 poll_cmp;
	bool     cmpl_available;
	/*
	 * Shared ownership between bng_re_roce_mpc_xmit (always holds 1 ref)
	 * and bng_re_mpc_roce_service_creq (acquires +1 while processing a
	 * completion for this ctx).  Whoever decrements to zero frees the
	 * object.  This prevents the use-after-free where a late completion
	 * writes into a ctx that xmit has already freed on a timeout/error
	 * path.
	 */
	refcount_t refcnt;
};

/* Same message types as bnge */
#define BNG_RE_MPC_TX_RING_SIZE	512
#define BNG_RE_MPC_CQ_RING_SIZE	(BNG_RE_MPC_TX_RING_SIZE * 4)
#define BNG_RE_MPC_TX_STRIDE	16	/* sizeof(struct tx_bd) */
#define BNG_RE_MPC_CQ_STRIDE	16	/* sizeof(struct tx_cmp) */
#define BNG_RE_MPC_INV_HDL	(-1UL)

#define MAX_ADV_ITERATIONS      (1000)

/*
 * TX opaque values mirror the definitions in the bnge driver's bnge_txrx.h,
 * which bng_re does not include.  TX_BD_TYPE_MPC_TX_BD is the MPC TX BD type
 * and is not defined by bnge.
 */
#define TX_OPAQUE_IDX_MASK	0x0000ffff
#define TX_OPAQUE_BDS_SHIFT	16
#define TX_OPAQUE_RING_SHIFT	24
#define TX_BD_TYPE_MPC_TX_BD	(0x08 << 0)

#define BNG_RE_MPC_SET_TX_OPAQUE(tx_napi_idx, idx, bds, tx_ring_mask) \
	(((tx_napi_idx) << TX_OPAQUE_RING_SHIFT) | \
	 ((bds) << TX_OPAQUE_BDS_SHIFT) | ((idx) & (tx_ring_mask)))

#define BNG_RE_MPC_TX_OPAQUE_IDX(opq)	((opq) & TX_OPAQUE_IDX_MASK)

static inline void bng_re_roce_mpc_set_stall(struct bng_re_dev *rdev)
{
	dev_warn(rdev_to_dev(rdev), "%s: MPC ch marked stalled\n", __func__);
	rdev->mpc_roce_creq.bm_mpc_stall = true;
}

int bng_re_mpc_roce_alloc_init(struct bng_re_dev *rdev);

void bng_re_mpc_roce_deinit_free(struct bng_re_dev *rdev);

int bng_re_mpc_roce_service_creq(struct bng_re_dev *rdev, int budget);

int bng_re_mpc_roce_service_cne(struct bng_re_dev *rdev, void *nq_cmp, int budget);

int bng_re_mpc_roce_diag_counters_debugfs_show(struct bng_re_dev *rdev,
					       struct seq_file *s);
int bng_re_mpc_roce_perf_debugfs_show(struct bng_re_dev *rdev,
				      struct seq_file *s, u8 level);
void bng_re_mpc_roce_perf_debugfs_clear(struct bng_re_dev *rdev);

void bng_re_mpc_roce_diag_counters_clear(struct bng_re_dev *rdev);

int bng_re_mpc_rings_alloc(struct bng_re_dev *rdev);
void bng_re_mpc_rings_free(struct bng_re_dev *rdev);

int bng_re_mpc_roce_alloc_stats(struct bng_re_dev *rdev);
void bng_re_mpc_roce_free_stats(struct bng_re_dev *rdev);

void bng_re_mpc_roce_add_perf_stats(struct bng_re_dev *rdev,
				    u8 req_type,
				    u8 req_subtype,
				    u32 latency_msec);

void bng_re_mpc_handle_event_cmpl(struct bng_re_dev *rdev,
				  void *cmpl, u32 cmpl_len);

u32 bng_re_snapdump_mpc_stats(struct bng_re_dev *rdev, void *buf, u32 buf_len);
void bng_re_roce_mpc_cmp(struct bng_re_dev *rdev, unsigned long handle,
			 struct bng_re_cmpl_entry *cmpl);
int bng_re_roce_mpc_xmit(struct bng_re_dev *rdev, void *cmd, uint cmd_len,
			 void *cmpl, uint cmpl_len, bool poll_cmp);

int bng_alloc_init_mpc(struct bng_re_dev *rdev);
int bng_deinit_mpc(struct bng_re_dev *rdev);
void bng_mpc_stop_irq(struct bng_mpc_ctx *mpc, bool kill);

int bng_re_alloc_mpc_doorbells(struct bng_re_dev *rdev);
void bng_re_unalloc_mpc_doorbells(struct bng_re_dev *rdev);
void bng_re_check_mpc_pending_empty(struct bng_re_dev *rdev);

#endif
