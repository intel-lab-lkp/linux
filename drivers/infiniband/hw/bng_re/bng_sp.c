// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.
#include <linux/interrupt.h>
#include <linux/pci.h>
#include <linux/unaligned.h>

#include "bng_res.h"
#include "bng_fw.h"
#include "bng_sp.h"
#include "bng_tlv.h"
#include "bng_re.h"
#include "bng_re_mpc_roce.h"
#include "bng_fp.h"

static const struct bng_re_gid bng_re_gid_zero = {{0,}};

static inline bool is_zero_gid(struct bng_re_gid *gid)
{
	return !memcmp(gid, &bng_re_gid_zero, sizeof(bng_re_gid_zero));
}

static bool bng_re_is_atomic_cap(struct bng_re_rcfw *rcfw)
{
	u16 pcie_ctl2 = 0;

	pcie_capability_read_word(rcfw->pdev, PCI_EXP_DEVCTL2, &pcie_ctl2);
	return (pcie_ctl2 & PCI_EXP_DEVCTL2_ATOMIC_REQ);
}

static void bng_re_query_version(struct bng_re_rcfw *rcfw,
				 char *fw_ver)
{
	struct creq_query_version_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct cmdq_query_version req = {};
	int rc;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_QUERY_VERSION,
			     sizeof(req));

	bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL, sizeof(req), sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		return;
	fw_ver[0] = resp.fw_maj;
	fw_ver[1] = resp.fw_minor;
	fw_ver[2] = resp.fw_bld;
	fw_ver[3] = resp.fw_rsvd;
}

int bng_re_get_dev_attr(struct bng_re_rcfw *rcfw)
{
	struct bng_re_dev_attr *attr = rcfw->res->dattr;
	struct creq_query_func_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct creq_query_func_resp_sb *sb;
	struct bng_re_rcfw_sbuf sbuf;
	struct cmdq_query_func req = {};
	u8 *tqm_alloc;
	int i, rc;
	u32 temp;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_QUERY_FUNC,
			     sizeof(req));

	sbuf.size = ALIGN(sizeof(*sb), BNG_FW_CMDQE_UNITS);
	sbuf.sb = dma_alloc_coherent(&rcfw->pdev->dev, sbuf.size,
				     &sbuf.dma_addr, GFP_KERNEL);
	if (!sbuf.sb)
		return -ENOMEM;
	sb = sbuf.sb;
	req.resp_size = sbuf.size / BNG_FW_CMDQE_UNITS;
	bng_re_fill_cmdqmsg(&msg, &req, &resp, &sbuf, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		goto bail;
	/* Extract the context from the side buffer */
	attr->max_qp = le32_to_cpu(sb->max_qp);
	/* max_qp value reported by FW doesn't include the QP1 */
	attr->max_qp += 1;
	attr->max_qp_rd_atom =
		sb->max_qp_rd_atom > BNG_RE_MAX_OUT_RD_ATOM ?
		BNG_RE_MAX_OUT_RD_ATOM : sb->max_qp_rd_atom;
	attr->max_qp_init_rd_atom =
		sb->max_qp_init_rd_atom > BNG_RE_MAX_OUT_RD_ATOM ?
		BNG_RE_MAX_OUT_RD_ATOM : sb->max_qp_init_rd_atom;
	attr->max_sq_wqes = le16_to_cpu(sb->max_qp_wr) - 1;

	/* Adjust for max_sq_wqes for variable wqe */
	attr->max_sq_wqes = min_t(u32, attr->max_sq_wqes, BNG_VAR_MAX_WQE - 1);

	attr->max_qp_sges = min_t(u32, sb->max_sge_var_wqe, BNG_VAR_MAX_SGE);
	attr->max_cq = le32_to_cpu(sb->max_cq);
	/*
	 * Bound by what RESIZE_CQ can encode, less one as the driver sizes
	 * the ring as cqe + 1.
	 */
	attr->max_cq_wqes = min_t(u32, le32_to_cpu(sb->max_cqe),
				  CMDQ_RESIZE_CQ_NEW_CQ_SIZE_MASK >>
				  CMDQ_RESIZE_CQ_NEW_CQ_SIZE_SFT);
	if (attr->max_cq_wqes)
		attr->max_cq_wqes--;
	attr->max_cq_sges = attr->max_qp_sges;
	attr->max_mr = le32_to_cpu(sb->max_mr);
	attr->max_mw = le32_to_cpu(sb->max_mw);

	attr->max_mr_size = le64_to_cpu(sb->max_mr_size);
	attr->max_pd = le32_to_cpu(sb->max_pd);
	attr->max_raw_ethy_qp = le32_to_cpu(sb->max_raw_eth_qp);
	attr->max_ah = le32_to_cpu(sb->max_ah);

	attr->max_srq = le16_to_cpu(sb->max_srq);
	attr->max_srq_wqes = le32_to_cpu(sb->max_srq_wr) - 1;
	/* The CREATE_SRQ SGE field is only 4 bits wide */
	attr->max_srq_sges = min_t(u32, sb->max_srq_sge,
				   CMDQ_CREATE_SRQ_SRQ_SGE_MASK >>
				   CMDQ_CREATE_SRQ_SRQ_SGE_SFT);
	attr->max_pkey = 1;
	attr->max_inline_data = le32_to_cpu(sb->max_inline_data);
	/*
	 * Read the max gid supported by HW.
	 * For each entry in HW  GID in HW table, we consume 2
	 * GID entries in the kernel GID table.  So max_gid reported
	 * to stack can be up to twice the value reported by the HW, up to 256 gids.
	 */
	attr->max_sgid = le32_to_cpu(sb->max_gid);
	attr->max_sgid = min_t(u32, BNG_RE_NUM_GIDS_SUPPORTED, 2 * attr->max_sgid);
	attr->dev_cap_flags = le16_to_cpu(sb->dev_cap_flags);
	attr->dev_cap_flags2 = le16_to_cpu(sb->dev_cap_ext_flags_2);

	if (_is_max_srq_ext_supported(attr->dev_cap_flags2))
		attr->max_srq += le16_to_cpu(sb->max_srq_ext);

	bng_re_query_version(rcfw, attr->fw_ver);
	for (i = 0; i < BNG_MAX_TQM_ALLOC_REQ / 4; i++) {
		temp = le32_to_cpu(sb->tqm_alloc_reqs[i]);
		tqm_alloc = (u8 *)&temp;
		attr->tqm_alloc_reqs[i * 4] = *tqm_alloc;
		attr->tqm_alloc_reqs[i * 4 + 1] = *(++tqm_alloc);
		attr->tqm_alloc_reqs[i * 4 + 2] = *(++tqm_alloc);
		attr->tqm_alloc_reqs[i * 4 + 3] = *(++tqm_alloc);
	}

	attr->max_dpi = le32_to_cpu(sb->max_dpi);
	attr->is_atomic = bng_re_is_atomic_cap(rcfw);
bail:
	dma_free_coherent(&rcfw->pdev->dev, sbuf.size,
			  sbuf.sb, sbuf.dma_addr);
	return rc;
}

