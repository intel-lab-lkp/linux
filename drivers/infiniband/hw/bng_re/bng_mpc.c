// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.

#include <linux/interrupt.h>
#include <linux/spinlock.h>
#include <linux/dma-mapping.h>
#include <linux/sched.h>
#include <linux/pci.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/module.h>

#include "bng_roce_hsi.h"
#include "bng_tlv.h"
#include "bng_res.h"
#include "bng_sp.h"
#include "bng_re.h"
#include "bng_re_mpc_roce.h"
#include "bng_fw.h"

struct rdma_user_mmap_entry;

#ifndef DBC_GROUP_SQ
#define DBC_GROUP_SQ	0
#define DBC_GROUP_CQ	3
#endif

static irqreturn_t bng_mpc_irq(int irq, void *dev_instance)
{
	struct bng_mpc_ctx *mpc = dev_instance;

	tasklet_schedule(&mpc->mpc_tasklet);
	/*
	 * Only this handler writes the counter and one vector's handler does
	 * not run concurrently with itself; the debugfs reader may see a
	 * slightly stale value, which is fine for a statistic.
	 */
	dev_dbg(rdev_to_dev(mpc->rdev), "%s: MPC IRQ Received (0x%llx)\n",
		__func__, mpc->stats.num_irq_received);
	mpc->stats.num_irq_received++;

	return IRQ_HANDLED;
}

static void bng_service_mpc(struct tasklet_struct *t)
{
	struct bng_mpc_ctx *mpc = from_tasklet(mpc, t, mpc_tasklet);

	struct bng_re_res *res = &mpc->rdev->bng_res;
	struct bng_re_hwq *nq_hwq = &mpc->hwq;
	struct bng_re_dev *rdev = mpc->rdev;
	int budget = 16; /*mpc->budget;*/
	u32 has_more_nq = 1;
	struct nq_base *nqe;
	u32 type;

	/*Process pending MPC completions before servicing NQ*/
	if (mpc->cq_pending) {
		mpc->cq_pending = bng_re_mpc_roce_service_cne(rdev, NULL,
							      BNG_MPC_MAX_MESSAGES_PER_POLL);
		if (mpc->cq_pending) {
			mpc->stats.num_cq_pending++;
			mpc->stats.num_tasklet_resched++;
			tasklet_schedule(&mpc->mpc_tasklet);
			dev_dbg(rdev_to_dev(mpc->rdev),
				"%s:%d MPC IRQ Rescheduled due to CQ pending\n",
				__func__, __LINE__);
			return;
		}
	}

	spin_lock_bh(&nq_hwq->lock);
	do {
		nqe = bng_re_get_qe(nq_hwq, nq_hwq->cons, NULL);
		if (!NQE_CMP_VALID(nqe, mpc->nq_db.dbinfo.flags)) {
			has_more_nq = 0;
			break;
		}
		/* The valid test of the entry must be done first before
		 * reading any further.
		 */
		dma_rmb();
		type = le16_to_cpu(nqe->info10_type) & NQ_BASE_TYPE_MASK;
		switch (type) {
		case NQ_CN_TYPE_CQ_NOTIFICATION:
		mpc->cq_pending =
			bng_re_mpc_roce_service_cne(rdev, nqe,
						    BNG_MPC_MAX_MESSAGES_PER_POLL);
			if (mpc->cq_pending)
				mpc->stats.num_cq_pending++;

			break;
		default:
			dev_err(rdev_to_dev(mpc->rdev), "%s: Unsupported NQ type(0x%x)\n",
				__func__, type);
		}
		bng_re_hwq_incr_cons(nq_hwq->max_elements, &nq_hwq->cons,
				     1, &mpc->nq_db.dbinfo.flags);
		dev_dbg(rdev_to_dev(mpc->rdev),
			"%s: MPC IRQ NQ Processed Cons(0x%x) flag(0x%x) type(0x%x) max(0x%x)\n",
			__func__, nq_hwq->cons, mpc->nq_db.dbinfo.flags,
			type, nq_hwq->max_elements);
	} while ((budget--) && (!mpc->cq_pending));

	if (mpc->cq_pending) {
		/* Update the consumer index only and dont enable arm */
		bng_re_ring_nq_db(&mpc->nq_db.dbinfo, res->cctx, false);
		mpc->stats.num_tasklet_resched++;
		tasklet_schedule(&mpc->mpc_tasklet);
		dev_dbg(rdev_to_dev(mpc->rdev),
			"%s:%d MPC IRQ NQ Rescheduled due to CQ pending\n",
			__func__, __LINE__);
	} else {
		if (!has_more_nq) {
			/*
			 * bng_mpc_stop_irq() clears requested under hwq.lock
			 * after disarming the NQ; do not re-arm behind it.
			 */
			if (mpc->requested) {
				mpc->stats.num_nq_rearm++;
				bng_re_ring_nq_db(&mpc->nq_db.dbinfo,
						  res->cctx, true);
				dev_dbg(rdev_to_dev(mpc->rdev),
					"%s: MPC IRQ NQ Armed flag(0x%x)\n",
					__func__, mpc->nq_db.dbinfo.flags);
			}
		} else if (mpc->requested) {
			/* Update the consumer index only and dont enable arm */
			bng_re_ring_nq_db(&mpc->nq_db.dbinfo, res->cctx, false);
			mpc->stats.num_tasklet_resched++;
			tasklet_schedule(&mpc->mpc_tasklet);
			dev_dbg(rdev_to_dev(mpc->rdev),
				"%s: MPC IRQ NQ Rescheduled due to NQ pending\n",
				__func__);
		}
	}
	spin_unlock_bh(&nq_hwq->lock);
}

