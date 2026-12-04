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
#include "bng_verbs.h"

#define CQE_CMP_VALID(hdr, pass)                        \
	(!!((hdr)->cqe_type_toggle & CQ_BASE_TOGGLE) ==   \
	   !((pass) & BNG_RE_FLAG_EPOCH_CONS_MASK))

#define BNG_SP_QP_MODIFY_FIRST_MODIFY \
	MPC_QP_MODIFY_CMD_QP_MODIFY_DATA_QP_MODIFY_FLAGS_QP_MODIFY_FLAGS_QP_FIRST_MODIFY
#define BNG_SP_QP_MODIFY_XID_FIRST_USE \
	MPC_QP_MODIFY_CMD_QP_MODIFY_DATA_QP_MODIFY_FLAGS_QP_MODIFY_FLAGS_XID_FIRST_USE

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
	/*
	 * FW reports one per-QP work-request limit (max_qp_wr) shared by the
	 * SQ and RQ; no RQ-specific field exists in the HSI. Initialise the
	 * RQ limit from it independently so it can diverge if one appears.
	 */
	attr->max_rq_wqes = le16_to_cpu(sb->max_qp_wr) - 1;

	/* Adjust for max_sq_wqes for variable wqe */
	attr->max_sq_wqes = min_t(u32, attr->max_sq_wqes, BNG_VAR_MAX_WQE - 1);
	attr->max_rq_wqes = min_t(u32, attr->max_rq_wqes, BNG_VAR_MAX_WQE - 1);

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
	/*
	 * Inline data is intentionally not supported by this driver, so 0 is
	 * reported (and enforced) regardless of what firmware advertises; the
	 * data-path has no inline-copy implementation.
	 */
	attr->max_inline_data = 0;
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
	attr->dev_cap_ext_flags = sb->dev_cap_ext_flags;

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
	INIT_LIST_HEAD(&cq->sqf_head);
	INIT_LIST_HEAD(&cq->rqf_head);
	spin_lock_init(&cq->flush_lock);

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

static void bng_re_free_qp_hdr_buf(struct bng_re_res *res,
				   struct bng_sp_qp *qp)
{
	struct bng_re_q *rq = &qp->rq;
	struct bng_re_q *sq = &qp->sq;

	if (qp->rq_hdr_buf)
		dma_free_coherent(&res->pdev->dev,
				  rq->max_wqe * qp->rq_hdr_buf_size,
				  qp->rq_hdr_buf, qp->rq_hdr_buf_map);
	if (qp->sq_hdr_buf)
		dma_free_coherent(&res->pdev->dev,
				  sq->max_wqe * qp->sq_hdr_buf_size,
				  qp->sq_hdr_buf, qp->sq_hdr_buf_map);
	qp->rq_hdr_buf = NULL;
	qp->sq_hdr_buf = NULL;
	qp->rq_hdr_buf_map = 0;
	qp->sq_hdr_buf_map = 0;
	qp->sq_hdr_buf_size = 0;
	qp->rq_hdr_buf_size = 0;
}

void bng_re_free_qp_res(struct bng_re_res *res,
			struct bng_sp_qp *qp)
{
	bng_re_free_qp_hdr_buf(res, qp);
	bng_re_free_hwq(res, &qp->sq.hwq);
	kvfree(qp->sq.swq);

	bng_re_free_hwq(res, &qp->rq.hwq);
	kvfree(qp->rq.swq);

	if (qp->irrq.max_elements)
		bng_re_free_hwq(res, &qp->irrq);
	if (qp->orrq.max_elements)
		bng_re_free_hwq(res, &qp->orrq);
}

/* Lock the two CQs in address order, as a QP's send and receive CQs may be swapped */
static void bng_re_order_flush_cqs(struct bng_sp_qp *qp, struct bng_sp_cq **first,
				   struct bng_sp_cq **second)
{
	*first = qp->scq;
	*second = qp->rcq;
	if (*first > *second)
		swap(*first, *second);
}

static void bng_re_acquire_cq_flush_locks(struct bng_sp_qp *qp,
					  unsigned long *flags)
	__acquires(&qp->scq->flush_lock) __acquires(&qp->rcq->flush_lock)
{
	struct bng_sp_cq *first, *second;

	bng_re_order_flush_cqs(qp, &first, &second);
	spin_lock_irqsave(&first->flush_lock, *flags);
	if (second == first)
		__acquire(&second->flush_lock);
	else
		spin_lock_nested(&second->flush_lock, SINGLE_DEPTH_NESTING);
}

static void bng_re_cancel_phantom_processing(struct bng_sp_qp *qp)
{
	qp->sq.condition = false;
	qp->sq.send_phantom = false;
	qp->sq.single = false;
}

