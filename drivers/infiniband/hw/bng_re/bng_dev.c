// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/auxiliary_bus.h>

#include <net/addrconf.h>

#include <rdma/ib_verbs.h>
#include <rdma/bng_re-abi.h>

#include "bng_res.h"
#include "bng_sp.h"
#include "bng_fw.h"
#include "bnge.h"
#include "bnge_auxr.h"
#include "bng_re.h"
#include "bnge_hwrm.h"
#include "bng_debugfs.h"
#include "bng_re_mpc_roce.h"
#include "bng_xid.h"
#include "bng_verbs.h"
#include "bng_fp.h"
#include "bng_hw_counters.h"

MODULE_AUTHOR("Siva Reddy Kallam <siva.kallam@broadcom.com>");
MODULE_DESCRIPTION(BNG_RE_DESC);
MODULE_LICENSE("Dual BSD/GPL");

static const struct ib_device_ops bng_re_dev_ops = {
	.owner			= THIS_MODULE,
	.driver_id              = RDMA_DRIVER_BNG_RE,
	.uverbs_abi_ver         = BNG_RE_ABI_VERSION,
	.query_device		= bng_re_query_device,
	.modify_device		= bng_re_modify_device,
	.get_dev_fw_str		= bng_re_query_fw_str,
	.query_port		= bng_re_query_port,
	.get_link_layer		= bng_re_get_link_layer,
	.get_port_immutable	= bng_re_get_port_immutable,
	.query_pkey		= bng_re_query_pkey,
	.alloc_ucontext		= bng_re_alloc_ucontext,
	.dealloc_ucontext	= bng_re_dealloc_ucontext,
	.disassociate_ucontext	= bng_re_disassociate_ucontext,
	.mmap			= bng_re_mmap,
	.mmap_free		= bng_re_mmap_free,
	.add_gid		= bng_re_add_gid,
	.del_gid		= bng_re_del_gid,
	.alloc_pd		= bng_re_alloc_pd,
	.dealloc_pd		= bng_re_dealloc_pd,
	.get_dma_mr		= bng_re_get_dma_mr,
	.alloc_mr		= bng_re_alloc_mr,
	.map_mr_sg		= bng_re_map_mr_sg,
	.reg_user_mr		= bng_re_reg_user_mr,
	.reg_user_mr_dmabuf	= bng_re_reg_user_mr_dmabuf,
	.dereg_mr		= bng_re_dereg_mr,
	.create_cq		= bng_re_create_cq,
	.create_user_cq		= bng_re_create_user_cq,
	.resize_user_cq		= bng_re_resize_cq,
	.req_notify_cq		= bng_re_req_notify_cq,
	.pre_destroy_cq		= bng_re_pre_destroy_cq,
	.destroy_cq		= bng_re_destroy_cq,
	.poll_cq		= bng_re_poll_cq,
	.create_srq		= bng_re_create_srq,
	.modify_srq		= bng_re_modify_srq,
	.query_srq		= bng_re_query_srq,
	.destroy_srq		= bng_re_destroy_srq,
	.query_qp		= bng_re_query_qp,
	.create_qp		= bng_re_create_qp,
	.modify_qp		= bng_re_modify_qp,
	.destroy_qp		= bng_re_destroy_qp,
	.alloc_hw_port_stats	= bng_re_alloc_hw_port_stats,
	.get_hw_stats		= bng_re_ib_get_hw_stats,
	.create_ah		= bng_re_create_ah,
	.create_user_ah		= bng_re_create_ah,
	.destroy_ah		= bng_re_destroy_ah,
	.query_ah		= bng_re_query_ah,
	INIT_RDMA_OBJ_SIZE(ib_ah, bng_re_ah, ib_ah),
	INIT_RDMA_OBJ_SIZE(ib_srq, bng_re_srq, ib_srq),
	INIT_RDMA_OBJ_SIZE(ib_cq, bng_re_cq, ib_cq),
	INIT_RDMA_OBJ_SIZE(ib_pd, bng_re_pd, ib_pd),
	INIT_RDMA_OBJ_SIZE(ib_qp, bng_re_qp, ib_qp),
	INIT_RDMA_OBJ_SIZE(ib_ucontext, bng_re_ucontext, ib_uctx),
};

