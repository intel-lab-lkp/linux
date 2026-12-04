// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.

#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/fs.h>
#include <linux/string.h>

#include "bng_roce_hsi.h"
#include "bng_re.h"
#include "bng_res.h"
#include "bng_fw.h"
#include "bnge.h"
#include "bnge_hwrm.h"
#include "bng_re_mpc_roce.h"
#include "bnge_auxr.h"

/* Handle unsolicited MPC completion (e.g. RCA QP XID cleanup complete). */

/**
 * bng_re_mpc_handle_event_cmpl - core handler for unsolicited MPC event completions
 * @rdev:     RoCE device
 * @cmpl:     pointer to the 32-byte completion payload (mpc_event_resp_cmpl)
 * @cmpl_len: byte length of the payload
 *
 * Called directly from bng_re_mpc_roce_service_creq when handle == 0 and the
 * completion is an EVENT type, bypassing the old ULP callback mechanism.
 */
void bng_re_mpc_handle_event_cmpl(struct bng_re_dev *rdev,
				  void *cmpl, u32 cmpl_len)
{
	struct mpc_event_resp_cmpl *hdr = (struct mpc_event_resp_cmpl *)cmpl;
	int event_data;
	int event;
	int xid;

	if (!rdev || !cmpl) {
		pr_warn("%s: Invalid driver state or completion pointer: %p,%p\n",
			__func__, rdev, cmpl);
		return;
	}
	if (cmpl_len != sizeof(struct mpc_event_resp_cmpl)) {
		dev_warn(rdev_to_dev(rdev),
			 "unsolicited mpc cmpl too short: %u < %zu\n",
			 cmpl_len, sizeof(struct mpc_event_resp_cmpl));
		return;
	}
	xid        = (int)le32_to_cpu(hdr->xid);
	event      = (int)le32_to_cpu(hdr->event_type);
	event_data = (int)le32_to_cpu(hdr->event_data);
	/*  sanity check the fields look sane */
	if (!(event == MPC_EVENT_RESP_CMPL_EVENT_TYPE_EVENT_TYPE_QP_EVENT &&
	      event_data == MPC_EVENT_RESP_CMPL_EVENT_DATA_EVENT_TYPE_FASTQP_MD_COMPLETE))
		dev_warn(rdev_to_dev(rdev),
			 "unexpected event mpc cmpl: xid=%d event=%d data=%d\n",
			 xid, event, event_data);
	/* process even if event / event_data isn't as expected, as we don't use them rn */
	/* bng_re_qp_xid_pending_process_unsolicited_cmpl(rdev, xid); */
}

/**
 * bng_re_roce_mpc_cmp - Deliver one solicited MPC completion to a command context
 * @rdev: RoCE device
 * @handle: Pointer to struct bng_re_roce_cmd_ctx cast to unsigned long
 * @cmpl: Completion entry (payload and length)
 *
 * Copies the completion into the context, issues a write memory barrier, then
 * either sets cmpl_available for polling mode or completes the wait queue.
 */
void bng_re_roce_mpc_cmp(struct bng_re_dev *rdev, unsigned long handle,
			 struct bng_re_cmpl_entry *cmpl)
{
	struct bng_re_roce_cmd_ctx *ctx;
	struct mpc_cmpl_hdr *cmp;
	u32 len;

	dev_dbg(rdev_to_dev(rdev), "%s: handle:%p\n", __func__, (void *)handle);

	if (cmpl->len != MPC_ROCE_COMPL_MAX_SIZE) {
		dev_warn(rdev_to_dev(rdev), "%s: Unexpected cmpl_len:%d\n",
			 __func__, cmpl->len);
		return;
	}
	len = cmpl->len;
	cmp = cmpl->cmpl;
	ctx = (void *)handle;
	if (!ctx) {
		dev_warn(rdev_to_dev(rdev), "%s: ctx null\n",
			 __func__);
		return;
	}
	memcpy(&ctx->roce_cmp, cmp, len);
	/* make sure memory is updated */
	smp_wmb();
	if (ctx->poll_cmp)
		WRITE_ONCE(ctx->cmpl_available, 1);
	else
		complete(&ctx->cmp);
}

/**
 * bng_re_mpc_tx_avail - Free TX ring slots for new MPC posts
 * @creq: RoCE MPC channel state
 *
 * Return: Number of unused BD slots in the MPC TX ring.
 */
static u32 bng_re_mpc_tx_avail(struct bng_re_mpc_roce_creq_info *creq)
{
	u32 used = READ_ONCE(creq->tx_prod) - READ_ONCE(creq->tx_cons);

	/*
	 * used is already the true outstanding count (0..tx_ring_mask+1);
	 * masking it here would map a completely full ring (used ==
	 * tx_ring_mask+1) to 0, making the ring appear entirely free.
	 */
	return (creq->tx_ring_mask + 1) - used;
}

/**
 * bng_re_mpc_adv_tx_cons - Advance MPC TX consumer past completed multi-BD posts
 * @creq: RoCE MPC channel state
 *
 * Walks the software TX ring from tx_cons while each slot's last_cons marks
 * the post as fully completed, so out-of-order completions can be absorbed
 * safely. Bounded by MAX_ADV_ITERATIONS to avoid infinite loops on corruption.
 */
static void bng_re_mpc_adv_tx_cons(struct bng_re_mpc_roce_creq_info *creq)
{
	u32 tx_cons, slot, tx_prod, diff;
	unsigned int iter = 0;

	if (unlikely(!creq || !creq->tx_sw_ring)) {
		WARN_ONCE(1, "%s: null creq or tx_sw_ring\n", __func__);
		return;
	}

	tx_cons = creq->tx_cons;
	/* Pairs with smp_store_release() of tx_prod in bng_re_mpc_roce_send() */
	tx_prod = smp_load_acquire(&creq->tx_prod);
	/* Use unsigned subtraction (modular u32) so the check remains correct
	 * after tx_prod wraps past 0xFFFFFFFF.  A raw tx_cons > tx_prod
	 * comparison is unsafe at rollover: e.g. tx_prod=2, tx_cons=0xFFFFFFFE
	 * is a valid 4-entry-in-flight state but would incorrectly satisfy
	 * tx_cons > tx_prod.
	 */
	if (unlikely((tx_prod - tx_cons) > (creq->tx_ring_mask + 1))) {
		WARN_ONCE(1,
			  "%s: tx_cons (%u) > tx_prod (%u): consumer ahead of producer (double-consume, bad chain, or prod reset?)\n",
			  __func__, tx_cons, tx_prod);
		return;
	}

	diff = tx_prod - tx_cons;
	if (diff <= creq->tx_ring_mask && (diff & creq->tx_ring_mask) == 0)
		return;

	slot = tx_cons & creq->tx_ring_mask;
	do {
		/* Pairs with smp_store_release() of tx_prod in bng_re_mpc_roce_send() */
		tx_prod = smp_load_acquire(&creq->tx_prod);
		diff = tx_prod - tx_cons;
		if (diff <= creq->tx_ring_mask && (diff & creq->tx_ring_mask) == 0)
			break;
		{
			u32 bds = creq->tx_sw_ring[slot].inline_bds;
			u32 next = tx_cons + bds;

			/* Use unsigned distance (modular u32) so the bound check
			 * stays correct after either counter wraps past 0xFFFFFFFF.
			 * A raw next > tx_prod comparison gives wrong results when
			 * next has wrapped and tx_prod has not, or vice versa.
			 */
			if (unlikely((tx_prod - next) > (creq->tx_ring_mask + 1))) {
				WARN_ONCE(1,
					  "%s: would advance tx_cons %u -> %u past tx_prod %u (bds=%u cons_slot=%u)\n",
					  __func__, tx_cons, next, tx_prod, bds, slot);
				return;
			}
			tx_cons = next;
		}
		WRITE_ONCE(creq->tx_cons, tx_cons);
		iter++;
		/*
		 * Re-read producer after advancing: we may have just caught up
		 * (tx_cons == tx_prod) while the physical slot still shows INV for
		 * the next logical post — must exit before the while re-enters.
		 */
		tx_prod = smp_load_acquire(&creq->tx_prod);
		diff = tx_prod - tx_cons;
		if (diff <= creq->tx_ring_mask && (diff & creq->tx_ring_mask) == 0)
			break;
		if (iter >= MAX_ADV_ITERATIONS)
			break;
		slot = tx_cons & creq->tx_ring_mask;
	} while (creq->tx_sw_ring[slot].last_cons == BNG_RE_MPC_INV_HDL);

	if (iter >= MAX_ADV_ITERATIONS) {
		/* Pairs with smp_store_release() of tx_prod in bng_re_mpc_roce_send() */
		tx_prod = smp_load_acquire(&creq->tx_prod);
		diff = tx_prod - tx_cons;
		if (diff > creq->tx_ring_mask || (diff & creq->tx_ring_mask) != 0) {
			u32 prod_slot = tx_prod & creq->tx_ring_mask;

			slot = tx_cons & creq->tx_ring_mask;
			pr_err("bng_re: %s: exceeded max iterations (%u) tx_cons=%u tx_prod=%u d=%u cons_slot=%u prod_slot=%u last_cons=0x%lx\n",
			       __func__, iter, tx_cons, tx_prod, diff, slot, prod_slot,
			       creq->tx_sw_ring[slot].last_cons);
		}
	}
}

/**
 * bng_re_mpc_roce_alloc_hwq - Allocate MPC TX and CQ hardware queues
 * @rdev: RoCE device
 *
 * Ensures CQ page layout fits whole LONG completions, then allocates TX and CQ
 * HWQs via the qpxxx. Sets ring masks and CQ copy-bit metadata.
 *
 * Return: 0 on success, %-ENOMEM on allocation failure (partial cleanup on CQ fail).
 */