int bng_sp_alloc_sgid_tbl(struct bng_re_sgid_tbl *sgid_tbl, u16 size)
{
	u16 i;

	sgid_tbl->tbl = kcalloc(size, sizeof(*sgid_tbl->tbl), GFP_KERNEL);
	if (!sgid_tbl->tbl)
		return -ENOMEM;

	sgid_tbl->hw_id = kcalloc(size, sizeof(u16), GFP_KERNEL);
	if (!sgid_tbl->hw_id)
		goto free_tbl;

	sgid_tbl->ctx = kcalloc(size, sizeof(*sgid_tbl->ctx), GFP_KERNEL);
	if (!sgid_tbl->ctx)
		goto free_hwid;

	for (i = 0; i < size; i++) {
		sgid_tbl->tbl[i].vlan_id = 0xFFFF;
		sgid_tbl->ctx[i].idx = i;
	}
	sgid_tbl->max = size;
	memset(sgid_tbl->hw_id, -1, sizeof(u16) * sgid_tbl->max);

	return 0;

free_hwid:
	kfree(sgid_tbl->hw_id);
	sgid_tbl->hw_id = NULL;
free_tbl:
	kfree(sgid_tbl->tbl);
	sgid_tbl->tbl = NULL;
	return -ENOMEM;
}

void bng_sp_free_sgid_tbl(struct bng_re_sgid_tbl *sgid_tbl)
{
	kfree(sgid_tbl->tbl);
	kfree(sgid_tbl->hw_id);
	kfree(sgid_tbl->ctx);
	memset(sgid_tbl, 0, sizeof(*sgid_tbl));
}

void bng_sp_cleanup_sgid_tbl(struct bng_re_sgid_tbl *sgid_tbl)
{
	u16 i;

	for (i = 0; i < sgid_tbl->max; i++) {
		if (!is_zero_gid(&sgid_tbl->tbl[i].gid))
			bng_sp_del_sgid(sgid_tbl, i, true);
		sgid_tbl->tbl[i].vlan_id = 0xFFFF;
		sgid_tbl->ctx[i].refcnt = 0;
	}

	memset(sgid_tbl->hw_id, -1, sizeof(u16) * sgid_tbl->max);
	sgid_tbl->active = 0;
}

int bng_sp_add_sgid(struct bng_re_sgid_tbl *sgid_tbl,
		    struct bng_re_gid *gid, const u8 *smac, u16 vlan_id,
		    bool update, u32 *index, bool is_ugid, u32 stats_ctx_id)
{
	struct bng_re_res *res = to_bng_re_res(sgid_tbl, sgid_tbl);
	struct bng_re_dev *rdev = to_bng_re_dev(res, bng_res);
	int i, free_idx;

	free_idx = sgid_tbl->max;
	for (i = 0; i < sgid_tbl->max; i++) {
		if (!memcmp(&sgid_tbl->tbl[i].gid, gid, sizeof(*gid)) &&
		    sgid_tbl->tbl[i].vlan_id == vlan_id) {
			dev_dbg(&res->pdev->dev,
				"SGID entry already exist in entry %d!\n",
				i);
			*index = i;
			return -EALREADY;
		}
		if (free_idx == sgid_tbl->max &&
		    is_zero_gid(&sgid_tbl->tbl[i].gid))
			free_idx = i;
	}

	if (free_idx == sgid_tbl->max) {
		dev_dbg(&res->pdev->dev, "SGID table is full\n");
		return -ENOMEM;
	}

	if (update) {
		struct creq_add_gid_resp resp = {};
		struct bng_re_cmdqmsg msg = {};
		struct cmdq_add_gid req = {};
		int rc;

		bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
				     CMDQ_BASE_OPCODE_ADD_GID, sizeof(req));

		req.host_gid_index = cpu_to_le16(free_idx);

		/* GID as four le32 dwords in reverse array order */
		req.gid[0] = cpu_to_le32(get_unaligned_be32(&gid->data[12]));
		req.gid[1] = cpu_to_le32(get_unaligned_be32(&gid->data[8]));
		req.gid[2] = cpu_to_le32(get_unaligned_be32(&gid->data[4]));
		req.gid[3] = cpu_to_le32(get_unaligned_be32(&gid->data[0]));

		if (vlan_id != 0xFFFF) {
			req.vlan = cpu_to_le16(vlan_id &
					CMDQ_ADD_GID_VLAN_VLAN_ID_MASK);
			req.vlan |=
				cpu_to_le16(CMDQ_ADD_GID_VLAN_TPID_TPID_8100 |
					    CMDQ_ADD_GID_VLAN_VLAN_EN);
		}

		/* MAC in network format */
		req.src_mac[0] = cpu_to_le16(get_unaligned_be16(&smac[0]));
		req.src_mac[1] = cpu_to_le16(get_unaligned_be16(&smac[2]));
		req.src_mac[2] = cpu_to_le16(get_unaligned_be16(&smac[4]));

		if (is_ugid)
			req.stats_ctx = cpu_to_le16(CMDQ_ADD_GID_STATS_CTX_STATS_CTX_VALID |
						    (u16)stats_ctx_id);

		bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL,
				    sizeof(req), sizeof(resp), 0);
		rc = bng_re_rcfw_send_message(&rdev->rcfw, &msg);
		if (rc)
			return rc;
		sgid_tbl->hw_id[free_idx] = le32_to_cpu(resp.xid);
	}

	/* Add GID to the sgid_tbl */
	memcpy(&sgid_tbl->tbl[free_idx].gid, gid, sizeof(*gid));
	sgid_tbl->tbl[free_idx].vlan_id = vlan_id;
	sgid_tbl->active++;

	dev_dbg(&res->pdev->dev,
		"SGID added hw_id[0x%x] = 0x%x active = 0x%x\n",
		free_idx, sgid_tbl->hw_id[free_idx], sgid_tbl->active);

	*index = free_idx;
	return 0;
}