static struct bng_re_dev *bng_re_dev_add(struct auxiliary_device *adev,
					 struct bnge_auxr_dev *aux_dev)
{
	struct bng_re_dev *rdev;

	/* Allocate bng_re_dev instance */
	rdev = ib_alloc_device(bng_re_dev, ibdev);
	if (!rdev) {
		pr_err("%s: bng_re_dev allocation failure!", KBUILD_MODNAME);
		return NULL;
	}

	/* Assign auxiliary device specific data */
	rdev->netdev = aux_dev->net;
	rdev->aux_dev = aux_dev;
	rdev->adev = adev;
	rdev->fn_id = rdev->aux_dev->pdev->devfn;

	/* Valid for the whole lifetime of rdev, independent of table alloc */
	mutex_init(&rdev->bng_res.dpi_tbl_lock);

	/* The QP list is used as soon as the device is registered with ib-core,
	 * since ib_mad creates the GSI QP from ib_register_device().
	 */
	mutex_init(&rdev->qp_lock);
	INIT_LIST_HEAD(&rdev->qp_list);

	return rdev;
}

static int bng_re_register_netdev(struct bng_re_dev *rdev)
{
	struct bnge_auxr_dev *aux_dev;

	aux_dev = rdev->aux_dev;
	return bnge_register_dev(aux_dev, rdev->adev);
}

static void bng_re_destroy_chip_ctx(struct bng_re_dev *rdev)
{
	struct bng_re_chip_ctx *chip_ctx;

	bng_res_unmap_db_bar(&rdev->bng_res);

	kfree(rdev->dev_attr);
	rdev->dev_attr = NULL;

	chip_ctx = rdev->chip_ctx;
	rdev->chip_ctx = NULL;
	rdev->rcfw.res = NULL;
	rdev->bng_res.rcfw = NULL;
	rdev->bng_res.cctx = NULL;
	rdev->bng_res.pdev = NULL;
	kfree(chip_ctx);
}

static void bng_re_set_db_offset(struct bng_re_dev *rdev)
{
	struct bnge_auxr_dev *aux_dev;
	struct bng_re_res *res;

	res = &rdev->bng_res;
	aux_dev = rdev->aux_dev;

	res->dpi_tbl.ucreg.offset = aux_dev->l2_db_offset;
	res->dpi_tbl.wcreg.offset = aux_dev->l2_db_size;
}

static int bng_re_setup_chip_ctx(struct bng_re_dev *rdev)
{
	struct bng_re_chip_ctx *chip_ctx;
	struct bnge_auxr_dev *aux_dev;
	int rc = -ENOMEM;

	aux_dev = rdev->aux_dev;
	rdev->bng_res.pdev = aux_dev->pdev;
	rdev->rcfw.res = &rdev->bng_res;
	rdev->bng_res.rcfw = &rdev->rcfw;
	chip_ctx = kzalloc_obj(*chip_ctx);
	if (!chip_ctx)
		return -ENOMEM;
	chip_ctx->chip_num = aux_dev->chip_num;
	chip_ctx->hw_stats_size = aux_dev->hw_ring_stats_size;
	chip_ctx->modes.init_fw_state_rtr = true;

	rdev->chip_ctx = chip_ctx;
	rdev->bng_res.cctx = rdev->chip_ctx;
	rdev->dev_attr = kzalloc_obj(*rdev->dev_attr);
	if (!rdev->dev_attr)
		goto free_chip_ctx;
	rdev->bng_res.dattr = rdev->dev_attr;

	bng_re_set_db_offset(rdev);
	rc = bng_res_map_db_bar(&rdev->bng_res);
	if (rc)
		goto free_attr;

	return 0;
free_attr:
	kfree(rdev->dev_attr);
	rdev->dev_attr = NULL;
free_chip_ctx:
	kfree(rdev->chip_ctx);
	rdev->chip_ctx = NULL;
	return rc;
}

void bng_re_init_hwrm_hdr(struct input *hdr, u16 opcd)
{
	hdr->req_type = cpu_to_le16(opcd);
	hdr->cmpl_ring = cpu_to_le16(-1);
	hdr->target_id = cpu_to_le16(-1);
}