static int bng_re_mpc_roce_alloc_hwq(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	struct bng_re_res *res = &rdev->bng_res;
	struct bng_re_hwq_attr hwq_attr = {};
	struct bng_re_sg_info sginfo = {};

	dev_dbg(rdev_to_dev(rdev), "%s: %p\n", __func__, rdev);

	/*
	 * Each CQ page must hold a whole number of 32-byte LONG completions
	 * (sizeof(mpc_qp_modify_cmpl) == 32 == 2 x BNG_RE_MPC_CQ_STRIDE).
	 * This guarantees that a LONG completion never straddles a page
	 * boundary, making non-contiguous scatter-gather handling unnecessary.
	 */
	BUILD_BUG_ON(PAGE_SIZE % sizeof(struct mpc_qp_modify_cmpl));

	sginfo.pgsize = PAGE_SIZE;
	sginfo.pgshft = PAGE_SHIFT;
	hwq_attr.res = res;
	hwq_attr.sginfo = &sginfo;
	hwq_attr.type = BNG_HWQ_TYPE_QUEUE;

	/* TX ring */
	hwq_attr.depth = BNG_RE_MPC_TX_RING_SIZE;
	hwq_attr.stride = BNG_RE_MPC_TX_STRIDE;
	if (bng_re_alloc_init_hwq(&creq->tx_hwq, &hwq_attr)) {
		dev_err(rdev_to_dev(rdev), "%s: TX HWQ alloc failed\n", __func__);
		return -ENOMEM;
	}
	creq->tx_ring_mask = creq->tx_hwq.max_elements - 1;

	memset(&sginfo, 0, sizeof(sginfo));
	sginfo.pgsize = PAGE_SIZE;
	sginfo.pgshft = PAGE_SHIFT;
	/* CQ ring */
	hwq_attr.depth = BNG_RE_MPC_CQ_RING_SIZE;
	hwq_attr.stride = BNG_RE_MPC_CQ_STRIDE;
	hwq_attr.type = BNG_HWQ_TYPE_QUEUE;
	if (bng_re_alloc_init_hwq(&creq->cq_hwq, &hwq_attr)) {
		dev_err(rdev_to_dev(rdev), "%s: CQ HWQ alloc failed\n", __func__);
		bng_re_free_hwq(res, &creq->tx_hwq);
		return -ENOMEM;
	}

	creq->cq_ring_mask = creq->cq_hwq.max_elements - 1;
	creq->cq_cp_bit = creq->cq_hwq.max_elements;

	return 0;
}

/**
 * bng_re_mpc_roce_alloc_init - Initialize RoCE MPC channel software state and HWQs
 * @rdev: RoCE device
 *
 * Allocates poll/diag/tune structures, stats, TX/CQ HWQs, software TX ring,
 * command context kmem cache, firmware rings, and MPC doorbells. Initializes
 * spinlocks and DB info for L2 doorbell posting.
 *
 * Return: 0 on success, negative errno on failure (all partial allocations rolled back).
 */
int bng_re_mpc_roce_alloc_init(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	struct bnge_auxr_dev *auxr_dev = rdev->aux_dev;
	struct bng_re_res *res = &rdev->bng_res;
	int rc;

	res = &rdev->bng_res;

	dev_dbg(rdev_to_dev(rdev), "%s: %p\n", __func__, rdev);

	if (!auxr_dev || !auxr_dev->bar1) {
		dev_err(rdev_to_dev(rdev), "%s: bad auxr_dev info: auxr_dev=%p, bar1=%p\n",
			__func__, auxr_dev, auxr_dev ? auxr_dev->bar1 : NULL);
		return -ENODEV;
	}

	creq->tx_ring_id = INVALID_HW_RING_ID_32BIT;
	creq->cq_ring_id = INVALID_HW_RING_ID;

	spin_lock_init(&creq->tx_lock);
	spin_lock_init(&creq->mpc_ctx_lock);
	spin_lock_init(&creq->bm_lock);

	creq->bm_poll_info = kzalloc_obj(*creq->bm_poll_info, GFP_KERNEL);
	if (!creq->bm_poll_info)
		return -ENOMEM;

	creq->bm_poll_info->bm_current_cons_indx = -1;

	creq->bm_diag_counters = kzalloc_obj(*creq->bm_diag_counters, GFP_KERNEL);
	if (!creq->bm_diag_counters) {
		rc = -ENOMEM;
		goto err_free_poll;
	}

	creq->mpc_tune_params = kzalloc_obj(*creq->mpc_tune_params, GFP_KERNEL);
	if (!creq->mpc_tune_params) {
		rc = -ENOMEM;
		goto err_free_diag;
	}
	creq->mpc_tune_params->short_timeout = BNG_RE_MPC_ROCE_TMO_MSECS_SHORT;
	creq->mpc_tune_params->long_timeout = BNG_RE_MPC_ROCE_TMO_MSECS_LONG;
	creq->mpc_tune_params->max_retries = BNG_RE_MPC_ROCE_MAX_RETRIES;
	creq->mpc_tune_params->retry_sleep = BNG_RE_MPC_ROCE_RETRY_SLEEP;

	rc = bng_re_mpc_roce_alloc_stats(rdev);
	if (rc) {
		dev_err(rdev_to_dev(rdev), "%s: stats_info alloc failed\n", __func__);
		rc = -ENOMEM;
		goto err_free_tune;
	}

	rc = bng_re_mpc_roce_alloc_hwq(rdev);
	if (rc)
		goto err_free_stats;

	creq->tx_sw_ring = kcalloc(creq->tx_ring_mask + 1,
				   sizeof(*creq->tx_sw_ring), GFP_KERNEL);
	if (!creq->tx_sw_ring) {
		rc = -ENOMEM;
		goto err_free_hwq;
	}

	atomic_set(&creq->pending, 0);
	atomic_set(&creq->max_pending, 0);
	creq->avail_buffer = ~0U;
	creq->min_avail_buffer = ~0U;
	creq->bm_mpc_stall = false;

	rc = bng_re_mpc_rings_alloc(rdev);
	if (rc) {
		dev_err(rdev_to_dev(rdev), "%s: mpc_rings_alloc failed rc=%d\n",
			__func__, rc);
		goto err_free_rings;
	}

	creq->tx_db_info.db = auxr_dev->bar1 + auxr_dev->l2_db_offset;

	creq->tx_db_info.hwq = &creq->tx_hwq;
	creq->tx_db_info.xid = creq->tx_ring_id;
	creq->tx_db_info.seed = creq->tx_ring_id;
	creq->tx_db_info.flags = 0;
	spin_lock_init(&creq->tx_db_info.lock);
	creq->tx_db_info.max_slot = 1;
	creq->tx_db_info.res = res;
	creq->tx_db_info.is_l2 = true;
	creq->cq_db_info.toggle = 0;

	creq->cq_db_info.db = auxr_dev->bar1 + auxr_dev->l2_db_offset;
	creq->cq_db_info.hwq = &creq->cq_hwq;
	creq->cq_db_info.xid = creq->cq_ring_id;
	creq->cq_db_info.seed = creq->cq_ring_id;
	creq->cq_db_info.flags = 0;
	spin_lock_init(&creq->cq_db_info.lock);
	creq->cq_db_info.max_slot = 1;
	creq->cq_db_info.res = res;
	/*
	 * The MPC CQ is an L2 completion ring (RING_ALLOC_REQ_RING_TYPE_L2_CMPL),
	 * so its arm doorbell must carry DBC_DBC64_PATH_L2. Without is_l2 the
	 * CQ_ARMALL below goes out on the RoCE path, the CQ is never armed, and
	 * firmware never raises an MPC NQ notification -> IRQ never fires and
	 * MPC commands time out (-110). Matches thor3.
	 */
	creq->cq_db_info.is_l2 = true;

	creq->tx_prod = 0;
	creq->tx_cons = 0;
	creq->tx_napi_idx = 0;

	rc = bng_re_alloc_mpc_doorbells(rdev);
	if (rc) {
		dev_err(rdev_to_dev(rdev),
			"[%s:%d:%d] Error allocating mpc dbs (err : %d)\n",
			__func__, current->pid, __LINE__, rc);
		goto err_free_rings;
	}

	set_bit(BNG_RE_FLAG_MPC_DB_PAGE_EN, &rdev->flags);
	bng_re_ring_db(&creq->cq_db_info, DBC_DBC_TYPE_CQ_ARMALL);

	return 0;

err_free_rings:
	bng_re_mpc_rings_free(rdev);
	kfree(creq->tx_sw_ring);
	creq->tx_sw_ring = NULL;
err_free_hwq:
	bng_re_free_hwq(res, &creq->cq_hwq);
	bng_re_free_hwq(res, &creq->tx_hwq);
err_free_stats:
	bng_re_mpc_roce_free_stats(rdev);
err_free_tune:
	kfree(creq->mpc_tune_params);
	creq->mpc_tune_params = NULL;
err_free_diag:
	kfree(creq->bm_diag_counters);
	creq->bm_diag_counters = NULL;
err_free_poll:
	kfree(creq->bm_poll_info);
	creq->bm_poll_info = NULL;

	return rc;
}

/**
 * bng_re_mpc_roce_deinit_free - Tear down RoCE MPC channel and free resources
 * @rdev: RoCE device
 *
 * Frees firmware rings, HWQs, TX software ring, stats, and auxiliary
 * allocations created by bng_re_mpc_roce_alloc_init().
 */