static int bng_mpc_start_irq(struct bng_mpc_ctx *mpc, int msix_vector,
			     bool need_init)
{
	struct bng_re_res *res;
	int rc;

	res = &mpc->rdev->bng_res;

	if (mpc->requested) {
		dev_info(rdev_to_dev(mpc->rdev), "%s: MPC IRQ - Already Started\n", __func__);
		return 0;
	}
	mpc->msix_vec = msix_vector;
	if (need_init)
		tasklet_setup(&mpc->mpc_tasklet,
			      bng_service_mpc);
	else
		tasklet_enable(&mpc->mpc_tasklet);

	mpc->irq_name = kasprintf(GFP_KERNEL, "bng_re-mpc@pci:%s",
				  pci_name(res->pdev));
	if (!mpc->irq_name) {
		dev_err(rdev_to_dev(mpc->rdev), "%s: Failed to alloc irq_name\n", __func__);
		return -ENOMEM;
	}
	rc = request_irq(mpc->msix_vec, bng_mpc_irq, 0,
			 mpc->irq_name, mpc);
	if (rc) {
		kfree(mpc->irq_name);
		mpc->irq_name = NULL;
		tasklet_disable(&mpc->mpc_tasklet);
		dev_err(rdev_to_dev(mpc->rdev), "%s: request_irq failed rc(0x%x)\n", __func__, rc);
		return rc;
	}
	mpc->requested = true;
	/*
	 * hwq.cons/nq_db.dbinfo.flags are also updated by the tasklet under
	 * hwq.lock; take the same lock here so the doorbell is formatted
	 * from a consistent (cons, epoch) pair instead of a possibly torn
	 * read if an IRQ fires and schedules the tasklet concurrently.
	 */
	spin_lock_bh(&mpc->hwq.lock);
	bng_re_ring_nq_db(&mpc->nq_db.dbinfo, res->cctx, true);
	spin_unlock_bh(&mpc->hwq.lock);

	mpc->stats.num_irq_started++;

	return 0;
}

void bng_mpc_stop_irq(struct bng_mpc_ctx *mpc, bool kill)
{
	struct bng_re_res *res;

	dev_dbg(rdev_to_dev(mpc->rdev), "%s: Start(%d)\n",
		__func__, mpc->requested);

	if (!mpc->requested)
		return;

	res = &mpc->rdev->bng_res;
	/* Mask h/w interrupt; take hwq.lock so this doesn't race the
	 * tasklet's read/update of hwq.cons/nq_db.dbinfo.flags.  Clear
	 * requested under the same lock so the tasklet cannot re-arm the
	 * NQ after it has been disarmed here.
	 */
	spin_lock_bh(&mpc->hwq.lock);
	mpc->requested = false;
	bng_re_ring_nq_db(&mpc->nq_db.dbinfo, res->cctx, false);
	spin_unlock_bh(&mpc->hwq.lock);
	/* Sync with last running IRQ handler */
	synchronize_irq(mpc->msix_vec);
	irq_set_affinity_hint(mpc->msix_vec, NULL);
	free_irq(mpc->msix_vec, mpc);
	kfree(mpc->irq_name);
	mpc->irq_name = NULL;

	/* Cleanup Tasklet */
	if (kill)
		tasklet_kill(&mpc->mpc_tasklet);
	else
		tasklet_disable(&mpc->mpc_tasklet);
}