void bng_re_fill_fw_msg(struct bnge_fw_msg *fw_msg, void *msg,
			int msg_len, void *resp, int resp_max_len,
			int timeout)
{
	fw_msg->msg = msg;
	fw_msg->msg_len = msg_len;
	fw_msg->resp = resp;
	fw_msg->resp_max_len = resp_max_len;
	fw_msg->timeout = timeout;
}

int bng_re_net_ring_free(struct bng_re_dev *rdev,
			 u32 fw_ring_id, int type)
{
	struct bnge_auxr_dev *aux_dev = rdev->aux_dev;
	struct hwrm_ring_free_input req = {};
	struct hwrm_ring_free_output resp;
	struct bnge_fw_msg fw_msg = {};
	int rc = -EINVAL;

	bng_re_init_hwrm_hdr((void *)&req, HWRM_RING_FREE);
	req.ring_type = type;
	req.ring_id = cpu_to_le32(fw_ring_id);
	bng_re_fill_fw_msg(&fw_msg, (void *)&req, sizeof(req), (void *)&resp,
			   sizeof(resp), BNGE_DFLT_HWRM_CMD_TIMEOUT);
	rc = bnge_send_msg(aux_dev, &fw_msg);
	if (rc)
		ibdev_err(&rdev->ibdev, "Failed to free HW ring:%u :%#x",
			  fw_ring_id, rc);
	return rc;
}

int bng_re_net_ring_alloc(struct bng_re_dev *rdev,
			  struct bng_re_ring_attr *ring_attr,
			  u16 *fw_ring_id)
{
	struct bnge_auxr_dev *aux_dev = rdev->aux_dev;
	struct hwrm_ring_alloc_input req = {};
	struct hwrm_ring_alloc_output resp;
	struct bnge_fw_msg fw_msg = {};
	int rc;

	bng_re_init_hwrm_hdr((void *)&req, HWRM_RING_ALLOC);
	req.enables = 0;
	req.page_tbl_addr =  cpu_to_le64(ring_attr->dma_arr[0]);
	if (ring_attr->pages > 1) {
		/* Page size is in log2 units */
		req.page_size = BNGE_PAGE_SHIFT;
		req.page_tbl_depth = 1;
	}
	req.fbo = 0;
	/* Association of ring index with doorbell index and MSIX number */
	req.logical_id = cpu_to_le16(ring_attr->lrid);
	req.length = cpu_to_le32(ring_attr->depth + 1);
	req.ring_type = ring_attr->type;
	req.int_mode = ring_attr->mode;
	bng_re_fill_fw_msg(&fw_msg, (void *)&req, sizeof(req), (void *)&resp,
			   sizeof(resp), BNGE_DFLT_HWRM_CMD_TIMEOUT);
	rc = bnge_send_msg(aux_dev, &fw_msg);
	if (!rc)
		*fw_ring_id = (u16)le32_to_cpu(resp.ring_id);

	return rc;
}

static int bng_re_stats_ctx_free(struct bng_re_dev *rdev)
{
	struct bnge_auxr_dev *aux_dev = rdev->aux_dev;
	struct hwrm_stat_ctx_free_input req = {};
	struct hwrm_stat_ctx_free_output resp = {};
	struct bnge_fw_msg fw_msg = {};
	int rc;

	bng_re_init_hwrm_hdr((void *)&req, HWRM_STAT_CTX_FREE);
	req.stat_ctx_id = cpu_to_le32(rdev->stats_ctx.fw_id);
	bng_re_fill_fw_msg(&fw_msg, (void *)&req, sizeof(req), (void *)&resp,
			   sizeof(resp), BNGE_DFLT_HWRM_CMD_TIMEOUT);
	rc = bnge_send_msg(aux_dev, &fw_msg);
	if (rc)
		ibdev_err(&rdev->ibdev, "Failed to free HW stats context %#x",
			  rc);

	return rc;
}