void bng_re_mpc_roce_deinit_free(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	struct bng_re_res *res = &rdev->bng_res;

	dev_dbg(rdev_to_dev(rdev), "%s: %p\n", __func__, rdev);

	bng_re_mpc_rings_free(rdev);
	bng_re_free_hwq(res, &creq->cq_hwq);
	bng_re_free_hwq(res, &creq->tx_hwq);
	kfree(creq->tx_sw_ring);
	creq->tx_sw_ring = NULL;

	bng_re_mpc_roce_free_stats(rdev);
	kfree(creq->mpc_tune_params);
	kfree(creq->bm_diag_counters);
	kfree(creq->bm_poll_info);
	creq->mpc_tune_params = NULL;
	creq->bm_diag_counters = NULL;
	creq->bm_poll_info = NULL;
}

/**
 * bng_re_mpc_roce_send - Post one MPC command to the TX ring and ring the doorbell
 * @rdev: RoCE device
 * @cmd: MPC command payload
 * @cmd_len: Length of @cmd in bytes
 * @handle: Opaque handle stored in the TX software ring (e.g. command context pointer)
 * @mctx: Optional out; set to the address of the stored handle slot for error cleanup
 *
 * Splits the command across header and data BDs, updates HWQ producer with
 * bng_hwq_incr_prod(), writes a memory barrier, and rings the producer DB.
 *
 * Return: 0 on success, %-EBUSY if the ring lacks space, %-EIO on queue indexing failure.
 */
static int bng_re_mpc_roce_send(struct bng_re_dev *rdev, void *cmd, uint cmd_len,
				unsigned long handle, void **mctx)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	struct bng_re_hwq *tx_hwq = &creq->tx_hwq;
	u32 bds, total_bds, free_slots, prod;
	unsigned long flags;
	struct tx_bd *txbd;

	dev_dbg(rdev_to_dev(rdev), "[%s:%d:%d] enter\n",
		__func__, current->pid, __LINE__);

	bds = DIV_ROUND_UP(cmd_len, BNG_RE_MPC_TX_STRIDE);
	total_bds = bds + 1;	/* header BD + data BDs */

	spin_lock_irqsave(&creq->tx_lock, flags);
	free_slots = bng_re_mpc_tx_avail(creq);
	if (free_slots < total_bds) {
		spin_unlock_irqrestore(&creq->tx_lock, flags);
		dev_dbg(rdev_to_dev(rdev), "%s: no space, need %u have %u\n",
			__func__, total_bds, free_slots);
		return -EBUSY;
	}

	prod = creq->tx_prod;

	txbd = bng_re_get_qe(tx_hwq, prod & creq->tx_ring_mask, NULL);

	dev_dbg(rdev_to_dev(rdev), "[1]%s, page:%d, index:%d, prod:%d,len:%d,bds:%d,total_bds:%d\n",
		__func__,
		0,
		0,
		prod,
		cmd_len,
		bds,
		total_bds
	);
	if (!txbd) {
		spin_unlock_irqrestore(&creq->tx_lock, flags);
		dev_err(rdev_to_dev(rdev), "%s: get_qe failed at prod %u\n",
			__func__, prod);
		return -EIO;
	}

	creq->tx_sw_ring[prod & creq->tx_ring_mask].handle = handle;
	creq->tx_sw_ring[prod & creq->tx_ring_mask].inline_bds = total_bds;
	creq->tx_sw_ring[prod & creq->tx_ring_mask].last_cons = 0;  /* pending */
	if (mctx)
		*(unsigned long **)mctx = &creq->tx_sw_ring[prod & creq->tx_ring_mask].handle;

	txbd->tx_bd_len_flags_type =
		cpu_to_le32((cmd_len << TX_BD_LEN_SHIFT) | TX_BD_TYPE_MPC_TX_BD |
			    (total_bds << TX_BD_FLAGS_BD_CNT_SHIFT));
	txbd->tx_bd_opaque = BNG_RE_MPC_SET_TX_OPAQUE(creq->tx_napi_idx, prod,
						      total_bds, creq->tx_ring_mask);
	/*
	 * Completion processing (bng_re_mpc_adv_tx_cons()) runs under
	 * mpc_ctx_lock, not tx_lock, so tx_prod is published with release
	 * semantics; this makes the tx_sw_ring/txbd writes above visible to
	 * it before it can observe the new tx_prod. Pairs with the
	 * smp_load_acquire() of tx_prod in bng_re_mpc_adv_tx_cons().
	 */
	prod = creq->tx_prod + 1;
	/* Publish the BD writes before the new tx_prod; pairs with smp_load_acquire() */
	smp_store_release(&creq->tx_prod, prod);

	/* Copy payload into following BD slots */
	while (bds > 0) {
		u32 chunk = min_t(u32, cmd_len, (uint)BNG_RE_MPC_TX_STRIDE);

		txbd = bng_re_get_qe(tx_hwq, prod & creq->tx_ring_mask, NULL);
		if (!txbd) {
			spin_unlock_irqrestore(&creq->tx_lock, flags);
			dev_err(rdev_to_dev(rdev), "%s: get_qe data failed\n", __func__);
			return -EIO;
		}
		memcpy(txbd, cmd, chunk);
		cmd += chunk;
		cmd_len -= chunk;
		prod = creq->tx_prod + 1;
		/* Publish the BD write before the new tx_prod; pairs with smp_load_acquire() */
		smp_store_release(&creq->tx_prod, prod);
		bds--;
	}

	/*
	 * Advance hwq->prod by the total number of BDs posted.
	 * bng_re_hwq_incr_prod keeps hwq->prod within [0, hwq->depth) and
	 * toggles the epoch bit in tx_db_info.flags on wrap-around.  Both are
	 * required for bng_re_ring_prod_db to write a correct doorbell.
	 */
	bng_hwq_incr_prod(&creq->tx_db_info, tx_hwq, total_bds);

	dev_dbg(rdev_to_dev(rdev),
		"[2]%s, page:%d, index:%d, prod:%d,len:%d,bds:%d,total_bds:%d\n",
		__func__,
		0,
		0,
		prod,
		cmd_len,
		bds,
		total_bds
	);
	/* make sure memory is updated */
	wmb();

	bng_ring_prod_db(&creq->tx_db_info, DBC_DBC_TYPE_SQ);

	spin_unlock_irqrestore(&creq->tx_lock, flags);

	return 0;
}

/**
 * bng_re_mpc_dispatch_event_cmpl - Handle unsolicited MPC LONG completions (no TX ctx)
 * @rdev: RoCE device
 * @entry: Completion entry (32-byte LONG payload)
 *
 * For EVENT/RESP_CMPL, forwards to bng_re_mpc_handle_event_cmpl(). Other
 * unsolicited types are logged. Mirrors the null-handle path in bnge MPC completion
 * processing.
 */
static void bng_re_mpc_dispatch_event_cmpl(struct bng_re_dev *rdev,
					   struct bng_re_cmpl_entry *entry)
{
	struct mpc_cmpl_hdr *hdr = (struct mpc_cmpl_hdr *)entry->cmpl;

	if (hdr->req_type == MPC_CMD_HDR_REQ_TYPE_EVENT &&
	    hdr->req_subtype == MPC_CMD_HDR_REQ_SUB_TYPE_EVENT_RESP_CMPL)
		bng_re_mpc_handle_event_cmpl(rdev, entry->cmpl, entry->len);
	else
		dev_warn(rdev_to_dev(rdev),
			 "%s: null handle, unsolicited mpc cmpl type:%u subtype:%u\n",
			 __func__, hdr->req_type, hdr->req_subtype);
}

/**
 * bng_re_mpc_roce_service_creq - Poll the MPC completion ring
 * @rdev: RoCE device
 * @budget: Maximum LONG completions to process this call
 *
 * Validates CQ epoch and LONG completion layout (two contiguous slots), handles
 * PF/VF forward completions, unsolicited events, and solicited completions
 * (opaque TX index, out-of-order-safe tx_cons advance, then bng_re_roce_mpc_cmp()).
 *
 * Return: 1 if the budget was fully consumed (more completions may remain), else 0.
 */