int bng_sp_del_sgid(struct bng_re_sgid_tbl *sgid_tbl, u32 index, bool update)
{
	struct bng_re_res *res = to_bng_re_res(sgid_tbl, sgid_tbl);
	u16 hw_id;

	if (!sgid_tbl->active) {
		dev_err(&res->pdev->dev, "SGID table has no active entries\n");
		return -EINVAL;
	}
	if (index >= sgid_tbl->max) {
		dev_err(&res->pdev->dev, "Invalid index: %u\n", index);
		return -EINVAL;
	}

	/* Remove GID from the SGID table */
	hw_id = sgid_tbl->hw_id[index];
	if (update) {
		struct bng_re_dev *rdev = to_bng_re_dev(res, bng_res);
		struct creq_delete_gid_resp resp = {};
		struct cmdq_delete_gid req = {};
		struct bng_re_cmdqmsg msg = {};
		int rc;

		if (hw_id == 0xFFFF) {
			dev_err(&res->pdev->dev,
				"GID entry contains an invalid HW id\n");
			return -EINVAL;
		}

		bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
				     CMDQ_BASE_OPCODE_DELETE_GID, sizeof(req));
		req.gid_index = cpu_to_le16(hw_id);
		bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL,
				    sizeof(req), sizeof(resp), 0);
		rc = bng_re_rcfw_send_message(&rdev->rcfw, &msg);
		if (rc)
			return rc;
	}

	memcpy(&sgid_tbl->tbl[index].gid, &bng_re_gid_zero,
	       sizeof(bng_re_gid_zero));
	sgid_tbl->tbl[index].vlan_id = 0xFFFF;
	sgid_tbl->hw_id[index] = 0xFFFF;
	sgid_tbl->active--;

	dev_dbg(&res->pdev->dev,
		"SGID deleted hw_id[0x%x] = 0x%x active = 0x%x\n",
		index, hw_id, sgid_tbl->active);
	return 0;
}

/*
 * PD ids are software only, no firmware command is involved. They are
 * handed out by an IDA and range over 0 .. max_pd - 1.
 */
int bng_sp_alloc_pd(struct bng_re_res *res, struct bng_sp_pd *pd)
{
	u32 max_pd = res->dattr->max_pd;
	int id;

	if (!max_pd)
		return -ENOSPC;

	id = ida_alloc_max(&res->pd_ida, max_pd - 1, GFP_KERNEL);
	if (id < 0)
		return id;

	pd->id = id;
	return 0;
}

void bng_sp_dealloc_pd(struct bng_re_res *res, struct bng_sp_pd *pd)
{
	ida_free(&res->pd_ida, pd->id);
}

/* MR allocation/de-allocation functions */
int bng_sp_alloc_mrw(struct bng_re_res *res, struct bng_re_mrw *mrw)
{
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct creq_allocate_mrw_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct cmdq_allocate_mrw req = {};
	int rc;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_ALLOCATE_MRW,
			     sizeof(req));

	req.pd_id = cpu_to_le32(mrw->pd->id);
	req.mrw_flags = mrw->type;

	if ((mrw->type == CMDQ_ALLOCATE_MRW_MRW_FLAGS_PMR &&
	     mrw->access_flags & BNG_RE_FR_PMR) ||
	    mrw->type == CMDQ_ALLOCATE_MRW_MRW_FLAGS_MW_TYPE2A ||
	    mrw->type == CMDQ_ALLOCATE_MRW_MRW_FLAGS_MW_TYPE2B)
		req.access = CMDQ_ALLOCATE_MRW_ACCESS_CONSUMER_OWNED_KEY;
	req.mrw_handle = cpu_to_le64((uintptr_t)mrw);

	bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		return rc;

	if (mrw->type == CMDQ_ALLOCATE_MRW_MRW_FLAGS_MW_TYPE1 ||
	    mrw->type == CMDQ_ALLOCATE_MRW_MRW_FLAGS_MW_TYPE2A ||
	    mrw->type == CMDQ_ALLOCATE_MRW_MRW_FLAGS_MW_TYPE2B)
		mrw->rkey = le32_to_cpu(resp.xid);
	else
		mrw->lkey = le32_to_cpu(resp.xid);

	return 0;
}

int bng_sp_alloc_fast_reg_page_list(struct bng_re_res *res,
				    struct bng_re_frpl *frpl,
				    int max_pg_ptrs)
{
	struct bng_re_hwq_attr hwq_attr = {};
	struct bng_re_sg_info sginfo = {};
	struct bng_re_hwq *hwq;
	int pg_ptrs, rc;

	pg_ptrs = roundup_pow_of_two(max_pg_ptrs);

	sginfo.pgsize = PAGE_SIZE;
	sginfo.nopte = true;

	hwq_attr.res = res;
	hwq_attr.depth = pg_ptrs;
	hwq_attr.stride = PAGE_SIZE;
	hwq_attr.sginfo = &sginfo;
	hwq_attr.type = BNG_HWQ_TYPE_CTX;

	hwq = &frpl->hwq;
	rc = bng_re_alloc_init_hwq(hwq, &hwq_attr);
	if (!rc)
		frpl->max_pg_ptrs = pg_ptrs;

	return rc;
}

int bng_sp_free_mrw(struct bng_re_res *res,
		    struct bng_re_mrw *mrw)
{
	struct creq_deallocate_key_resp resp = {};
	struct cmdq_deallocate_key req = {};
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct bng_re_cmdqmsg msg = {};
	struct bng_re_hwq *hwq;
	u32 key;
	int rc;

	/* Memory windows are keyed by rkey, all other types by lkey */
	if (mrw->type == CMDQ_ALLOCATE_MRW_MRW_FLAGS_MW_TYPE1 ||
	    mrw->type == CMDQ_ALLOCATE_MRW_MRW_FLAGS_MW_TYPE2A ||
	    mrw->type == CMDQ_ALLOCATE_MRW_MRW_FLAGS_MW_TYPE2B)
		key = mrw->rkey;
	else
		key = mrw->lkey;

	/* The reserved key is never allocated from firmware. Every caller
	 * allocates the key first, so 0 is a valid firmware key here.
	 */
	if (key == BNG_RE_RSVD_LKEY)
		return 0;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_DEALLOCATE_KEY,
			     sizeof(req));

	req.mrw_flags = mrw->type;
	req.key = cpu_to_le32(key);

	bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		return rc;

	hwq = &mrw->hwq;
	if (hwq->max_elements)
		bng_re_free_hwq(res, hwq);

	return 0;
}