static int bng_re_stats_ctx_alloc(struct bng_re_dev *rdev)
{
	struct bnge_auxr_dev *aux_dev = rdev->aux_dev;
	struct bng_re_stats *stats = &rdev->stats_ctx;
	struct hwrm_stat_ctx_alloc_output resp = {};
	struct hwrm_stat_ctx_alloc_input req = {};
	struct bnge_fw_msg fw_msg = {};
	int rc;

	stats->fw_id = BNGE_INVALID_STATS_CTX_ID;

	bng_re_init_hwrm_hdr((void *)&req, HWRM_STAT_CTX_ALLOC);
	req.update_period_ms = cpu_to_le32(1000);
	req.stats_dma_addr = cpu_to_le64(stats->dma_map);
	req.stats_dma_length = cpu_to_le16(rdev->chip_ctx->hw_stats_size);
	req.stat_ctx_flags = STAT_CTX_ALLOC_REQ_STAT_CTX_FLAGS_ROCE;
	bng_re_fill_fw_msg(&fw_msg, (void *)&req, sizeof(req), (void *)&resp,
			   sizeof(resp), BNGE_DFLT_HWRM_CMD_TIMEOUT);
	rc = bnge_send_msg(aux_dev, &fw_msg);
	if (!rc)
		stats->fw_id = le32_to_cpu(resp.stat_ctx_id);
	return rc;
}

static int bng_re_query_hwrm_version(struct bng_re_dev *rdev)
{
	struct bnge_auxr_dev *aux_dev = rdev->aux_dev;
	struct hwrm_ver_get_output ver_get_resp = {};
	struct hwrm_ver_get_input ver_get_req = {};
	struct bng_re_chip_ctx *cctx;
	struct bnge_fw_msg fw_msg = {};
	int rc;

	bng_re_init_hwrm_hdr((void *)&ver_get_req, HWRM_VER_GET);
	ver_get_req.hwrm_intf_maj = HWRM_VERSION_MAJOR;
	ver_get_req.hwrm_intf_min = HWRM_VERSION_MINOR;
	ver_get_req.hwrm_intf_upd = HWRM_VERSION_UPDATE;
	bng_re_fill_fw_msg(&fw_msg, (void *)&ver_get_req, sizeof(ver_get_req),
			   (void *)&ver_get_resp, sizeof(ver_get_resp),
			   BNGE_DFLT_HWRM_CMD_TIMEOUT);
	rc = bnge_send_msg(aux_dev, &fw_msg);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to query HW version, rc = 0x%x",
			  rc);
		return rc;
	}

	cctx = rdev->chip_ctx;
	cctx->hwrm_intf_ver =
		(u64)le16_to_cpu(ver_get_resp.hwrm_intf_major) << 48 |
		(u64)le16_to_cpu(ver_get_resp.hwrm_intf_minor) << 32 |
		(u64)le16_to_cpu(ver_get_resp.hwrm_intf_build) << 16 |
		le16_to_cpu(ver_get_resp.hwrm_intf_patch);

	cctx->hwrm_cmd_max_timeout = le16_to_cpu(ver_get_resp.max_req_timeout);

	if (!cctx->hwrm_cmd_max_timeout)
		cctx->hwrm_cmd_max_timeout = BNG_ROCE_FW_MAX_TIMEOUT;

	cctx->chip_rev = ver_get_resp.chip_rev;
	cctx->chip_metal = ver_get_resp.chip_metal;

	return 0;
}

/*
 * Get the split of the QP context space (L2 / QP1 / fast-QP metadata entries).
 * The RoCE QP XIDs start after the QP1 and L2 entries.
 */
static int bng_re_hwrm_qp_limit_qcaps(struct bng_re_dev *rdev)
{
	struct hwrm_func_backing_store_qcaps_v2_output resp = {};
	struct hwrm_func_backing_store_qcaps_v2_input req = {};
	struct bng_re_qpc_limit_info *info = &rdev->qpc_limit_info;
	struct bnge_fw_msg fw_msg = {};
	struct qpc_split_entries *qpc;
	int rc;

	bng_re_init_hwrm_hdr((void *)&req, HWRM_FUNC_BACKING_STORE_QCAPS_V2);
	req.type = cpu_to_le16(FUNC_BACKING_STORE_QCAPS_V2_REQ_TYPE_QP);
	bng_re_fill_fw_msg(&fw_msg, (void *)&req, sizeof(req),
			   (void *)&resp, sizeof(resp),
			   BNGE_DFLT_HWRM_CMD_TIMEOUT);
	rc = bnge_send_msg(rdev->aux_dev, &fw_msg);
	if (rc) {
		ibdev_err(&rdev->ibdev,
			  "Failed to query QP limit caps, rc = 0x%x", rc);
		return rc;
	}

	qpc = (struct qpc_split_entries *)&resp.split_entry_0;
	info->qp_num_l2_entries = le32_to_cpu(qpc->qp_num_l2_entries);
	info->qp_num_qp1_entries = le32_to_cpu(qpc->qp_num_qp1_entries);
	info->qp_num_fast_qpmd_entries =
		le32_to_cpu(qpc->qp_num_fast_qpmd_entries);

	ibdev_dbg(&rdev->ibdev,
		  "qp_limit_qcaps: l2 entries:%u, qp1 entries:%u, fast_qpmd entries:%u\n",
		  info->qp_num_l2_entries, info->qp_num_qp1_entries,
		  info->qp_num_fast_qpmd_entries);

	return 0;
}