int bng_re_mpc_roce_service_creq(struct bng_re_dev *rdev, int budget)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	struct bng_re_hwq *cq_hwq = &creq->cq_hwq;
	struct bng_re_cmpl_entry cmpl_entry;
	struct mpc_cmpl_hdr *hdr = NULL;
	struct bng_re_mpc_cmp *mpcmp2;
	bool mpc_unsol = false;
	struct bng_re_mpc_cmp *mpcmp;
	struct tx_cmp *txcmp;
	unsigned long flags;
	u32 iterations = 0;
	u32 cons_next;
	u32 cmp_type;
	u32 opaque;
	u32 cons;
	u16 idx;

	spin_lock_irqsave(&creq->bm_lock, flags);

	cons = cq_hwq->cons;

	while (iterations < budget) {
		/*
		 * Valid polarity alternates each CQ lap (HW toggles when posting
		 * at index 0 again).  bng_re_hwq_incr_cons() XORs the same
		 * phase into cq_db_info.flags when cons wraps — not (cons & cp_bit)
		 * with cp_bit == max_elements and wrapped cons (always 0..max-1).
		 */
		u32 cq_epoch = creq->cq_db_info.flags &
			       BNG_QP_FLAG_EPOCH_CONS_MASK;

		dma_rmb();
		txcmp = bng_re_get_qe(cq_hwq, cons, NULL);
		if (!txcmp) {
			dev_err(rdev_to_dev(rdev), "%s: get_qe failed cons %u\n",
				__func__, cons);
			break;
		}
		if (!(!!(txcmp->tx_cmp_errors_v & cpu_to_le32(TX_CMP_V)) ==
		      !cq_epoch))
			break;

		dma_rmb();
		mpcmp = (struct bng_re_mpc_cmp *)txcmp;
		cmp_type = le32_to_cpu(mpcmp->mpc_cmp_client_subtype_type) &
			   MPC_CMP_TYPE;
		/*
		 * Only MID_PATH_LONG (two slots) is expected on this ring.  A
		 * non-LONG entry indicates a firmware bug; skipping one slot may
		 * leave cons misaligned.
		 */
		if (cmp_type != MPC_CMP_TYPE_MID_PATH_LONG) {
			dev_err(rdev_to_dev(rdev), "%s: unexpected cmp type 0x%x\n",
				__func__, cmp_type);
			bng_re_hwq_incr_cons(cq_hwq->max_elements, &cons,
					     1, &creq->cq_db_info.flags);
			iterations++;
			continue;
		}

		/*
		 * Fetch and validate the second 16-byte slot of the
		 * LONG completion before reading any data from it.
		 * HW may write the two slots non-atomically; returning
		 * without advancing cons lets the caller retry.
		 */
		cons_next = cons + 1;
		if (cons_next >= cq_hwq->max_elements)
			cons_next = 0;

		mpcmp2 = bng_re_get_qe(cq_hwq, cons_next, NULL);
		if (!mpcmp2) {
			dev_err(rdev_to_dev(rdev),
				"%s: get_qe slot2 failed at cons %u\n",
				__func__, cons_next);
			break;
		}

		/* Same HW write as slot 1 — same V polarity / consumer epoch */
		if (!(!!(mpcmp2->mpc_cmp_v & cpu_to_le32(MPC_CMP_V)) ==
		      !cq_epoch)) {
			dev_dbg(rdev_to_dev(rdev),
				"%s: slot2 not valid yet at cons %u\n",
				__func__, cons_next);
			break;
		}

		/* Ensure slot2 valid bit is read before its payload */
		dma_rmb();

		/*
		 * Safety check: the two slots must be contiguous in
		 * virtual memory (same page).  PAGE_SIZE is guaranteed
		 * to be a multiple of sizeof(mpc_qp_modify_cmpl) by the
		 * BUILD_BUG_ON in bng_re_mpc_roce_alloc_hwq, so this
		 * path should never be reached in practice.
		 */
		if (unlikely((char *)mpcmp2 !=
			     (char *)mpcmp + BNG_RE_MPC_CQ_STRIDE)) {
			dev_err(rdev_to_dev(rdev),
				"%s: LONG cmpl sl non-contig [%p,%p] cons %u/%u - skip\n",
				__func__,
				mpcmp,
				mpcmp2,
				cons,
				cons_next);
			bng_re_hwq_incr_cons(cq_hwq->max_elements,
					     &cons, 2,
					     &creq->cq_db_info.flags);
			cq_hwq->cons = cons;
			iterations++;
			continue;
		}

		/*
		 * IRQs are already disabled by the outer
		 * bm_lock irqsave; use a plain spin_lock here
		 * so we do not overwrite 'flags' and corrupt
		 * the IRQ state restored when bm_lock is
		 * released.
		 */
		hdr = (struct mpc_cmpl_hdr *)mpcmp;
		mpc_unsol =
			(hdr->req_type == MPC_CMD_HDR_REQ_TYPE_EVENT &&
			 hdr->req_subtype ==
			 MPC_CMD_HDR_REQ_SUB_TYPE_EVENT_RESP_CMPL);

		cmpl_entry.cmpl = mpcmp;
		cmpl_entry.len = sizeof(*mpcmp) * 2;

		if (mpc_unsol) {
			/*
			 * Unsolicited EVENT from firmware: no TX ring
			 * slot was consumed, so tx_cons must not change.
			 */
			bng_re_mpc_dispatch_event_cmpl(rdev, &cmpl_entry);
		} else {
			/*
			 * Scoped per completion so a bad opaque (idx past the
			 * ring) can't reuse the previous completion's ctx.
			 */
			unsigned long handle = 0;

			opaque = mpcmp->mpc_cmp_opaque;
			idx = BNG_RE_MPC_TX_OPAQUE_IDX(opaque);
			/*
			 * Solicited completion.  Mark the slot done and
			 * advance tx_cons using the out-of-order-safe
			 * mechanism (mirrors bnge_adv_mpc_cons_re):
			 *
			 * - Only advance from the current consumer position.
			 *   If this completion arrived out of order (i.e.
			 *   the slot is not the oldest outstanding entry),
			 *   mark last_cons and leave tx_cons unchanged; the
			 *   consumer will be swept forward when the older
			 *   entry's completion arrives.
			 * - inline_bds is NOT cleared here so the advance
			 *   function can use it to step past the slot.
			 */
			spin_lock(&creq->mpc_ctx_lock);
			if (idx <= creq->tx_ring_mask) {
				handle = creq->tx_sw_ring[idx].handle;
				if (handle) {
					/*
					 * Acquire a reference on the ctx while
					 * still under the lock so that
					 * bng_re_roce_mpc_xmit cannot free it
					 * between here and the cmp call below.
					 * Zero the slot so a concurrent or
					 * future xmit error-path clear sees an
					 * already-consumed handle.
					 */
					refcount_inc(&((struct bng_re_roce_cmd_ctx *)
						       handle)->refcnt);
					creq->tx_sw_ring[idx].handle = 0;
				}
				creq->tx_sw_ring[idx].last_cons =
					BNG_RE_MPC_INV_HDL;
			}
			if ((creq->tx_cons & creq->tx_ring_mask) == idx)
				bng_re_mpc_adv_tx_cons(creq);
			spin_unlock(&creq->mpc_ctx_lock);

			if (!handle) {
				dev_warn(rdev_to_dev(rdev),
					 "%s: null ctx at idx %u, opaque: %x %s 0x%x.%x\n",
					 __func__, idx, opaque,
					 "skip processing MPC completion, req_type",
					 hdr->req_type,
					 hdr->req_subtype);
			} else {
				struct bng_re_roce_cmd_ctx *cmp_ctx =
					(struct bng_re_roce_cmd_ctx *)handle;

				bng_re_roce_mpc_cmp(rdev, handle, &cmpl_entry);
				if (refcount_dec_and_test(&cmp_ctx->refcnt))
					kfree(cmp_ctx);
			}
		}

		/* LONG completion always occupies two ring slots */
		bng_re_hwq_incr_cons(cq_hwq->max_elements, &cons,
				     2, &creq->cq_db_info.flags);
		cq_hwq->cons = cons;
		iterations++;
	}

	creq->cq_hwq.cons = cons;
	spin_unlock_irqrestore(&creq->bm_lock, flags);

	return (iterations >= budget) ? 1 : 0;
}

int bng_re_mpc_roce_service_cne(struct bng_re_dev *rdev, void *nq_cmp, int budget)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	u64 dbr_type = DBC_DBC_TYPE_CQ_ARMALL;
	struct nq_cn *nqcne = nq_cmp;
	int has_more_work = 0;
	unsigned long flags;
	u16 type;

	if (nqcne) {
		type = le16_to_cpu(nqcne->type);
		if ((type & NQ_CN_TYPE_MASK) == NQ_CN_TYPE_CQ_NOTIFICATION)
			creq->cq_db_info.toggle = ((type) & NQ_CN_TOGGLE_MASK) >> NQ_CN_TOGGLE_SFT;
	}

	has_more_work = bng_re_mpc_roce_service_creq(rdev, budget);

	if (has_more_work)
		dbr_type = DBC_DBC_TYPE_CQ;

	/*
	 * bng_re_ring_db() reads cq_hwq.cons/cq_db_info.flags, which
	 * service_creq() only updates under bm_lock; take it here too so a
	 * concurrent service_creq() call (e.g. from the poll_cmp busy-wait
	 * in bng_re_roce_mpc_xmit()) can't interleave a torn (cons, epoch)
	 * pair into this doorbell.
	 */
	spin_lock_irqsave(&creq->bm_lock, flags);
	bng_re_ring_db(&creq->cq_db_info, dbr_type);
	spin_unlock_irqrestore(&creq->bm_lock, flags);

	return has_more_work;
}

static void bng_re_print_mpc_msg(struct bng_re_dev *rdev,
				 u8 *cmd,
				 uint cmd_len,
				 unsigned long tx_start_time,
				 unsigned long tx_end_time,
				 unsigned long poll_end_time,
				 int rc,
				 int retries_left)
{
	unsigned long poll_duration = jiffies_to_msecs(poll_end_time - tx_end_time);
	unsigned long tx_duration = jiffies_to_msecs(tx_end_time - tx_start_time);
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	u8 req_subtype = *(cmd + 1);
	u8 req_type = *cmd;

	dev_dbg(rdev_to_dev(rdev),
		"MPC_TX mtyp:%x:%x,len:%d,tx st time:%ld,enq dur:%ld,comp dur:%ld,rc %d,outst:%d,max_pend:%d,avail_buf:%u,min_avail_buf:%u,retries_left:%d\n",
		req_type,
		req_subtype,
		cmd_len,
		tx_start_time,
		tx_duration,
		poll_duration,
		rc,
		atomic_read(&creq->pending),
		atomic_read(&creq->max_pending),
		creq->avail_buffer,
		creq->min_avail_buffer,
		retries_left);
}

/**
 * bng_re_roce_mpc_xmit - Send an MPC command and wait for or poll its completion
 * @rdev: RoCE device
 * @cmd: MPC command buffer
 * @cmd_len: Length of @cmd
 * @cmpl: Caller buffer for completion payload (copied from internal context)
 * @cmpl_len: Max bytes to copy into @cmpl
 * @poll_cmp: If true, busy-poll completion; else use completion / timed wait
 *
 * With @poll_cmp the caller spins in udelay() for up to the short_timeout
 * tunable (default 8s), so use it only when the caller cannot sleep; prefer
 * @poll_cmp == false otherwise.
 *
 * Allocates a per-command context, posts via bng_re_mpc_roce_send() with EBUSY
 * retries, services the CQ as needed, updates diagnostics and optional stall
 * detection, and records performance stats.
 *
 * Return: 0 on success, negative errno on validation, stall, timeout, or I/O errors.
 */