void bng_sp_free_fast_reg_page_list(struct bng_re_res *res,
				    struct bng_re_frpl *frpl)
{
	bng_re_free_hwq(res, &frpl->hwq);
}

int bng_sp_reg_mr(struct bng_re_res *res, struct bng_re_mrw *mr,
		  struct ib_umem *umem, u32 num_pbls, u32 buf_pg_size,
		  bool unified_mr)
{
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct bng_re_hwq_attr hwq_attr = {};
	struct bng_re_sg_info sginfo = {};
	struct creq_register_mr_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct cmdq_register_mr req = {};
	u32 pages;
	int rc;
	u32 pg_size;
	u16 level;

	if (num_pbls) {
		pages = roundup_pow_of_two(num_pbls);
		/* Allocate memory for the non-leaf pages to store buf ptrs.
		 * Non-leaf pages always uses system PAGE_SIZE
		 */
		hwq_attr.res = res;
		hwq_attr.depth = pages;
		hwq_attr.stride = sizeof(dma_addr_t);
		hwq_attr.type = BNG_HWQ_TYPE_MR;
		hwq_attr.sginfo = &sginfo;
		hwq_attr.sginfo->umem = umem;
		hwq_attr.sginfo->pgsize = buf_pg_size;
		hwq_attr.sginfo->pgshft = ilog2(buf_pg_size);
		rc = bng_re_alloc_init_hwq(&mr->hwq, &hwq_attr);
		if (rc) {
			dev_err(&res->pdev->dev,
				"SP: Reg MR memory allocation failed\n");
			return rc;
		}
	} else {
		/* Mark as unallocated when no PBLs are required */
		mr->hwq.level = BNG_PBL_LVL_MAX;
	}

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_REGISTER_MR,
			     sizeof(req));

	/* Configure the request */
	if (mr->hwq.level == BNG_PBL_LVL_MAX) {
		/* No PBL provided, just use system PAGE_SIZE */
		level = 0;
		req.pbl = 0;
	} else {
		level = mr->hwq.level;
		req.pbl = cpu_to_le64(mr->hwq.pbl[BNG_PBL_LVL_0].pg_map_arr[0]);
	}
	pg_size = buf_pg_size ? buf_pg_size : PAGE_SIZE;
	req.log2_pg_size_lvl = (level << CMDQ_REGISTER_MR_LVL_SFT) |
			       ((ilog2(pg_size) <<
				 CMDQ_REGISTER_MR_LOG2_PG_SIZE_SFT) &
				CMDQ_REGISTER_MR_LOG2_PG_SIZE_MASK);
	req.log2_pbl_pg_size = cpu_to_le16(((ilog2(PAGE_SIZE) <<
				 CMDQ_REGISTER_MR_LOG2_PBL_PG_SIZE_SFT) &
				CMDQ_REGISTER_MR_LOG2_PBL_PG_SIZE_MASK));
	req.access = (mr->access_flags & BNG_RE_MR_ACCESS_MASK);
	req.va = cpu_to_le64(mr->va);
	req.key = cpu_to_le32(mr->lkey);
	if (unified_mr)
		req.key = cpu_to_le32(mr->pd->id);
	req.flags = cpu_to_le16(mr->flags);
	req.mr_size = cpu_to_le64(mr->total_size);

	bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		goto free_hwq;

	if (unified_mr) {
		mr->lkey = le32_to_cpu(resp.xid);
		mr->rkey = mr->lkey;
	}

	return 0;

free_hwq:
	if (mr->hwq.max_elements)
		bng_re_free_hwq(res, &mr->hwq);
	return rc;
}

/*
 * Make the CQ unreachable from the NQ and wait for a running comp_handler().
 * Must not be called from comp_handler().
 */
void bng_sp_cq_untrack(struct bng_sp_cq *cq)
{
	if (!cq->cq_handle)
		return;

	spin_lock_bh(&cq->nq->hwq.lock);
	xa_erase_bh(&cq->nq->cq_xa, cq->cq_handle);
	spin_unlock_bh(&cq->nq->hwq.lock);
	cq->cq_handle = 0;
	wait_var_event(&cq->nq_users, !atomic_read(&cq->nq_users));
}

int bng_sp_create_cq(struct bng_re_res *res, struct bng_sp_cq *cq)
{
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct bng_re_hwq_attr hwq_attr = {};
	struct creq_create_cq_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct cmdq_create_cq req = {};
	struct bng_re_pbl *pbl;
	u32 pg_sz_lvl, handle;
	int rc;

	if (!cq->dpi) {
		dev_err(&rcfw->pdev->dev,
			"FP: CREATE_CQ failed due to NULL DPI\n");
		return -EINVAL;
	}

	if (!bng_re_rcfw_alive(rcfw))
		return -ENODEV;

	/* Cyclic, so a stale NQE of a destroyed CQ doesn't match a new one */
	rc = xa_alloc_cyclic_bh(&cq->nq->cq_xa, &handle, cq, xa_limit_32b,
				&cq->nq->cq_xa_next, GFP_KERNEL);
	if (rc < 0)
		return rc;
	cq->cq_handle = handle;

	cq->dbinfo.flags = 0;
	hwq_attr.res = res;
	hwq_attr.depth = cq->max_wqe;
	hwq_attr.stride = sizeof(struct cq_base);
	hwq_attr.type = BNG_HWQ_TYPE_QUEUE;
	hwq_attr.sginfo = &cq->sg_info;
	rc = bng_re_alloc_init_hwq(&cq->hwq, &hwq_attr);
	if (rc)
		goto free_handle;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			      CMDQ_BASE_OPCODE_CREATE_CQ,
			      sizeof(req));

	req.dpi = cpu_to_le32(cq->dpi->dpi);
	req.cq_handle = cpu_to_le64(cq->cq_handle);
	req.cq_size = cpu_to_le32(cq->max_wqe);

	pbl = &cq->hwq.pbl[BNG_PBL_LVL_0];
	pg_sz_lvl = (bng_re_base_pg_size(&cq->hwq) <<
		     CMDQ_CREATE_CQ_PG_SIZE_SFT);
	pg_sz_lvl |= (cq->hwq.level & CMDQ_CREATE_CQ_LVL_MASK);
	req.pg_size_lvl = cpu_to_le32(pg_sz_lvl);
	req.pbl = cpu_to_le64(pbl->pg_map_arr[0]);
	req.cq_fco_cnq_id = cpu_to_le32(
			(cq->cnq_hw_ring_id & CMDQ_CREATE_CQ_CNQ_ID_MASK) <<
			 CMDQ_CREATE_CQ_CNQ_ID_SFT);
	bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		goto fail;

	cq->id = le32_to_cpu(resp.xid);
	cq->period = BNG_QUEUE_START_PERIOD;

	cq->dbinfo.hwq = &cq->hwq;
	cq->dbinfo.xid = cq->id;
	cq->dbinfo.db = cq->dpi->dbr;
	cq->dbinfo.priv_db = res->dpi_tbl.priv_db;
	cq->dbinfo.flags = 0;
	cq->dbinfo.toggle = 0;
	cq->dbinfo.seed = 0;
	spin_lock_init(&cq->dbinfo.lock);
	cq->dbinfo.res = res;
	cq->dbinfo.is_l2 = false;

	bng_re_armen_db(&cq->dbinfo, DBC_DBC_TYPE_CQ_ARMENA);

	return 0;