static void bng_re_dev_uninit(struct bng_re_dev *rdev)
{
	int rc;

	/* Remove debugfs first: its handlers dereference MPC/XID state freed below */
	bng_re_debugfs_rem_pdev(rdev);

	if (rdev->dest_ah_wq) {
		/*
		 * Deferred AH destroys are queued with no delay, so
		 * destroy_workqueue() drains every pending one before the MPC
		 * state and XID tables below are freed.
		 */
		destroy_workqueue(rdev->dest_ah_wq);
		rdev->dest_ah_wq = NULL;
	}

	if (rdev->bng_res.dpi_tbl.max)
		bng_re_dealloc_dpi(&rdev->bng_res,
				   &rdev->dpi_privileged);

	bng_deinit_mpc(rdev);
	bng_re_free_xid_tables(&rdev->bng_res);
	bng_sp_cleanup_sgid_tbl(&rdev->bng_res.sgid_tbl);

	bng_fp_free_nq_res(rdev);
	if (test_and_clear_bit(BNG_RE_FLAG_TBLS_ALLOC_INITED, &rdev->flags))
		bng_res_free_tbls(&rdev->bng_res);

	if (test_and_clear_bit(BNG_RE_FLAG_RCFW_CHANNEL_EN, &rdev->flags)) {
		rc = bng_re_deinit_rcfw(&rdev->rcfw);
		if (rc)
			ibdev_warn(&rdev->ibdev,
				   "Failed to deinitialize RCFW: %#x", rc);
		bng_re_stats_ctx_free(rdev);
		bng_re_free_stats_ctx_mem(rdev->bng_res.pdev, &rdev->stats_ctx);
		bng_re_disable_rcfw_channel(&rdev->rcfw);
		bng_re_net_ring_free(rdev, rdev->rcfw.creq.ring_id,
				     RING_ALLOC_REQ_RING_TYPE_NQ);
		bng_re_free_rcfw_channel(&rdev->rcfw);
	}

	kfree(rdev->nqr);
	rdev->nqr = NULL;
	bng_re_destroy_chip_ctx(rdev);
	if (test_and_clear_bit(BNG_RE_FLAG_NETDEV_REGISTERED, &rdev->flags))
		bnge_unregister_dev(rdev->aux_dev);
}