int bng_re_roce_mpc_xmit(struct bng_re_dev *rdev, void *cmd, uint cmd_len,
			 void *cmpl, uint cmpl_len, bool poll_cmp)
{
	struct bng_re_mpc_roce_creq_info *creq;
	unsigned long tx_start_time = jiffies;
	struct bng_re_mpc_diag_counters *dc;
	struct bng_re_roce_cmd_ctx *ctx;
	unsigned long poll_end_time = 0;
	/*
	 * Defaults to tx_start_time (not 0) so an early exit before the send
	 * loop runs doesn't record a bogus multi-year "latency" sample
	 * (poll_end_time - 0) in the perf histogram.
	 */
	unsigned long tx_end_time = jiffies;
	unsigned long max_timeout;
	unsigned long retries = 0;
	bool sent_started = false;
	unsigned long tmo_left;
	ktime_t deadline;
	unsigned long timeout;
	unsigned long flags;
	u16 retry_sleep_ms;
	void *pctx = NULL;
	int pending;
	int old;
	int cnt;
	int rc;

	dev_dbg(rdev_to_dev(rdev), "%s: enter, poll_cmp:%d\n", __func__, poll_cmp);

	creq = &rdev->mpc_roce_creq;

	if (!cmd || !cmpl) {
		dev_err(rdev_to_dev(rdev), "%s: NULL cmd or cmpl\n", __func__);
		return -EINVAL;
	}

	/*
	 * Take the pending reference and check for teardown before touching
	 * any state that teardown frees (tune params, diag counters, stats).
	 * Order the pending increment before the uninstall_pending check;
	 * pairs with the smp_mb() in bng_deinit_mpc_creq() so that either
	 * teardown sees our pending count or we see uninstall_pending.
	 */
	pending = atomic_inc_return(&creq->pending);
	/* Order the pending increment before the uninstall_pending check */
	smp_mb__after_atomic();
	old = atomic_read(&creq->max_pending);
	while (pending > old &&
	       !atomic_try_cmpxchg(&creq->max_pending, &old, pending))
		;

	if (READ_ONCE(creq->bm_mpc_uninstall_pending)) {
		rc = -EHOSTUNREACH;
		dev_warn(rdev_to_dev(rdev), "%s QUIT(0): driver uninit in progress\n",
			 __func__);
		goto exit;
	}

	dc = creq->bm_diag_counters;
	if (!creq->mpc_tune_params || !dc) {
		dev_err(rdev_to_dev(rdev), "%s: MPC channel not initialized\n", __func__);
		rc = -EINVAL;
		goto exit;
	}

	max_timeout = creq->mpc_tune_params->short_timeout;
	retry_sleep_ms = creq->mpc_tune_params->retry_sleep;
	atomic_inc(&dc->bm_mpc_verb_try);

	if (creq->bm_mpc_stall || test_bit(BNG_RE_FLAG_ERR_DEVICE_DETACHED, &rdev->flags) ||
	    READ_ONCE(creq->bm_mpc_uninstall_pending)) {
		rc = -EHOSTUNREACH;
		atomic_inc(&dc->bm_mpc_stalled_err);
		dev_warn(rdev_to_dev(rdev), "%s QUIT(1) as %s:%d or %s:%d or %s:%d",
			 __func__,
			 "mpc stall detected",
			 creq->bm_mpc_stall,
			 "HW FATAL Cond(stall)",
			 test_bit(BNG_RE_FLAG_ERR_DEVICE_DETACHED, &rdev->flags),
			 "driver uninit in progress",
		creq->bm_mpc_uninstall_pending);
		goto exit;
	}

	ctx = kzalloc_obj(*ctx, GFP_ATOMIC);

	if (!ctx) {
		rc = -ENOMEM;
		dev_err(rdev_to_dev(rdev), "%s: ctx alloc failed\n", __func__);
		goto exit;
	}
	refcount_set(&ctx->refcnt, 1);
	ctx->poll_cmp = poll_cmp;
	if (!poll_cmp) {
		init_completion(&ctx->cmp);
		might_sleep();
		retries = creq->mpc_tune_params->max_retries;
		max_timeout = creq->mpc_tune_params->long_timeout;
	}

	do {
		atomic_inc(&dc->bm_mpc_sent_try);
		rc = bng_re_mpc_roce_send(rdev, cmd, cmd_len, (unsigned long)ctx, &pctx);
		if (rc == -EBUSY) {
			atomic_inc(&dc->bm_mpc_sent_started_ebusy);
		} else if (!rc) {
			atomic_inc(&dc->bm_mpc_sent_started_ok);
			sent_started = true;
		} else {
			atomic_inc(&dc->bm_mpc_sent_started_misc_err);
		}

		if (rc != -EBUSY) {
			dev_dbg(rdev_to_dev(rdev), "[%s,%d]: msg %x.%x BREAK: sleep retry remaining: %ld. outst msgs:%d,rc:%d",
				__func__,
				current->pid,
				((u8 *)cmd)[0],
				((u8 *)cmd)[1],
				retries,
				atomic_read(&creq->pending),
				rc);
			break;
		}
		/* -EBUSY: one try per (initial + max_retries); last EBUSY exits here */
		if (!retries) {
			dev_dbg(rdev_to_dev(rdev), "[%s,%d]: msg %x.%x BREAK: no retries left. outst msgs:%d,rc:%d",
				__func__,
				current->pid,
				((u8 *)cmd)[0],
				((u8 *)cmd)[1],
				atomic_read(&creq->pending),
				rc);
			break;
		}
		dev_warn(rdev_to_dev(rdev), "[%s,%d]: msg %x.%x sleep retry remaining: %ld. outstanding msgs:%d",
			 __func__,
			 current->pid,
			 ((u8 *)cmd)[0],
			 ((u8 *)cmd)[1],
			 retries,
			 atomic_read(&creq->pending));
		msleep(retry_sleep_ms);
		retries--;
		if (creq->bm_mpc_stall || test_bit(BNG_RE_FLAG_ERR_DEVICE_DETACHED, &rdev->flags) ||
		    creq->bm_mpc_uninstall_pending
		) {
			rc = -EHOSTUNREACH;
			atomic_inc(&dc->bm_mpc_stalled_err);
			dev_warn(rdev_to_dev(rdev), "%s QUIT(2) as %s:%d or %s:%d or %s:%d",
				 __func__,
				 "mpc stall detected",
				 creq->bm_mpc_stall,
				 "HW FATAL Cond(stall)",
				 test_bit(BNG_RE_FLAG_ERR_DEVICE_DETACHED, &rdev->flags),
				 "driver uninit in progress",
		creq->bm_mpc_uninstall_pending);
			break;
		}
	} while (true);

	tx_end_time = jiffies;

	if (rc)
		goto xmit_done;

	if (poll_cmp) {
		/*
		 * Use ktime, not jiffies: the caller may have IRQs disabled on
		 * the CPU that advances jiffies, and the tick would then never
		 * reach the deadline.
		 */
		deadline = ktime_add_ms(ktime_get(), max_timeout);
		do {
			bool avail = READ_ONCE(ctx->cmpl_available);
			/* make sure completion is available */
			smp_rmb();
			/* check for completion availability */
			if (avail)
				break;

			udelay(9);
			bng_re_mpc_roce_service_creq(rdev, 32);
			if (ktime_compare(ktime_get(), deadline) >= 0) {
				rc = -ETIMEDOUT;
				goto xmit_done;
			}
			if (creq->bm_mpc_stall ||
			    test_bit(BNG_RE_FLAG_ERR_DEVICE_DETACHED, &rdev->flags) ||
			    creq->bm_mpc_uninstall_pending
			) {
				rc = -EHOSTUNREACH;
				atomic_inc(&dc->bm_mpc_stalled_err);
				dev_warn(rdev_to_dev(rdev), "%s QUIT(3) as %s:%d or %s:%d or %s:%d",
					 __func__,
					 "mpc stall detected",
					 creq->bm_mpc_stall,
					 "HW FATAL Cond(stall)",
					 test_bit(BNG_RE_FLAG_ERR_DEVICE_DETACHED, &rdev->flags),
					 "driver uninit in progress",
					 creq->bm_mpc_uninstall_pending);
				goto xmit_done;
			}
		} while (true);
	} else {
		if (max_timeout < 100) {
			dev_err(rdev_to_dev(rdev),
				"%s: long_timeout (%lu ms) < 100; poll_cmp=false wait loop is underspecified\n",
				__func__, max_timeout);
		}
		/*
		 * Wait in fixed-size chunks instead of one long wait, so a
		 * stalled/detached device can be noticed and aborted on
		 * before the full timeout elapses.
		 */
		timeout = min_t(unsigned long, max_timeout ?: 1, 100);
		cnt = max_t(int, 1, (int)DIV_ROUND_UP(max_timeout, timeout));

		do {
			tmo_left = wait_for_completion_timeout(&ctx->cmp,
							       msecs_to_jiffies(timeout));
			if (tmo_left)
				break;
			cnt--;
			dev_dbg(rdev_to_dev(rdev), "%s:%d Wait For Completion: iteration:%d\n",
				__func__, current->pid, cnt);
			if (creq->bm_mpc_stall ||
			    test_bit(BNG_RE_FLAG_ERR_DEVICE_DETACHED, &rdev->flags) ||
			    creq->bm_mpc_uninstall_pending) {
				rc = -EHOSTUNREACH;
				atomic_inc(&dc->bm_mpc_stalled_err);
				dev_warn(rdev_to_dev(rdev), "%s QUIT(4) as %s:%d or %s:%d or %s:%d",
					 __func__,
					 "mpc stall detected",
					 creq->bm_mpc_stall,
					 "HW FATAL Cond(stall)",
					 test_bit(BNG_RE_FLAG_ERR_DEVICE_DETACHED, &rdev->flags),
				 "driver uninit in progress",
					 creq->bm_mpc_uninstall_pending);
				goto xmit_done;
			}
		} while (cnt);
		if (!tmo_left) {
			rc = -ETIMEDOUT;
			goto xmit_done;
		}
	}

	memcpy(cmpl, &ctx->roce_cmp, min(cmpl_len, (uint)sizeof(ctx->roce_cmp)));

xmit_done:
	if (rc) {
		int consecutive_errs;

		if (sent_started)
			atomic_inc(&dc->bm_mpc_sent_response_err);

		dev_warn(rdev_to_dev(rdev), "RoCE MP cmd %08x failed with error:%d\n"
			 "verb try:%d,sent try:%d,sent s.ok:%d,ebusy:%d,resp ok:%d,reps err:%d,%s:%d,%s:%d",
			 *((u32 *)cmd), rc,
			 atomic_read(&dc->bm_mpc_verb_try),
			 atomic_read(&dc->bm_mpc_sent_try),
			 atomic_read(&dc->bm_mpc_sent_started_ok),
			 atomic_read(&dc->bm_mpc_sent_started_ebusy),
			 atomic_read(&dc->bm_mpc_sent_response_ok),
			 atomic_read(&dc->bm_mpc_sent_response_err),
			 "pending",
			 atomic_read(&creq->pending),
			 "stalled",
			 atomic_read(&dc->bm_mpc_stalled_err));
		spin_lock_irqsave(&creq->mpc_ctx_lock, flags);
		/*
		 * The slot's last_cons is deliberately left "pending" here:
		 * hardware may still own the TX BDs, so tx_cons must not
		 * advance past the slot (the producer could overwrite them or
		 * reuse the slot while a stale completion is in flight).  A late
		 * completion marks the slot done and unblocks tx_cons; if
		 * firmware never completes it the ring stays blocked and needs
		 * a reset (stall detection only makes the failure fast).
		 *
		 * Only clear the slot's handle if it still points at our own
		 * ctx: if a completion for this command already arrived and
		 * the slot was reused for a new post between the timeout and
		 * this cleanup, pctx now belongs to that new command and
		 * must not be zeroed here.
		 */
		if (pctx && *(unsigned long *)pctx == (unsigned long)ctx)
			*(unsigned long *)pctx = 0;
		spin_unlock_irqrestore(&creq->mpc_ctx_lock, flags);

		if (rc == -EBUSY)
			atomic_inc(&dc->bm_mpc_fatal_ebusy);
		else if (rc == -ETIMEDOUT)
			atomic_inc(&dc->bm_mpc_sent_timeout);
		else
			atomic_inc(&dc->bm_mpc_misc_err);

		/*
		 * Mark the channel stalled once too many commands fail in a
		 * row, so later commands fail fast instead of retrying.  Log
		 * the transition once: consecutive_errs keeps growing on every
		 * later failure while stalled.
		 */
		consecutive_errs = atomic_inc_return(&dc->bm_mpc_consecutive_sent_err);
		if (consecutive_errs > BNG_RE_MPC_ROCE_ERR_THRESHOLD &&
		    !creq->bm_mpc_stall) {
			dev_warn(rdev_to_dev(rdev),
				 "%s:%d consecutive err;MPC ch marked stalled\n",
				 __func__,
				 consecutive_errs);
			creq->bm_mpc_stall = true;
		}
	} else {
		atomic_inc(&dc->bm_mpc_sent_response_ok);
		atomic_set(&dc->bm_mpc_consecutive_sent_err, 0);
	}
	if (refcount_dec_and_test(&ctx->refcnt))
		kfree(ctx);
 exit:
	poll_end_time = jiffies;

	spin_lock_irqsave(&creq->mpc_ctx_lock, flags);
	/* Track available buffer space */
	creq->avail_buffer = bng_re_mpc_tx_avail(creq);
	creq->min_avail_buffer = min(creq->avail_buffer,
				     creq->min_avail_buffer);
	bng_re_mpc_roce_add_perf_stats(rdev,
				       ((u8 *)cmd)[0],
				       ((u8 *)cmd)[1],
				       (u32)jiffies_to_msecs(poll_end_time - tx_end_time));
	spin_unlock_irqrestore(&creq->mpc_ctx_lock, flags);
	bng_re_print_mpc_msg(rdev, cmd, cmd_len, tx_start_time,
			     tx_end_time, poll_end_time, rc, retries);
	/* Drop the pending reference last: teardown frees the state used above */
	atomic_dec(&creq->pending);
	return rc;
}

