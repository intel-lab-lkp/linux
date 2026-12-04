// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Broadcom.
//
#include <linux/interrupt.h>
#include <linux/types.h>
#include <linux/io.h>
#include <rdma/bng_re-abi.h>

#include "bng_res.h"
#include "bng_sp.h"
#include "bng_fp.h"
#include "bng_re.h"
#include "bng_verbs.h"

void bng_fp_req_notify_cq(struct bng_sp_cq *cq, u32 arm_type)
{
	cq->dbinfo.toggle = cq->toggle;

	if (arm_type)
		bng_re_ring_db(&cq->dbinfo, arm_type);
}

/*
 * Called with nq->hwq.lock held. The NQE handle indexes nq->cq_xa, so an
 * NQE for an untracked CQ is dropped.
 */
static void bng_fp_process_cqn(struct bng_re_nq *nq, struct nq_cn *nqcne)
{
	struct bng_sp_cq *sp_cq;
	struct bng_re_cq *cq;
	unsigned long flags;
	u64 q_handle;

	q_handle = le32_to_cpu(nqcne->cq_handle_low);
	q_handle |= (u64)le32_to_cpu(nqcne->cq_handle_high) << 32;
	sp_cq = xa_load(&nq->cq_xa, q_handle);
	if (!sp_cq)
		return;
	cq = container_of(sp_cq, struct bng_re_cq, sp_cq);

	/*
	 * HW disables arming after it posts a CQ notification. Re-enable it
	 * with the new toggle, which the next ARM doorbell must carry. Hold
	 * cq_lock, which serializes dbinfo with req_notify_cq() and with a
	 * resize switching the CQ ring; drop it before comp_handler(), which
	 * may re-arm the CQ.
	 */
	spin_lock_irqsave(&cq->cq_lock, flags);
	sp_cq->toggle = (le16_to_cpu(nqcne->type) & NQ_CN_TOGGLE_MASK) >>
			NQ_CN_TOGGLE_SFT;
	sp_cq->dbinfo.toggle = sp_cq->toggle;
	bng_re_armen_db(&sp_cq->dbinfo, DBC_DBC_TYPE_CQ_ARMENA);
	spin_unlock_irqrestore(&cq->cq_lock, flags);

	if (!cq->ib_cq.comp_handler)
		return;

	/* Call the ULP unlocked; nq_users makes untrack wait for it */
	atomic_inc(&sp_cq->nq_users);
	spin_unlock_bh(&nq->hwq.lock);
	cq->ib_cq.comp_handler(&cq->ib_cq, cq->ib_cq.cq_context);
	if (atomic_dec_and_test(&sp_cq->nq_users))
		wake_up_var(&sp_cq->nq_users);
	spin_lock_bh(&nq->hwq.lock);
}

/* Runs in softirq context, from system_bh_wq */
static void bng_fp_service_nq(struct work_struct *work)
{
	struct bng_re_nq *nq = container_of(work, struct bng_re_nq, nq_work);
	struct bng_re_hwq *hwq = &nq->hwq;
	int budget = nq->budget;
	struct nq_base *nqe;
	u16 type;

	spin_lock_bh(&hwq->lock);
	while (budget) {
		nqe = bng_re_get_qe(hwq, hwq->cons, NULL);
		if (!NQE_CMP_VALID(nqe, nq->nq_db.dbinfo.flags))
			break;

		/*
		 * The valid test of the entry must be done first before
		 * reading any further.
		 */
		dma_rmb();

		type = le16_to_cpu(nqe->info10_type) & NQ_BASE_TYPE_MASK;
		switch (type) {
		case NQ_BASE_TYPE_CQ_NOTIFICATION:
			bng_fp_process_cqn(nq, (struct nq_cn *)nqe);
			break;
		default:
			dev_dbg(&nq->pdev->dev,
				"FP: unhandled NQE type %#x\n", type);
			break;
		}
		bng_re_hwq_incr_cons(hwq->max_elements, &hwq->cons, 1,
				     &nq->nq_db.dbinfo.flags);
		budget--;
	}

	if (!nq->requested) {
		/* Stopping: update the consumer index, keep the NQ unarmed */
		bng_re_ring_nq_db(&nq->nq_db.dbinfo, nq->res->cctx, false);
	} else if (!budget) {
		/* Budget exhausted: update the consumer index, poll again */
		bng_re_ring_nq_db(&nq->nq_db.dbinfo, nq->res->cctx, false);
		queue_work(system_bh_wq, &nq->nq_work);
	} else {
		bng_re_ring_nq_db(&nq->nq_db.dbinfo, nq->res->cctx, true);
	}
	spin_unlock_bh(&hwq->lock);
}