static void __bng_re_add_flush_qp(struct bng_sp_qp *qp)
{
	struct bng_sp_cq *scq, *rcq;

	scq = qp->scq;
	rcq = qp->rcq;

	if (!qp->sq.flushed) {
		dev_dbg(&scq->hwq.pdev->dev,
			"SP: Adding to SQ Flush list = %p\n", qp);
		bng_re_cancel_phantom_processing(qp);
		list_add_tail(&qp->sq_flush, &scq->sqf_head);
		qp->sq.flushed = true;
	}
	if (!qp->srq) {
		if (!qp->rq.flushed) {
			dev_dbg(&rcq->hwq.pdev->dev,
				"SP: Adding to RQ Flush list = %p\n", qp);
			list_add_tail(&qp->rq_flush, &rcq->rqf_head);
			qp->rq.flushed = true;
		}
	}
}

static void bng_re_release_cq_flush_locks(struct bng_sp_qp *qp,
					  unsigned long *flags)
	__releases(&qp->scq->flush_lock) __releases(&qp->rcq->flush_lock)
{
	struct bng_sp_cq *first, *second;

	bng_re_order_flush_cqs(qp, &first, &second);
	if (second == first)
		__release(&second->flush_lock);
	else
		spin_unlock(&second->flush_lock);
	spin_unlock_irqrestore(&first->flush_lock, *flags);
}

void bng_re_add_flush_qp(struct bng_sp_qp *qp)
{
	unsigned long flags;

	bng_re_acquire_cq_flush_locks(qp, &flags);
	__bng_re_add_flush_qp(qp);
	bng_re_release_cq_flush_locks(qp, &flags);
}

static void __bng_re_del_flush_qp(struct bng_sp_qp *qp)
{
	if (qp->sq.flushed) {
		qp->sq.flushed = false;
		list_del(&qp->sq_flush);
	}
	if (!qp->srq) {
		if (qp->rq.flushed) {
			qp->rq.flushed = false;
			list_del(&qp->rq_flush);
		}
	}
}

static void __clean_cq(struct bng_sp_cq *cq, u64 qp)
{
	struct bng_re_hwq *cq_hwq = &cq->hwq;
	u32 peek_flags, peek_cons;
	struct cq_base *hw_cqe;
	int i;

	peek_flags = cq->dbinfo.flags;
	peek_cons = cq_hwq->cons;
	/* This loop will terminate based on value of i */
	for (i = 0; i < cq_hwq->max_elements; i++) {
		hw_cqe = bng_re_get_qe(cq_hwq, peek_cons, NULL);
		if (!CQE_CMP_VALID(hw_cqe, peek_flags))
			break; /* ring is consumed in order: first invalid CQE ends the scan */
		/*
		 * The valid test of the entry must be done first before
		 * reading any further.
		 */
		dma_rmb();
		switch (hw_cqe->cqe_type_toggle & CQ_BASE_CQE_TYPE_MASK) {
		case CQ_BASE_CQE_TYPE_REQ:
		case CQ_BASE_CQE_TYPE_TERMINAL:
		{
			struct cq_req *cqe = (struct cq_req *)hw_cqe;

			if (qp == le64_to_cpu(cqe->qp_handle))
				cqe->qp_handle = 0;
			break;
		}
		case CQ_BASE_CQE_TYPE_RES_RC:
		case CQ_BASE_CQE_TYPE_RES_UD:
		case CQ_BASE_CQE_TYPE_RES_RAWETH_QP1:
		{
			struct cq_res_rc *cqe = (struct cq_res_rc *)hw_cqe;

			if (qp == le64_to_cpu(cqe->qp_handle))
				cqe->qp_handle = 0;
			break;
		}
		default:
			break;
		}
		bng_re_hwq_incr_cons(cq_hwq->max_elements, &peek_cons,
				     1, &peek_flags);
	}
}

void bng_re_clean_qp(struct bng_sp_qp *qp)
{
	unsigned long flags;

	bng_re_acquire_cq_flush_locks(qp, &flags);
	__clean_cq(qp->scq, (u64)(unsigned long)qp);
	qp->sq.hwq.prod = 0;
	qp->sq.hwq.cons = 0;
	qp->sq.swq_start = 0;
	qp->sq.swq_last = 0;
	__clean_cq(qp->rcq, (u64)(unsigned long)qp);
	qp->rq.hwq.prod = 0;
	qp->rq.hwq.cons = 0;
	qp->rq.swq_start = 0;
	qp->rq.swq_last = 0;

	__bng_re_del_flush_qp(qp);
	bng_re_release_cq_flush_locks(qp, &flags);
}

int bng_re_alloc_init_swq(struct bng_re_q *que)
{
	int indx;

	que->swq = kvcalloc(que->max_sw_wqe, sizeof(*que->swq), GFP_KERNEL);
	if (!que->swq)
		return -ENOMEM;

	que->swq_start = 0;
	que->swq_last = que->max_sw_wqe - 1;
	for (indx = 0; indx < que->max_sw_wqe; indx++)
		que->swq[indx].next_idx = indx + 1;
	que->swq[que->swq_last].next_idx = 0;
	que->swq_last = 0;

	return 0;
}

static bool bng_sp_get_initial_created_flag(struct bng_re_res *res,
					    struct bng_sp_qp *qp)
{
	struct bng_re_reftbl *tbl;
	unsigned long flag;
	bool val = false;
	u32 qp_idx;