/**
 * bng_re_mpc_rings_alloc - Allocate MPC TX and CQ rings with firmware
 * @rdev: RoCE device
 *
 * Must be called after the MPC TX and CQ HWQs are allocated via
 * bng_re_alloc_init_hwq(). Issues HWRM_RING_ALLOC for L2 completion then TX
 * (MPC primate channel), wiring CQ ring id and page tables.
 *
 * Return: 0 on success, negative errno from firmware or %-ENODEV if detached.
 */
int bng_re_mpc_rings_alloc(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	struct bng_re_chip_ctx *cctx = rdev->chip_ctx;
	struct hwrm_ring_alloc_input req = {0};
	struct hwrm_ring_alloc_output resp;
	struct bnge_fw_msg fw_msg = {};
	int cq_pages, tx_pages;
	int rc;

	dev_dbg(rdev_to_dev(rdev), "%s: %p", __func__, rdev);

	if (test_bit(BNG_RE_FLAG_ERR_DEVICE_DETACHED, &rdev->flags)) {
		dev_err(rdev_to_dev(rdev), "%s: device detached\n", __func__);
		return -ENODEV;
	}

	cq_pages = creq->cq_hwq.pbl[creq->cq_hwq.level].pg_count;
	tx_pages = creq->tx_hwq.pbl[creq->tx_hwq.level].pg_count;

	/* 1. Allocate CQ (completion) ring first */
	bng_re_init_hwrm_hdr((struct input *)&req, HWRM_RING_ALLOC);
	req.ring_type = RING_ALLOC_REQ_RING_TYPE_L2_CMPL;
	req.length = cpu_to_le32(creq->cq_ring_mask + 1);
	req.logical_id = cpu_to_le16(creq->bm_lr_index);
	req.page_tbl_addr = cpu_to_le64(creq->cq_hwq.pbl[BNG_PBL_LVL_0].pg_map_arr[0]);
	if (cq_pages > 1) {
		req.page_size = BNGE_PAGE_SHIFT;
		req.page_tbl_depth = 1;
	} else {
		req.page_size = 4;
		req.page_tbl_depth = 0;
	}
	req.fbo = 0;

	req.enables = cpu_to_le32(RING_ALLOC_REQ_ENABLES_NQ_RING_ID_VALID);

	req.nq_ring_id = cpu_to_le16(creq->bm_nq_ring_id);
	if (cctx->modes.st_tag_supported) {
		req.steering_tag = cpu_to_le16(BNG_RE_STEERING_TO_HOST);
		req.enables |= cpu_to_le32(RING_ALLOC_REQ_ENABLES_STEERING_TAG_VALID);
	}
	req.flags |=
		cpu_to_le16(RING_ALLOC_REQ_FLAGS_DISABLE_CQ_OVERFLOW_DETECTION);

	bng_re_fill_fw_msg(&fw_msg, (void *)&req, sizeof(req), (void *)&resp,
			   sizeof(resp), BNGE_DFLT_HWRM_CMD_TIMEOUT);
	rc = bnge_send_msg(rdev->aux_dev, &fw_msg);
	if (rc) {
		dev_err(rdev_to_dev(rdev), "%s: CQ ring alloc failed rc=%d\n",
			__func__, rc);
		return rc;
	}
	creq->cq_ring_id = (u16)le32_to_cpu(resp.ring_id);
	dev_dbg(rdev_to_dev(rdev), "%s: CQ ring_id=0x%x\n", __func__, creq->cq_ring_id);

	/* 2. Allocate TX ring (associated with CQ) */
	memset(&req, 0, sizeof(req));
	bng_re_init_hwrm_hdr((void *)&req, HWRM_RING_ALLOC);
	req.ring_type = RING_ALLOC_REQ_RING_TYPE_TX;
	req.length = cpu_to_le32(creq->tx_ring_mask + 1);
	req.logical_id = cpu_to_le16(creq->bm_lr_index);
	req.cmpl_ring_id = cpu_to_le16(creq->cq_ring_id);
	req.stat_ctx_id = cpu_to_le32(creq->bm_stat_index);
	req.page_tbl_addr = cpu_to_le64(creq->tx_hwq.pbl[BNG_PBL_LVL_0].pg_map_arr[0]);
	if (tx_pages > 1) {
		req.page_size = BNGE_PAGE_SHIFT;
		req.page_tbl_depth = 1;
	} else {
		req.page_size = 4;
		req.page_tbl_depth = 0;
	}
	req.fbo = 0;
	req.enables = cpu_to_le32(RING_ALLOC_REQ_ENABLES_MPC_CHNLS_TYPE);
	req.mpc_chnls_type = RING_ALLOC_REQ_MPC_CHNLS_TYPE_PRIMATE;
	if (cctx->modes.st_tag_supported) {
		req.steering_tag = cpu_to_le16(BNG_RE_STEERING_TO_HOST);
		req.enables |= cpu_to_le32(RING_ALLOC_REQ_ENABLES_STEERING_TAG_VALID);
	}

	bng_re_fill_fw_msg(&fw_msg, (void *)&req, sizeof(req), (void *)&resp,
			   sizeof(resp), BNGE_DFLT_HWRM_CMD_TIMEOUT);
	rc = bnge_send_msg(rdev->aux_dev, &fw_msg);

	if (rc) {
		dev_err(rdev_to_dev(rdev), "%s: TX ring alloc failed rc=%d\n",
			__func__, rc);
		bng_re_net_ring_free(rdev, creq->cq_ring_id,
				     RING_FREE_REQ_RING_TYPE_L2_CMPL);
		creq->cq_ring_id = INVALID_HW_RING_ID;
		return rc;
	}
	creq->tx_ring_id = le32_to_cpu(resp.ring_id);
	dev_dbg(rdev_to_dev(rdev), "%s: TX ring_id=0x%x\n", __func__, creq->tx_ring_id);

	dev_dbg(rdev_to_dev(rdev),
		"mpc rings: cq_ring_id=0x%x tx_ring_id=0x%x lr_index=%u nq_ring_id=%u stat_index=%u\n",
		creq->cq_ring_id, creq->tx_ring_id, creq->bm_lr_index,
		creq->bm_nq_ring_id, creq->bm_stat_index);

	return 0;
}

