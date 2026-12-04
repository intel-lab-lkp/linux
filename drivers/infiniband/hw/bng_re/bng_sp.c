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
	attr->max_cq_wqes = le32_to_cpu(sb->max_cqe);
	attr->max_cq_sges = attr->max_qp_sges;
	attr->max_mr = le32_to_cpu(sb->max_mr);
	attr->max_mw = le32_to_cpu(sb->max_mw);

	attr->max_mr_size = le64_to_cpu(sb->max_mr_size);
	attr->max_pd = le32_to_cpu(sb->max_pd);
	attr->max_raw_ethy_qp = le32_to_cpu(sb->max_raw_eth_qp);
	attr->max_ah = le32_to_cpu(sb->max_ah);

	attr->max_srq = le16_to_cpu(sb->max_srq);
	attr->max_srq_wqes = le32_to_cpu(sb->max_srq_wr) - 1;
	attr->max_srq_sges = sb->max_srq_sge;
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