	tbl = &res->reftbl.qpref;
	qp_idx = map_qp_id_to_reftbl_indx(qp->id, tbl);
	spin_lock_irqsave(&tbl->lock, flag);
	/* Make sure we have the right table index */
	if (tbl->rec[qp_idx].xid == qp->id &&
	    tbl->rec[qp_idx].handle == qp)
		val = tbl->rec[qp_idx].initial_mpc_sent;
	spin_unlock_irqrestore(&tbl->lock, flag);
	return val;
}

static bool is_optimized_state_transition(struct bng_sp_qp *qp)
{
	if ((qp->cur_qp_state == CMDQ_MODIFY_QP_NEW_STATE_INIT &&
	     qp->state == CMDQ_MODIFY_QP_NEW_STATE_RTR) ||
	     (qp->cur_qp_state == CMDQ_MODIFY_QP_NEW_STATE_RTR &&
	     qp->state == CMDQ_MODIFY_QP_NEW_STATE_RTS))
		return true;

	return false;
}

static void bng_set_mandatory_attributes(struct bng_re_res *res,
					 struct bng_sp_qp *qp,
					 struct cmdq_modify_qp *req)
{
	u32 mandatory_flags = 0;

	if (qp->type == CMDQ_MODIFY_QP_QP_TYPE_RC)
		mandatory_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_ACCESS;

	if (qp->cur_qp_state == CMDQ_MODIFY_QP_NEW_STATE_INIT &&
	    qp->state == CMDQ_MODIFY_QP_NEW_STATE_RTR) {
		if (qp->type == CMDQ_MODIFY_QP_QP_TYPE_RC && qp->srq)
			req->flags = cpu_to_le16(CMDQ_MODIFY_QP_FLAGS_SRQ_USED);
		mandatory_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_PKEY;
	}

	if (_is_min_rnr_in_rtr_rts_mandatory(res->dattr->dev_cap_flags2) &&
	    (qp->cur_qp_state == CMDQ_MODIFY_QP_NEW_STATE_RTR &&
	    qp->state == CMDQ_MODIFY_QP_NEW_STATE_RTS)) {
		if (qp->type == CMDQ_MODIFY_QP_QP_TYPE_RC)
			mandatory_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_MIN_RNR_TIMER;
	}

	if (qp->type == CMDQ_MODIFY_QP_QP_TYPE_UD || qp->type == CMDQ_MODIFY_QP_QP_TYPE_GSI)
		mandatory_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_QKEY;

	qp->modify_flags |= mandatory_flags;
	req->qp_type = qp->type;
}

static int bng_sp_get_iqm_xrrq_size(bool xrrq, struct bng_re_res *res, struct bng_re_qp *qp)
{
	struct bng_sp_qp *sp = &qp->sp_qp;
	int xrrq_overflow = 0;
	int iqm_xrrq_size;
	int qp_xrrq_size;
	int xrrq_size;

	iqm_xrrq_size = xrrq ? qp->iqm_res.irrq_size : qp->iqm_res.orrq_size;
	qp_xrrq_size = xrrq ? sp->max_dest_rd_atomic : sp->max_rd_atomic;
	qp_xrrq_size = max_t(int, 4, qp_xrrq_size);
	/* To avoid irrq overflow, irrq needs to be greater than orrq */
	xrrq_overflow = xrrq ?  BNG_RE_IQM_IRRQ_OVERFLOW_COMP : 0;
	qp_xrrq_size = qp_xrrq_size + xrrq_overflow;

	if (xrrq)
		iqm_xrrq_size = IRRQ_CACHELINE_TO_ENTRIES(iqm_xrrq_size);
	else
		iqm_xrrq_size = ORRQ_CACHELINE_TO_ENTRIES(iqm_xrrq_size);

	/* irrq/orrq size will be minimum of device attribute & per qp rd_atomic size */
	xrrq_size = min_t(int, iqm_xrrq_size, qp_xrrq_size);

	return xrrq_size;
}

static int bng_sp_fill_mpc_qp_create_parms(struct bng_re_res *res,
					   struct qp_modify_data *d,
					   struct bng_re_qp *qp)
{
	struct bng_sp_qp *sp = &qp->sp_qp;
	struct bng_re_q *sq = &sp->sq;
	struct bng_re_q *rq = &sp->rq;
	struct bng_re_pbl *pbl;
	u32 qp_flags = 0;
	u8 pg_sz_lvl = 0;
	u16 nsge;