static int bng_re_dev_init(struct bng_re_dev *rdev)
{
	struct bng_re_ring_attr rattr = {};
	struct bng_re_creq_ctx *creq;
	u32 db_offt;
	int vid;
	u8 type;
	int rc;

	/* Registered a new RoCE device instance to netdev */
	rc = bng_re_register_netdev(rdev);
	if (rc) {
		ibdev_err(&rdev->ibdev,
			  "Failed to register with netedev: %#x\n", rc);
		goto reg_netdev_fail;
	}

	set_bit(BNG_RE_FLAG_NETDEV_REGISTERED, &rdev->flags);

	if (rdev->aux_dev->auxr_info->msix_requested < BNG_RE_MIN_MSIX) {
		ibdev_err(&rdev->ibdev,
			  "RoCE requires minimum %d MSI-X vectors, but only %d reserved\n",
			  BNG_RE_MIN_MSIX,
			  rdev->aux_dev->auxr_info->msix_requested);
		rc = -EINVAL;
		goto msix_ctx_fail;
	}
	ibdev_dbg(&rdev->ibdev, "Got %d MSI-X vectors\n",
		  rdev->aux_dev->auxr_info->msix_requested);

	rc = bng_re_setup_chip_ctx(rdev);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to get chip context\n");
		goto msix_ctx_fail;
	}

	rc = bng_re_query_hwrm_version(rdev);
	if (rc)
		goto destroy_chip_ctx;

	rc = bng_re_hwrm_qp_limit_qcaps(rdev);
	if (rc)
		goto destroy_chip_ctx;

	rc = bng_re_alloc_fw_channel(&rdev->bng_res, &rdev->rcfw);
	if (rc) {
		ibdev_err(&rdev->ibdev,
			  "Failed to allocate RCFW Channel: %#x\n", rc);
		goto destroy_chip_ctx;
	}

	/* Allocate nq record memory */
	rdev->nqr = kzalloc_obj(*rdev->nqr);
	if (!rdev->nqr) {
		rc = -ENOMEM;
		goto nq_alloc_fail;
	}

	mutex_init(&rdev->nqr->load_lock);
	rdev->nqr->num_msix = rdev->aux_dev->auxr_info->msix_requested;
	memcpy(rdev->nqr->msix_entries, rdev->aux_dev->msix_info,
	       sizeof(struct bnge_msix_info) * rdev->nqr->num_msix);

	type = RING_ALLOC_REQ_RING_TYPE_NQ;
	creq = &rdev->rcfw.creq;
	rattr.dma_arr = creq->hwq.pbl[BNG_PBL_LVL_0].pg_map_arr;
	rattr.pages = creq->hwq.pbl[creq->hwq.level].pg_count;
	rattr.type = type;
	rattr.mode = RING_ALLOC_REQ_INT_MODE_MSIX;
	rattr.depth = BNG_FW_CREQE_MAX_CNT - 1;
	rattr.lrid = rdev->nqr->msix_entries[BNG_RE_CREQ_NQ_IDX].ring_idx;
	rc = bng_re_net_ring_alloc(rdev, &rattr, &creq->ring_id);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to allocate CREQ: %#x\n", rc);
		goto free_rcfw;
	}
	db_offt = rdev->nqr->msix_entries[BNG_RE_CREQ_NQ_IDX].db_offset;
	vid = rdev->nqr->msix_entries[BNG_RE_CREQ_NQ_IDX].vector;

	rc = bng_re_enable_fw_channel(&rdev->rcfw,
				      vid, db_offt);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to enable RCFW channel: %#x\n",
			  rc);
		goto free_ring;
	}

	rc = bng_re_get_dev_attr(&rdev->rcfw);
	if (rc)
		goto disable_rcfw;

	rc = bng_re_init_xid_tables(rdev);
	if (rc) {
		ibdev_err(&rdev->ibdev,
			  "Failed to init XID / IQM tables: %#x\n", rc);
		goto disable_rcfw;
	}

	bng_re_debugfs_add_pdev(rdev);
	rc = bng_re_alloc_stats_ctx_mem(rdev->bng_res.pdev, rdev->chip_ctx,
					&rdev->stats_ctx);
	if (rc) {
		ibdev_err(&rdev->ibdev,
			  "Failed to allocate stats context: %#x\n", rc);
		goto disable_rcfw;
	}

	rc = bng_re_stats_ctx_alloc(rdev);
	if (rc) {
		ibdev_err(&rdev->ibdev,
			  "Failed to allocate QP context: %#x\n", rc);
		goto free_stats_ctx;
	}

	rc = bng_re_init_rcfw(&rdev->rcfw, &rdev->stats_ctx);
	if (rc) {
		ibdev_err(&rdev->ibdev,
			  "Failed to initialize RCFW: %#x\n", rc);
		goto free_sctx;
	}
	set_bit(BNG_RE_FLAG_RCFW_CHANNEL_EN, &rdev->flags);

	rc = bng_res_alloc_init_tbls(&rdev->bng_res);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to allocate tbls: %#x\n", rc);
		goto deinit_fw;
	}
	set_bit(BNG_RE_FLAG_TBLS_ALLOC_INITED, &rdev->flags);

	/* Allocate FP NQ resources */
	rc = bng_fp_alloc_nq_res(rdev);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to allocate NQ resources");
		goto fp_nq_alloc_fail;
	}

	rc = bng_re_alloc_dpi(&rdev->bng_res,
			      &rdev->dpi_privileged,
			      rdev, BNG_RE_DPI_TYPE_KERNEL);
	if (rc)
		goto alloc_dpi_fail;

	rc = bng_alloc_init_mpc(rdev);
	if (rc) {
		ibdev_err(&rdev->ibdev,
			  "MPC alloc-init failed rc = %#x\n", rc);
		goto deinit_mpc;
	}
	bng_re_debugfs_add_mpc(rdev);
	bng_re_debugfs_add_mpctune(rdev);

	rdev->dest_ah_wq = alloc_ordered_workqueue("bng_re_dest_ah", 0);
	if (!rdev->dest_ah_wq) {
		rc = -ENOMEM;
		goto deinit_mpc;
	}
	return 0;