fail:
	/* After a timeout FW may still create the CQ on this ring: leak it */
	if (!bng_re_fw_may_own(rcfw, rc))
		bng_re_free_hwq(res, &cq->hwq);
free_handle:
	bng_sp_cq_untrack(cq);
	return rc;
}

/*
 * Switch to the resized ring; the caller holds cq_lock and frees @old_hwq.
 * Only the rings move, each hwq keeps its own lock.
 */
void bng_sp_resize_cq_complete(struct bng_sp_cq *cq,
			       struct bng_re_hwq *old_hwq)
{
	old_hwq->ring = cq->hwq.ring;
	cq->hwq.ring = cq->resize_hwq.ring;
	memset(&cq->resize_hwq.ring, 0, sizeof(cq->resize_hwq.ring));
	cq->dbinfo.flags &= ~(1UL << BNG_RE_FLAG_EPOCH_CONS_SHIFT);
}

/*
 * Resize a user CQ. FW completes RESIZE_CQ only after HW has written the
 * CUT_OFF CQE to the old ring and switched the CQ context to the new one,
 * so HW no longer accesses the old ring once this returns successfully.
 */
int bng_sp_resize_cq(struct bng_re_res *res, struct bng_sp_cq *cq,
		     int new_cqes)
{
	struct bng_re_hwq_attr hwq_attr = {};
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct creq_resize_cq_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct cmdq_resize_cq req = {};
	struct bng_re_pbl *pbl;
	u32 pg_sz, lvl, new_sz;
	int rc;

	if (!bng_re_rcfw_alive(rcfw))
		return -ENODEV;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_RESIZE_CQ,
			     sizeof(req));
	hwq_attr.sginfo = &cq->sg_info;
	hwq_attr.res = res;
	hwq_attr.depth = new_cqes;
	hwq_attr.stride = sizeof(struct cq_base);
	hwq_attr.type = BNG_HWQ_TYPE_QUEUE;
	rc = bng_re_alloc_init_hwq(&cq->resize_hwq, &hwq_attr);
	if (rc)
		return rc;

	req.cq_cid = cpu_to_le32(cq->id);
	pbl = &cq->resize_hwq.pbl[BNG_PBL_LVL_0];
	pg_sz = (bng_re_base_pg_size(&cq->resize_hwq) <<
		 CMDQ_RESIZE_CQ_PG_SIZE_SFT) & CMDQ_RESIZE_CQ_PG_SIZE_MASK;
	lvl = (cq->resize_hwq.level << CMDQ_RESIZE_CQ_LVL_SFT) &
				       CMDQ_RESIZE_CQ_LVL_MASK;
	new_sz = (new_cqes << CMDQ_RESIZE_CQ_NEW_CQ_SIZE_SFT) &
		  CMDQ_RESIZE_CQ_NEW_CQ_SIZE_MASK;
	req.new_cq_size_pg_size_lvl = cpu_to_le32(new_sz | pg_sz | lvl);
	req.new_pbl = cpu_to_le64(pbl->pg_map_arr[0]);

	bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	/* After a timeout FW may still switch to the new ring: keep it */
	if (rc && !bng_re_fw_may_own(rcfw, rc))
		bng_re_free_hwq(res, &cq->resize_hwq);
	return rc;
}

int bng_sp_destroy_cq(struct bng_re_res *res, struct bng_sp_cq *cq)
{
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct creq_destroy_cq_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct cmdq_destroy_cq req = {};
	int rc;

	/* Untrack first, so the NQ work never rings ARMENA for a released xid */
	bng_sp_cq_untrack(cq);

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_DESTROY_CQ,
			     sizeof(req));

	req.cq_cid = cpu_to_le32(cq->id);
	bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc) {
		/* FW may still DMA into the ring: leave it allocated */
		dev_err(&rcfw->pdev->dev,
			"SP: Destroy CQ failed! Check FW health");
		return rc;
	}

	bng_re_free_hwq(res, &cq->hwq);
	return 0;
}