	d->qp_cid = cpu_to_le32(sp->id);
	if (!test_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT, &sp->flags)) {
		u8 qmf = BNG_SP_QP_MODIFY_FIRST_MODIFY;

		if (!bng_sp_get_initial_created_flag(res, sp))
			qmf |= BNG_SP_QP_MODIFY_XID_FIRST_USE;

		d->qp_modify_flags |= qmf;
	}

	if (sp->type != CMDQ_CREATE_QP_TYPE_GSI &&
	    _is_ext_stats_supported(sp->dev_cap_ext_flags)) {
		d->ext_stats_ctx_id = cpu_to_le32(sp->roce_stat_ext_xid);
		qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_EXT_STATS_CTX_VALID;
	}

	d->qp_type = sp->type;
	d->type = sp->type;
	d->schq_id = 0;
	d->dpi = cpu_to_le32(sp->dpi->dpi);
	d->qp_handle = cpu_to_le64(sp->qp_handle);
	d->sq_size = cpu_to_le32(sq->max_sw_wqe);
	d->scq_cid = cpu_to_le32(sp->scq->id);
	pbl = &sq->hwq.pbl[BNG_PBL_LVL_0];
	d->sq_pbl = cpu_to_le64(pbl->pg_map_arr[0]);

	qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_RESERVED_LKEY_ENABLE;
	qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_FR_PMR_ENABLED;
	if (sp->sig_type)
		qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_FORCE_COMPLETION;
	qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_VARIABLE_SIZED_WQE_ENABLED;
	if (sp->type == CMDQ_CREATE_QP_TYPE_RC)
		qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_RDMA_READ_OR_ATOMICS_USED;
	if (sp->type == CMDQ_CREATE_QP_TYPE_GSI || sp->type == CMDQ_CREATE_QP_TYPE_UD)
		qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_RESPONDER_UD_CQE_WITH_CFA;
	if (res->dattr &&
	    bng_ext_stats_supported(res->cctx, res->dattr->dev_cap_flags))
		qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_EXT_STATS_ENABLED;
	if (res->cctx->modes.te_bypass)
		qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_OPTIMIZED_TRANSMIT_ENABLED;

	pg_sz_lvl = (bng_re_base_pg_size(&sq->hwq) << CMDQ_CREATE_QP_SQ_PG_SIZE_SFT);
	pg_sz_lvl |= (sq->hwq.level & CMDQ_CREATE_QP_SQ_LVL_MASK) << CMDQ_CREATE_QP_SQ_LVL_SFT;
	d->sq_pg_size_sq_lvl = pg_sz_lvl;
	d->sq_fwo_sq_sge =
			cpu_to_le16(((0 << CMDQ_CREATE_QP_SQ_FWO_SFT) &
				    CMDQ_CREATE_QP_SQ_FWO_MASK) |
				    (sq->max_sge & CMDQ_CREATE_QP_SQ_SGE_MASK));

	d->sq_max_num_wqes = cpu_to_le16(min_t(u16, sq->max_wqe - 1, SQ_MAX_NUM_WQES_DEFAULT));

	if (!sp->srq && rq->max_wqe) {
		pbl = &rq->hwq.pbl[BNG_PBL_LVL_0];
		d->rq_pbl = cpu_to_le64(pbl->pg_map_arr[0]);
		pg_sz_lvl = (bng_re_base_pg_size(&rq->hwq) <<
			     CMDQ_CREATE_QP_RQ_PG_SIZE_SFT);
		pg_sz_lvl |= (rq->hwq.level & CMDQ_CREATE_QP_RQ_LVL_MASK)
						<< CMDQ_CREATE_QP_RQ_LVL_SFT;
		d->rq_pg_size_rq_lvl = pg_sz_lvl;
		nsge = rq->max_sge;
		d->rq_fwo_rq_sge =
				cpu_to_le16(((0 << CMDQ_CREATE_QP_RQ_FWO_SFT) &
					    CMDQ_CREATE_QP_RQ_FWO_MASK) |
					    (nsge & CMDQ_CREATE_QP_RQ_SGE_MASK));

		d->rq_size = cpu_to_le32(rq->max_wqe);
		d->rq_prod_idx = cpu_to_le16((u16)(rq->hwq.prod & 0xffffU));
	} else {
		d->rq_size = 0;
		d->rq_prod_idx = 0;
	}

	if (sp->srq) {
		qp_flags |= CMDQ_CREATE_QP_QP_FLAGS_SRQ_USED;
		d->srq_cid = cpu_to_le32(sp->srq->id);
	}

	d->rcq_cid = cpu_to_le32(sp->rcq->id);

	if (sp->type == CMDQ_CREATE_QP_TYPE_RC &&
	    qp->iqm_res.irrq_addr != BNG_RE_IQM_INVALID_IDX) {
		d->msn_iqp = cpu_to_le32(qp->iqm_res.msn_addr);
		d->irrq_iqp = cpu_to_le32(qp->iqm_res.irrq_addr);
		d->orrq_iqp = cpu_to_le32(qp->iqm_res.orrq_addr);
		d->msn_size = cpu_to_le32(qp->iqm_res.msn_size);
		d->irrq_size = cpu_to_le32(qp->iqm_res.irrq_size);
		d->orrq_size = cpu_to_le32(qp->iqm_res.orrq_size);
	}

	d->qp_flags = cpu_to_le32(qp_flags);
	d->pd_id = cpu_to_le32(sp->pd->id);

	return 0;
}