static irqreturn_t bng_fp_nq_irq(int irq, void *dev_instance)
{
	struct bng_re_nq *nq = dev_instance;

	queue_work(system_bh_wq, &nq->nq_work);
	return IRQ_HANDLED;
}

static void bng_fp_map_nq_db(struct bng_re_nq *nq, u32 reg_offt)
{
	struct bng_re_reg_desc *dbreg = &nq->res->dpi_tbl.ucreg;
	struct bng_re_nq_db *nq_db = &nq->nq_db;

	nq_db->reg.bar_id = dbreg->bar_id;
	nq_db->reg.bar_base = dbreg->bar_base;
	nq_db->reg.bar_reg = dbreg->bar_reg + reg_offt;
	nq_db->reg.len = sizeof(u64);

	nq_db->dbinfo.db = nq_db->reg.bar_reg;
	nq_db->dbinfo.hwq = &nq->hwq;
	nq_db->dbinfo.xid = nq->ring_id;
	nq_db->dbinfo.seed = nq->ring_id;
	nq_db->dbinfo.flags = 0;
	spin_lock_init(&nq_db->dbinfo.lock);
	nq_db->dbinfo.res = nq->res;
}

static int bng_fp_start_nq_irq(struct bng_re_nq *nq, int nq_idx,
			       int msix_vec)
{
	int rc;

	nq->name = kasprintf(GFP_KERNEL, "bng_re-nq-%d@pci:%s", nq_idx,
			     pci_name(nq->pdev));
	if (!nq->name)
		return -ENOMEM;

	nq->msix_vec = msix_vec;
	INIT_WORK(&nq->nq_work, bng_fp_service_nq);
	rc = request_irq(nq->msix_vec, bng_fp_nq_irq, 0, nq->name, nq);
	if (rc) {
		kfree(nq->name);
		nq->name = NULL;
		return rc;
	}

	/* Arm the NQ under hwq.lock, against the NQ work */
	spin_lock_bh(&nq->hwq.lock);
	nq->requested = true;
	bng_re_ring_nq_db(&nq->nq_db.dbinfo, nq->res->cctx, true);
	spin_unlock_bh(&nq->hwq.lock);
	return 0;
}

static void bng_fp_stop_nq_irq(struct bng_re_nq *nq)
{
	if (!nq->requested)
		return;

	/* Under hwq.lock, so the NQ work neither re-arms nor requeues */
	spin_lock_bh(&nq->hwq.lock);
	nq->requested = false;
	bng_re_ring_nq_db(&nq->nq_db.dbinfo, nq->res->cctx, false);
	spin_unlock_bh(&nq->hwq.lock);
	synchronize_irq(nq->msix_vec);
	free_irq(nq->msix_vec, nq);
	cancel_work_sync(&nq->nq_work);
	kfree(nq->name);
	nq->name = NULL;
}

/* NQ resource management functions */
static void bng_fp_free_nq(struct bng_re_res *res, struct bng_re_nq *nq)
{
	if (!nq)
		return;

	xa_destroy(&nq->cq_xa);
	bng_re_free_hwq(res, &nq->hwq);
	nq->pdev = NULL;
	nq->res = NULL;
}

static int bng_fp_alloc_nq(struct bng_re_res *res, struct bng_re_nq *nq)
{
	struct bng_re_hwq_attr hwq_attr = {};
	struct bng_re_sg_info sginfo = {};

	nq->pdev = res->pdev;
	nq->res = res;
	/* CQ handles start at 1 */
	xa_init_flags(&nq->cq_xa, XA_FLAGS_ALLOC1 | XA_FLAGS_LOCK_BH);
	if (!nq->hwq.max_elements ||
	    nq->hwq.max_elements > BNG_NQE_MAX_CNT)
		nq->hwq.max_elements = BNG_NQE_MAX_CNT;

	sginfo.pgsize = PAGE_SIZE;
	sginfo.pgshft = PAGE_SHIFT;
	hwq_attr.res = res;
	hwq_attr.sginfo = &sginfo;
	hwq_attr.depth = nq->hwq.max_elements;
	hwq_attr.stride = sizeof(struct nq_base);
	hwq_attr.type = BNG_HWQ_TYPE_QUEUE;
	if (bng_re_alloc_init_hwq(&nq->hwq, &hwq_attr)) {
		dev_err(&nq->pdev->dev, "FP NQ allocation failed");
		return -ENOMEM;
	}
	nq->budget = BNG_NQ_BUDGET_DEFAULT;
	return 0;
}