int bng_sp_create_srq(struct bng_re_res *res, struct bng_sp_srq *srq)
{
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct bng_re_hwq_attr hwq_attr = {};
	struct creq_create_srq_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct cmdq_create_srq req = {};
	struct bng_re_pbl *pbl;
	u16 pg_sz_lvl;
	int rc;

	if (srq->max_wqe > BNG_SP_SRQ_SIZE_MAX) {
		dev_err(&res->pdev->dev, "SRQ size %u exceeds max %u\n",
			srq->max_wqe, BNG_SP_SRQ_SIZE_MAX);
		return -EINVAL;
	}

	hwq_attr.res = res;
	hwq_attr.sginfo = &srq->sginfo;
	hwq_attr.depth = srq->max_wqe;
	hwq_attr.stride = srq->wqe_size;
	hwq_attr.type = BNG_HWQ_TYPE_QUEUE;
	rc = bng_re_alloc_init_hwq(&srq->hwq, &hwq_attr);
	if (rc)
		return rc;

	srq->dbinfo.flags = 0;
	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_CREATE_SRQ,
			     sizeof(req));

	/* Configure the request */
	req.dpi = cpu_to_le32(srq->dpi->dpi);
	req.srq_handle = cpu_to_le64((uintptr_t)srq);

	req.srq_size = cpu_to_le16(srq->hwq.max_elements & U16_MAX);
	req.srq_size_hi = (srq->hwq.max_elements >> 16) & U8_MAX;
	pbl = &srq->hwq.pbl[BNG_PBL_LVL_0];
	pg_sz_lvl = ((u16)bng_re_base_pg_size(&srq->hwq) <<
		     CMDQ_CREATE_SRQ_PG_SIZE_SFT);
	pg_sz_lvl |= (srq->hwq.level & CMDQ_CREATE_SRQ_LVL_MASK) <<
		      CMDQ_CREATE_SRQ_LVL_SFT;
	req.pg_size_lvl = cpu_to_le16(pg_sz_lvl);
	req.pbl = cpu_to_le64(pbl->pg_map_arr[0]);
	req.pd_id = cpu_to_le32(srq->pd->id);
	req.eventq_id = cpu_to_le16(srq->eventq_hw_ring_id);
	req.srq_fwo = cpu_to_le16(((res->dattr->max_srq_sges <<
				    CMDQ_CREATE_SRQ_SRQ_SGE_SFT) &
				   CMDQ_CREATE_SRQ_SRQ_SGE_MASK) |
				  (((srq->fwo_offset >> BNG_SP_FWO_4K_SHIFT) <<
				    CMDQ_CREATE_SRQ_SRQ_FWO_SFT) &
				   CMDQ_CREATE_SRQ_SRQ_FWO_MASK));

	bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL, sizeof(req), sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		goto fail;

	srq->id = le32_to_cpu(resp.xid);

	srq->dbinfo.hwq = &srq->hwq;
	srq->dbinfo.xid = srq->id;
	srq->dbinfo.db = srq->dpi->dbr;
	srq->dbinfo.max_slot = 1;
	srq->dbinfo.priv_db = res->dpi_tbl.priv_db;
	srq->dbinfo.toggle = 0;
	srq->dbinfo.seed = 0;
	spin_lock_init(&srq->dbinfo.lock);
	srq->dbinfo.res = res;
	srq->dbinfo.is_l2 = false;

	/* Arm the SRQ */
	bng_re_armen_db(&srq->dbinfo, DBC_DBC_TYPE_SRQ_ARMENA);

	return 0;

fail:
	bng_re_free_hwq(res, &srq->hwq);

	return rc;
}

int bng_sp_query_srq(struct bng_re_res *res, struct bng_sp_srq *srq)
{
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct creq_query_srq_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct bng_re_rcfw_sbuf sbuf;
	struct creq_query_srq_resp_sb *sb;
	struct cmdq_query_srq req = {};
	int rc;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_QUERY_SRQ,
			     sizeof(req));

	/* Configure the request */
	sbuf.size = ALIGN(sizeof(*sb), BNG_FW_CMDQE_UNITS);
	sbuf.sb = dma_alloc_coherent(&rcfw->pdev->dev, sbuf.size,
				     &sbuf.dma_addr, GFP_KERNEL);
	if (!sbuf.sb)
		return -ENOMEM;
	req.resp_size = sbuf.size / BNG_FW_CMDQE_UNITS;
	req.srq_cid = cpu_to_le32(srq->id);
	sb = sbuf.sb;

	bng_re_fill_cmdqmsg(&msg, &req, &resp, &sbuf, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (!rc)
		srq->threshold = le16_to_cpu(sb->srq_limit) |
				 ((u32)sb->srq_limit_hi << 16);

	/* After a timeout the command is only abandoned, firmware may still
	 * write the response. Leave the small buffer allocated in that case.
	 */
	if (rc != -ETIMEDOUT)
		dma_free_coherent(&rcfw->pdev->dev, sbuf.size,
				  sbuf.sb, sbuf.dma_addr);

	return rc;
}

int bng_sp_destroy_srq(struct bng_re_res *res, struct bng_sp_srq *srq)
{
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct creq_destroy_srq_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct cmdq_destroy_srq req = {};
	int rc;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_DESTROY_SRQ,
			     sizeof(req));

	/* Configure the request */
	req.srq_cid = cpu_to_le32(srq->id);

	bng_re_fill_cmdqmsg(&msg, &req, &resp, NULL, sizeof(req), sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		return rc;
	bng_re_free_hwq(res, &srq->hwq);

	return 0;
}

/*
 * Free a response side buffer after a query.
 *
 * Firmware DMAs the response straight into the side buffer. If a posted
 * command times out, the driver only abandons it, firmware may still
 * write the response later. Freeing the buffer then would let firmware
 * write into memory that has been reused, so leave this small buffer
 * allocated in that case.
 *
 * A timeout reported before the command was posted, such as after a
 * firmware stall was already detected, never exposed the buffer to
 * firmware, so it is freed as usual to avoid leaking one on every call.
 */
static void bng_re_free_sbuf(struct bng_re_rcfw *rcfw, struct bng_re_rcfw_sbuf *sbuf,
			     struct bng_re_cmdqmsg *msg, int rc)
{
	if (rc == -ETIMEDOUT && msg->posted)
		return;

	dma_free_coherent(&rcfw->pdev->dev, sbuf->size, sbuf->sb, sbuf->dma_addr);
}