deinit_mpc:
	bng_re_dealloc_dpi(&rdev->bng_res,
			   &rdev->dpi_privileged);
	bng_re_debugfs_rem_pdev(rdev);
	bng_deinit_mpc(rdev);
alloc_dpi_fail:
	bng_fp_free_nq_res(rdev);
fp_nq_alloc_fail:
	if (test_and_clear_bit(BNG_RE_FLAG_TBLS_ALLOC_INITED, &rdev->flags))
		bng_res_free_tbls(&rdev->bng_res);
deinit_fw:
	/* Firmware was initialized with the stats context; undo that first */
	if (test_and_clear_bit(BNG_RE_FLAG_RCFW_CHANNEL_EN, &rdev->flags)) {
		int fw_rc = bng_re_deinit_rcfw(&rdev->rcfw);

		if (fw_rc)
			ibdev_warn(&rdev->ibdev,
				   "Failed to deinitialize RCFW: %#x", fw_rc);
	}
free_sctx:
	bng_re_stats_ctx_free(rdev);
free_stats_ctx:
	bng_re_free_stats_ctx_mem(rdev->bng_res.pdev, &rdev->stats_ctx);
disable_rcfw:
	bng_re_debugfs_rem_pdev(rdev);
	bng_re_free_xid_tables(&rdev->bng_res);
	bng_re_disable_rcfw_channel(&rdev->rcfw);
free_ring:
	bng_re_net_ring_free(rdev, rdev->rcfw.creq.ring_id, type);
free_rcfw:
	kfree(rdev->nqr);
nq_alloc_fail:
	bng_re_free_rcfw_channel(&rdev->rcfw);
destroy_chip_ctx:
	bng_re_destroy_chip_ctx(rdev);
msix_ctx_fail:
	bnge_unregister_dev(rdev->aux_dev);
	clear_bit(BNG_RE_FLAG_NETDEV_REGISTERED, &rdev->flags);
reg_netdev_fail:
	return rc;
}

static int bng_re_register_ib(struct bng_re_dev *rdev)
{
	struct ib_device *ibdev = &rdev->ibdev;
	int ret;

	/* ib device init */
	ibdev->node_type = RDMA_NODE_IB_CA;
	strscpy(ibdev->node_desc, BNG_RE_DESC " HCA");
	ibdev->phys_port_cnt = 1;

	addrconf_addr_eui48((u8 *)&ibdev->node_guid, rdev->netdev->dev_addr);

	ibdev->num_comp_vectors	= rdev->nqr->num_msix - BNG_RE_MAX_RSVD_IRQ;
	ibdev->dev.parent = &rdev->aux_dev->pdev->dev;
	ibdev->local_dma_lkey = BNG_RE_RSVD_LKEY;

	ib_set_device_ops(ibdev, &bng_re_dev_ops);
	/*
	 * Associating the netdev also makes ib-core report port state:
	 * its netdevice notifier dispatches IB_EVENT_PORT_ACTIVE and
	 * IB_EVENT_PORT_ERR on NETDEV_UP/CHANGE/DOWN for this port.
	 */
	ret = ib_device_set_netdev(&rdev->ibdev, rdev->netdev, 1);
	if (ret)
		return ret;

	dma_set_max_seg_size(&rdev->aux_dev->pdev->dev, UINT_MAX);
	ibdev->uverbs_cmd_mask |= BIT_ULL(IB_USER_VERBS_CMD_POLL_CQ);
	return ib_register_device(ibdev, "bng_re%d", &rdev->aux_dev->pdev->dev);
}