static void __filter_modify_flags(struct bng_sp_qp *qp)
{
	switch (qp->cur_qp_state) {
	case CMDQ_MODIFY_QP_NEW_STATE_RESET:
		switch (qp->state) {
		case CMDQ_MODIFY_QP_NEW_STATE_INIT:
			break;
		default:
			break;
	}
		break;
	case CMDQ_MODIFY_QP_NEW_STATE_INIT:
		switch (qp->state) {
		case CMDQ_MODIFY_QP_NEW_STATE_RTR:
			/* INIT->RTR, configure the path_mtu to the default
			 * 2048 if not being requested
			 */
			if (qp->type != CMDQ_CREATE_QP_TYPE_GSI &&
			    qp->type != CMDQ_CREATE_QP_TYPE_UD &&
			    !(qp->modify_flags &
			    CMDQ_MODIFY_QP_MODIFY_MASK_PATH_MTU)) {
				qp->modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_PATH_MTU;
				qp->path_mtu = CMDQ_MODIFY_QP_PATH_MTU_MTU_2048;
			}

			/* Bono FW requires the max_dest_rd_atomic to be >= 1 */
			if (qp->max_dest_rd_atomic < 1)
				qp->max_dest_rd_atomic = 1;

			/* TODO: Bono FW 0.0.12.0+ does not allow SRC_MAC modification */
			qp->modify_flags &= ~CMDQ_MODIFY_QP_MODIFY_MASK_SRC_MAC;
			/* Bono FW 20.6.5 requires SGID_INDEX to be configured */
			if (!(qp->modify_flags & CMDQ_MODIFY_QP_MODIFY_MASK_SGID_INDEX)) {
				qp->modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_SGID_INDEX;
				qp->ah.sgid_index = 0;
			}
				break;
		default:
			break;
		}
			break;
	case CMDQ_MODIFY_QP_NEW_STATE_RTR:
		switch (qp->state) {
		case CMDQ_MODIFY_QP_NEW_STATE_RTS:
			/* Bono FW requires the max_rd_atomic to be >= 1 */
			if (qp->max_rd_atomic < 1)
				qp->max_rd_atomic = 1;

			/* TODO: Bono FW 0.0.12.0+ does not allow PKEY_INDEX,
			 * DGID, FLOW_LABEL, SGID_INDEX, HOP_LIMIT,
			 * TRAFFIC_CLASS, DEST_MAC, PATH_MTU, RQ_PSN,
			 * MIN_RNR_TIMER, MAX_DEST_RD_ATOMIC, DEST_QP_ID
			 * modification
			 */

			qp->modify_flags &=
					~(CMDQ_MODIFY_QP_MODIFY_MASK_PKEY |
					CMDQ_MODIFY_QP_MODIFY_MASK_DGID |
					CMDQ_MODIFY_QP_MODIFY_MASK_FLOW_LABEL |
					CMDQ_MODIFY_QP_MODIFY_MASK_SGID_INDEX |
					CMDQ_MODIFY_QP_MODIFY_MASK_HOP_LIMIT |
					CMDQ_MODIFY_QP_MODIFY_MASK_TRAFFIC_CLASS |
					CMDQ_MODIFY_QP_MODIFY_MASK_DEST_MAC |
					CMDQ_MODIFY_QP_MODIFY_MASK_PATH_MTU |
					CMDQ_MODIFY_QP_MODIFY_MASK_RQ_PSN |
					CMDQ_MODIFY_QP_MODIFY_MASK_MIN_RNR_TIMER |
					CMDQ_MODIFY_QP_MODIFY_MASK_MAX_DEST_RD_ATOMIC |
					CMDQ_MODIFY_QP_MODIFY_MASK_DEST_QP_ID);
				break;
		default:
			break;
		}
		break;
	case CMDQ_MODIFY_QP_NEW_STATE_RTS:
		break;
	case CMDQ_MODIFY_QP_NEW_STATE_SQD:
		break;
	case CMDQ_MODIFY_QP_NEW_STATE_SQE:
		break;
	case CMDQ_MODIFY_QP_NEW_STATE_ERR:
		break;
	default:
		break;
	}
}

static int bng_sp_fill_mpc_qp_modify_parms(struct bng_re_res *res,
					   struct qp_modify_data *d,
					   struct bng_re_qp *qp)
{
	struct cmdq_modify_qp temp_req = {};
	struct bng_sp_qp *sp = &qp->sp_qp;
	u32 m = (u32)sp->modify_flags;
	u16 vlan;

	/* Filter out the qp_attr_mask based on the state->new transition */
	__filter_modify_flags(sp);
	m = (u32)sp->modify_flags;