int bng_re_get_roce_stats(struct bng_re_rcfw *rcfw, struct bng_roce_stats *stats)
{
	struct creq_query_roce_stats_resp resp = {};
	struct creq_query_roce_stats_resp_sb *sb;
	struct cmdq_query_roce_stats req = {};
	struct bng_re_cmdqmsg msg = {};
	struct bng_re_rcfw_sbuf sbuf;
	int rc;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_QUERY_ROCE_STATS, sizeof(req));

	sbuf.size = ALIGN(sizeof(*sb), BNG_FW_CMDQE_UNITS);
	sbuf.sb = dma_alloc_coherent(&rcfw->pdev->dev, sbuf.size,
				     &sbuf.dma_addr, GFP_KERNEL);
	if (!sbuf.sb)
		return -ENOMEM;
	sb = sbuf.sb;
	req.resp_size = sbuf.size / BNG_FW_CMDQE_UNITS;
	bng_re_fill_cmdqmsg(&msg, &req, &resp, &sbuf, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		goto bail;
	stats->to_retransmits = le64_to_cpu(sb->to_retransmits);
	stats->seq_err_naks_rcvd = le64_to_cpu(sb->seq_err_naks_rcvd);
	stats->max_retry_exceeded = le64_to_cpu(sb->max_retry_exceeded);
	stats->rnr_naks_rcvd = le64_to_cpu(sb->rnr_naks_rcvd);
	stats->missing_resp = le64_to_cpu(sb->missing_resp);
	stats->unrecoverable_err = le64_to_cpu(sb->unrecoverable_err);
	stats->bad_resp_err = le64_to_cpu(sb->bad_resp_err);
	stats->local_qp_op_err = le64_to_cpu(sb->local_qp_op_err);
	stats->local_protection_err = le64_to_cpu(sb->local_protection_err);
	stats->mem_mgmt_op_err = le64_to_cpu(sb->mem_mgmt_op_err);
	stats->remote_invalid_req_err = le64_to_cpu(sb->remote_invalid_req_err);
	stats->remote_access_err = le64_to_cpu(sb->remote_access_err);
	stats->remote_op_err = le64_to_cpu(sb->remote_op_err);
	stats->dup_req = le64_to_cpu(sb->dup_req);
	stats->res_exceed_max = le64_to_cpu(sb->res_exceed_max);
	stats->res_length_mismatch = le64_to_cpu(sb->res_length_mismatch);
	stats->res_exceeds_wqe = le64_to_cpu(sb->res_exceeds_wqe);
	stats->res_opcode_err = le64_to_cpu(sb->res_opcode_err);
	stats->res_rx_invalid_rkey = le64_to_cpu(sb->res_rx_invalid_rkey);
	stats->res_rx_domain_err = le64_to_cpu(sb->res_rx_domain_err);
	stats->res_rx_no_perm = le64_to_cpu(sb->res_rx_no_perm);
	stats->res_rx_range_err = le64_to_cpu(sb->res_rx_range_err);
	stats->res_tx_invalid_rkey = le64_to_cpu(sb->res_tx_invalid_rkey);
	stats->res_tx_domain_err = le64_to_cpu(sb->res_tx_domain_err);
	stats->res_tx_no_perm = le64_to_cpu(sb->res_tx_no_perm);
	stats->res_tx_range_err = le64_to_cpu(sb->res_tx_range_err);
	stats->res_irrq_oflow = le64_to_cpu(sb->res_irrq_oflow);
	stats->res_unsup_opcode = le64_to_cpu(sb->res_unsup_opcode);
	stats->res_unaligned_atomic = le64_to_cpu(sb->res_unaligned_atomic);
	stats->res_rem_inv_err = le64_to_cpu(sb->res_rem_inv_err);
	stats->res_mem_error = le64_to_cpu(sb->res_mem_error);
	stats->res_srq_err = le64_to_cpu(sb->res_srq_err);
	stats->res_cmp_err = le64_to_cpu(sb->res_cmp_err);
	stats->res_invalid_dup_rkey = le64_to_cpu(sb->res_invalid_dup_rkey);
	stats->res_wqe_format_err = le64_to_cpu(sb->res_wqe_format_err);
	stats->res_cq_load_err = le64_to_cpu(sb->res_cq_load_err);
	stats->res_srq_load_err = le64_to_cpu(sb->res_srq_load_err);
	stats->res_tx_pci_err = le64_to_cpu(sb->res_tx_pci_err);
	stats->res_rx_pci_err = le64_to_cpu(sb->res_rx_pci_err);
	if (!rcfw->init_oos_stats) {
		rcfw->oos_prev = le64_to_cpu(sb->res_oos_drop_count);
		rcfw->init_oos_stats = 1;
	} else {
		stats->res_oos_drop_count +=
				(le64_to_cpu(sb->res_oos_drop_count) -
				 rcfw->oos_prev) & BNG_RE_OOS_COUNT_MASK;
		rcfw->oos_prev = le64_to_cpu(sb->res_oos_drop_count);
	}

bail:
	bng_re_free_sbuf(rcfw, &sbuf, &msg, rc);
	return rc;
}

int bng_re_qext_stat(struct bng_re_rcfw *rcfw, u32 fid,
		     struct bng_re_ext_stat *estat)
{
	struct creq_query_roce_stats_ext_resp resp = {};
	struct creq_query_roce_stats_ext_resp_sb *sb;
	struct cmdq_query_roce_stats_ext req = {};
	struct bng_re_cmdqmsg msg = {};
	struct bng_re_rcfw_sbuf sbuf;
	int rc;

	sbuf.size = ALIGN(sizeof(*sb), BNG_FW_CMDQE_UNITS);
	sbuf.sb = dma_alloc_coherent(&rcfw->pdev->dev, sbuf.size,
				     &sbuf.dma_addr, GFP_KERNEL);
	if (!sbuf.sb)
		return -ENOMEM;

	sb = sbuf.sb;
	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_QUERY_ROCE_STATS_EXT_OPCODE_QUERY_ROCE_STATS,
			     sizeof(req));

	req.resp_size = sbuf.size / BNG_FW_CMDQE_UNITS;
	req.resp_addr = cpu_to_le64(sbuf.dma_addr);
	req.function_id = cpu_to_le32(fid);
	req.flags = cpu_to_le16(CMDQ_QUERY_ROCE_STATS_EXT_FLAGS_FUNCTION_ID);

	bng_re_fill_cmdqmsg(&msg, &req, &resp, &sbuf, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (rc)
		goto bail;

	estat->tx_atomic_req = le64_to_cpu(sb->tx_atomic_req_pkts);
	estat->tx_read_req = le64_to_cpu(sb->tx_read_req_pkts);
	estat->tx_read_res = le64_to_cpu(sb->tx_read_res_pkts);
	estat->tx_write_req = le64_to_cpu(sb->tx_write_req_pkts);
	estat->tx_send_req = le64_to_cpu(sb->tx_send_req_pkts);
	estat->tx_roce_pkts = le64_to_cpu(sb->tx_roce_pkts);
	estat->tx_roce_bytes = le64_to_cpu(sb->tx_roce_bytes);
	estat->rx_atomic_req = le64_to_cpu(sb->rx_atomic_req_pkts);
	estat->rx_read_req = le64_to_cpu(sb->rx_read_req_pkts);
	estat->rx_read_res = le64_to_cpu(sb->rx_read_res_pkts);
	estat->rx_write_req = le64_to_cpu(sb->rx_write_req_pkts);
	estat->rx_send_req = le64_to_cpu(sb->rx_send_req_pkts);
	estat->rx_roce_pkts = le64_to_cpu(sb->rx_roce_pkts);
	estat->rx_roce_bytes = le64_to_cpu(sb->rx_roce_bytes);
	estat->rx_roce_good_pkts = le64_to_cpu(sb->rx_roce_good_pkts);
	estat->rx_roce_good_bytes = le64_to_cpu(sb->rx_roce_good_bytes);
	estat->rx_out_of_buffer = le64_to_cpu(sb->rx_out_of_buffer_pkts);
	estat->rx_out_of_sequence = le64_to_cpu(sb->rx_out_of_sequence_pkts);
	estat->tx_cnp = le64_to_cpu(sb->tx_cnp_pkts);
	estat->rx_cnp = le64_to_cpu(sb->rx_cnp_pkts);
	estat->rx_ecn_marked = le64_to_cpu(sb->rx_ecn_marked_pkts);

bail:
	bng_re_free_sbuf(rcfw, &sbuf, &msg, rc);
	return rc;
}

