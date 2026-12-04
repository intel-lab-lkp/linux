// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.

#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/pci.h>

#include "bng_re.h"
#include "bng_res.h"
#include "bng_sp.h"
#include "bng_xid.h"
#include "bng_fw.h"

int bng_re_qp_alloc_xid_and_iqm(struct bng_re_res *res, u8 qp_type,
				int num_xids, u32 max_wqe, int vf_id,
				void *iqm_res, int *xid)
{
	dev_dbg(&res->pdev->dev,
		"XID+IQM: enter qp_type=%u num_xids=%d max_wqe=%u vf_id=%d qp_xids=%p\n",
		qp_type, num_xids, max_wqe, vf_id, res->qp_xids);

	if (qp_type == CMDQ_CREATE_QP_TYPE_GSI) {
		*xid = 1;
		dev_dbg(&res->pdev->dev, "XID+IQM: GSI fixed xid=%d\n", *xid);
		return 0;
	}
	if (qp_type == CMDQ_CREATE_QP_TYPE_RC) {
		/* IQM not implemented yet */
		return -EOPNOTSUPP;
	}
	if (!res->qp_xids) {
		dev_dbg(&res->pdev->dev,
			"XID+IQM: no driver qp_xids pool -> ENODEV\n");
		return -ENODEV;
	}
	*xid = bng_re_xm_alloc_range(res->qp_xids, num_xids, vf_id);
	if (*xid < 0) {
		dev_dbg(&res->pdev->dev,
			"XID+IQM: xm_alloc_range failed ret=%d num_xids=%d vf_id=%d\n",
			*xid, num_xids, vf_id);
		{
			struct xid_public_stats st;

			bng_re_xm_get_stats(res->qp_xids, &st);
			dev_warn(&res->pdev->dev,
				 "QP xid allocation failed, curr_active=%d max_active=%d alloc_ids=%llu\n",
				 bng_re_xm_curr_active_get(res->qp_xids),
				 bng_re_xm_max_active_get(res->qp_xids),
				 st.xp_current_alloc_ids);
		}
		return -ENOMEM;
	}
	dev_dbg(&res->pdev->dev, "XID+IQM: xm_alloc ok xid=%d\n", *xid);
	return 0;
}

void bng_re_qp_free_xid_and_iqm(struct bng_re_res *res, u8 qp_type, int xid,
				void *iqm_res, bool free_qp_xid)
{
	if (qp_type == CMDQ_CREATE_QP_TYPE_GSI)
		return;

	if (free_qp_xid && res->qp_xids)
		bng_re_xm_free_range(res->qp_xids, xid, true);
}

int bng_re_init_xid_tables(struct bng_re_dev *rdev)
{
	struct bng_re_res *res = &rdev->bng_res;
	int qp_start;
	int qp_num_ids;
	int qp_max;
	int rc;

	/* max_qp includes QP1; the pool covers the RoCE QPs only */
	qp_max = (int)rdev->dev_attr->max_qp - 1;
	if (qp_max < 1)
		return -EINVAL;

	/*
	 * RoCE QP XIDs start after the QP1 and L2 QP entries (as reported by
	 * the firmware backing-store QCAPS).
	 * TODO: when TIM optimization is supported the firmware moves the
	 * RoCE XIDs to start right after QP1, so only qp1 entries are skipped.
	 */
	qp_start = rdev->qpc_limit_info.qp_num_qp1_entries +
		   rdev->qpc_limit_info.qp_num_l2_entries;
	/*
	 * Headroom for the fast-QP metadata entries: a QP XID may fall past
	 * max_qp.  The firmware-reported count is
	 * qpc_limit_info.qp_num_fast_qpmd_entries; use the default until the
	 * pool is sized from it.
	 */
	qp_num_ids = qp_max + BNG_RE_DEF_FAST_QPMD_ENTRIES;

	res->qp_xids = bng_re_xm_init(qp_start, qp_num_ids, qp_max, BNG_RE_XID_AVOID_REUSE);
	if (!res->qp_xids)
		return -ENOMEM;

	res->ah_xids = bng_re_xm_init(0, (int)rdev->dev_attr->max_ah,
				      (int)rdev->dev_attr->max_ah,
				      BNG_RE_XID_AVOID_REUSE);
	if (!res->ah_xids) {
		rc = -ENOMEM;
		goto free_qp_xm;
	}

	return 0;

free_qp_xm:
	bng_re_xm_destroy(res->qp_xids);
	res->qp_xids = NULL;
	return rc;
}

void bng_re_free_xid_tables(struct bng_re_res *res)
{
	if (res->ah_xids) {
		bng_re_xm_destroy(res->ah_xids);
		res->ah_xids = NULL;
	}
	if (res->qp_xids) {
		bng_re_xm_destroy(res->qp_xids);
		res->qp_xids = NULL;
	}
}