static void bng_map_mpc_nq_db(struct bng_mpc_ctx *mpc,  u32 reg_offt)
{
	struct bng_re_reg_desc *dbreg;
	struct bng_re_nq_db *nq_db;
	struct bng_re_res *res;

	nq_db = &mpc->nq_db;
	res = &mpc->rdev->bng_res;
	dbreg = &res->dpi_tbl.ucreg;

	nq_db->reg.bar_id = dbreg->bar_id;
	nq_db->reg.bar_base = dbreg->bar_base;
	nq_db->reg.bar_reg = dbreg->bar_reg + reg_offt;
	nq_db->reg.len = sizeof(u64);

	nq_db->dbinfo.db = nq_db->reg.bar_reg;
	nq_db->dbinfo.hwq = &mpc->hwq;
	nq_db->dbinfo.xid = mpc->ring_id;
	nq_db->dbinfo.seed = mpc->ring_id;
	nq_db->dbinfo.flags = 0;
	spin_lock_init(&nq_db->dbinfo.lock);
	nq_db->dbinfo.res =  &mpc->rdev->bng_res;
}

static int bng_alloc_mpc_nq_mem(struct bng_mpc_ctx *mpc)
{
	struct bng_re_hwq_attr hwq_attr = {};
	struct bng_re_sg_info sginfo = {};

	if (!mpc->hwq.max_elements ||
	    mpc->hwq.max_elements > BNG_NQE_MAX_CNT)
		mpc->hwq.max_elements = BNG_NQE_MAX_CNT;

	sginfo.pgsize = PAGE_SIZE;
	sginfo.pgshft = PAGE_SHIFT;
	hwq_attr.res = &mpc->rdev->bng_res;
	hwq_attr.sginfo = &sginfo;
	hwq_attr.depth = mpc->hwq.max_elements;
	hwq_attr.stride = sizeof(struct nq_base);
	hwq_attr.type = BNG_HWQ_TYPE_QUEUE;
	if (bng_re_alloc_init_hwq(&mpc->hwq, &hwq_attr)) {
		dev_err(&mpc->rdev->bng_res.pdev->dev, "QP: MPC NQ allocation failed");
		return -ENOMEM;
	}
	return 0;
}

static void bng_free_mpc_nq_mem(struct bng_mpc_ctx *mpc)
{
	if (mpc->hwq.max_elements) {
		bng_re_free_hwq(&mpc->rdev->bng_res, &mpc->hwq);
		mpc->hwq.max_elements = 0;
	}
}

static int bng_setup_mpc_nq(struct bng_mpc_ctx *mpc)
{
	struct bng_re_dev *rdev = mpc->rdev;
	struct bng_re_ring_attr rattr = {};
	int depth;
	int rc;

	depth = BNG_NQE_MAX_CNT;
	mpc->hwq.max_elements = depth;
	rc = bng_alloc_mpc_nq_mem(mpc);
	if (rc) {
		dev_err(rdev_to_dev(rdev),
			"Failed to get mem for MPC NQ %d, rc = 0x%x",
			BNG_RE_MPC_IRQ_IDX, rc);
		return rc;
	}

	rattr.dma_arr = mpc->hwq.pbl[BNG_PBL_LVL_0].pg_map_arr;
	rattr.pages = mpc->hwq.pbl[mpc->hwq.level].pg_count;
	rattr.type = RING_ALLOC_REQ_RING_TYPE_NQ;
	rattr.mode = RING_ALLOC_REQ_INT_MODE_MSIX;
	rattr.depth = mpc->hwq.max_elements - 1;
	rattr.lrid = rdev->nqr->msix_entries[BNG_RE_MPC_IRQ_IDX].ring_idx;

	rc = bng_re_net_ring_alloc(rdev, &rattr, &mpc->ring_id);
	if (rc) {
		mpc->ring_id = INVALID_HW_RING_ID;
		dev_err(rdev_to_dev(rdev),
			"%s:pages(0x%x) type(0x%x) mode(0x%x)depth(0x%x) lrid(0x%x) ring_id(0x%x)",
			__func__, rattr.pages, rattr.type, rattr.mode,
			rattr.depth, rattr.lrid, mpc->ring_id);
		dev_err(rdev_to_dev(rdev),
			"Failed to get fw id for MPC NQ %d, rc = 0x%x",
			BNG_RE_MPC_IRQ_IDX, rc);
		goto fail_ring;
	}
	dev_dbg(rdev_to_dev(rdev),
		"%s: pages(0x%x) type(0x%x) mode(0x%x) depth(0x%x) lrid(0x%x) ring_id(0x%x)",
		__func__, rattr.pages, rattr.type, rattr.mode,
		rattr.depth, rattr.lrid, mpc->ring_id);

	return 0;

fail_ring:
	bng_free_mpc_nq_mem(mpc);
	return rc;
}