	/* Check if QP free flag is required */
	if (test_bit(BNG_SP_QP_FLAG_MPC_QP_FREE, &sp->flags))
		d->qp_modify_flags |=
			MPC_QP_MODIFY_CMD_QP_MODIFY_DATA_QP_MODIFY_FLAGS_QP_MODIFY_FLAGS_QP_FREE;

	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_STATE) {
		/* Set mandatory attributes for INIT -> RTR and RTR -> RTS
		 * transition
		 */
		if (_is_optimize_modify_qp_supported(res->dattr->dev_cap_flags2) &&
		    is_optimized_state_transition(sp)) {
			bng_set_mandatory_attributes(res, sp, &temp_req);
			d->flags = temp_req.flags;
			d->qp_type = temp_req.qp_type;
			/* The mandatory bits were just added to modify_flags */
			m = (u32)sp->modify_flags;
		}
	}

	if (bng_re_init_fw_state_rtr_enabled(res->cctx))
		d->rq_prod_idx = cpu_to_le16(sp->req_buffer_count);

	if (sp->udcc_exclude)
		d->flags |= cpu_to_le16(CMDQ_MODIFY_QP_FLAGS_EXCLUDE_QP_UDCC);

	d->modify_mask = cpu_to_le32(m);
	d->qp_cid = cpu_to_le32(sp->id);

	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_STATE) {
		d->network_type_en_sqd_async_notify_new_state =
				(sp->state & CMDQ_MODIFY_QP_NEW_STATE_MASK) |
				(sp->en_sqd_async_notify
						? CMDQ_MODIFY_QP_EN_SQD_ASYNC_NOTIFY : 0);
	}
	d->network_type_en_sqd_async_notify_new_state |= sp->nw_type;

	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_ACCESS)
		d->access = sp->access;
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_PKEY)
		d->pkey = cpu_to_le16(IB_DEFAULT_PKEY_FULL);
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_QKEY)
		d->qkey = cpu_to_le32(sp->qkey);
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_FLOW_LABEL)
		d->flow_label = cpu_to_le32(sp->ah.flow_label);
	/* The GID is a byte array, so copy it as is; no word conversion is needed */
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_DGID)
		memcpy(d->dgid, sp->ah.dgid.data, sizeof(d->dgid));
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_SGID_INDEX)
		d->sgid_index = cpu_to_le16(res->sgid_tbl.hw_id[sp->ah.sgid_index]);
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_HOP_LIMIT)
		d->hop_limit = sp->ah.hop_limit;
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_TRAFFIC_CLASS)
		d->traffic_class = sp->ah.traffic_class;
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_DEST_MAC)
		memcpy(d->dest_mac, sp->ah.dmac, 6);
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_PATH_MTU)
		d->path_mtu_pingpong_push_enable = sp->path_mtu;
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_TIMEOUT)
		d->timeout = sp->timeout;
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_RETRY_CNT)
		d->retry_cnt = sp->retry_cnt;
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_RNR_RETRY)
		d->rnr_retry = sp->rnr_retry;
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_MIN_RNR_TIMER)
		d->min_rnr_timer = sp->min_rnr_timer;
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_RQ_PSN)
		d->rq_psn = cpu_to_le32(sp->rq.psn);
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_SQ_PSN)
		d->sq_psn = cpu_to_le32(sp->sq.psn);

	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_MAX_RD_ATOMIC)
		d->max_rd_atomic = bng_sp_get_iqm_xrrq_size(0, res, qp);

	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_MAX_DEST_RD_ATOMIC)
		d->max_dest_rd_atomic = bng_sp_get_iqm_xrrq_size(1, res, qp);

	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_SQ_SIZE)
		d->sq_size = cpu_to_le32(bng_re_set_sq_size(&sp->sq));
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_RQ_SIZE) {
		if (!sp->srq && sp->rq.max_wqe)
			d->rq_size = cpu_to_le32(sp->rq.max_wqe);
	}
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_SQ_SGE)
		d->sq_sge = cpu_to_le16(sp->sq.max_sge);
	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_RQ_SGE && !sp->srq)
		d->rq_sge = cpu_to_le16(sp->rq.max_sge);

	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_DEST_QP_ID)
		d->dest_qp_id = cpu_to_le32(sp->dest_qpn);

	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_ENABLE_CC)
		d->enable_cc = cpu_to_le16(CMDQ_MODIFY_QP_ENABLE_CC);

	if (m & CMDQ_MODIFY_QP_MODIFY_MASK_VLAN_ID) {
		vlan = ((res->sgid_tbl.tbl[sp->ah.sgid_index].vlan_id
				<< CMDQ_MODIFY_QP_VLAN_ID_SFT) &
				CMDQ_MODIFY_QP_VLAN_ID_MASK);
		vlan |= ((sp->ah.sl << CMDQ_MODIFY_QP_VLAN_PCP_SFT) &
				CMDQ_MODIFY_QP_VLAN_PCP_MASK);
		d->vlan_pcp_vlan_dei_vlan_id = cpu_to_le16(vlan);
	}

	return 0;
}

static int bng_sp_fill_mpc_qp_modify_and_create_parms(struct bng_re_res *res,
						      struct qp_modify_data *d,
						      struct bng_re_qp *qp)
{
	if (!test_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT, &qp->sp_qp.flags) &&
	    !test_bit(BNG_SP_QP_FLAG_MPC_QP_FREE, &qp->sp_qp.flags))
		bng_sp_fill_mpc_qp_create_parms(res, d, qp);

	bng_sp_fill_mpc_qp_modify_parms(res, d, qp);
	return 0;
}

static void bng_sp_set_initial_created_flag(struct bng_re_res *res,
					    struct bng_sp_qp *qp)
{
	u32 qp_idx;
	unsigned long flag;
	struct bng_re_reftbl *tbl;