static int bng_re_ib_init(struct bng_re_dev *rdev)
{
	int rc;

	set_bit(BNG_RE_FLAG_ISSUE_ROCE_STATS, &rdev->flags);
	/* Register ib dev */
	rc = bng_re_register_ib(rdev);
	if (rc) {
		dev_err(&rdev->aux_dev->pdev->dev,
			"Failed to register with IB: %d\n", rc);
		clear_bit(BNG_RE_FLAG_ISSUE_ROCE_STATS, &rdev->flags);
		return rc;
	}
	ibdev_info(&rdev->ibdev, "Device registered with IB successfully\n");

	return 0;
}

static int bng_re_add_device(struct auxiliary_device *adev)
{
	struct bnge_auxr_priv *auxr_priv =
		container_of(adev, struct bnge_auxr_priv, aux_dev);
	struct bng_re_en_dev_info *dev_info;
	struct bng_re_dev *rdev;
	int rc;

	dev_info = auxiliary_get_drvdata(adev);

	rdev = bng_re_dev_add(adev, auxr_priv->auxr_dev);
	if (!rdev) {
		rc = -ENOMEM;
		goto exit;
	}

	dev_info->rdev = rdev;

	rc = bng_re_dev_init(rdev);
	if (rc)
		goto re_dev_dealloc;

	rc = bng_re_ib_init(rdev);
	if (rc)
		goto re_dev_uninit;

	return 0;

re_dev_uninit:
	bng_re_dev_uninit(rdev);
re_dev_dealloc:
	mutex_destroy(&rdev->qp_lock);
	mutex_destroy(&rdev->bng_res.dpi_tbl_lock);
	ib_dealloc_device(&rdev->ibdev);
exit:
	return rc;
}

static void bng_re_remove_device(struct bng_re_dev *rdev,
				 struct auxiliary_device *aux_dev)
{
	ib_unregister_device(&rdev->ibdev);
	bng_re_dev_uninit(rdev);
	mutex_destroy(&rdev->qp_lock);
	mutex_destroy(&rdev->bng_res.dpi_tbl_lock);
	ib_dealloc_device(&rdev->ibdev);
}

static int bng_re_probe(struct auxiliary_device *adev,
			const struct auxiliary_device_id *id)
{
	struct bnge_auxr_priv *aux_priv =
		container_of(adev, struct bnge_auxr_priv, aux_dev);
	struct bng_re_en_dev_info *en_info;
	int rc;

	/*
	 * bnge publishes the netdev only after auxiliary_device_add()
	 * returns, so a synchronous probe can run before it is set.
	 * Defer; the retry is triggered once bnge's PCI probe binds.
	 */
	if (!aux_priv->auxr_dev->net)
		return -EPROBE_DEFER;

	en_info = kzalloc_obj(*en_info);
	if (!en_info)
		return -ENOMEM;

	en_info->auxr_dev = aux_priv->auxr_dev;

	auxiliary_set_drvdata(adev, en_info);

	rc = bng_re_add_device(adev);
	if (rc)
		kfree(en_info);

	return rc;
}

static void bng_re_remove(struct auxiliary_device *adev)
{
	struct bng_re_en_dev_info *dev_info = auxiliary_get_drvdata(adev);
	struct bng_re_dev *rdev;

	rdev = dev_info->rdev;

	bng_re_remove_device(rdev, adev);
	kfree(dev_info);
}

static const struct auxiliary_device_id bng_re_id_table[] = {
	{ .name = BNG_RE_ADEV_NAME ".rdma", },
	{},
};

MODULE_DEVICE_TABLE(auxiliary, bng_re_id_table);

static struct auxiliary_driver bng_re_driver = {
	.name = "rdma",
	.probe = bng_re_probe,
	.remove = bng_re_remove,
	.id_table = bng_re_id_table,
};

static int __init bng_re_mod_init(void)
{
	int rc;

	bng_re_register_debugfs();

	rc = auxiliary_driver_register(&bng_re_driver);
	if (rc) {
		pr_err("%s: Failed to register auxiliary driver\n",
		       KBUILD_MODNAME);
		goto unreg_debugfs;
	}
	return 0;
unreg_debugfs:
	bng_re_unregister_debugfs();
	return rc;
}

static void __exit bng_re_mod_exit(void)
{
	auxiliary_driver_unregister(&bng_re_driver);
	bng_re_unregister_debugfs();
}

module_init(bng_re_mod_init);
module_exit(bng_re_mod_exit);