static int bng_enable_mpc_nq(struct bng_mpc_ctx *mpc, int msix_vec, int bar_reg_offset)
{
	int rc;

	rc = bng_setup_mpc_nq(mpc);
	if (rc)
		return rc;

	bng_map_mpc_nq_db(mpc, bar_reg_offset);

	rc = bng_mpc_start_irq(mpc, msix_vec, true);
	if (rc)
		return rc;

	return 0;
}

static int bng_disable_mpc_nq(struct bng_mpc_ctx *mpc)
{
	/* Make sure the HW is stopped! */
	bng_mpc_stop_irq(mpc, true);

	mpc->nq_db.reg.bar_reg = NULL;
	mpc->nq_db.dbinfo.db = NULL;

	mpc->msix_vec = 0;

	return 0;
}

static int bng_alloc_mpc_ctx(struct bng_re_dev *rdev)
{
	rdev->mpc = kzalloc_obj(*rdev->mpc, GFP_KERNEL);
	if (!rdev->mpc)
		return -ENOMEM;

	rdev->mpc->rdev = rdev;
	rdev->mpc->ring_id = INVALID_HW_RING_ID; /* until actually allocated */
	return 0;
}

static void bng_free_mpc_ctx(struct bng_re_dev *rdev)
{
	kfree(rdev->mpc);
	rdev->mpc = NULL;
}

static int bng_alloc_init_mpc_irq(struct bng_re_dev *rdev)
{
	int reg_offset = 0;
	int msix_vec = 0;
	int rc = 0;

	rc = bng_alloc_mpc_ctx(rdev);
	if (rc) {
		dev_err(rdev_to_dev(rdev), "%s: MPC Ctx Alloc Failed rc (0x%x)\n", __func__, rc);
		return rc;
	}

	msix_vec = rdev->nqr->msix_entries[BNG_RE_MPC_IRQ_IDX].vector;
	reg_offset = rdev->nqr->msix_entries[BNG_RE_MPC_IRQ_IDX].db_offset;

	rc = bng_enable_mpc_nq(rdev->mpc, msix_vec, reg_offset);
	if (rc) {
		dev_err(rdev_to_dev(rdev), "%s: Enable MPC NQ Failed rc (0x%x)\n", __func__, rc);
		return rc;
	}

	return 0;
}

static void bng_mask_mpc_irq(struct bng_re_dev *rdev)
{
	if (!rdev->mpc)
		return;

	bng_disable_mpc_nq(rdev->mpc);
}

static void bng_deinit_mpc_irq(struct bng_re_dev *rdev)
{
	if (!rdev->mpc)
		return;

	/* Tell firmware the ring is gone before freeing its DMA memory */
	if (rdev->mpc->ring_id != INVALID_HW_RING_ID) {
		bng_re_net_ring_free(rdev, rdev->mpc->ring_id, RING_ALLOC_REQ_RING_TYPE_NQ);
		rdev->mpc->ring_id = INVALID_HW_RING_ID;
	}
	bng_free_mpc_nq_mem(rdev->mpc);
	bng_free_mpc_ctx(rdev);
}

static int bng_alloc_init_mpc_creq(struct bng_re_dev *rdev)
{
	int rc = 0;

	/* init mpc creq channel */
	rdev->mpc_roce_creq.bm_lr_index = rdev->nqr->msix_entries[BNG_RE_MPC_IRQ_IDX].ring_idx;
	rdev->mpc_roce_creq.bm_nq_ring_id = rdev->mpc->ring_id;
	rdev->mpc_roce_creq.bm_stat_index = rdev->stats_ctx.fw_id;

	dev_dbg(rdev_to_dev(rdev),
		"[%s:%d:%d] bm_lr_index:%d, nq_ring_id:%d, stat_index:%d\n",
		__func__, current->pid, __LINE__,
		rdev->mpc_roce_creq.bm_lr_index,
		rdev->mpc_roce_creq.bm_nq_ring_id,
		rdev->mpc_roce_creq.bm_stat_index);

	rc = bng_re_mpc_roce_alloc_init(rdev);
	if (rc) {
		dev_err(rdev_to_dev(rdev),
			"[%s:%d:%d] Error alloc init mpc roce creq (err : %d)\n",
			__func__, current->pid, __LINE__, rc);
		return rc;
	}
	set_bit(BNG_RE_FLAG_MPC_FW_CHANNEL_EN, &rdev->flags);

	return rc;
}