/* Free the NQ memory only once FW has released the ring */
static void bng_fp_release_nq(struct bng_re_dev *rdev, struct bng_re_nq *nq)
{
	if (bng_re_net_ring_free(rdev, nq->ring_id,
				 RING_ALLOC_REQ_RING_TYPE_NQ) &&
	    !pci_channel_offline(rdev->bng_res.pdev)) {
		ibdev_err(&rdev->ibdev, "Failed to free NQ ring %#x, leaking it",
			  nq->ring_id);
		return;
	}
	bng_fp_free_nq(&rdev->bng_res, nq);
}

static void bng_fp_destroy_nq(struct bng_re_dev *rdev, struct bng_re_nq *nq)
{
	bng_fp_stop_nq_irq(nq);
	bng_fp_release_nq(rdev, nq);
	nq->ring_id = 0xffff;
}

int bng_fp_alloc_nq_res(struct bng_re_dev *rdev)
{
	struct bng_re_ring_attr rattr = {};
	int num_vec_created = 0;
	int rc, i;
	u8 type = RING_ALLOC_REQ_RING_TYPE_NQ;

	for (i = 0; i < rdev->nqr->num_msix - BNG_RE_MAX_RSVD_IRQ; i++) {
		struct bnge_msix_info *msix;
		struct bng_re_nq *nq;

		nq = &rdev->nqr->nq[i];
		msix = &rdev->nqr->msix_entries[i + BNG_RE_MAX_RSVD_IRQ];
		nq->hwq.max_elements = BNG_NQE_MAX_CNT;
		rc = bng_fp_alloc_nq(&rdev->bng_res, nq);
		if (rc) {
			ibdev_err(&rdev->ibdev, "Alloc Failed NQ%d rc:%#x",
				  i, rc);
			goto free_nq;
		}

		rattr.dma_arr = nq->hwq.pbl[BNG_PBL_LVL_0].pg_map_arr;
		rattr.pages = nq->hwq.pbl[rdev->nqr->nq[i].hwq.level].pg_count;
		rattr.type = type;
		rattr.mode = RING_ALLOC_REQ_INT_MODE_MSIX;
		rattr.depth = BNG_NQE_MAX_CNT - 1;
		rattr.lrid = msix->ring_idx;
		rc = bng_re_net_ring_alloc(rdev, &rattr, &nq->ring_id);
		if (rc) {
			ibdev_err(&rdev->ibdev,
				  "Failed to allocate NQ fw id with rc = 0x%x",
				  rc);
			/* On HWRM timeout (-EBUSY) FW may own the ring */
			if (rc != -EBUSY ||
			    pci_channel_offline(rdev->bng_res.pdev))
				bng_fp_free_nq(&rdev->bng_res, nq);
			goto free_nq;
		}

		/* Service the NQ so CQ notifications reach comp_handler() */
		bng_fp_map_nq_db(nq, msix->db_offset);
		rc = bng_fp_start_nq_irq(nq, i, msix->vector);
		if (rc) {
			ibdev_err(&rdev->ibdev,
				  "Failed to request NQ%d irq rc = %d", i, rc);
			bng_fp_release_nq(rdev, nq);
			goto free_nq;
		}
		num_vec_created++;
	}
	return 0;
free_nq:
	for (i = num_vec_created - 1; i >= 0; i--)
		bng_fp_destroy_nq(rdev, &rdev->nqr->nq[i]);
	return rc;
}

void bng_fp_free_nq_res(struct bng_re_dev *rdev)
{
	int i;

	for (i = 0; i < rdev->nqr->num_msix - BNG_RE_MAX_RSVD_IRQ; i++)
		bng_fp_destroy_nq(rdev, &rdev->nqr->nq[i]);
}