	tbl = &res->reftbl.qpref;
	qp_idx = map_qp_id_to_reftbl_indx(qp->id, tbl);
	spin_lock_irqsave(&tbl->lock, flag);
	/* Make sure we have the right table index */
	if (tbl->rec[qp_idx].xid == qp->id &&
	    tbl->rec[qp_idx].handle == qp &&
	    !tbl->rec[qp_idx].initial_mpc_sent)
		tbl->rec[qp_idx].initial_mpc_sent = true;
	spin_unlock_irqrestore(&tbl->lock, flag);
}

int bng_sp_fill_and_send_mpc_qp_modify(struct bng_re_res *res,
				       struct bng_re_qp *qp)
{
	struct bng_re_dev *rdev = to_bng_re_dev(res, bng_res);
	struct mpc_qp_modify_cmpl resp;
	struct mpc_qp_modify_cmd cmd;
	struct qp_modify_data *d;
	u32 cpu_modify_mask;
	int rc = 0;

	if (bng_re_init_fw_state_rtr_enabled(res->cctx)) {
		if (!test_bit(BNG_SP_QP_FLAG_MPC_QP_FREE, &qp->sp_qp.flags)) {
			if ((qp->sp_qp.state == CMDQ_MODIFY_QP_NEW_STATE_RESET ||
			     qp->sp_qp.state == CMDQ_MODIFY_QP_NEW_STATE_INIT) &&
			     (qp->sp_qp.cur_qp_state == CMDQ_MODIFY_QP_NEW_STATE_RESET ||
			     qp->sp_qp.cur_qp_state == CMDQ_MODIFY_QP_NEW_STATE_INIT)) {
				dev_warn(&res->pdev->dev,
					 "MPC-skip modify qp- id: %d State: %d->%d\n",
					 qp->sp_qp.id, qp->sp_qp.cur_qp_state,
					 qp->sp_qp.state);
				qp->sp_qp.cur_qp_state = qp->sp_qp.state;
				return 0;
			}
		}
	}

	memset(&cmd, 0, sizeof(cmd));
	memset(&resp, 0, sizeof(resp));

	d = (struct qp_modify_data *)&cmd.qp_cid;
	bng_sp_fill_mpc_qp_modify_and_create_parms(res, d, qp);

	cmd.resp_size = sizeof(resp) / BNG_RE_MPC_CQ_STRIDE;
	cmd.req_type = MPC_CMD_HDR_REQ_TYPE_RCA;
	cmd.req_subtype = MPC_CMD_HDR_REQ_SUB_TYPE_RCA_QP_MODIFY;

	dev_dbg(&res->pdev->dev, "MPC: ROCE QP modify id:%d %d->%d\n",
		qp->sp_qp.id, qp->sp_qp.cur_qp_state, qp->sp_qp.state);

	cpu_modify_mask = le32_to_cpu(d->modify_mask);

	if ((MPC_QP_MODIFY_CMD_QP_MODIFY_DATA_QP_MODIFY_FLAGS_QP_MODIFY_FLAGS_QP_FIRST_MODIFY &
					cmd.qp_modify_flags) &&
					!(cpu_modify_mask & CMDQ_MODIFY_QP_MODIFY_MASK_STATE)) {
		dev_err(&res->pdev->dev,
			"%s: bad state trans. cqpst:%d,qpst:%d,xid:%d,mask:%x",
			__func__,
			qp->sp_qp.cur_qp_state,
			qp->sp_qp.state,
			qp->sp_qp.id,
			cpu_modify_mask);
		return -EINVAL;
	}

	rc = bng_re_roce_mpc_xmit(rdev, &cmd, sizeof(cmd),
				  &resp, sizeof(resp), false);

	if (rc) {
		dev_err(&res->pdev->dev, "MPC: QP modify failed for QP %d, rc=%d\n",
			qp->sp_qp.id, rc);
		return rc;
	}

	if (le16_to_cpu(resp.error_code) != MPC_QP_MODIFY_CMPL_ERROR_CODE_SUCCESS) {
		dev_err(&res->pdev->dev,
			"MPC: QP modify cmpl error=%u qp=%u\n",
			le16_to_cpu(resp.error_code), qp->sp_qp.id);
		return -EIO;
	}

	if (qp->sp_qp.id != 1 &&
	    le32_to_cpu(resp.xid) != qp->sp_qp.id) {
		dev_err(&res->pdev->dev,
			"MPC: ROCE QP modify xid mismatch cmd:%d resp:%u\n",
			qp->sp_qp.id, le32_to_cpu(resp.xid));
		return -EIO;
	}

	if (qp->sp_qp.state == CMDQ_MODIFY_QP_NEW_STATE_RTR)
		qp->sp_qp.lag_src_mac = le32_to_cpu(resp.lag_src_mac);