static int bng_deinit_mpc_creq(struct bng_re_dev *rdev)
{
	WRITE_ONCE(rdev->mpc_roce_creq.bm_mpc_uninstall_pending, 1);
	/* Pairs with smp_mb__after_atomic() in bng_re_roce_mpc_xmit() */
	smp_mb();
	/*
	 * Callers are expected to be quiesced before teardown (verbs are
	 * unregistered first), and xmit bails out with -EHOSTUNREACH once
	 * uninstall_pending is set.  If the drain below still times out we
	 * log an error and free anyway: leaking the rings registered with
	 * firmware would be worse.
	 */
	bng_re_check_mpc_pending_empty(rdev);
	if (test_and_clear_bit(BNG_RE_FLAG_MPC_FW_CHANNEL_EN, &rdev->flags))
		bng_re_mpc_roce_deinit_free(rdev);
	else
		dev_dbg(rdev_to_dev(rdev),
			"Did not free mpc roce creq rings");

	return 0;
}

int bng_alloc_init_mpc(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	int rc = 0;

	if (creq->mpc_tune_params && creq->bm_diag_counters)
		return 0;

	rc = bng_alloc_init_mpc_irq(rdev);
	if (rc) {
		dev_err(rdev_to_dev(rdev), "%s: Init MPC IRQ Failed (0x%x)\n", __func__, rc);
		return rc;
	}
	rc = bng_alloc_init_mpc_creq(rdev);
	if (rc) {
		dev_err(rdev_to_dev(rdev), "%s: Alloc Init MPC CREQ Failed(0x%x)\n", __func__, rc);
		return rc;
	}
	/* to make sure it isn't a ghost setting */
	rdev->mpc_roce_creq.bm_mpc_uninstall_pending = 0;
	return rc;
}

int bng_deinit_mpc(struct bng_re_dev *rdev)
{
	int rc = 0;

	/* Mask the MPC IRQ and kill the tasklet before draining/freeing
	 * the CREQ hwqs and cache, so an in-flight completion can't run
	 * against memory that is about to be freed.
	 */
	bng_mask_mpc_irq(rdev);

	rc = bng_deinit_mpc_creq(rdev);
	if (rc) {
		dev_err(rdev_to_dev(rdev), "%s: DeInit MPC CREQ Failed (0x%x)\n", __func__, rc);
		return rc;
	}

	bng_deinit_mpc_irq(rdev);
	return rc;
}

/**
 * bng_re_alloc_mpc_doorbells - Allocate MPC doorbell resources
 * @rdev: RoCE device
 *
 * Currently a stub: hardware doorbell recovery is not yet implemented, so
 * nothing is allocated and the call always succeeds.
 *
 * Return: 0 always.
 */
int bng_re_alloc_mpc_doorbells(struct bng_re_dev *rdev)
{
	/* TODO: hw doorbell recovery is not yet implemented */
	return 0;
}

/**
 * bng_re_unalloc_mpc_doorbells - Release MPC doorbell resources
 * @rdev: RoCE device
 *
 * Counterpart of bng_re_alloc_mpc_doorbells(). Only clears the doorbell
 * pointers; hardware doorbell recovery is not yet implemented.
 */
void bng_re_unalloc_mpc_doorbells(struct bng_re_dev *rdev)
{
	struct bng_re_db_info *tx_db = &rdev->mpc_roce_creq.tx_db_info;
	struct bng_re_db_info *cq_db = &rdev->mpc_roce_creq.cq_db_info;

	tx_db->dbc = NULL;
	cq_db->dbc = NULL;
}

void bng_re_check_mpc_pending_empty(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	int iters = 0;
	const int max_iters = (CHECK_MPC_PENDING_MAX_SECS * 1000) / 20;

	while (atomic_read(&creq->pending)) {
		if (iters >= max_iters) {
			dev_err(rdev_to_dev(rdev),
				"%s - MPC pending did not drain within %d seconds\n",
				__func__,
				CHECK_MPC_PENDING_MAX_SECS);
			return;
		}
		msleep(20);
		iters++;
	}
	dev_dbg(rdev_to_dev(rdev),
		"%s - MPC pending completed in %d iterations\n",
		__func__,
		iters);
}