/**
 * bng_re_mpc_rings_free - Free MPC TX and CQ rings with firmware
 * @rdev: RoCE device
 *
 * Frees the TX ring first when allocated, then the L2 completion ring.
 */
void bng_re_mpc_rings_free(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;

	dev_dbg(rdev_to_dev(rdev), "%s: %p", __func__, creq);

	if (creq->tx_ring_id != INVALID_HW_RING_ID_32BIT) {
		bng_re_net_ring_free(rdev, creq->tx_ring_id,
				     RING_FREE_REQ_RING_TYPE_TX);
		creq->tx_ring_id = INVALID_HW_RING_ID_32BIT;
	}
	if (creq->cq_ring_id != INVALID_HW_RING_ID) {
		bng_re_net_ring_free(rdev, creq->cq_ring_id,
				     RING_FREE_REQ_RING_TYPE_L2_CMPL);
		creq->cq_ring_id = INVALID_HW_RING_ID;
	}
}

/******************************************************
 * Stats section                                       *
 *****************************************************/

/**
 * bng_re_mpc_roce_alloc_stats - Allocate MPC performance statistics structures
 * @rdev: RoCE device
 *
 * Allocates latency histograms and per-verb latency ring buffers under
 * mpc_roce_creq.bm_stats_info. Enables stats only if every allocation succeeds;
 * otherwise stats are disabled and 0 is returned.
 *
 * Return: 0 on success, %-ENOMEM on failure (partial allocations freed).
 */
int bng_re_mpc_roce_alloc_stats(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_stats_info *p;

	p = vzalloc(sizeof(*p));
	if (!p)
		return -ENOMEM;

	p->bms_stats_enabled = false;
	p->bms_qp_modify_stats = vzalloc(sizeof(u64) * BNG_RE_MPC_MAX_STAT_INDEX);
	p->bms_ah_modify_stats = vzalloc(sizeof(u64) * BNG_RE_MPC_MAX_STAT_INDEX);
	p->bms_other_stats = vzalloc(sizeof(u64) * BNG_RE_MPC_MAX_STAT_INDEX);
	p->bms_lat_slab_sec = vzalloc(sizeof(u32) *
				      BNG_RE_MPC_MAX_LATENCY_SEC_SLAB_INDEX);
	p->bms_lat_slab_msec = vzalloc(sizeof(u32) *
				       BNG_RE_MPC_MAX_LATENCY_MSEC_SLAB_INDEX);
	rdev->mpc_roce_creq.bm_stats_info = p;

	if (p->bms_qp_modify_stats &&
	    p->bms_ah_modify_stats &&
	    p->bms_other_stats &&
	    p->bms_lat_slab_sec &&
	    p->bms_lat_slab_msec) {
		p->bms_stats_enabled = true;
		return 0;
	}
	/* Stats are optional diagnostics; run without them rather than fail probe */
	bng_re_mpc_roce_free_stats(rdev);
	dev_warn(rdev_to_dev(rdev), "MPC perf stats disabled: allocation failed\n");
	return 0;
}

/**
 * bng_re_mpc_roce_free_stats - Free MPC performance statistics
 * @rdev: RoCE device
 */
void bng_re_mpc_roce_free_stats(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_stats_info *p = rdev->mpc_roce_creq.bm_stats_info;

	if (!p)
		return;

	if (p->bms_qp_modify_stats)
		vfree(p->bms_qp_modify_stats);
	if (p->bms_ah_modify_stats)
		vfree(p->bms_ah_modify_stats);
	if (p->bms_other_stats)
		vfree(p->bms_other_stats);
	if (p->bms_lat_slab_sec)
		vfree(p->bms_lat_slab_sec);
	if (p->bms_lat_slab_msec)
		vfree(p->bms_lat_slab_msec);

	vfree(p);
	rdev->mpc_roce_creq.bm_stats_info = NULL;
}

/**
 * bng_re_mpc_roce_add_perf_stats - Record one MPC round-trip latency sample
 * @rdev: RoCE device
 * @req_type: MPC command header req_type
 * @req_subtype: MPC command header req_subtype
 * @latency_msec: Elapsed time from post to completion, in milliseconds
 *
 * Updates second- and millisecond-resolution histograms and stores
 * the latency in the rotating sample array for QP modify, AH modify, or other.
 */
void bng_re_mpc_roce_add_perf_stats(struct bng_re_dev *rdev,
				    u8 req_type,
				    u8 req_subtype,
				    u32 latency_msec)
{
	struct bng_re_mpc_roce_stats_info *p =
		rdev->mpc_roce_creq.bm_stats_info;
	u64 *dest_stats_ptr = NULL;
	u32 dest_stats_id;

	if (!p || !p->bms_stats_enabled)
		return;

	if (latency_msec / 1000 < BNG_RE_MPC_MAX_LATENCY_SEC_SLAB_INDEX)
		p->bms_lat_slab_sec[latency_msec / 1000]++;

	if (latency_msec < BNG_RE_MPC_MAX_LATENCY_MSEC_SLAB_INDEX)
		p->bms_lat_slab_msec[latency_msec]++;

	if (req_type == MPC_CMD_HDR_REQ_TYPE_RCA &&
	    req_subtype == MPC_CMD_HDR_REQ_SUB_TYPE_RCA_QP_MODIFY) {
		dest_stats_id = p->bms_qp_modify_stats_id++;
		dest_stats_id = dest_stats_id % BNG_RE_MPC_MAX_STAT_INDEX;
		dest_stats_ptr = &p->bms_qp_modify_stats[dest_stats_id];
	} else if (((req_type == MPC_CMD_HDR_REQ_TYPE_RCA) ||
		    (req_type == MPC_CMD_HDR_REQ_TYPE_PFVF)) &&
		   (req_subtype == MPC_CMD_HDR_REQ_SUB_TYPE_RCA_AH_MODIFY)) {
		dest_stats_id = p->bms_ah_modify_stats_id++;
		dest_stats_id = dest_stats_id % BNG_RE_MPC_MAX_STAT_INDEX;
		dest_stats_ptr = &p->bms_ah_modify_stats[dest_stats_id];
	} else {
		dest_stats_id = p->bms_other_stats_id++;
		dest_stats_id = dest_stats_id % BNG_RE_MPC_MAX_STAT_INDEX;
		dest_stats_ptr = &p->bms_other_stats[dest_stats_id];
	}
	if (dest_stats_ptr)
		*dest_stats_ptr = latency_msec;
}

/**
 * bng_re_mpc_roce_diag_counters_debugfs_show - Print MPC diagnostic counters to seq_file
 * @rdev: RoCE device
 * @s: debugfs seq_file output
 *
 * Return: 0 on success, %-ENOMEM if diagnostic counters are not allocated.
 */
int bng_re_mpc_roce_diag_counters_debugfs_show(struct bng_re_dev *rdev,
					       struct seq_file *s)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	struct bng_re_mpc_diag_counters *mpc_diag_counters =
		creq->bm_diag_counters;

	if (!mpc_diag_counters)
		return -ENOMEM;

	seq_printf(s,
		   "%s:\n%s: %d\n%s: %d\n%s: %d\n%s: %d\n%s: %d\n%s: %d\n",
		   "RoCE MP cmd stats",
		   "verb try",
		   atomic_read(&mpc_diag_counters->bm_mpc_verb_try),
		   "sent try",
		   atomic_read(&mpc_diag_counters->bm_mpc_sent_try),
		   "sent s.ok",
		   atomic_read(&mpc_diag_counters->bm_mpc_sent_started_ok),
		   "ebusy",
		   atomic_read(&mpc_diag_counters->bm_mpc_sent_started_ebusy),
		   "sent s.misc err",
		   atomic_read(&mpc_diag_counters->bm_mpc_sent_started_misc_err),
		   "resp ok",
		   atomic_read(&mpc_diag_counters->bm_mpc_sent_response_ok));
	seq_printf(s,
		   "%s: %d\n%s: %d\n%s: %d\n%s: %u\n%s: %u\n",
		   "resp err",
		   atomic_read(&mpc_diag_counters->bm_mpc_sent_response_err),
		   "pending",
		   atomic_read(&creq->pending),
		   "max_pending",
		   atomic_read(&creq->max_pending),
		   "avail_buf",
		   creq->avail_buffer,
		   "min_avail_buf",
		   creq->min_avail_buffer);
	seq_puts(s, ".... MP cmd stats:\n");
	seq_printf(s, "fatal ebusy: %d\nsent timeout: %d\nmisc err: %d\n",
		   atomic_read(&mpc_diag_counters->bm_mpc_fatal_ebusy),
		   atomic_read(&mpc_diag_counters->bm_mpc_sent_timeout),
		   atomic_read(&mpc_diag_counters->bm_mpc_misc_err));
	seq_printf(s, "consecutive errs: %d\nchannel stalled: %d\nstalled errs:%d\n",
		   atomic_read(&mpc_diag_counters->bm_mpc_consecutive_sent_err),
		   creq->bm_mpc_stall,
		   atomic_read(&mpc_diag_counters->bm_mpc_stalled_err));

	return 0;
}