	if (!test_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT, &qp->sp_qp.flags)) {
		set_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT, &qp->sp_qp.flags);

		/* INITIAL_CREATE_SENT is reset when the QP state is modified to RST
		 * QP_DESTROY has QP_FREE flag to release some stats resource
		 * as part of QP destroy in FW and can be sent in RST state
		 */

		if (!test_bit(BNG_SP_QP_FLAG_MPC_ALLOW_QP_DESTROY, &qp->sp_qp.flags)) {
			set_bit(BNG_SP_QP_FLAG_MPC_ALLOW_QP_DESTROY, &qp->sp_qp.flags);
			dev_dbg(&res->pdev->dev, "MPC: QP %d marked as initial create sent\n",
				qp->sp_qp.id);
		}
	}

	qp->sp_qp.cur_qp_state = qp->sp_qp.state;

	/* If the QP is moved back to INIT->RTR then send create params again */
	if (qp->sp_qp.cur_qp_state == CMDQ_MODIFY_QP_NEW_STATE_RESET) {
		clear_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT, &qp->sp_qp.flags);
		dev_dbg(&res->pdev->dev, "MPC: QP[%d] CLEAR initial create sent flag\n",
			qp->sp_qp.id);
	}

	bng_sp_set_initial_created_flag(res, &qp->sp_qp);

	return 0;
}

int bng_sp_mpc_modify_qp(struct bng_re_res *res, struct bng_sp_qp *sp_qp)
{
	struct bng_re_qp *qp = container_of(sp_qp, struct bng_re_qp, sp_qp);

	return bng_sp_fill_and_send_mpc_qp_modify(res, qp);
}

int bng_sp_query_qp(struct bng_re_res *res, struct bng_sp_qp *qp)
{
	struct bng_re_rcfw *rcfw = res->rcfw;
	struct creq_query_qp_resp resp = {};
	struct bng_re_cmdqmsg msg = {};
	struct bng_re_rcfw_sbuf sbuf;
	struct creq_query_qp_resp_sb *sb;
	struct cmdq_query_qp req = {};
	int rc, i;

	bng_re_rcfw_cmd_prep((struct cmdq_base *)&req,
			     CMDQ_BASE_OPCODE_QUERY_QP,
			     sizeof(req));

	sbuf.size = ALIGN(sizeof(*sb), BNG_FW_CMDQE_UNITS);
	sbuf.sb = dma_alloc_coherent(&rcfw->pdev->dev, sbuf.size,
				     &sbuf.dma_addr, GFP_KERNEL);
	if (!sbuf.sb)
		return -ENOMEM;
	req.resp_size = sbuf.size / BNG_FW_CMDQE_UNITS;
	req.qp_cid = cpu_to_le32(qp->id);
	sb = sbuf.sb;

	bng_re_fill_cmdqmsg(&msg, &req, &resp, &sbuf, sizeof(req),
			    sizeof(resp), 0);
	rc = bng_re_rcfw_send_message(rcfw, &msg);
	if (!rc) {
		qp->state = sb->en_sqd_async_notify_state & CREQ_QUERY_QP_RESP_SB_STATE_MASK;
		qp->cur_qp_state = qp->state; /* Assume same for now */
		qp->en_sqd_async_notify =
			(sb->en_sqd_async_notify_state &
			CREQ_QUERY_QP_RESP_SB_EN_SQD_ASYNC_NOTIFY) ? 1 : 0;
		qp->access = sb->access;
		qp->pkey_index = le16_to_cpu(sb->pkey);
		qp->qkey = le32_to_cpu(sb->qkey);
		/* The firmware reports the hardware GID index; map it back to the table
		 * index. host_sgid_index is the caller's own and is left untouched.
		 */
		qp->ah.sgid_index = 0;
		for (i = 0; i < res->sgid_tbl.max; i++) {
			if (res->sgid_tbl.hw_id[i] == le16_to_cpu(sb->sgid_index)) {
				qp->ah.sgid_index = i;
				break;
			}
		}
		qp->udp_sport = le16_to_cpu(sb->udp_src_port);
		qp->ah.hop_limit = sb->hop_limit;
		qp->ah.traffic_class = sb->traffic_class;
		qp->ah.sl = 0;
		/* Store it in the CMDQ_MODIFY_QP_PATH_MTU_* encoding that __to_ib_mtu() expects */
		qp->path_mtu = ((le16_to_cpu(sb->path_mtu_dest_vlan_id)
				 & CREQ_QUERY_QP_RESP_SB_PATH_MTU_MASK)
				>> CREQ_QUERY_QP_RESP_SB_PATH_MTU_SFT)
				<< CMDQ_MODIFY_QP_PATH_MTU_SFT;
		qp->timeout = sb->timeout;
		qp->retry_cnt = sb->retry_cnt;
		qp->rnr_retry = sb->rnr_retry;
		qp->min_rnr_timer = sb->min_rnr_timer;
		qp->port_id = le16_to_cpu(sb->port_id);
		qp->rq.psn = le32_to_cpu(sb->rq_psn) & 0xffffff;
		qp->max_rd_atomic = sb->max_rd_atomic;
		qp->sq.psn = le32_to_cpu(sb->sq_psn) & 0xffffff;
		qp->max_dest_rd_atomic = sb->max_dest_rd_atomic;
		qp->dest_qpn = le32_to_cpu(sb->dest_qp_id);
		memcpy(qp->ah.dgid.data, sb->dgid, sizeof(qp->ah.dgid.data));
	}
	dma_free_coherent(&rcfw->pdev->dev, sbuf.size,
			  sbuf.sb, sbuf.dma_addr);

	return rc;
}