static void bng_sp_fill_mpc_ah_modify_parms(struct bng_re_res *res,
					    struct ah_modify_data *data,
					    struct bng_sp_ah *ah,
					    bool for_destroy)
{
	u32 flags = 0;

	if (for_destroy) {
		flags |= AH_MODIFY_DATA_AH_MODIFY_FLAGS_AH_MODIFY_FLAGS_AH_DESTROY;
	} else {
		flags |= AH_MODIFY_DATA_AH_MODIFY_FLAGS_AH_MODIFY_FLAGS_AH_CREATE;
		flags |= AH_MODIFY_DATA_AH_MODIFY_FLAGS_AH_MODIFY_FLAGS_XID_FIRST_USE;
	}
	data->ah_modify_flags = cpu_to_le32(flags);
	/*
	 * Firmware does not interpret ah_handle; use the XID, which is
	 * identical on create and destroy and does not expose a kernel pointer.
	 */
	data->ah_handle = cpu_to_le64(ah->id);
	data->xid = cpu_to_le32(ah->id);

	if (!for_destroy) {
		if (ah->pd)
			data->pd_id = cpu_to_le32(ah->pd->id);
		data->type = ah->nw_type;
		data->hop_limit = ah->hop_limit;
		data->traffic_class = ah->traffic_class;
		data->sgid_index = cpu_to_le16(ah->sgid_index);
		/* vlan_id 0xfff (from an untagged 0xffff) means no VLAN to FW */
		data->dest_vlan_id_flow_label = cpu_to_le32((ah->flow_label &
							     CMDQ_CREATE_AH_FLOW_LABEL_MASK) |
							    ((u32)(ah->vlan_id & 0x0fff) <<
							     CMDQ_CREATE_AH_DEST_VLAN_ID_SFT));
		memcpy(data->dgid, ah->dgid.data, sizeof(data->dgid));
		memcpy(data->dest_mac, ah->dmac, sizeof(ah->dmac));
	}

	dev_dbg(&res->pdev->dev, "MPC: AH modify params - AH ID=%d, flags=0x%x, for_destroy=%s\n",
		ah->id, flags, for_destroy ? "true" : "false");
}

int bng_sp_fill_and_send_mpc_ah_modify(struct bng_re_res *res,
				       struct bng_sp_ah **ahs,
				       int num_ahs, bool for_destroy, bool block)
{
	struct bng_re_dev *rdev = to_bng_re_dev(res, bng_res);
	struct mpc_ah_modify_cmpl resp;
	struct mpc_ah_modify_cmd cmd;
	struct ah_modify_data *data;
	struct bng_sp_ah *ah;
	bool fw_rejected;
	int rc;

	if (!ahs || !*ahs)
		return -EINVAL;

	/* for 1st iteration, don't allow batch */
	if (num_ahs != 1)
		return -EINVAL;

	ah = *ahs;

	if (!for_destroy) {
		int xid;

		xid = bng_re_xm_alloc_range(res->ah_xids, 1, 0);
		if (xid < 0) {
			dev_err(&res->pdev->dev,
				"%s - error allocating ah xid\n", __func__);
			return -ENOMEM;
		}
		ah->id = xid;
	}

	memset(&cmd, 0, sizeof(cmd));
	memset(&resp, 0, sizeof(resp));
	data = (struct ah_modify_data *)&cmd.ah_modify_flags;

	bng_sp_fill_mpc_ah_modify_parms(res, data, ah, for_destroy);

	cmd.resp_size = sizeof(resp) / BNG_RE_MPC_CQ_STRIDE;
	cmd.req_type = MPC_CMD_HDR_REQ_TYPE_RCA;
	cmd.req_subtype = MPC_CMD_HDR_REQ_SUB_TYPE_RCA_AH_MODIFY;

	dev_dbg(&res->pdev->dev, "MPC: %s - sending to mpc: AH ID=%d, block=%s\n",
		__func__, ah->id, block ? "true" : "false");

	rc = bng_re_roce_mpc_xmit(rdev, &cmd, sizeof(cmd), &resp, sizeof(resp), !block);

	fw_rejected = !rc && le16_to_cpu(resp.error_code) !=
			     MPC_AH_MODIFY_CMPL_ERROR_CODE_SUCCESS;
	if (fw_rejected) {
		dev_err(&res->pdev->dev, "%s - FW rejected AH %s, id=%d, error_code=%u\n",
			__func__, for_destroy ? "destroy" : "create", ah->id,
			le16_to_cpu(resp.error_code));
		rc = -EIO;
	} else if (rc) {
		dev_err(&res->pdev->dev, "%s - error sending mpc: id=%d rc=%d\n",
			__func__, ah->id, rc);
	}

	if (for_destroy) {
		/*
		 * Release the XID only once HW confirmed the destroy; otherwise
		 * it may still be live and must not be handed to a new AH.
		 */
		if (!rc)
			bng_re_xm_free_range(res->ah_xids, ah->id, true);
		return rc;
	}

	/*
	 * After a timeout, or a stall/detach abort (-EHOSTUNREACH) that can hit
	 * once the command is posted, HW may still apply the create, so keep
	 * the XID reserved. Any other failure means no AH was created.
	 */
	if (rc && rc != -ETIMEDOUT && rc != -EHOSTUNREACH)
		bng_re_xm_free_range(res->ah_xids, ah->id, true);

	dev_dbg(&res->pdev->dev, "MPC: AH create for AH ID=%d rc=%d\n",
		ah->id, rc);
	return rc;
}