/**
 * bng_re_mpc_roce_perf_debugfs_show - Print MPC latency / perf stats to seq_file
 * @rdev: RoCE device
 * @s: debugfs seq_file output
 * @level: Verbosity (0 = slabs in seconds only; 1 adds msec slabs; 3 adds per-slot
 *	   totals; 10+ dumps each index line for QP/AH/other arrays)
 *
 * Return: 0 on success, %-ENOMEM if stats are disabled or missing.
 */
int bng_re_mpc_roce_perf_debugfs_show(struct bng_re_dev *rdev,
				      struct seq_file *s,
				      u8 level)
{
	struct bng_re_mpc_roce_stats_info *p = rdev->mpc_roce_creq.bm_stats_info;
	u64 qp_modify_total_msec = 0;
	u64 ah_modify_total_msec = 0;
	u64 other_total_msec = 0;
	int qp_modify_total = 0;
	int ah_modify_total = 0;
	bool add_entry = false;
	int other_total = 0;
	int i = 0;

	seq_puts(s, "==\n");

	seq_printf(s, "bng_re mpc roce perf stats enabled:%s\n",
		   (p && p->bms_stats_enabled) ? "Enabled" : "Disabled");

	if (!(p && p->bms_stats_enabled))
		return -ENOMEM;

	for (i = 0; i < BNG_RE_MPC_MAX_LATENCY_SEC_SLAB_INDEX; i++) {
		if (p->bms_lat_slab_sec[i])
			seq_printf(s, "\tlatency_slab [%d - %d] sec = %d\n",
				   i, i + 1, p->bms_lat_slab_sec[i]);
	}
	if (level < 1)
		goto exit;

	seq_puts(s, "==\n");
	for (i = 0; i < BNG_RE_MPC_MAX_LATENCY_MSEC_SLAB_INDEX; i++) {
		if (p->bms_lat_slab_msec[i])
			seq_printf(s, "\tlatency_slab [%d - %d] msec = %d\n",
				   i, i + 1, p->bms_lat_slab_msec[i]);
	}

	if (level < 3)
		goto exit;

	seq_puts(s, "==\n");
	for (i = 0; i < BNG_RE_MPC_MAX_STAT_INDEX; i++) {
		if (p->bms_qp_modify_stats[i] > 0) {
			qp_modify_total++;
			qp_modify_total_msec += p->bms_qp_modify_stats[i];
			add_entry = true;
		}
		if (p->bms_ah_modify_stats[i] > 0) {
			ah_modify_total++;
			ah_modify_total_msec += p->bms_ah_modify_stats[i];
			add_entry = true;
		}
		if (p->bms_other_stats[i] > 0) {
			other_total++;
			other_total_msec += p->bms_other_stats[i];
			add_entry = true;
		}

		if (level >= 10) {
			if (add_entry)
				seq_printf(s, "<qp_modify> %lld <ah_modify> %lld <other> %lld\n",
					   p->bms_qp_modify_stats[i],
					   p->bms_ah_modify_stats[i],
					   p->bms_other_stats[i]);
		}

		add_entry = false;
	}

	seq_puts(s, "==\n");
	seq_printf(s, "Total qp_modify %d in msec %lld\n",
		   qp_modify_total, qp_modify_total_msec);
	seq_printf(s, "Total ah_modify %d in msec %lld\n",
		   ah_modify_total, ah_modify_total_msec);
	seq_printf(s, "Total other %d in msec %lld\n",
		   other_total, other_total_msec);
exit:
	seq_puts(s, "\n");

	return 0;
}

/**
 * bng_re_mpc_roce_perf_debugfs_clear - Zero MPC perf histograms and sample arrays
 * @rdev: RoCE device
 */
void bng_re_mpc_roce_perf_debugfs_clear(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_roce_stats_info *p = rdev->mpc_roce_creq.bm_stats_info;
	int i;

	if (!(p && p->bms_stats_enabled))
		return;

	for (i = 0; i < BNG_RE_MPC_MAX_LATENCY_MSEC_SLAB_INDEX; i++)
		p->bms_lat_slab_msec[i] = 0;

	for (i = 0; i < BNG_RE_MPC_MAX_LATENCY_SEC_SLAB_INDEX; i++)
		p->bms_lat_slab_sec[i] = 0;

	for (i = 0; i < BNG_RE_MPC_MAX_STAT_INDEX; i++) {
		p->bms_qp_modify_stats[i] = 0;
		p->bms_ah_modify_stats[i] = 0;
		p->bms_other_stats[i] = 0;
	}
}

/**
 * bng_re_mpc_roce_diag_counters_clear - Reset MPC xmit/diagnostic atomics to zero
 * @rdev: RoCE device
 */
void bng_re_mpc_roce_diag_counters_clear(struct bng_re_dev *rdev)
{
	struct bng_re_mpc_diag_counters *mpc_diag_counters =
					rdev->mpc_roce_creq.bm_diag_counters;

	if (!mpc_diag_counters)
		return;

	atomic_set(&mpc_diag_counters->bm_mpc_verb_try, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_sent_try, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_sent_started_ok, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_sent_started_ebusy, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_sent_started_misc_err, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_sent_response_ok, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_sent_response_err, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_fatal_ebusy, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_sent_timeout, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_misc_err, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_consecutive_sent_err, 0);
	atomic_set(&mpc_diag_counters->bm_mpc_stalled_err, 0);
}

/**
 * bng_re_snapdump_mpc_stats - Collect MPC performance and latency stats for coredump.
 * @rdev:	RoCE device
 * @buf:	Dump buffer
 * @buf_len:	Buffer length
 * Returns:	Number of bytes written
 */
u32 bng_re_snapdump_mpc_stats(struct bng_re_dev *rdev, void *buf, u32 buf_len)
{
	struct bng_re_mpc_roce_creq_info *creq = &rdev->mpc_roce_creq;
	struct bng_re_mpc_roce_stats_info *p = creq->bm_stats_info;
	struct bng_re_mpc_diag_counters *mpc_diag =
		creq->bm_diag_counters;
	u32 len = 0;
	int i;

	dev_dbg(rdev_to_dev(rdev), "%s: buf_len:%d\n", __func__, buf_len);

	/* Collect MPC perf stats if enabled */
	if (p && p->bms_stats_enabled) {
		len += snprintf(buf + len, buf_len - len, "==\n");
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len,
				"bnge mpc roce perf stats enabled:%s\n",
				p->bms_stats_enabled ? "Enabled" : "Disabled");
		if (len >= buf_len)
			return len;

		for (i = 0; i < BNG_RE_MPC_MAX_LATENCY_SEC_SLAB_INDEX; i++) {
			if (p->bms_lat_slab_sec[i]) {
				len += snprintf(buf + len, buf_len - len,
						"\tlatency_slab [%d - %d] sec = %d\n",
						i, i + 1, p->bms_lat_slab_sec[i]);
				if (len >= buf_len)
					return len;
			}
		}

		len += snprintf(buf + len, buf_len - len, "==\n");
		if (len >= buf_len)
			return len;

		for (i = 0; i < BNG_RE_MPC_MAX_LATENCY_MSEC_SLAB_INDEX; i++) {
			if (p->bms_lat_slab_msec[i]) {
				len += snprintf(buf + len, buf_len - len,
						"\tlatency_slab [%d - %d] msec = %d\n",
						i, i + 1, p->bms_lat_slab_msec[i]);
				if (len >= buf_len)
					return len;
			}
		}
	}

	/* Collect MPC diagnostic counters */
	if (mpc_diag) {
		len += snprintf(buf + len, buf_len - len, "RoCE MP cmd stats:\n");
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "verb try: %d\n",
				atomic_read(&mpc_diag->bm_mpc_verb_try));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "sent try: %d\n",
				atomic_read(&mpc_diag->bm_mpc_sent_try));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "sent s.ok: %d\n",
				atomic_read(&mpc_diag->bm_mpc_sent_started_ok));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "pending: %d\n",
				atomic_read(&creq->pending));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "max_pending: %d\n",
				atomic_read(&creq->max_pending));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "avail_buf: %u\n",
				creq->avail_buffer);
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "min_avail_buf: %u\n",
				creq->min_avail_buffer);
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "ebusy: %d\n",
				atomic_read(&mpc_diag->bm_mpc_sent_started_ebusy));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "sent s.misc err: %d\n",
				atomic_read(&mpc_diag->bm_mpc_sent_started_misc_err));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "resp ok: %d\n",
				atomic_read(&mpc_diag->bm_mpc_sent_response_ok));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "resp err: %d\n",
				atomic_read(&mpc_diag->bm_mpc_sent_response_err));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, ".... MP cmd stats:\n");
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "fatal ebusy: %d\n",
				atomic_read(&mpc_diag->bm_mpc_fatal_ebusy));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "sent timeout: %d\n",
				atomic_read(&mpc_diag->bm_mpc_sent_timeout));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "misc err: %d\n",
				atomic_read(&mpc_diag->bm_mpc_misc_err));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "consecutive sent err: %d\n",
				atomic_read(&mpc_diag->bm_mpc_consecutive_sent_err));
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "channel stalled: %d\n",
				creq->bm_mpc_stall);
		if (len >= buf_len)
			return len;

		len += snprintf(buf + len, buf_len - len, "stalled err: %d\n",
				atomic_read(&mpc_diag->bm_mpc_stalled_err));
		if (len >= buf_len)
			return len;
	}

	return len;
}
