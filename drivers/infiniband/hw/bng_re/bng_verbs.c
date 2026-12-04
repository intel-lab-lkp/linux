// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Broadcom.

#include <linux/interrupt.h>
#include <linux/types.h>
#include <linux/pci.h>
#include <linux/io.h>
#include <linux/crc16.h>
#include <net/addrconf.h>
#include <rdma/ib_cache.h>
#include <rdma/ib_verbs.h>
#include <rdma/ib_umem.h>
#include <rdma/ib_pack.h>
#include <rdma/ib_addr.h>
#include <rdma/ib_mad.h>
#include <rdma/uverbs_ioctl.h>
#include <rdma/bng_re-abi.h>

#include "bng_res.h"
#include "bng_fw.h"
#include "bnge.h"
#include "bnge_auxr.h"
#include "bng_re.h"
#include "bng_verbs.h"
#include "bng_fp.h"
#include "bng_xid.h"

int bng_re_query_device(struct ib_device *ibdev,
			struct ib_device_attr *ib_attr,
			struct ib_udata *udata)
{
	struct bng_re_dev *rdev = to_bng_re_dev(ibdev, ibdev);
	struct bng_re_dev_attr *dev_attr = rdev->dev_attr;

	memset(ib_attr, 0, sizeof(*ib_attr));
	/* fw_ver is reported as the raw version bytes (major, minor, build,
	 * reserved) in the lowest-addressed bytes of the u64. The byte layout is
	 * the same on every host, but the integer value is not: it depends on the
	 * host endianness. The version string comes from bng_re_query_fw_str().
	 */
	memcpy(&ib_attr->fw_ver, dev_attr->fw_ver,
	       min(sizeof(dev_attr->fw_ver),
		   sizeof(ib_attr->fw_ver)));
	addrconf_addr_eui48((u8 *)&ib_attr->sys_image_guid,
			    rdev->netdev->dev_addr);
	ib_attr->max_mr_size = BNG_RE_MAX_MR_SIZE;
	ib_attr->page_size_cap = BNG_RE_PAGE_SIZE_SUPPORTED;
	ib_attr->vendor_id = rdev->aux_dev->pdev->vendor;
	ib_attr->vendor_part_id = rdev->aux_dev->pdev->device;
	ib_attr->hw_ver = rdev->aux_dev->pdev->revision;
	ib_attr->max_qp = dev_attr->max_qp;
	ib_attr->max_qp_wr = dev_attr->max_sq_wqes;
	ib_attr->device_cap_flags = IB_DEVICE_CURR_QP_STATE_MOD
				    | IB_DEVICE_RC_RNR_NAK_GEN
				    | IB_DEVICE_SHUTDOWN_PORT
				    | IB_DEVICE_SYS_IMAGE_GUID
				    | IB_DEVICE_PORT_ACTIVE_EVENT
				    | IB_DEVICE_N_NOTIFY_CQ
				    | IB_DEVICE_MEM_MGT_EXTENSIONS;
	ib_attr->kernel_cap_flags = IBK_LOCAL_DMA_LKEY;
	ib_attr->max_send_sge = dev_attr->max_qp_sges;
	ib_attr->max_recv_sge = dev_attr->max_qp_sges;
	ib_attr->max_sge_rd = dev_attr->max_qp_sges;
	ib_attr->max_cq = dev_attr->max_cq;
	ib_attr->max_cqe = dev_attr->max_cq_wqes;
	ib_attr->max_mr = dev_attr->max_mr;
	ib_attr->max_pd = dev_attr->max_pd;
	ib_attr->max_qp_rd_atom = dev_attr->max_qp_rd_atom;
	ib_attr->max_qp_init_rd_atom = dev_attr->max_qp_init_rd_atom;
	ib_attr->atomic_cap = IB_ATOMIC_NONE;
	ib_attr->masked_atomic_cap = IB_ATOMIC_NONE;
	if (dev_attr->is_atomic) {
		ib_attr->atomic_cap = IB_ATOMIC_GLOB;
		ib_attr->masked_atomic_cap = IB_ATOMIC_GLOB;
	}
	ib_attr->max_ee_rd_atom = 0;
	ib_attr->max_res_rd_atom = 0;
	ib_attr->max_ee_init_rd_atom = 0;
	ib_attr->max_ee = 0;
	ib_attr->max_rdd = 0;
	ib_attr->max_mw = dev_attr->max_mw;
	ib_attr->max_raw_ipv6_qp = 0;
	ib_attr->max_raw_ethy_qp = dev_attr->max_raw_ethy_qp;
	ib_attr->max_mcast_grp = 0;
	ib_attr->max_mcast_qp_attach = 0;
	ib_attr->max_total_mcast_qp_attach = 0;
	ib_attr->max_ah = dev_attr->max_ah;
	ib_attr->max_srq = dev_attr->max_srq;
	ib_attr->max_srq_wr = dev_attr->max_srq_wqes;
	ib_attr->max_srq_sge = dev_attr->max_srq_sges;
	ib_attr->max_fast_reg_page_list_len = MAX_PBL_LVL_1_PGS;
	ib_attr->max_pkeys = 1;
	ib_attr->local_ca_ack_delay = BNG_RE_DEFAULT_ACK_DELAY;

	return 0;
}

int bng_re_modify_device(struct ib_device *ibdev,
			 int device_modify_mask,
			 struct ib_device_modify *device_modify)
{
	ibdev_dbg(ibdev, "Modify device with mask 0x%x", device_modify_mask);

	if (device_modify_mask & ~IB_DEVICE_MODIFY_NODE_DESC)
		return -EOPNOTSUPP;

	if (!(device_modify_mask & IB_DEVICE_MODIFY_NODE_DESC))
		return 0;

	memcpy(ibdev->node_desc, device_modify->node_desc, IB_DEVICE_NODE_DESC_MAX);

	return 0;
}

void bng_re_query_fw_str(struct ib_device *ibdev, char *str)
{
	struct bng_re_dev *rdev = to_bng_re_dev(ibdev, ibdev);

	snprintf(str, IB_FW_VERSION_NAME_MAX, "%d.%d.%d.%d",
		 rdev->dev_attr->fw_ver[0], rdev->dev_attr->fw_ver[1],
		 rdev->dev_attr->fw_ver[2], rdev->dev_attr->fw_ver[3]);
}

int bng_re_query_port(struct ib_device *ibdev, u32 port_num,
		      struct ib_port_attr *port_attr)
{
	struct bng_re_dev *rdev = to_bng_re_dev(ibdev, ibdev);
	struct bng_re_dev_attr *dev_attr = rdev->dev_attr;
	int rc;

	memset(port_attr, 0, sizeof(*port_attr));

	if (netif_running(rdev->netdev) && netif_carrier_ok(rdev->netdev)) {
		port_attr->state = IB_PORT_ACTIVE;
		port_attr->phys_state = IB_PORT_PHYS_STATE_LINK_UP;
	} else {
		port_attr->state = IB_PORT_DOWN;
		port_attr->phys_state = IB_PORT_PHYS_STATE_DISABLED;
	}
	port_attr->max_mtu = IB_MTU_4096;
	port_attr->active_mtu = iboe_get_mtu(rdev->netdev->mtu);
	port_attr->gid_tbl_len = dev_attr->max_sgid;
	port_attr->port_cap_flags = IB_PORT_CM_SUP | IB_PORT_REINIT_SUP |
				    IB_PORT_DEVICE_MGMT_SUP |
				    IB_PORT_VENDOR_CLASS_SUP;
	port_attr->ip_gids = true;

	port_attr->max_msg_sz = (u32)BNG_RE_MAX_MR_SIZE_LOW;
	port_attr->bad_pkey_cntr = 0;
	port_attr->qkey_viol_cntr = 0;
	port_attr->pkey_tbl_len = dev_attr->max_pkey;
	port_attr->lid = 0;
	port_attr->sm_lid = 0;
	port_attr->lmc = 0;
	port_attr->max_vl_num = 4;
	port_attr->sm_sl = 0;
	port_attr->subnet_timeout = 0;
	port_attr->init_type_reply = 0;
	rc = ib_get_eth_speed(&rdev->ibdev, port_num, &port_attr->active_speed,
			      &port_attr->active_width);

	return rc;
}

enum rdma_link_layer bng_re_get_link_layer(struct ib_device *ibdev, u32 port_num)
{
	return IB_LINK_LAYER_ETHERNET;
}

int bng_re_get_port_immutable(struct ib_device *ibdev, u32 port_num,
			      struct ib_port_immutable *immutable)
{
	struct ib_port_attr port_attr;

	if (bng_re_query_port(ibdev, port_num, &port_attr))
		return -EINVAL;

	immutable->pkey_tbl_len = port_attr.pkey_tbl_len;
	immutable->gid_tbl_len = port_attr.gid_tbl_len;
	immutable->core_cap_flags = RDMA_CORE_PORT_IBA_ROCE;
	immutable->core_cap_flags |= RDMA_CORE_CAP_PROT_ROCE_UDP_ENCAP;
	immutable->max_mad_size = IB_MGMT_MAD_SIZE;

	return 0;
}

int bng_re_query_pkey(struct ib_device *ibdev, u32 port_num,
		      u16 index, u16 *pkey)
{
	if (index > 0)
		return -EINVAL;

	*pkey = IB_DEFAULT_PKEY_FULL;

	return 0;
}

static struct bng_re_user_mmap_entry*
bng_re_mmap_entry_insert(struct bng_re_ucontext *uctx, u64 cpu_addr,
			 u8 user_mmap_hint, u64 *offset)
{
	struct bng_re_user_mmap_entry *entry;
	int ret;

	entry = kzalloc_obj(*entry, GFP_KERNEL);
	if (!entry)
		return NULL;

	entry->cpu_addr = cpu_addr;
	entry->mmap_flag = user_mmap_hint;

	switch (user_mmap_hint) {
	case BNG_RE_MMAP_UC_DB:
		ret = rdma_user_mmap_entry_insert_range(&uctx->ib_uctx,
							&entry->rdma_entry,
							PAGE_SIZE, 0xF, U32_MAX);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	if (ret) {
		kfree(entry);
		return NULL;
	}

	dev_dbg(rdev_to_dev(uctx->rdev),
		"mmap entry inserted: hint %s offset 0x%lx\n",
		bng_re_mmap_str(user_mmap_hint),
		(unsigned long)rdma_user_mmap_get_offset(&entry->rdma_entry));

	if (offset)
		*offset = rdma_user_mmap_get_offset(&entry->rdma_entry);

	return entry;
}

static int bng_re_get_user_dpi(struct bng_re_dev *rdev,
			       struct bng_re_ucontext *cntx)
{
	int ret = 0;
	u8 type;

	type = BNG_RE_DPI_TYPE_UC;
	ret = bng_re_alloc_dpi(&rdev->bng_res, &cntx->dpi, cntx, type);
	if (ret)
		dev_err(rdev_to_dev(rdev), "Alloc doorbell page failed!");

	return ret;
}

int bng_re_alloc_ucontext(struct ib_ucontext *ctx, struct ib_udata *udata)
{
	struct ib_device *ibdev = ctx->device;
	struct bng_re_ucontext *uctx =
		container_of(ctx, struct bng_re_ucontext, ib_uctx);
	struct bng_re_dev *rdev = to_bng_re_dev(ibdev, ibdev);
	struct bng_re_dev_attr *dev_attr = rdev->dev_attr;
	struct bng_re_user_mmap_entry *is_entry;
	struct bng_re_uctx_resp resp = {};
	struct bng_re_uctx_req ureq = {};
	u32 chip_met_rev_num = 0;
	int rc;

	uctx->rdev = rdev;

	if (udata->inlen >= sizeof(ureq)) {
		rc = ib_copy_from_udata(&ureq, udata, sizeof(ureq));
		if (rc)
			return rc;
		if (udata->inlen > sizeof(ureq) &&
		    !ib_is_udata_cleared(udata, sizeof(ureq),
					 udata->inlen - sizeof(ureq)))
			return -EOPNOTSUPP;
		if (ureq.comp_mask & ~BNG_RE_COMP_MASK_REQ_UCNTX_SUPPORTED)
			return -EOPNOTSUPP;
	}

	rc = bng_re_get_user_dpi(rdev, uctx);
	if (rc) {
		ibdev_dbg(ibdev, "user DPI alloc failed");
		return rc;
	}

	resp.dpi = uctx->dpi.dpi;
	is_entry = bng_re_mmap_entry_insert(uctx,
					    (u64)uctx->dpi.umdbr,
					    BNG_RE_MMAP_UC_DB,
					    &resp.uc_db_mmap_key);
	if (!is_entry) {
		rc = -ENOMEM;
		goto err_entry_insert;
	}
	uctx->uc_db_mmap = &is_entry->rdma_entry;

	resp.comp_mask = BNG_RE_UCNTX_CMASK_HAVE_CCTX;
	if (bng_re_is_internal_queue_memory(dev_attr->dev_cap_flags))
		resp.comp_mask |= BNG_RE_UCNTX_CMASK_INTERNAL_QUEUE_MEMORY;
	chip_met_rev_num = rdev->chip_ctx->chip_num;
	chip_met_rev_num |= ((u32)rdev->chip_ctx->chip_rev & 0xFF) <<
			     BNG_RE_CHIP_REV_SFT;
	chip_met_rev_num |= ((u32)rdev->chip_ctx->chip_metal & 0xFF) <<
			     BNG_RE_CHIP_MET_SFT;
	resp.chip_id = chip_met_rev_num;
	resp.dev_id = rdev->aux_dev->pdev->devfn;
	resp.max_qp = rdev->dev_attr->max_qp;
	resp.cqe_sz = sizeof(struct cq_base);
	resp.max_cqd = dev_attr->max_cq_wqes;

	if (ureq.comp_mask & BNG_RE_COMP_MASK_REQ_UCNTX_POW2_SUPPORT)
		resp.comp_mask |= BNG_RE_UCNTX_CMASK_POW2_DISABLED;
	if (ureq.comp_mask & BNG_RE_COMP_MASK_REQ_UCNTX_RSVD_WQE)
		resp.comp_mask |= BNG_RE_UCNTX_CMASK_RSVD_WQE_DISABLED;

	resp.comp_mask |= BNG_RE_UCNTX_CMASK_MQP_EX_SUPPORTED;
	uctx->cmask = (uint64_t)resp.comp_mask;

	rc = ib_copy_to_udata(udata, &resp, min(udata->outlen, sizeof(resp)));
	if (rc) {
		ibdev_err(ibdev, "Failed to copy user context");
		rc = -EFAULT;
		goto copy_udata_fail;
	}

	return 0;

copy_udata_fail:
	rdma_user_mmap_entry_remove(uctx->uc_db_mmap);
	uctx->uc_db_mmap = NULL;
err_entry_insert:
	bng_re_dealloc_dpi(&rdev->bng_res, &uctx->dpi);
	return rc;
}

void bng_re_dealloc_ucontext(struct ib_ucontext *ib_uctx)
{
	struct bng_re_ucontext *uctx = container_of(ib_uctx,
						    struct bng_re_ucontext,
						    ib_uctx);
	struct bng_re_dev *rdev = uctx->rdev;
	int rc;

	rdma_user_mmap_entry_remove(uctx->uc_db_mmap);
	uctx->uc_db_mmap = NULL;
	rc = bng_re_dealloc_dpi(&rdev->bng_res, &uctx->dpi);
	if (rc)
		dev_err(rdev_to_dev(rdev), "Deallocate DPI failed");
}

void bng_re_disassociate_ucontext(struct ib_ucontext *ib_uctx)
{
}

int bng_re_mmap(struct ib_ucontext *ib_uctx, struct vm_area_struct *vma)
{
	struct bng_re_user_mmap_entry *bng_entry;
	struct rdma_user_mmap_entry *rdma_entry;
	int ret = 0;
	u64 pfn;

	if (vma->vm_end - vma->vm_start != PAGE_SIZE)
		return -EINVAL;

	rdma_entry = rdma_user_mmap_entry_get(ib_uctx, vma);
	if (!rdma_entry)
		return -EINVAL;

	bng_entry = container_of(rdma_entry, struct bng_re_user_mmap_entry,
				 rdma_entry);

	switch (bng_entry->mmap_flag) {
	case BNG_RE_MMAP_UC_DB:
		pfn = bng_entry->cpu_addr >> PAGE_SHIFT;
		ret = rdma_user_mmap_io(ib_uctx, vma, pfn, PAGE_SIZE,
					pgprot_noncached(vma->vm_page_prot),
					rdma_entry);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	rdma_user_mmap_entry_put(rdma_entry);
	return ret;
}

void bng_re_mmap_free(struct rdma_user_mmap_entry *rdma_entry)
{
	struct bng_re_user_mmap_entry *bng_entry;

	bng_entry = container_of(rdma_entry, struct bng_re_user_mmap_entry,
				 rdma_entry);

	kfree(bng_entry);
}

int bng_re_add_gid(const struct ib_gid_attr *attr, void **context)
{
	struct bng_re_dev *rdev = to_bng_re_dev(attr->device, ibdev);
	struct bng_re_sgid_tbl *sgid_tbl = &rdev->bng_res.sgid_tbl;
	struct bng_re_gid *gid = (struct bng_re_gid *)&attr->gid;
	struct bng_re_gid_ctx *ctx;
	u8 mac[ETH_ALEN] = {0};
	u16 vlan_id = 0xFFFF;
	u32 tbl_idx = 0;
	int rc;

	rc = rdma_read_gid_l2_fields(attr, &vlan_id, mac);
	if (rc)
		return rc;

	/* -EALREADY: same GID/VLAN already in HW, share the slot */
	rc = bng_sp_add_sgid(sgid_tbl, gid, mac, vlan_id,
			     true, &tbl_idx, false, 0);
	if (rc < 0 && rc != -EALREADY) {
		dev_err(rdev_to_dev(rdev), "Failed to add GID: rc=%d\n", rc);
		return rc;
	}

	ctx = &sgid_tbl->ctx[tbl_idx];
	ctx->refcnt++;
	*context = ctx;

	return 0;
}

int bng_re_del_gid(const struct ib_gid_attr *attr, void **context)
{
	struct bng_re_dev *rdev = to_bng_re_dev(attr->device, ibdev);
	struct bng_re_sgid_tbl *sgid_tbl = &rdev->bng_res.sgid_tbl;
	struct bng_re_gid_ctx *ctx = *context;
	int rc = 0;

	if (!ctx) {
		dev_err(rdev_to_dev(rdev), "GID entry has no ctx\n");
		return -EINVAL;
	}
	if (!sgid_tbl->active) {
		dev_err(rdev_to_dev(rdev), "SGID table has no active entries\n");
		return -EINVAL;
	}
	if (ctx->idx >= sgid_tbl->max || ctx != &sgid_tbl->ctx[ctx->idx] || !ctx->refcnt) {
		dev_err(rdev_to_dev(rdev), "GID entry is invalid ctx\n");
		return -EINVAL;
	}

	/* Delete the entry from the hardware */
	ctx->refcnt--;
	if (!ctx->refcnt) {
		rc = bng_sp_del_sgid(sgid_tbl, ctx->idx, true);
		if (rc) {
			/* IB-core continues with its gid table cleanup even if we
			 * return error from here. Hence we keep the ctx->refcnt as 0,
			 * indicating no reference from IB-core; but hold on to the
			 * sgid table entry, indicating FW GID still exists.
			 * It will be re-used if same GID is added again.
			 */
			dev_err(rdev_to_dev(rdev),
				"Failed to remove GID, rc=%d\n", rc);
		}
	}

	return rc;
}

int bng_re_alloc_pd(struct ib_pd *ib_pd, struct ib_udata *udata)
{
	struct bng_re_pd *pd = container_of(ib_pd, struct bng_re_pd, ib_pd);
	struct ib_device *ibdev = ib_pd->device;
	struct bng_re_dev *rdev = container_of(ibdev, struct bng_re_dev, ibdev);
	int rc;

	pd->rdev = rdev;

	rc = ib_is_udata_in_empty(udata);
	if (rc)
		return rc;

	rc = bng_sp_alloc_pd(&rdev->bng_res, &pd->sp_pd);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to allocate PD: %d\n", rc);
		return rc;
	}

	if (udata) {
		struct bng_re_pd_resp resp = {};

		resp.pdid = pd->sp_pd.id;
		rc = ib_respond_udata(udata, resp);
		if (rc) {
			ibdev_err(&rdev->ibdev, "Failed to copy PD udata\n");
			bng_sp_dealloc_pd(&rdev->bng_res, &pd->sp_pd);
			return rc;
		}
	}

	return 0;
}

int bng_re_dealloc_pd(struct ib_pd *ib_pd, struct ib_udata *udata)
{
	struct bng_re_pd *pd = container_of(ib_pd, struct bng_re_pd, ib_pd);
	struct bng_re_dev *rdev = pd->rdev;

	/*
	 * A non-sleepable AH destroy returns before HW has dropped the AH.
	 * Wait for those so the PD id is not reused while an AH still carries it.
	 */
	if (rdev->dest_ah_wq)
		flush_workqueue(rdev->dest_ah_wq);

	bng_sp_dealloc_pd(&rdev->bng_res, &pd->sp_pd);
	return 0;
}

/* Helper functions for MR operations */
static inline bool _is_relaxed_ordering_supported(u16 dev_cap_ext_flags2)
{
	return dev_cap_ext_flags2 & CREQ_QUERY_FUNC_RESP_SB_MEMORY_REGION_RO_SUPPORTED;
}

static void bng_re_check_and_set_relaxed_ordering(struct bng_re_dev *rdev,
						  struct bng_re_mrw *mr)
{
	struct bng_re_dev_attr *dev_attr = rdev->dev_attr;

	if (_is_relaxed_ordering_supported(dev_attr->dev_cap_flags2) &&
	    pcie_relaxed_ordering_enabled(rdev->aux_dev->pdev))
		mr->flags |= CMDQ_REGISTER_MR_FLAGS_ENABLE_RO;
}

static int __qp_access_flags_to_ib(u32 cctx, u8 access)
{
	int qflags = 0;

	if (access & CMDQ_MODIFY_QP_ACCESS_LOCAL_WRITE)
		qflags |= IB_ACCESS_LOCAL_WRITE;
	if (access & CMDQ_MODIFY_QP_ACCESS_REMOTE_READ)
		qflags |= IB_ACCESS_REMOTE_READ;
	if (access & CMDQ_MODIFY_QP_ACCESS_REMOTE_WRITE)
		qflags |= IB_ACCESS_REMOTE_WRITE;
	if (access & CMDQ_MODIFY_QP_ACCESS_REMOTE_ATOMIC)
		qflags |= IB_ACCESS_REMOTE_ATOMIC;
	return qflags;
}

static int __from_ib_access_flags(int iflags)
{
	int qflags = 0;

	if (iflags & IB_ACCESS_LOCAL_WRITE)
		qflags |= BNG_RE_ACCESS_LOCAL_WRITE;
	if (iflags & IB_ACCESS_REMOTE_READ)
		qflags |= BNG_RE_ACCESS_REMOTE_READ;
	if (iflags & IB_ACCESS_REMOTE_WRITE)
		qflags |= BNG_RE_ACCESS_REMOTE_WRITE;
	if (iflags & IB_ACCESS_REMOTE_ATOMIC)
		qflags |= BNG_RE_ACCESS_REMOTE_ATOMIC;
	if (iflags & IB_ACCESS_MW_BIND)
		qflags |= BNG_RE_ACCESS_MW_BIND;
	if (iflags & IB_ZERO_BASED)
		qflags |= BNG_RE_ACCESS_ZERO_BASED;
	if (iflags & IB_ACCESS_ON_DEMAND)
		qflags |= BNG_RE_ACCESS_ON_DEMAND;

	return qflags;
}

static inline bool _is_alloc_mr_unified(struct bng_re_dev_attr *dattr)
{
	return dattr->dev_cap_flags &
	       CREQ_QUERY_FUNC_RESP_SB_MR_REGISTER_ALLOC;
}

struct ib_mr *bng_re_get_dma_mr(struct ib_pd *ib_pd, int mr_access_flags)
{
	struct bng_re_pd *pd = container_of(ib_pd, struct bng_re_pd, ib_pd);
	struct bng_re_dev *rdev = pd->rdev;
	struct bng_re_mr *mr;
	struct bng_re_res *sp_res;
	int rc;

	mr = kzalloc_obj(*mr, GFP_KERNEL);
	if (!mr)
		return ERR_PTR(-ENOMEM);

	mr->rdev = rdev;
	mr->sp_mr.pd = &pd->sp_pd;
	mr->sp_mr.access_flags = __from_ib_access_flags(mr_access_flags);
	mr->sp_mr.type = CMDQ_ALLOCATE_MRW_MRW_FLAGS_PMR;

	if (mr_access_flags & IB_ACCESS_RELAXED_ORDERING)
		bng_re_check_and_set_relaxed_ordering(rdev, &mr->sp_mr);

	sp_res = &rdev->bng_res;
	rc = bng_sp_alloc_mrw(sp_res, &mr->sp_mr);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Allocate DMA MR failed: %d\n", rc);
		goto free_mr;
	}

	mr->sp_mr.hwq.level = BNG_PBL_LVL_MAX;
	/* Infinite length for DMA MR */
	mr->sp_mr.total_size = -1;

	/* Register the MR */
	rc = bng_sp_reg_mr(sp_res, &mr->sp_mr, NULL, 0, PAGE_SIZE, false);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Register DMA MR failed: %d\n", rc);
		goto free_mrw;
	}

	/* Set the keys */
	mr->ib_mr.lkey = mr->sp_mr.lkey;
	if (mr_access_flags & (IB_ACCESS_REMOTE_WRITE | IB_ACCESS_REMOTE_READ |
			       IB_ACCESS_REMOTE_ATOMIC))
		mr->ib_mr.rkey = mr->ib_mr.lkey;

	return &mr->ib_mr;

free_mrw:
	bng_sp_free_mrw(sp_res, &mr->sp_mr);
free_mr:
	kfree(mr);
	return ERR_PTR(rc);
}

struct ib_mr *bng_re_alloc_mr(struct ib_pd *ib_pd, enum ib_mr_type type,
			      u32 max_num_sg)
{
	struct bng_re_pd *pd = container_of(ib_pd, struct bng_re_pd, ib_pd);
	struct bng_re_dev *rdev = pd->rdev;
	struct bng_re_res *sp_res;
	struct bng_re_mr *mr = NULL;
	int rc;

	if (type != IB_MR_TYPE_MEM_REG) {
		ibdev_dbg(&rdev->ibdev, "MR type 0x%x not supported\n", type);
		return ERR_PTR(-EINVAL);
	}

	if (!max_num_sg || max_num_sg > MAX_PBL_LVL_1_PGS) {
		ibdev_dbg(&rdev->ibdev, "Max SG %u not in range 1..%d\n",
			  max_num_sg, MAX_PBL_LVL_1_PGS);
		return ERR_PTR(-EINVAL);
	}

	mr = kzalloc_obj(*mr, GFP_KERNEL);
	if (!mr)
		return ERR_PTR(-ENOMEM);

	mr->rdev = rdev;
	mr->sp_mr.pd = &pd->sp_pd;
	mr->sp_mr.access_flags = BNG_RE_FR_PMR;
	mr->sp_mr.type = CMDQ_ALLOCATE_MRW_MRW_FLAGS_PMR;

	sp_res = &rdev->bng_res;
	rc = bng_sp_alloc_mrw(sp_res, &mr->sp_mr);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Allocate MR failed: %d\n", rc);
		goto free_mr;
	}

	mr->ib_mr.lkey = mr->sp_mr.lkey;
	mr->ib_mr.rkey = mr->ib_mr.lkey;

	rc = bng_sp_alloc_fast_reg_page_list(sp_res,
					     &mr->sp_frpl, max_num_sg);
	if (rc) {
		ibdev_err(&rdev->ibdev,
			  "Failed to allocate HW FR page list: %d\n", rc);
		goto free_mrw;
	}

	mr->pages = kcalloc(mr->sp_frpl.max_pg_ptrs, sizeof(*mr->pages),
			    GFP_KERNEL);
	if (!mr->pages) {
		rc = -ENOMEM;
		goto free_frpl;
	}

	return &mr->ib_mr;

free_frpl:
	bng_sp_free_fast_reg_page_list(sp_res, &mr->sp_frpl);
free_mrw:
	bng_sp_free_mrw(sp_res, &mr->sp_mr);
free_mr:
	kfree(mr);
	return ERR_PTR(rc);
}

static int bng_re_set_page(struct ib_mr *ib_mr, u64 addr)
{
	struct bng_re_mr *mr = container_of(ib_mr, struct bng_re_mr, ib_mr);

	if (unlikely(mr->npages == mr->sp_frpl.max_pg_ptrs))
		return -ENOMEM;

	mr->pages[mr->npages++] = addr;
	return 0;
}

int bng_re_map_mr_sg(struct ib_mr *ib_mr, struct scatterlist *sg, int sg_nents,
		     unsigned int *sg_offset)
{
	struct bng_re_mr *mr = container_of(ib_mr, struct bng_re_mr, ib_mr);

	mr->npages = 0;
	return ib_sg_to_pages(ib_mr, sg, sg_nents, sg_offset, bng_re_set_page);
}

static struct ib_mr *__bng_re_user_reg_mr(struct ib_pd *ib_pd, u64 length,
					  u64 virt_addr, int mr_access_flags,
					  struct ib_umem *umem)
{
	struct bng_re_pd *pd = container_of(ib_pd, struct bng_re_pd, ib_pd);
	struct bng_re_dev *rdev = pd->rdev;
	unsigned long page_size;
	struct bng_re_mr *mr;
	u32 umem_pgs;
	int rc;

	if (length > BNG_RE_MAX_MR_SIZE) {
		ibdev_err(&rdev->ibdev, "MR Size: %llu > Max supported:%llu\n",
			  (unsigned long long)length,
			  (unsigned long long)BNG_RE_MAX_MR_SIZE);
		return ERR_PTR(-EINVAL);
	}

	page_size = ib_umem_find_best_pgsz(umem, BNG_RE_PAGE_SIZE_SUPPORTED, virt_addr);
	if (!page_size) {
		ibdev_err(&rdev->ibdev, "umem page size unsupported!\n");
		return ERR_PTR(-EINVAL);
	}

	umem_pgs = ib_umem_num_dma_blocks(umem, page_size);

	mr = kzalloc_obj(*mr, GFP_KERNEL);
	if (!mr)
		return ERR_PTR(-ENOMEM);

	mr->rdev = rdev;
	mr->sp_mr.pd = &pd->sp_pd;
	mr->sp_mr.access_flags = __from_ib_access_flags(mr_access_flags);
	mr->sp_mr.type = CMDQ_ALLOCATE_MRW_MRW_FLAGS_MR;
	/* Default to MAX level so zero-length MRs skip PBL dereferencing */
	mr->sp_mr.hwq.level = BNG_PBL_LVL_MAX;

	if (!_is_alloc_mr_unified(rdev->dev_attr)) {
		rc = bng_sp_alloc_mrw(&rdev->bng_res, &mr->sp_mr);
		if (rc) {
			ibdev_err(&rdev->ibdev, "Failed to allocate MR rc = %d\n", rc);
			goto free_mr;
		}
	} else {
		mr->sp_mr.flags = CMDQ_REGISTER_MR_FLAGS_ALLOC_MR;
	}
	mr->ib_umem = umem;
	mr->sp_mr.va = virt_addr;
	mr->sp_mr.total_size = length;

	if (mr_access_flags & IB_ACCESS_RELAXED_ORDERING)
		bng_re_check_and_set_relaxed_ordering(rdev, &mr->sp_mr);

	rc = bng_sp_reg_mr(&rdev->bng_res, &mr->sp_mr, umem,
			   umem_pgs, page_size,
			   _is_alloc_mr_unified(rdev->dev_attr));
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to register user MR - rc = %d\n", rc);
		/* Key was only explicitly allocated for non-unified MRs */
		if (!_is_alloc_mr_unified(rdev->dev_attr))
			bng_sp_free_mrw(&rdev->bng_res, &mr->sp_mr);
		goto free_mr;
	}

	mr->ib_mr.lkey = mr->sp_mr.lkey;
	mr->ib_mr.rkey = mr->sp_mr.lkey;

	return &mr->ib_mr;

free_mr:
	kfree(mr);
	return ERR_PTR(rc);
}

struct ib_mr *bng_re_reg_user_mr(struct ib_pd *ib_pd, u64 start, u64 length,
				 u64 virt_addr, int mr_access_flags,
				 struct ib_dmah *dmah,
				 struct ib_udata *udata)
{
	struct bng_re_pd *pd = container_of(ib_pd, struct bng_re_pd, ib_pd);
	struct bng_re_dev *rdev = pd->rdev;
	struct ib_umem *umem;
	struct ib_mr *ib_mr;
	int rc;

	rc = ib_is_udata_in_empty(udata);
	if (rc)
		return ERR_PTR(rc);

	umem = ib_umem_get_va(&rdev->ibdev, start, length, mr_access_flags);
	if (IS_ERR(umem))
		return ERR_CAST(umem);

	ib_mr = __bng_re_user_reg_mr(ib_pd, length, virt_addr, mr_access_flags, umem);
	if (IS_ERR(ib_mr))
		ib_umem_release(umem);
	return ib_mr;
}

struct ib_mr *bng_re_reg_user_mr_dmabuf(struct ib_pd *ib_pd, u64 start,
					u64 length, u64 virt_addr, int fd,
					int mr_access_flags,
					struct ib_dmah *dmah,
					struct uverbs_attr_bundle *attrs)
{
	struct bng_re_pd *pd = container_of(ib_pd, struct bng_re_pd, ib_pd);
	struct bng_re_dev *rdev = pd->rdev;
	struct ib_umem_dmabuf *umem_dmabuf;
	struct ib_umem *umem;
	struct ib_mr *ib_mr;

	ibdev_dbg(&rdev->ibdev, "Register user DMA-BUF MR\n");

	umem_dmabuf = ib_umem_dmabuf_get_pinned(&rdev->ibdev, start, length,
						fd, mr_access_flags);
	if (IS_ERR(umem_dmabuf))
		return ERR_CAST(umem_dmabuf);

	umem = &umem_dmabuf->umem;

	ib_mr = __bng_re_user_reg_mr(ib_pd, length, virt_addr, mr_access_flags, umem);
	if (IS_ERR(ib_mr)) {
		ib_umem_release(umem);
		return ib_mr;
	}

	return ib_mr;
}

int bng_re_dereg_mr(struct ib_mr *ib_mr, struct ib_udata *udata)
{
	struct bng_re_mr *mr = container_of(ib_mr, struct bng_re_mr, ib_mr);
	struct bng_re_dev *rdev = mr->rdev;
	struct bng_re_res *sp_res;
	int rc;

	sp_res = &rdev->bng_res;

	/* If firmware did not confirm the key is gone, the MR may still be
	 * live and able to DMA into the pinned pages. Keep the MR, its PBL and
	 * the umem intact rather than hand them back for reuse. The core
	 * retries only an explicit dereg from userspace, otherwise they stay
	 * allocated.
	 */
	rc = bng_sp_free_mrw(sp_res, &mr->sp_mr);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Dereg MR failed: %d\n", rc);
		return rc;
	}

	/* Free page list if it was allocated for fast registration */
	if (mr->pages) {
		bng_sp_free_fast_reg_page_list(sp_res, &mr->sp_frpl);
		kfree(mr->pages);
	}

	ib_umem_release(mr->ib_umem);

	kfree(mr);

	return 0;
}

/* Returns NULL if the device has no fast path NQ to attach a CQ to. */
static struct bng_re_nq *bng_re_get_nq(struct bng_re_dev *rdev)
{
	int min, indx;

	if (rdev->nqr->num_msix <= BNG_RE_MAX_RSVD_IRQ)
		return NULL;

	mutex_lock(&rdev->nqr->load_lock);
	for (indx = 0, min = 0; indx < (rdev->nqr->num_msix - BNG_RE_MAX_RSVD_IRQ);
	     indx++) {
		if (rdev->nqr->nq[min].load > rdev->nqr->nq[indx].load)
			min = indx;
	}
	rdev->nqr->nq[min].load++;
	mutex_unlock(&rdev->nqr->load_lock);

	return &rdev->nqr->nq[min];
}

static void bng_re_put_nq(struct bng_re_dev *rdev, struct bng_re_nq *nq)
{
	mutex_lock(&rdev->nqr->load_lock);
	nq->load--;
	mutex_unlock(&rdev->nqr->load_lock);
}

/* Stop NQE delivery and drop the NQ load; only the first call does it */
static void bng_re_cq_detach_nq(struct bng_re_cq *cq)
{
	if (!cq->sp_cq.cq_handle)
		return;

	bng_sp_cq_untrack(&cq->sp_cq);
	bng_re_put_nq(cq->rdev, cq->sp_cq.nq);
}

static int bng_re_setup_sginfo(struct bng_re_dev *rdev,
			       struct ib_umem *umem,
			       struct bng_re_sg_info *sginfo)
{
	unsigned long page_size;

	if (!umem)
		return -EINVAL;

	page_size = ib_umem_find_best_pgsz(umem, SZ_4K, 0);
	if (!page_size || page_size != SZ_4K)
		return -EINVAL;

	sginfo->umem = umem;
	sginfo->npages = ib_umem_num_dma_blocks(umem, page_size);
	sginfo->pgsize = page_size;
	sginfo->pgshft = __builtin_ctz(page_size);
	return 0;
}

int bng_re_create_user_cq(struct ib_cq *ibcq, const struct ib_cq_init_attr *attr,
			  struct uverbs_attr_bundle *attrs)
{
	struct bng_re_cq *cq = container_of(ibcq, struct bng_re_cq, ib_cq);
	struct bng_re_dev *rdev = to_bng_re_dev(ibcq->device, ibdev);
	struct ib_udata *udata = &attrs->driver_udata;
	struct bng_re_ucontext *uctx =
		rdma_udata_to_drv_context(udata, struct bng_re_ucontext, ib_uctx);
	struct bng_re_dev_attr *dev_attr = rdev->dev_attr;
	struct bng_re_cq_resp resp = {};
	struct bng_re_cq_req req;
	int rc, entries;

	if (attr->flags)
		return -EOPNOTSUPP;

	/* Check for valid CQ entries */
	if (attr->cqe > dev_attr->max_cq_wqes) {
		ibdev_dbg(&rdev->ibdev,
			  "Failed to create CQ, cqe:%d max_cq_wqes:%d",
			  attr->cqe, dev_attr->max_cq_wqes);
		return -EINVAL;
	}

	cq->rdev = rdev;
	spin_lock_init(&cq->cq_lock);

	entries = bng_re_init_depth(attr->cqe + 1, uctx);
	/* Power-of-two rounding can exceed the device limit. */
	if (entries > dev_attr->max_cq_wqes + 1)
		entries = dev_attr->max_cq_wqes + 1;

	rc = ib_copy_validate_udata_in(udata, req, cq_va);
	if (rc)
		return rc;

	/* Honors the core CQ buffer attributes (VA/FD/UMEM) and falls back to
	 * the VA passed in the driver udata.
	 */
	cq->umem = ib_umem_get_cq_buf_or_va(&rdev->ibdev, attrs, req.cq_va,
					    entries * sizeof(struct cq_base),
					    IB_ACCESS_LOCAL_WRITE);
	if (IS_ERR(cq->umem))
		return PTR_ERR(cq->umem);

	rc = bng_re_setup_sginfo(rdev, cq->umem, &cq->sp_cq.sg_info);
	if (rc)
		goto free_umem;

	cq->sp_cq.dpi = &uctx->dpi;
	cq->sp_cq.max_wqe = entries;
	cq->sp_cq.nq = bng_re_get_nq(rdev);
	if (!cq->sp_cq.nq) {
		ibdev_err(&rdev->ibdev, "Failed to create CQ, no NQ available");
		rc = -ENODEV;
		goto free_umem;
	}
	cq->sp_cq.cnq_hw_ring_id = cq->sp_cq.nq->ring_id;
	rc = bng_sp_create_cq(&rdev->bng_res, &cq->sp_cq);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to create HW CQ");
		bng_re_put_nq(rdev, cq->sp_cq.nq);
		/* After a timeout FW may still DMA: keep the pages pinned */
		if (bng_re_fw_may_own(&rdev->rcfw, rc))
			return rc;
		goto free_umem;
	}

	mutex_init(&cq->resize_lock);
	cq->ib_cq.cqe = entries;

	/*
	 * CQ toggle page support (the comp_mask flag in the ABI and the
	 * matching mmap of the toggle page) will be added in the next patch
	 * series. Until then resp.comp_mask stays 0, so userspace will not
	 * request the page.
	 */
	resp.cqid = cq->sp_cq.id;
	resp.tail = cq->sp_cq.hwq.cons;
	resp.phase = cq->sp_cq.period;
	resp.rsvd = 0;
	rc = ib_respond_udata(udata, resp);
	if (rc) {
		/* User-triggerable: a bad response buffer */
		ibdev_dbg(&rdev->ibdev, "Failed to copy CQ udata");
		goto destroy_cq;
	}

	return 0;

destroy_cq:
	mutex_destroy(&cq->resize_lock);
	bng_re_cq_detach_nq(cq);
	/* On failure FW may still DMA: keep the pages pinned */
	if (bng_sp_destroy_cq(&rdev->bng_res, &cq->sp_cq))
		return rc;
free_umem:
	ib_umem_release(cq->umem);
	return rc;
}

int bng_re_create_cq(struct ib_cq *ibcq, const struct ib_cq_init_attr *attr,
		     struct uverbs_attr_bundle *attrs)
{
	struct bng_re_cq *cq = container_of(ibcq, struct bng_re_cq, ib_cq);
	struct bng_re_dev *rdev = to_bng_re_dev(ibcq->device, ibdev);
	struct bng_re_dev_attr *dev_attr = rdev->dev_attr;
	int rc, depth;

	/*
	 * The ib_wc translation in bng_re_poll_cq() is added in the next
	 * patch series. Until then a kernel CQ can be created, armed and
	 * destroyed, but polling it returns no completions. bng_re provides
	 * no post_send/post_recv yet, so ib-core does not treat it as a
	 * kernel verbs provider and no in-kernel ULP attaches to it.
	 */
	ibdev_warn_ratelimited(&rdev->ibdev,
			"kernel CQ completions are not supported yet\n");

	if (attr->flags) {
		rc = -EOPNOTSUPP;
		goto cq_fail;
	}

	/* Check for valid CQ entries */
	if (attr->cqe > dev_attr->max_cq_wqes) {
		ibdev_err(&rdev->ibdev,
			  "Failed to create CQ, cqe:%d max_cq_wqes:%d",
			  attr->cqe, dev_attr->max_cq_wqes);
		rc = -EINVAL;
		goto cq_fail;
	}

	cq->rdev = rdev;
	spin_lock_init(&cq->cq_lock);

	depth = attr->cqe + 1;
	cq->sp_cq.sg_info.pgsize = SZ_4K;
	cq->sp_cq.dpi = &rdev->dpi_privileged;
	cq->sp_cq.max_wqe = depth;
	cq->sp_cq.nq = bng_re_get_nq(rdev);
	if (!cq->sp_cq.nq) {
		ibdev_err(&rdev->ibdev, "Failed to create CQ, no NQ available");
		rc = -ENODEV;
		goto cq_fail;
	}
	cq->sp_cq.cnq_hw_ring_id = cq->sp_cq.nq->ring_id;

	rc = bng_sp_create_cq(&rdev->bng_res, &cq->sp_cq);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to create HW CQ");
		goto create_cq_fail;
	}

	mutex_init(&cq->resize_lock);
	cq->ib_cq.cqe = depth;
	return 0;

create_cq_fail:
	bng_re_put_nq(rdev, cq->sp_cq.nq);
cq_fail:
	return rc;
}

int bng_re_resize_cq(struct ib_cq *ibcq, unsigned int cqe, struct ib_udata *udata)
{
	struct bng_re_sg_info sg_info = {};
	struct bng_re_ucontext *uctx = NULL;
	struct bng_re_dpi *orig_dpi = NULL;
	struct bng_re_dev_attr *dev_attr;
	struct bng_re_resize_cq_req req;
	struct bng_re_dev *rdev;
	struct bng_re_cq *cq;
	int rc, entries;

	cq =  container_of(ibcq, struct bng_re_cq, ib_cq);
	rdev = cq->rdev;
	dev_attr = rdev->dev_attr;
	if (!ibcq->uobject || !udata) {
		ibdev_dbg(&rdev->ibdev, "Kernel CQ Resize not supported");
		rc = -EOPNOTSUPP;
		goto resize_fail;
	}

	rc = ib_copy_validate_udata_in(udata, req, cq_va);
	if (rc)
		goto resize_fail;

	/* There is no driver response data */
	rc = ib_respond_empty_udata(udata);
	if (rc)
		goto resize_fail;

	/* All failures below are user-triggerable: log at debug level only */
	mutex_lock(&cq->resize_lock);
	if (cq->resize_umem) {
		ibdev_dbg(&rdev->ibdev, "Resize CQ %#x failed - Busy",
			  cq->sp_cq.id);
		mutex_unlock(&cq->resize_lock);
		rc = -EBUSY;
		goto resize_fail;
	}

	/* Check the requested cq depth out of supported depth */
	if (cqe < 1 || cqe > dev_attr->max_cq_wqes) {
		ibdev_dbg(&rdev->ibdev, "Resize CQ %#x failed - out of range cqe %d",
			  cq->sp_cq.id, cqe);
		mutex_unlock(&cq->resize_lock);
		rc = -EINVAL;
		goto resize_fail;
	}

	uctx = rdma_udata_to_drv_context(udata, struct bng_re_ucontext, ib_uctx);
	entries = bng_re_init_depth(cqe + 1, uctx);
	if (entries > dev_attr->max_cq_wqes + 1)
		entries = dev_attr->max_cq_wqes + 1;

	/* Check to see if the new requested size can be handled by already
	 * existing CQ
	 */
	if (entries == cq->ib_cq.cqe) {
		ibdev_dbg(&rdev->ibdev, "CQ is already at size %d", cqe);
		mutex_unlock(&cq->resize_lock);
		return 0;
	}

	cq->resize_umem = ib_umem_get_va(&rdev->ibdev, req.cq_va,
					 entries * sizeof(struct cq_base),
					 IB_ACCESS_LOCAL_WRITE);
	if (IS_ERR(cq->resize_umem)) {
		rc = PTR_ERR(cq->resize_umem);
		ibdev_dbg(&rdev->ibdev, "ib_umem_get_va failed! rc = %pe\n",
			  cq->resize_umem);
		cq->resize_umem = NULL;
		goto udata_fail;
	}

	cq->resize_cqe = entries;
	memcpy(&sg_info, &cq->sp_cq.sg_info, sizeof(sg_info));
	orig_dpi = cq->sp_cq.dpi;

	rc = bng_re_setup_sginfo(rdev, cq->resize_umem, &cq->sp_cq.sg_info);
	if (rc)
		goto udata_fail;
	cq->sp_cq.dpi = &uctx->dpi;

	rc = bng_sp_resize_cq(&rdev->bng_res, &cq->sp_cq, entries);
	if (bng_re_fw_may_own(&rdev->rcfw, rc)) {
		/*
		 * FW may still switch rings: keep the new one pending until
		 * destroy_cq frees it.
		 */
		ibdev_err_ratelimited(&rdev->ibdev, "Resize HW CQ %#x timed out",
				      cq->sp_cq.id);
		cq->resize_timedout = true;
		memcpy(&cq->sp_cq.sg_info, &sg_info, sizeof(sg_info));
		cq->sp_cq.dpi = orig_dpi;
		mutex_unlock(&cq->resize_lock);
		return rc;
	}
	if (rc) {
		ibdev_err_ratelimited(&rdev->ibdev, "Resize HW CQ %#x failed!",
				      cq->sp_cq.id);
		goto udata_fail;
	}

	cq->ib_cq.cqe = cq->resize_cqe;
	mutex_unlock(&cq->resize_lock);
	return 0;

udata_fail:
	if (cq->resize_umem) {
		ib_umem_release(cq->resize_umem);
		cq->resize_umem = NULL;
		cq->resize_cqe = 0;
		memcpy(&cq->sp_cq.sg_info, &sg_info, sizeof(sg_info));
		cq->sp_cq.dpi = orig_dpi;
	}
	mutex_unlock(&cq->resize_lock);
resize_fail:
	return rc;
}

int bng_re_req_notify_cq(struct ib_cq *ib_cq,
			 enum ib_cq_notify_flags ib_cqn_flags)
{
	struct bng_re_cq *cq = container_of(ib_cq, struct bng_re_cq, ib_cq);
	unsigned long flags;
	int type = 0;

	/*
	 * A user CQ is armed by the user library through its own doorbell
	 * page, with the consumer index only it knows. The kernel has no
	 * valid cons/epoch for a user ring, so don't ring an ARM doorbell
	 * on its behalf.
	 */
	if (cq->umem)
		return -EOPNOTSUPP;

	/* Trigger on the very next completion */
	if (ib_cqn_flags & IB_CQ_NEXT_COMP)
		type = DBC_DBC_TYPE_CQ_ARMALL;
	/* Trigger on the next solicited completion */
	else if (ib_cqn_flags & IB_CQ_SOLICITED)
		type = DBC_DBC_TYPE_CQ_ARMSE;

	/*
	 * IB_CQ_REPORT_MISSED_EVENTS is not reported yet: bng_re_poll_cq()
	 * does not consume kernel CQEs, so a positive return would make
	 * ib_cq_poll_work() requeue itself forever.
	 */
	spin_lock_irqsave(&cq->cq_lock, flags);
	bng_fp_req_notify_cq(&cq->sp_cq, type);
	spin_unlock_irqrestore(&cq->cq_lock, flags);
	return 0;
}

/* Called by ib_free_cq() before it cancels the CQ poll work */
int bng_re_pre_destroy_cq(struct ib_cq *ib_cq)
{
	bng_re_cq_detach_nq(container_of(ib_cq, struct bng_re_cq, ib_cq));
	return 0;
}

int bng_re_destroy_cq(struct ib_cq *ib_cq, struct ib_udata *udata)
{
	struct bng_re_dev *rdev;
	struct bng_re_cq *cq;
	int rc;

	cq = container_of(ib_cq, struct bng_re_cq, ib_cq);
	rdev = cq->rdev;

	/* destroy_cq takes no driver request data and returns none */
	rc = ib_no_udata_io(udata);
	if (rc)
		return rc;

	/* ib_free_cq() did this in pre_destroy_cq(); other destroy paths didn't */
	bng_re_cq_detach_nq(cq);

	/* On failure FW may still DMA into the CQ memory: don't free it */
	rc = bng_sp_destroy_cq(&rdev->bng_res, &cq->sp_cq);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to destroy HW CQ %#x rc %d",
			  cq->sp_cq.id, rc);
		return rc;
	}

	/* HW is done with the CQ now: release what a pending resize left behind */
	mutex_lock(&cq->resize_lock);
	if (cq->resize_umem) {
		/* resize was issued but never completed from poll_cq */
		bng_re_free_hwq(&rdev->bng_res, &cq->sp_cq.resize_hwq);
		ib_umem_release(cq->resize_umem);
		cq->resize_umem = NULL;
	}
	mutex_unlock(&cq->resize_lock);
	mutex_destroy(&cq->resize_lock);

	if (cq->umem)
		ib_umem_release(cq->umem);

	return 0;
}

/* Called with resize_lock held and a resize pending */
static void bng_re_resize_cq_complete(struct bng_re_cq *cq)
{
	struct bng_re_dev *rdev = cq->rdev;
	struct bng_re_hwq old_hwq = {};
	unsigned long flags;

	/* cq->hwq and cq->dbinfo are serialized by cq_lock */
	spin_lock_irqsave(&cq->cq_lock, flags);
	bng_sp_resize_cq_complete(&cq->sp_cq, &old_hwq);
	cq->sp_cq.max_wqe = cq->resize_cqe;
	spin_unlock_irqrestore(&cq->cq_lock, flags);

	bng_re_free_hwq(&rdev->bng_res, &old_hwq);
	ib_umem_release(cq->umem);
	cq->umem = cq->resize_umem;
	cq->resize_umem = NULL;
	cq->resize_cqe = 0;
}

int bng_re_poll_cq(struct ib_cq *ibcq, int num_entries, struct ib_wc *wc)
{
	struct bng_re_cq *cq =
		container_of(ibcq, struct bng_re_cq, ib_cq);

	/*
	 * User CQ: the only processing done here is to complete a pending
	 * resize, which the user library requests once it has consumed the
	 * CUT_OFF CQE of the old ring. Freeing the old ring is safe whenever
	 * this is called: FW completes RESIZE_CQ only after HW has written
	 * the CUT_OFF CQE and switched the CQ context to the new ring, so HW
	 * no longer accesses the old ring.
	 */
	if (cq->umem) {
		/*
		 * Safe to sleep here: this path only runs for user
		 * (umem-backed) CQs, whose poll_cq always runs in process
		 * context via ib_uverbs_poll_cq(). A future kernel CQ poll
		 * path must stay atomic-context safe - don't block there.
		 */
		mutex_lock(&cq->resize_lock);
		if (cq->resize_umem && !cq->resize_timedout)
			bng_re_resize_cq_complete(cq);
		mutex_unlock(&cq->resize_lock);
		return 0;
	}

	/*
	 * Kernel CQ completions are not supported yet: ib_wc translation is
	 * added in the next patch series. Until then neither drain the HW ring
	 * nor report completions: wc[] is never populated, and a positive
	 * return would make __ib_process_cq() call wr_cqe->done() on garbage.
	 */
	return 0;
}

/* SRQ helper function */
static int bng_re_init_user_srq(struct bng_re_dev *rdev,
				struct bng_re_srq *srq,
				struct ib_udata *udata)
{
	struct bng_re_ucontext *cntx =
		rdma_udata_to_drv_context(udata, struct bng_re_ucontext,
					  ib_uctx);
	struct bng_sp_srq *sp_srq = &srq->sp_srq;
	struct bng_re_srq_req ureq = {};
	struct ib_umem *umem;
	size_t bytes;

	/* srqva is mandatory, a shorter request cannot describe the ring.
	 * Fields past inlen (from an older library) stay zero.
	 */
	if (udata->inlen < offsetofend(struct bng_re_srq_req, srqva))
		return -EINVAL;

	if (ib_copy_from_udata(&ureq, udata, min(udata->inlen, sizeof(ureq))))
		return -EFAULT;

	/* The ring may start inside a page, firmware takes the offset in 4K
	 * units, so a finer alignment cannot be described.
	 */
	if (!IS_ALIGNED(ureq.srqva, BIT(BNG_SP_FWO_4K_SHIFT)))
		return -EINVAL;

	/* Bound the ring size before pinning any user memory */
	if (sp_srq->max_wqe > BNG_SP_SRQ_SIZE_MAX ||
	    check_mul_overflow((size_t)sp_srq->max_wqe,
			       (size_t)sp_srq->wqe_size, &bytes))
		return -EINVAL;

	bytes = PAGE_ALIGN(bytes);
	umem = ib_umem_get_va(&rdev->ibdev, ureq.srqva, bytes,
			      IB_ACCESS_LOCAL_WRITE);
	if (IS_ERR(umem))
		return PTR_ERR(umem);

	srq->umem = umem;
	sp_srq->sginfo.umem = umem;
	sp_srq->sginfo.pgsize = PAGE_SIZE;
	sp_srq->sginfo.pgshft = PAGE_SHIFT;
	sp_srq->fwo_offset = ureq.srqva & ~PAGE_MASK;
	sp_srq->dpi = &cntx->dpi;

	return 0;
}

/* SRQ operations */
int bng_re_create_srq(struct ib_srq *ib_srq,
		      struct ib_srq_init_attr *srq_init_attr,
		      struct ib_udata *udata)
{
	struct bng_re_dev_attr *dev_attr;
	struct bng_re_ucontext *uctx;
	struct bng_re_dev *rdev;
	struct bng_re_srq *srq;
	struct bng_re_srq_resp resp = {};
	struct bng_re_pd *pd;
	struct ib_pd *ib_pd;
	int rc, entries;

	ib_pd = ib_srq->pd;
	pd = container_of(ib_pd, struct bng_re_pd, ib_pd);
	rdev = pd->rdev;
	dev_attr = rdev->dev_attr;
	srq = container_of(ib_srq, struct bng_re_srq, ib_srq);
	spin_lock_init(&srq->lock);

	if (srq_init_attr->attr.max_wr > dev_attr->max_srq_wqes) {
		ibdev_err(&rdev->ibdev, "Create SRQ failed - max exceeded\n");
		rc = -EINVAL;
		goto exit;
	}

	if (srq_init_attr->attr.max_sge > dev_attr->max_srq_sges) {
		ibdev_err(&rdev->ibdev,
			  "Create SRQ failed - max_sge %u exceeds supported %u\n",
			  srq_init_attr->attr.max_sge, dev_attr->max_srq_sges);
		rc = -EINVAL;
		goto exit;
	}

	if (srq_init_attr->srq_type != IB_SRQT_BASIC) {
		rc = -EOPNOTSUPP;
		goto exit;
	}

	/* Kernel SRQs need post_srq_recv, which is not supported yet */
	if (!udata) {
		rc = -EOPNOTSUPP;
		goto exit;
	}

	uctx = rdma_udata_to_drv_context(udata, struct bng_re_ucontext, ib_uctx);
	srq->rdev = rdev;
	srq->sp_srq.pd = &pd->sp_pd;
	srq->sp_srq.dpi = &rdev->dpi_privileged;
	/* Allocate 1 more than what's provided so posting max doesn't
	 * mean empty
	 */
	entries = bng_re_init_depth(srq_init_attr->attr.max_wr + 1, uctx);
	/* max_srq_wqes is already one below the firmware maximum */
	if (entries > dev_attr->max_srq_wqes + 1)
		entries = dev_attr->max_srq_wqes + 1;
	srq->sp_srq.max_wqe = entries;
	srq->max_wr = srq_init_attr->attr.max_wr;

	srq->sp_srq.max_sge = srq_init_attr->attr.max_sge;
	/* Size every WQE for the device maximum number of SGEs */
	srq->sp_srq.wqe_size = bng_re_get_rwqe_size(dev_attr->max_srq_sges);
	srq->sp_srq.eventq_hw_ring_id = rdev->nqr->nq[0].ring_id;
	srq->sp_srq.sginfo.pgsize = PAGE_SIZE;
	srq->sp_srq.sginfo.pgshft = PAGE_SHIFT;

	rc = bng_re_init_user_srq(rdev, srq, udata);
	if (rc)
		goto fail;

	rc = bng_sp_create_srq(&rdev->bng_res, &srq->sp_srq);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Create HW SRQ failed!\n");
		goto fail;
	}

	resp.srqid = srq->sp_srq.id;
	rc = ib_copy_to_udata(udata, &resp, min(sizeof(resp), udata->outlen));
	if (rc) {
		ibdev_err(&rdev->ibdev, "SRQ copy to udata failed!\n");
		if (bng_sp_destroy_srq(&rdev->bng_res, &srq->sp_srq)) {
			/* Create fails, so the core drops the SRQ and nothing
			 * can retry the destroy. Release the queue memory
			 * instead of leaking it.
			 */
			ibdev_err(&rdev->ibdev, "Rollback of SRQ %u failed\n",
				  srq->sp_srq.id);
			bng_re_free_hwq(&rdev->bng_res, &srq->sp_srq.hwq);
		}
		goto fail;
	}

	return 0;

fail:
	ib_umem_release(srq->umem);
exit:
	return rc;
}

int bng_re_modify_srq(struct ib_srq *ib_srq, struct ib_srq_attr *srq_attr,
		      enum ib_srq_attr_mask srq_attr_mask,
		      struct ib_udata *udata)
{
	struct bng_re_srq *srq = container_of(ib_srq, struct bng_re_srq, ib_srq);
	struct bng_re_dev *rdev = srq->rdev;

	if (srq_attr_mask & IB_SRQ_MAX_WR) {
		/* SRQ resize is not supported */
		ibdev_dbg(&rdev->ibdev, "SRQ resize is not supported\n");
		return -EINVAL;
	}

	if (srq_attr_mask & IB_SRQ_LIMIT) {
		unsigned long flags;

		/* The limit is a count of posted WRs, so it cannot exceed the
		 * depth reported by query_srq (max_wr), which is one below the
		 * ring size.
		 */
		if (srq_attr->srq_limit > srq->max_wr)
			return -EINVAL;

		/* The limit is programmed into HW, but the resulting
		 * NQ_BASE_TYPE_SRQ_EVENT is not decoded yet, so
		 * IB_EVENT_SRQ_LIMIT_REACHED is not delivered. The NQ event
		 * handler is added with the NQ servicing patches.
		 */
		dev_warn_once(rdev_to_dev(rdev),
			      "SRQ limit event delivery is not supported yet\n");

		spin_lock_irqsave(&srq->lock, flags);
		srq->sp_srq.threshold = srq_attr->srq_limit;
		bng_re_srq_arm_db(&srq->sp_srq.dbinfo, srq->sp_srq.threshold);

		spin_unlock_irqrestore(&srq->lock, flags);
		return 0;
	}

	ibdev_err(&rdev->ibdev, "Unsupported srq_attr_mask 0x%x\n", srq_attr_mask);
	return -EINVAL;
}

int bng_re_query_srq(struct ib_srq *ib_srq, struct ib_srq_attr *srq_attr)
{
	struct bng_re_srq *srq = container_of(ib_srq, struct bng_re_srq, ib_srq);
	struct bng_re_dev *rdev = srq->rdev;
	struct bng_sp_srq sp_srq = {};
	int rc;

	/* Get live SRQ attr */
	sp_srq.id = srq->sp_srq.id;
	rc = bng_sp_query_srq(&rdev->bng_res, &sp_srq);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Query HW SRQ failed!\n");
		return rc;
	}

	/* Report the user-visible depth, not the ring size with its spare slot */
	srq_attr->max_wr = srq->max_wr;
	srq_attr->max_sge = srq->sp_srq.max_sge;
	srq_attr->srq_limit = sp_srq.threshold;

	return 0;
}

int bng_re_destroy_srq(struct ib_srq *ib_srq, struct ib_udata *udata)
{
	struct bng_re_dev *rdev;
	struct bng_re_srq *srq;
	int rc;

	srq = container_of(ib_srq, struct bng_re_srq, ib_srq);
	rdev = srq->rdev;

	rc = bng_sp_destroy_srq(&rdev->bng_res, &srq->sp_srq);
	if (rc) {
		/* The SRQ may still be live in firmware, keep its queue memory
		 * pinned. The core keeps the SRQ and may call destroy again.
		 */
		ibdev_err(&rdev->ibdev, "Destroy SRQ failed: %d\n", rc);
		return rc;
	}

	ib_umem_release(srq->umem);
	srq->umem = NULL;

	return 0;
}

void bng_re_posted_destroy_ah(struct work_struct *work)
{
	struct bng_destroy_ah *ah = container_of(work, struct bng_destroy_ah, work);
	struct bng_re_dev *rdev = ah->rdev;
	struct bng_sp_ah *ahs[1] = { &ah->sp_ah };
	int rc;

	rc = bng_sp_fill_and_send_mpc_ah_modify(&rdev->bng_res, ahs, 1, true, true);
	if (rc)
		dev_err_ratelimited(&rdev->ibdev.dev,
				    "%s failed to destroy AH id = %d rc = %d\n",
				    __func__, ah->sp_ah.id, rc);
	kfree(ah);
}

static u8 bng_re_stack_to_dev_nw_type(enum rdma_network_type ntype)
{
	u8 nw_type;

	switch (ntype) {
	case RDMA_NETWORK_IPV4:
		nw_type = CMDQ_CREATE_AH_TYPE_V2IPV4;
		break;
	case RDMA_NETWORK_IPV6:
		nw_type = CMDQ_CREATE_AH_TYPE_V2IPV6;
		break;
	default:
		nw_type = CMDQ_CREATE_AH_TYPE_V1;
		break;
	}
	return nw_type;
}

static int rdma_ah_get_sl_bounds(struct rdma_ah_attr *ah_attr)
{
	u8 sl;

	sl = rdma_ah_get_sl(ah_attr);

	if (sl >= BNG_RE_MAX_P2COS)
		return 0;

	return sl;
}

int bng_re_create_ah(struct ib_ah *ibah, struct rdma_ah_init_attr *init_attr,
		     struct ib_udata *udata)
{
	struct ib_pd *ibpd = ibah->pd;
	struct rdma_ah_attr *ah_attr = init_attr->ah_attr;
	const struct ib_global_route *grh = rdma_ah_read_grh(ah_attr);
	struct bng_re_dev *rdev = to_bng_re_dev(ibpd->device, ibdev);
	struct bng_re_pd *pd = container_of(ibpd, struct bng_re_pd, ib_pd);
	struct bng_re_ah *ah = to_bng_re_ah(ibah);
	bool block = !!(init_attr->flags & RDMA_CREATE_AH_SLEEPABLE);
	const struct ib_gid_attr *sgid_attr;
	struct bng_sp_ah *ahs[1];
	struct bng_re_gid_ctx *ctx;
	enum rdma_network_type nw_type;
	int rc;

	if (!(rdma_ah_get_ah_flags(ah_attr) & IB_AH_GRH)) {
		ibdev_err(&rdev->ibdev, "Failed to create AH: GRH not set");
		return -EINVAL;
	}

	ah->rdev = rdev;
	ah->sp_ah.pd = &pd->sp_pd;

	/* Supply the configuration for the HW */
	memcpy(ah->sp_ah.dgid.data, grh->dgid.raw, sizeof(union ib_gid));
	sgid_attr = grh->sgid_attr;
	if (!sgid_attr) {
		ibdev_err(&rdev->ibdev, "Failed to read GID attribute");
		return -EINVAL;
	}
	/* Get the HW context of the GID. The reference
	 * of GID table entry is already taken by the caller.
	 */
	ctx = rdma_read_gid_hw_context(sgid_attr);
	if (!ctx) {
		ibdev_err(&rdev->ibdev, "Failed to read GID HW context");
		return -EINVAL;
	}
	/*
	 * FW addresses GIDs by the id it returned at ADD_GID, which need not
	 * equal the host table slot, so translate before programming the AH.
	 */
	if (ctx->idx >= rdev->bng_res.sgid_tbl.max ||
	    rdev->bng_res.sgid_tbl.hw_id[ctx->idx] == 0xFFFF) {
		ibdev_err(&rdev->ibdev, "GID index %u has no HW id", ctx->idx);
		return -EINVAL;
	}
	ah->sp_ah.sgid_index = rdev->bng_res.sgid_tbl.hw_id[ctx->idx];
	ah->sp_ah.host_sgid_index = grh->sgid_index;
	ah->sp_ah.flow_label = grh->flow_label;
	ah->sp_ah.hop_limit = grh->hop_limit;
	ah->sp_ah.traffic_class = grh->traffic_class;
	ah->sp_ah.sl = rdma_ah_get_sl(ah_attr);

	/* Get network type from GID attribute */
	nw_type = rdma_gid_attr_network_type(sgid_attr);
	ah->sp_ah.nw_type = bng_re_stack_to_dev_nw_type(nw_type);

	rc = rdma_read_gid_l2_fields(sgid_attr, &ah->sp_ah.vlan_id, NULL);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to read GID L2 fields");
		return rc;
	}

	memcpy(ah->sp_ah.dmac, ah_attr->roce.dmac, ETH_ALEN);

	ahs[0] = &ah->sp_ah;

	dev_dbg(&rdev->ibdev.dev, "MPC: %s - sending AH modify(create) for: res:%p, ah:%p\n",
		__func__, &rdev->bng_res, &ah->sp_ah);
	rc = bng_sp_fill_and_send_mpc_ah_modify(&rdev->bng_res,
						ahs, 1, false, block);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to create HW AH");
		return rc;
	}

	if (udata) {
		struct bng_re_ah_resp resp = {};

		resp.ah_id = ah->sp_ah.id;
		rc = ib_copy_to_udata(udata, &resp,
				      min(udata->outlen, sizeof(resp)));
		if (rc) {
			ibdev_err(&rdev->ibdev, "Failed to copy AH response");
			goto fail_destroy;
		}
	}

	ibdev_dbg(&rdev->ibdev, "AH created with ID: %d", ah->sp_ah.id);
	return 0;

fail_destroy:
	bng_sp_fill_and_send_mpc_ah_modify(&rdev->bng_res, ahs, 1, true, block);
	return rc;
}

int bng_re_destroy_ah(struct ib_ah *ib_ah, u32 flags)
{
	struct bng_re_ah *ah = to_bng_re_ah(ib_ah);
	struct bng_re_dev *rdev = ah->rdev;
	bool block = !!(flags & RDMA_DESTROY_AH_SLEEPABLE);
	struct bng_destroy_ah *pos_ah;
	struct bng_sp_ah *ahs[1];
	int rc;

	if (!block) {
		/* Atomic context: let a worker sleep on the MPC completion. */
		pos_ah = kzalloc_obj(*pos_ah, GFP_ATOMIC);
		if (pos_ah) {
			INIT_WORK(&pos_ah->work, bng_re_posted_destroy_ah);
			pos_ah->rdev = rdev;
			memcpy(&pos_ah->sp_ah, &ah->sp_ah, sizeof(pos_ah->sp_ah));
			queue_work(rdev->dest_ah_wq, &pos_ah->work);
			return 0;
		}
	}

	ahs[0] = &ah->sp_ah;
	rc = bng_sp_fill_and_send_mpc_ah_modify(&rdev->bng_res, ahs, 1, true, block);
	if (rc)
		dev_err_ratelimited(&rdev->ibdev.dev,
				    "%s id = %d dest_ah failed rc = %d\n",
				    __func__, ah->sp_ah.id, rc);
	/*
	 * The ib_ah is released by the core regardless; returning an error
	 * would make uverbs destroy the same AH a second time.
	 */
	return 0;
}

int bng_re_query_ah(struct ib_ah *ib_ah, struct rdma_ah_attr *ah_attr)
{
	struct bng_re_ah *ah = to_bng_re_ah(ib_ah);

	ah_attr->type = ib_ah->type;
	ah_attr->ah_flags = IB_AH_GRH;
	rdma_ah_set_sl(ah_attr, ah->sp_ah.sl);
	memcpy(ah_attr->roce.dmac, ah->sp_ah.dmac, ETH_ALEN);
	rdma_ah_set_grh(ah_attr, NULL, ah->sp_ah.flow_label,
			ah->sp_ah.host_sgid_index,
			ah->sp_ah.hop_limit, ah->sp_ah.traffic_class);
	rdma_ah_set_dgid_raw(ah_attr, ah->sp_ah.dgid.data);
	rdma_ah_set_port_num(ah_attr, 1);
	rdma_ah_set_static_rate(ah_attr, 0);
	return 0;
}

/* Helper functions for QP operations */
static u8 __from_ib_qp_type(enum ib_qp_type type)
{
	switch (type) {
	case IB_QPT_GSI:
		return CMDQ_CREATE_QP1_TYPE_GSI;
	case IB_QPT_RC:
		return CMDQ_CREATE_QP_TYPE_RC;
	case IB_QPT_UD:
		return CMDQ_CREATE_QP_TYPE_UD;
	case IB_QPT_RAW_PACKET:
		return CMDQ_CREATE_QP_TYPE_RAW_ETHERTYPE;
	default:
		return IB_QPT_MAX;
	}
}

static bool bng_re_test_qp_limits(struct bng_re_dev *rdev,
				  struct ib_qp_init_attr *init_attr,
				  struct bng_re_dev_attr *dev_attr)
{
	bool rc = true;

	if (init_attr->cap.max_send_wr < 1) {
		ibdev_err(&rdev->ibdev, "Create QP failed - max_send_wr must be >= 1");
		rc = false;
	}
	if (!init_attr->srq && init_attr->cap.max_recv_wr < 1) {
		ibdev_err(&rdev->ibdev, "Create QP failed - max_recv_wr must be >= 1 when not using SRQ");
		rc = false;
	}
	if (init_attr->cap.max_send_wr > dev_attr->max_sq_wqes ||
	    init_attr->cap.max_recv_wr > dev_attr->max_rq_wqes ||
	    init_attr->cap.max_send_sge > dev_attr->max_qp_sges ||
	    init_attr->cap.max_recv_sge > dev_attr->max_qp_sges ||
	    init_attr->cap.max_inline_data > dev_attr->max_inline_data) {
		ibdev_err(&rdev->ibdev,
			  "Create QP failed - max exceeded! 0x%x/0x%x 0x%x/0x%x 0x%x/0x%x 0x%x/0x%x 0x%x/0x%x",
			  init_attr->cap.max_send_wr, dev_attr->max_sq_wqes,
			  init_attr->cap.max_recv_wr, dev_attr->max_rq_wqes,
			  init_attr->cap.max_send_sge, dev_attr->max_qp_sges,
			  init_attr->cap.max_recv_sge, dev_attr->max_qp_sges,
			  init_attr->cap.max_inline_data,
			  dev_attr->max_inline_data);
		rc = false;
	}
	return rc;
}

static int bng_re_init_qp_type(struct bng_re_dev *rdev,
			       struct ib_qp_init_attr *init_attr)
{
	int qptype;

	qptype = __from_ib_qp_type(init_attr->qp_type);
	if (qptype == IB_QPT_MAX) {
		ibdev_err(&rdev->ibdev, "QP type 0x%x not supported", init_attr->qp_type);
		qptype = -EOPNOTSUPP;
		goto out;
	}

	if (init_attr->qp_type == IB_QPT_GSI) {
		qptype = CMDQ_CREATE_QP_TYPE_GSI;
		rdev->gsi_ctx.gsi_qp_mode = BNG_RE_GSI_MODE_UD;
	}
out:
	return qptype;
}

static int bng_re_init_rq_attr(struct bng_re_qp *qp,
			       struct ib_qp_init_attr *init_attr,
			       struct bng_re_ucontext *uctx)
{
	struct bng_re_dev_attr *dev_attr;
	struct bng_sp_qp *sp_qp;
	struct bng_re_dev *rdev;
	struct bng_re_q *rq;

	rdev = qp->rdev;
	sp_qp = &qp->sp_qp;
	rq = &sp_qp->rq;
	dev_attr = rdev->dev_attr;

	if (init_attr->srq) {
		struct bng_re_srq *srq;

		srq = container_of(init_attr->srq, struct bng_re_srq, ib_srq);
		if (!srq) {
			dev_err(rdev_to_dev(rdev), "SRQ not found");
			return -EINVAL;
		}
		sp_qp->srq = (struct bng_sp_srq *)&srq->sp_srq;
		rq->max_wqe = 0;
	} else {
		rq->max_sge = init_attr->cap.max_recv_sge;
		if (rq->max_sge > dev_attr->max_qp_sges)
			rq->max_sge = dev_attr->max_qp_sges;
		init_attr->cap.max_recv_sge = rq->max_sge;
		rq->wqe_size = bng_re_get_rwqe_size(rq->max_sge);
		/* Allocate 1 more than what's provided so posting max doesn't
		 * mean empty.
		 */
		rq->max_wqe = bng_re_init_depth(init_attr->cap.max_recv_wr + 1,
						uctx);
		rq->max_sw_wqe = rq->max_wqe;
		rq->q_full_delta = 0;
		rq->sg_info.pgsize = PAGE_SIZE;
		rq->sg_info.pgshft = PAGE_SHIFT;
	}

	return 0;
}

static int bng_re_setup_swqe_size(struct bng_re_qp *qp)
{
	struct bng_re_dev_attr *dev_attr;
	struct bng_sp_qp *sp_qp;
	struct bng_re_dev *rdev;
	struct bng_re_q *sq;
	int align;

	rdev = qp->rdev;
	sp_qp = &qp->sp_qp;
	sq = &sp_qp->sq;
	dev_attr = rdev->dev_attr;

	align = sizeof(struct sq_sge);
	sq->wqe_size = ALIGN(__get_swqe_size(sq->max_sge), align);

	if (sq->wqe_size > ALIGN(__get_swqe_size(dev_attr->max_qp_sges), align))
		return -EINVAL;

	return 0;
}

static int bng_re_init_sq_attr(struct bng_re_qp *qp,
			       struct ib_qp_init_attr *init_attr,
			       struct bng_re_ucontext *uctx)
{
	struct bng_re_dev_attr *dev_attr;
	struct bng_sp_qp *sp_qp;
	struct bng_re_dev *rdev;
	struct bng_re_q *sq;
	int diff = 0;
	int entries;
	int rc;

	rdev = qp->rdev;
	sp_qp = &qp->sp_qp;
	sq = &sp_qp->sq;
	dev_attr = rdev->dev_attr;

	entries = init_attr->cap.max_send_wr;

	/*
	 * sq->max_sge must be seeded from the request before the WQE size is
	 * derived from it; otherwise every SQ would be sized for zero SGEs.
	 */
	sq->max_sge = init_attr->cap.max_send_sge;
	if (sq->max_sge > dev_attr->max_qp_sges) {
		sq->max_sge = dev_attr->max_qp_sges;
		init_attr->cap.max_send_sge = sq->max_sge;
	}

	rc = bng_re_setup_swqe_size(qp);
	if (rc)
		return rc;

	/*
	 * Change the SQ depth if user has requested minimum using
	 * configfs. Only supported for kernel consumers. Setting
	 * min_tx_depth to 4096 to handle iser SQ full condition
	 * in most of the newer OS distros
	 */

	entries = init_attr->cap.max_send_wr;

	if (!uctx && rdev->min_tx_depth && init_attr->qp_type != IB_QPT_GSI) {
		/*
		 * If users specify any value greater than 1 use min_tx_depth
		 * provided by user for comparison. Else, compare it with the
		 * BNG_RE_MIN_KERNEL_QP_TX_DEPTH and adjust it accordingly.
		 */
		if (rdev->min_tx_depth > 1 && entries < rdev->min_tx_depth)
			entries = rdev->min_tx_depth;
		else if (entries < BNG_RE_MIN_KERNEL_QP_TX_DEPTH)
			entries = BNG_RE_MIN_KERNEL_QP_TX_DEPTH;
	}

	diff = bng_re_get_diff(uctx, rdev->chip_ctx);
	sq->max_wqe = bng_re_init_depth(entries + diff + 1,
					uctx);
	sq->q_full_delta = diff + 1;
	/*
	 * Reserving one slot for Phantom WQE. Application can
	 * post one extra entry in this case. But allowing this to avoid
	 * unexpected Queue full condition
	 */
	sp_qp->sq.q_full_delta -= 1;
	sp_qp->sq.sg_info.pgsize = PAGE_SIZE;
	sp_qp->sq.sg_info.pgshft = PAGE_SHIFT;

	return 0;
}

static int bng_re_init_user_qp(struct bng_re_dev *rdev, struct bng_re_pd *pd,
			       struct bng_re_qp *qp, struct ib_udata *udata)
{
	struct bng_re_qp_req ureq = {};
	struct bng_re_sg_info *sginfo;
	struct bng_re_ucontext *cntx;
	struct ib_ucontext *context;
	struct bng_sp_qp *sp_qp;
	struct ib_umem *umem;
	int rc, bytes = 0;

	sp_qp = &qp->sp_qp;
	context = pd->ib_pd.uobject->context;
	cntx = to_bng_re(context, struct bng_re_ucontext, ib_uctx);
	sginfo = &sp_qp->sq.sg_info;

	if (udata) {
		if (udata->inlen < sizeof(ureq))
			dev_warn_once(rdev_to_dev(rdev),
				      "Update the library ulen %d klen %d",
				      (unsigned int)udata->inlen,
				      (unsigned int)sizeof(ureq));
		rc = ib_copy_from_udata(&ureq, udata, min(udata->inlen, sizeof(ureq)));
		if (rc)
			return rc;
		/* No create QP comp_mask bits are defined yet */
		if (ureq.comp_mask)
			return -EOPNOTSUPP;
	}

	bytes = (sp_qp->sq.max_wqe * sp_qp->sq.wqe_size);
	bytes = PAGE_ALIGN(bytes);

	umem = ib_umem_get_va(&rdev->ibdev, ureq.qpsva, bytes,
			      IB_ACCESS_LOCAL_WRITE);
	if (IS_ERR(umem)) {
		dev_err(rdev_to_dev(rdev), "%s: ib_umem_get_va failed with %ld\n",
			__func__, PTR_ERR(umem));
		return PTR_ERR(umem);
	}

	qp->sumem = umem;
	sginfo->npages = ib_umem_num_dma_blocks(umem, PAGE_SIZE);
	sginfo->umem = umem;
	sp_qp->qp_handle = ureq.qp_handle;

	if (!qp->sp_qp.srq) {
		sginfo = &sp_qp->rq.sg_info;
		bytes = (sp_qp->rq.max_wqe * sp_qp->rq.wqe_size);
		bytes = PAGE_ALIGN(bytes);
		umem = ib_umem_get_va(&rdev->ibdev, ureq.qprva, bytes,
				      IB_ACCESS_LOCAL_WRITE);
		if (IS_ERR(umem)) {
			dev_err(rdev_to_dev(rdev),
				"%s: ib_umem_get_va failed ret =%ld\n",
				__func__, PTR_ERR(umem));
			goto rq_fail;
		}
		qp->rumem = umem;
		sp_qp->rq.sg_info.umem = umem;
		sginfo->npages = ib_umem_num_dma_blocks(umem, PAGE_SIZE);
		sginfo->umem = umem;
	}

	sp_qp->dpi = &cntx->dpi;
	sp_qp->is_user = true;

	return 0;
rq_fail:
	ib_umem_release(qp->sumem);
	qp->sumem = NULL;
	sp_qp->sq.sg_info.umem = NULL;

	return PTR_ERR(umem);
}

static int bng_re_init_qp_attr(struct bng_re_qp *qp, struct bng_re_pd *pd,
			       struct ib_qp_init_attr *init_attr, struct ib_udata *udata)
{
	struct bng_re_ucontext *cntx = NULL;
	struct bng_re_dev_attr *dev_attr;
	struct ib_ucontext *context;
	struct bng_sp_qp *sp_qp;
	struct bng_re_dev *rdev;
	struct bng_re_cq *cq;
	int rc = 0, qptype;

	rdev = qp->rdev;
	sp_qp = &qp->sp_qp;
	dev_attr = rdev->dev_attr;

	sp_qp->vf_idx = INVALID_VF_IDX;

	if (udata) {
		context = pd->ib_pd.uobject->context;
		cntx = to_bng_re(context, struct bng_re_ucontext, ib_uctx);
	}

	sp_qp->is_user = udata ? true : false;
	sp_qp->pd = &pd->sp_pd;
	sp_qp->qp_handle = (u64)sp_qp;
	sp_qp->sig_type = init_attr->sq_sig_type == IB_SIGNAL_ALL_WR;
	qptype = bng_re_init_qp_type(rdev, init_attr);
	if (qptype < 0) {
		rc = qptype;
		goto out;
	}
	sp_qp->type = (u8)qptype;
	ether_addr_copy(sp_qp->smac, rdev->netdev->dev_addr);

	if (init_attr->qp_type == IB_QPT_RC) {
		sp_qp->max_rd_atomic = dev_attr->max_qp_rd_atom;
		sp_qp->max_dest_rd_atomic = dev_attr->max_qp_init_rd_atom;
	}
	sp_qp->mtu = ib_mtu_enum_to_int(iboe_get_mtu(rdev->netdev->mtu));
	sp_qp->dpi = &rdev->dpi_privileged;
	/* Cache the device capability flags used by bng_re_update_qp_info() */
	sp_qp->dev_cap_ext_flags2 = rdev->dev_attr->dev_cap_flags2;
	if (init_attr->create_flags) {
		ibdev_dbg(&rdev->ibdev,
			  "QP create flags 0x%x not supported",
			  init_attr->create_flags);
		return -EOPNOTSUPP;
	}

	/* Setup CQs */
	if (init_attr->send_cq) {
		cq = to_bng_re(init_attr->send_cq, struct bng_re_cq, ib_cq);
		if (!cq) {
			dev_err(rdev_to_dev(rdev), "Send CQ not found");
			rc = -EINVAL;
			goto out;
		}
		sp_qp->scq = &cq->sp_cq;
		qp->scq = cq;
	}

	if (init_attr->recv_cq) {
		cq = to_bng_re(init_attr->recv_cq, struct bng_re_cq, ib_cq);
		if (!cq) {
			dev_err(rdev_to_dev(rdev), "Recv CQ not found");
			rc = -EINVAL;
			goto out;
		}
		sp_qp->rcq = &cq->sp_cq;
		qp->rcq = cq;
	}

	if (init_attr->qp_type == IB_QPT_RC && (!sp_qp->scq || !sp_qp->rcq)) {
		ibdev_err(&rdev->ibdev,
			  "Create QP: RC requires both send_cq and recv_cq\n");
		return -EINVAL;
	}

	/*
	 * The flush-list and CQ locking paths (bng_re_lock_cqs(),
	 * bng_re_acquire_cq_flush_locks(), __bng_re_add_flush_qp(),
	 * __clean_cq()) dereference both scq and rcq unconditionally. For
	 * UD/GSI QPs the IB core may pass only one CQ, so alias the missing
	 * one to the other (the locking helpers already handle scq == rcq).
	 * At least one CQ is required.
	 */
	if (!sp_qp->scq && !sp_qp->rcq) {
		ibdev_err(&rdev->ibdev,
			  "Create QP: at least one of send_cq/recv_cq is required\n");
		return -EINVAL;
	}
	if (!sp_qp->scq) {
		sp_qp->scq = sp_qp->rcq;
		qp->scq = qp->rcq;
	} else if (!sp_qp->rcq) {
		sp_qp->rcq = sp_qp->scq;
		qp->rcq = qp->scq;
	}

	/* Setup RQ/SRQ */
	rc = bng_re_init_rq_attr(qp, init_attr, cntx);
	if (rc)
		goto out;

	/* Setup SQ */
	rc = bng_re_init_sq_attr(qp, init_attr, cntx);
	if (rc)
		goto out;

	if (udata) /* This will update DPI and qp_handle */
		rc = bng_re_init_user_qp(rdev, pd, qp, udata);
out:
	return rc;
}

/*
 * bng_re_create_qp_stage1
 *
 * Return: 0 on success, negative errno on failure (all partial allocations unwound).
 */
static int bng_re_create_qp_stage1(struct bng_re_res *res, struct bng_re_qp *qp)
{
	struct bng_re_hwq_attr hwq_attr = {};
	struct bng_sp_qp *fp = &qp->sp_qp;
	struct bng_re_q *sq = &fp->sq;
	struct bng_re_q *rq = &fp->rq;
	struct bng_re_reftbl *tbl;
	u32 sqsz;
	int vf_id = 0;
	int xid_out = 0;
	int rc;
	u32 qp_idx;
	unsigned long flag;

	if (!res || !res->pdev || !res->rcfw)
		return -EINVAL;
	if (!fp->dpi || !fp->dpi->dbr) {
		dev_err(&res->pdev->dev, "Stage1: QP DPI / doorbell not initialized\n");
		return -EINVAL;
	}

	dev_dbg(&res->pdev->dev,
		"MPC: Stage1 enter type=%u srq=%d rq_max_wqe=%u dpi=%u\n",
		fp->type, fp->srq ? 1 : 0, fp->srq ? 0U : rq->max_wqe,
		fp->dpi ? fp->dpi->dpi : 0U);

	fp->cctx = res->cctx;
	fp->flags = 0;
	sq->dbinfo.flags = 0;

	hwq_attr.res = res;
	hwq_attr.sginfo = &sq->sg_info;
	hwq_attr.stride = sizeof(struct sq_sge);
	hwq_attr.depth = bng_re_get_depth(sq, true);
	/* Thor3: no SQ aux ring for retransmission metadata */
	hwq_attr.aux_stride = 0;
	hwq_attr.aux_depth = 0;
	hwq_attr.type = BNG_HWQ_TYPE_QUEUE;

	rc = bng_re_alloc_init_hwq(&sq->hwq, &hwq_attr);
	if (rc) {
		dev_dbg(&res->pdev->dev, "MPC: Stage1 SQ hwq alloc failed rc=%d\n", rc);
		goto exit;
	}

	sqsz = bng_re_set_sq_size(sq);
	sq->max_sw_wqe = sqsz;
	if (!sqsz || sqsz > BNG_RE_MAX_SQSZ) {
		dev_err(&res->pdev->dev,
			"bng_re: Stage1 SQ size %u invalid (max %u)\n",
			sqsz, BNG_RE_MAX_SQSZ);
		rc = -EINVAL;
		goto fail_sq;
	}

	if (!fp->srq) {
		rq->dbinfo.flags = 0;
		hwq_attr.res = res;
		hwq_attr.sginfo = &rq->sg_info;
		hwq_attr.stride = sizeof(struct sq_sge);
		hwq_attr.depth = bng_re_get_depth(rq, false);
		hwq_attr.aux_stride = 0;
		hwq_attr.aux_depth = 0;
		hwq_attr.type = BNG_HWQ_TYPE_QUEUE;
		dev_dbg(&res->pdev->dev,
			"MPC: Stage1 RQ hwq depth=%u max_wqe=%u wqe_sz=%u\n",
			hwq_attr.depth, rq->max_wqe, rq->wqe_size);
		rc = bng_re_alloc_init_hwq(&rq->hwq, &hwq_attr);
		if (rc) {
			dev_dbg(&res->pdev->dev,
				"MPC: Stage1 RQ hwq alloc failed rc=%d\n", rc);
			goto fail_sq;
		}
		dev_dbg(&res->pdev->dev,
			"MPC: Stage1 RQ hwq ok max_elems=%u is_user=%d\n",
			rq->hwq.max_elements, rq->hwq.is_user);
	} else {
		dev_dbg(&res->pdev->dev, "MPC: Stage1 skip RQ hwq (SRQ)\n");
	}

	if (!sq->hwq.is_user) {
		dev_dbg(&res->pdev->dev,
			"MPC: Stage1 kernel SWQ path max_sw_wqe=%u\n", sq->max_sw_wqe);
		rc = bng_re_alloc_init_swq(sq);
		if (rc) {
			dev_dbg(&res->pdev->dev,
				"MPC: Stage1 SQ swq alloc failed rc=%d\n", rc);
			goto swq_sq;
		}
		if (!fp->srq) {
			rc = bng_re_alloc_init_swq(rq);
			if (rc) {
				dev_dbg(&res->pdev->dev,
					"MPC: Stage1 RQ swq alloc failed rc=%d\n", rc);
				goto swq_rq;
			}
		}
	} else {
		dev_dbg(&res->pdev->dev, "MPC: Stage1 skip kernel SWQ (user SQ)\n");
	}

	rc = bng_re_qp_alloc_xid_and_iqm(res, fp->type, 1, sq->max_sw_wqe,
					 vf_id, &qp->iqm_res, &xid_out);
	if (!rc)
		fp->id = (u32)xid_out;
	if (rc) {
		dev_dbg(&res->pdev->dev,
			"MPC: Stage1 XID/VF path failed rc=%d (no fp->id assign)\n", rc);
		goto swq_rq;
	}

	fp->cur_qp_state = CMDQ_MODIFY_QP_NEW_STATE_RESET;
	INIT_LIST_HEAD(&fp->sq_flush);
	INIT_LIST_HEAD(&fp->rq_flush);

	sq->dbinfo.hwq = &sq->hwq;
	sq->dbinfo.xid = fp->id;
	sq->dbinfo.db = fp->dpi->dbr;
	sq->dbinfo.max_slot = 1;
	sq->dbinfo.flags = 0;
	spin_lock_init(&sq->dbinfo.lock);
	sq->dbinfo.seed = fp->id;
	sq->dbinfo.res = res;
	sq->dbinfo.is_l2 = false;

	if (rq->max_wqe) {
		rq->dbinfo.hwq = &rq->hwq;
		rq->dbinfo.xid = fp->id;
		rq->dbinfo.db = fp->dpi->dbr;
		rq->dbinfo.max_slot = bng_re_set_rq_max_slot(rq->wqe_size);
		rq->dbinfo.flags = 0;
		spin_lock_init(&rq->dbinfo.lock);
		rq->dbinfo.seed = fp->id;
		rq->dbinfo.res = res;
		rq->dbinfo.is_l2 = false;
	}

	tbl = &res->reftbl.qpref;
	qp_idx = map_qp_id_to_reftbl_indx(fp->id, tbl);
	spin_lock_irqsave(&tbl->lock, flag);
	tbl->rec[qp_idx].xid = fp->id;
	tbl->rec[qp_idx].handle = fp;
	spin_unlock_irqrestore(&tbl->lock, flag);

	if (fp->type == CMDQ_CREATE_QP_TYPE_RC) {
		dev_dbg(&res->pdev->dev,
			"MPC: Stage1 ok id=%u IQM irrq=%#x sz=%u orrq=%#x msn=%#x\n",
			fp->id, qp->iqm_res.irrq_addr, qp->iqm_res.irrq_size,
			qp->iqm_res.orrq_addr, qp->iqm_res.msn_addr);
	} else {
		dev_dbg(&res->pdev->dev,
			"MPC: Stage1 ok id=%u type=%u (no RC IQM dump)\n",
			fp->id, fp->type);
	}

	return 0;

swq_rq:
	kvfree(sq->swq);
	sq->swq = NULL;
	if (!fp->srq) {
		kvfree(rq->swq);
		rq->swq = NULL;
		bng_re_free_hwq(res, &rq->hwq);
	}
	goto fail_sq;
swq_sq:
	if (!fp->srq)
		bng_re_free_hwq(res, &rq->hwq);
fail_sq:
	bng_re_free_hwq(res, &sq->hwq);
exit:
	if (rc)
		dev_dbg(&res->pdev->dev, "MPC: Stage1 fail exit rc=%d\n", rc);
	return rc;
}

static enum ib_qp_state bng_re_cmdq_new_state_to_ib(u8 state)
{
	switch (state) {
	case CMDQ_MODIFY_QP_NEW_STATE_RESET:
		return IB_QPS_RESET;
	case CMDQ_MODIFY_QP_NEW_STATE_INIT:
		return IB_QPS_INIT;
	case CMDQ_MODIFY_QP_NEW_STATE_RTR:
		return IB_QPS_RTR;
	case CMDQ_MODIFY_QP_NEW_STATE_RTS:
		return IB_QPS_RTS;
	case CMDQ_MODIFY_QP_NEW_STATE_SQD:
		return IB_QPS_SQD;
	case CMDQ_MODIFY_QP_NEW_STATE_SQE:
		return IB_QPS_SQE;
	case CMDQ_MODIFY_QP_NEW_STATE_ERR:
	default:
		return IB_QPS_ERR;
	}
}

static int __bng_re_query_qp(struct ib_qp *ib_qp, struct ib_qp_attr *qp_attr,
		    int qp_attr_mask, struct ib_qp_init_attr *qp_init_attr)
{
	struct bng_re_qp *qp = to_bng_re(ib_qp, struct bng_re_qp, ib_qp);
	struct bng_re_dev *rdev = qp->rdev;
	struct bng_sp_qp *sp_qp;
	bool is_alloced = false;
	int rc = 0;

	/* Callers such as uverbs pass uninitialized structs and copy back
	 * fields this driver does not fill in, so clear them first.
	 */
	memset(qp_attr, 0, sizeof(*qp_attr));
	memset(qp_init_attr, 0, sizeof(*qp_init_attr));

	if (rdev->bng_res.qp_xids &&
	    (!test_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT, &qp->sp_qp.flags))) {
		sp_qp = &qp->sp_qp;
	} else {
		sp_qp = kcalloc(1, sizeof(*sp_qp), GFP_KERNEL);
		if (!sp_qp)
			return -ENOMEM;
		is_alloced = true;
		sp_qp->id = qp->sp_qp.id;
		sp_qp->ah.host_sgid_index = qp->sp_qp.ah.host_sgid_index;
		sp_qp->sig_type = qp->sp_qp.sig_type;

		rc = bng_sp_query_qp(&rdev->bng_res, sp_qp);
		if (rc) {
			dev_err(rdev_to_dev(rdev), "Query HW QP (0x%x) failed! rc = %d",
				sp_qp->id, rc);
			goto free_mem;
		}
	}
	qp_attr->qp_state = bng_re_cmdq_new_state_to_ib(sp_qp->state);
	qp_attr->cur_qp_state = bng_re_cmdq_new_state_to_ib(sp_qp->cur_qp_state);
	qp_attr->en_sqd_async_notify = sp_qp->en_sqd_async_notify ? 1 : 0;
	qp_attr->qp_access_flags = __qp_access_flags_to_ib(0,
							   sp_qp->access);
	qp_attr->pkey_index = sp_qp->pkey_index;
	qp_attr->qkey = sp_qp->qkey;
	qp_attr->ah_attr.type = RDMA_AH_ATTR_TYPE_ROCE;
	memcpy(qp_attr->ah_attr.grh.dgid.raw, sp_qp->ah.dgid.data,
	       sizeof(sp_qp->ah.dgid.data));
	/* Mapping 16 bit udp_sport into 32 bit flow_lablel for qp_query, it should work fine */
	qp_attr->ah_attr.grh.flow_label = sp_qp->udp_sport;
	qp_attr->ah_attr.grh.sgid_index = sp_qp->ah.host_sgid_index;
	qp_attr->ah_attr.grh.hop_limit = sp_qp->ah.hop_limit;
	qp_attr->ah_attr.grh.traffic_class = sp_qp->ah.traffic_class;
	qp_attr->ah_attr.sl = sp_qp->ah.sl;
	qp_attr->path_mtu = __to_ib_mtu(sp_qp->path_mtu);
	qp_attr->timeout = sp_qp->timeout;
	qp_attr->retry_cnt = sp_qp->retry_cnt;
	qp_attr->rnr_retry = sp_qp->rnr_retry;
	qp_attr->min_rnr_timer = sp_qp->min_rnr_timer;
	qp_attr->port_num = __to_ib_port_num(sp_qp->port_id);
	qp_attr->rq_psn = sp_qp->rq.psn;
	qp_attr->max_rd_atomic = sp_qp->max_rd_atomic;
	qp_attr->sq_psn = sp_qp->sq.psn;
	qp_attr->max_dest_rd_atomic = sp_qp->max_dest_rd_atomic;
	qp_init_attr->sq_sig_type = sp_qp->sig_type ? IB_SIGNAL_ALL_WR : IB_SIGNAL_REQ_WR;
	qp_attr->dest_qp_num = sp_qp->dest_qpn;

	qp_attr->cap.max_send_wr = qp->sp_qp.sq.max_wqe;
	qp_attr->cap.max_send_sge = qp->sp_qp.sq.max_sge;
	qp_attr->cap.max_recv_wr = qp->sp_qp.rq.max_wqe;
	qp_attr->cap.max_recv_sge = qp->sp_qp.rq.max_sge;
	qp_attr->cap.max_inline_data = 0;
	qp_init_attr->cap = qp_attr->cap;

free_mem:
	if (is_alloced)
		kfree(sp_qp);
	return rc;
}

int bng_re_query_qp(struct ib_qp *ib_qp, struct ib_qp_attr *qp_attr,
		    int qp_attr_mask, struct ib_qp_init_attr *qp_init_attr)
{
	struct bng_re_qp *qp = to_bng_re(ib_qp, struct bng_re_qp, ib_qp);
	int rc;

	mutex_lock(&qp->state_lock);
	rc = __bng_re_query_qp(ib_qp, qp_attr, qp_attr_mask, qp_init_attr);
	mutex_unlock(&qp->state_lock);

	return rc;
}

int bng_re_create_qp(struct ib_qp *ib_qp, struct ib_qp_init_attr *qp_init_attr,
		     struct ib_udata *udata)
{
	struct bng_re_dev_attr *dev_attr;
	struct bng_re_qp_resp resp = {};
	struct bng_re_dev *rdev;
	struct bng_re_pd *pd;
	struct bng_re_reftbl *tbl;
	struct bng_re_qp *qp;
	struct ib_pd *ib_pd;
	unsigned long flags;
	u32 qp_idx;
	int rc;

	ib_pd = ib_qp->pd;
	pd = container_of(ib_pd, struct bng_re_pd, ib_pd);
	rdev = pd->rdev;
	dev_attr = rdev->dev_attr;
	qp = container_of(ib_qp, struct bng_re_qp, ib_qp);

	rc = bng_re_test_qp_limits(rdev, qp_init_attr, dev_attr);
	if (!rc) {
		rc = -EINVAL;
		goto fail;
	}

	qp->rdev = rdev;
	rc = bng_re_init_qp_attr(qp, pd, qp_init_attr, udata);
	if (rc)
		goto fail;

	rc = bng_re_create_qp_stage1(&rdev->bng_res, qp);
	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to create HW QP (stage1 / XID prep)");
		/*
		 * Stage1 already unwound its own allocations and never obtained
		 * an XID (fp->id is still 0), nothing but the umems is left.
		 */
		goto release_umem;
	}
	if (bng_re_init_fw_state_rtr_enabled(rdev->chip_ctx))
		qp->sp_qp.rtr_transition_pending = true;

	if (udata) {
		resp.qpid = qp->sp_qp.id;
		rc = ib_copy_to_udata(udata, &resp, min(udata->outlen, sizeof(resp)));
		if (rc) {
			ibdev_err(&rdev->ibdev,
				  "create_qp: ib_copy_to_udata failed rc=%d qpid=%u outlen=%zu\n",
				  rc, resp.qpid, udata->outlen);
			goto free_umem;
		}
	}

	qp->ib_qp.qp_num = qp->sp_qp.id;
	if (qp_init_attr->qp_type == IB_QPT_GSI)
		rdev->gsi_ctx.gsi_qp = qp;
	spin_lock_init(&qp->sq_lock);
	spin_lock_init(&qp->rq_lock);
	mutex_init(&qp->state_lock);
	INIT_LIST_HEAD(&qp->list);
	mutex_lock(&rdev->qp_lock);
	list_add_tail(&qp->list, &rdev->qp_list);
	mutex_unlock(&rdev->qp_lock);

	return 0;
free_umem:
	/* Invalidate the reftbl entry set in stage1 before the XID is released */
	tbl = &rdev->bng_res.reftbl.qpref;
	qp_idx = map_qp_id_to_reftbl_indx(qp->sp_qp.id, tbl);
	spin_lock_irqsave(&tbl->lock, flags);
	tbl->rec[qp_idx].xid = BNG_RE_IQM_INVALID_IDX;
	tbl->rec[qp_idx].handle = NULL;
	spin_unlock_irqrestore(&tbl->lock, flags);

	bng_re_free_qp_res(&rdev->bng_res, &qp->sp_qp);
	bng_re_qp_free_xid_and_iqm(&rdev->bng_res, qp->sp_qp.type, (int)qp->sp_qp.id,
				   &qp->iqm_res, true);
release_umem:
	ib_umem_release(qp->rumem);
	ib_umem_release(qp->sumem);
fail:
	return rc;
}

/*
 * A kernel ULP may create one QP with (scq=X, rcq=Y) and another with
 * (scq=Y, rcq=X), so lock the two CQs in address order, not send/receive order.
 */
static void bng_re_order_cqs(struct bng_re_qp *qp, struct bng_re_cq **first,
			     struct bng_re_cq **second)
{
	*first = qp->scq;
	*second = qp->rcq;
	if (*first > *second)
		swap(*first, *second);
}

static unsigned long bng_re_lock_cqs(struct bng_re_qp *qp)
{
	struct bng_re_cq *first, *second;
	unsigned long flags;

	bng_re_order_cqs(qp, &first, &second);
	spin_lock_irqsave(&first->cq_lock, flags);
	if (second != first)
		spin_lock_nested(&second->cq_lock, SINGLE_DEPTH_NESTING);

	return flags;
}

static void bng_re_unlock_cqs(struct bng_re_qp *qp, unsigned long flags)
{
	struct bng_re_cq *first, *second;

	bng_re_order_cqs(qp, &first, &second);
	if (second != first)
		spin_unlock(&second->cq_lock);
	spin_unlock_irqrestore(&first->cq_lock, flags);
}

static u8 __from_ib_qp_state(enum ib_qp_state state)
{
	switch (state) {
	case IB_QPS_RESET:
		return CMDQ_MODIFY_QP_NEW_STATE_RESET;
	case IB_QPS_INIT:
		return CMDQ_MODIFY_QP_NEW_STATE_INIT;
	case IB_QPS_RTR:
		return CMDQ_MODIFY_QP_NEW_STATE_RTR;
	case IB_QPS_RTS:
		return CMDQ_MODIFY_QP_NEW_STATE_RTS;
	case IB_QPS_SQD:
		return CMDQ_MODIFY_QP_NEW_STATE_SQD;
	case IB_QPS_SQE:
		return CMDQ_MODIFY_QP_NEW_STATE_SQE;
	case IB_QPS_ERR:
	default:
		return CMDQ_MODIFY_QP_NEW_STATE_ERR;
	}
}

static int bng_re_copy_to_udata(struct bng_re_dev *rdev, void *data,
				int len, struct ib_udata *udata)
{
	int rc;

	rc = ib_copy_to_udata(udata, data, len);
	if (rc)
		dev_err(rdev_to_dev(rdev),
			"ucontext copy failed from %ps rc %d",
			__builtin_return_address(0), rc);

	return rc;
}

static u8 __qp_access_flags_from_ib(struct bng_re_chip_ctx *cctx, int iflags)
{
	u8 qflags = 0;

	if (iflags & IB_ACCESS_LOCAL_WRITE)
		qflags |= CMDQ_MODIFY_QP_ACCESS_LOCAL_WRITE;
	if (iflags & IB_ACCESS_REMOTE_WRITE)
		qflags |= CMDQ_MODIFY_QP_ACCESS_REMOTE_WRITE;
	if (iflags & IB_ACCESS_REMOTE_READ)
		qflags |= CMDQ_MODIFY_QP_ACCESS_REMOTE_READ;
	if (iflags & IB_ACCESS_REMOTE_ATOMIC)
		qflags |= CMDQ_MODIFY_QP_ACCESS_REMOTE_ATOMIC;

	return qflags;
}

static void bng_re_update_qp_addr(struct bng_re_dev *rdev, struct bng_re_qp *qp)
{
	/* User-space can extract ip address with sgid_index. */
	if (ipv6_addr_v4mapped((struct in6_addr *)&qp->sp_qp.ah.dgid)) {
		qp->qp_info_entry.s_ip.ipv4_addr = ipv4_from_gid(qp->qp_info_entry.sgid.raw);
		qp->qp_info_entry.d_ip.ipv4_addr = ipv4_from_gid(qp->sp_qp.ah.dgid.data);
	} else {
		memcpy(&qp->qp_info_entry.s_ip.ipv6_addr, qp->qp_info_entry.sgid.raw,
		       sizeof(qp->qp_info_entry.s_ip.ipv6_addr));
		memcpy(&qp->qp_info_entry.d_ip.ipv6_addr, qp->sp_qp.ah.dgid.data,
		       sizeof(qp->qp_info_entry.d_ip.ipv6_addr));
	}
}

static u16 get_source_port(struct bng_re_dev *rdev, struct bng_re_qp *qp)
{
	u8 ip_off, data[48], smac[ETH_ALEN];
	u16 crc = 0, buf_len = 0, i;
	u8 addr_len;
	u32 qpn;

	if (qp->sp_qp.nw_type == CMDQ_MODIFY_QP_NETWORK_TYPE_ROCEV2_IPV6) {
		addr_len = 16;
		ip_off = 0;
	} else {
		addr_len = 4;
		ip_off = 12;
	}

	memcpy(smac, qp->sp_qp.smac, ETH_ALEN);

	memset(data, 0, 48);
	memcpy(data, qp->sp_qp.ah.dmac, ETH_ALEN);
	buf_len += ETH_ALEN;

	memcpy(data + buf_len, smac, ETH_ALEN);
	buf_len += ETH_ALEN;

	memcpy(data + buf_len, qp->sp_qp.ah.dgid.data + ip_off, addr_len);
	buf_len += addr_len;

	memcpy(data + buf_len, qp->qp_info_entry.sgid.raw + ip_off, addr_len);
	buf_len += addr_len;

	qpn = htonl(qp->sp_qp.dest_qpn);
	memcpy(data + buf_len, (u8 *)&qpn + 1, 3);
	buf_len += 3;

	for (i = 0; i < buf_len; i++)
		crc = crc16(crc, (data + i), 1);

	crc |= 0xc000;

	return crc;
}

static void bng_re_update_qp_info(struct bng_re_dev *rdev, struct bng_re_qp *qp)
{
	u16 type;

	type = __from_hw_to_ib_qp_type(qp->sp_qp.type);
	bng_re_update_qp_addr(rdev, qp);

	if ((type == IB_QPT_RC ||
	     (!BNG_RE_UDP_SP_WQE(qp->sp_qp.dev_cap_ext_flags2))) &&
	     (qp->sp_qp.nw_type == CMDQ_MODIFY_QP_NETWORK_TYPE_ROCEV2_IPV4 ||
	     qp->sp_qp.nw_type == CMDQ_MODIFY_QP_NETWORK_TYPE_ROCEV2_IPV6)) {
		qp->qp_info_entry.s_port = get_source_port(rdev, qp);
	}
	qp->qp_info_entry.d_port = BNG_RE_QP_DEST_PORT;
}

static int bng_re_update_ah_dscp_sl(struct bng_re_qp *qp, struct ib_qp_attr *qp_attr)
{
	struct bng_re_dev *rdev = qp->rdev;
	bool dscp_valid = false;
	bool pcp_valid = false;
	u8 cos, dscp_pri = 0;
	u8 dscp;
	u8 i, j;
	u8 pri;

	/*
	 * The traffic class passed by the applications
	 * contains both dscp and ecn values. DSCP is
	 * upper six bits of the traffic class.
	 */

	dscp = qp_attr->ah_attr.grh.traffic_class >> 2;
	pri = rdma_ah_get_sl_bounds(&qp_attr->ah_attr);
	qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_VLAN_ID;

	if (!dscp && !pri)
		goto default_queue;

	if (dscp) {
		for (i = 0; i < rdev->d2p_count; i++) {
			if (rdev->d2p[i].dscp == dscp) {
				dscp_pri = rdev->d2p[i].pri;
				if (dscp_pri >= ARRAY_SIZE(rdev->p2cos))
					continue;
				cos = rdev->p2cos[dscp_pri];
				for (j = 0; j < rdev->lossless_q_count; j++) {
					if (cos == rdev->lossless_qid[j]) {
						dscp_valid = true;
						break;
					}
				}
				/* Keep the first matching entry that maps to a lossless queue */
				if (dscp_valid)
					break;
			}
		}

		if (dscp_valid) {
			qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_TRAFFIC_CLASS;
			qp->sp_qp.ah.traffic_class = dscp;
			qp->sp_qp.ah.sl = dscp_pri;
			return 0;
		}
	}
	if (pri && pri < ARRAY_SIZE(rdev->p2cos)) {
		cos = rdev->p2cos[pri];
		for (j = 0; j < rdev->lossless_q_count; j++) {
			if (cos == rdev->lossless_qid[j]) {
				pcp_valid = true;
				break;
			}
		}
		if (pcp_valid) {
			qp->sp_qp.ah.sl = qp_attr->ah_attr.sl;
			qp->sp_qp.ah.traffic_class = 0;
			return 0;
		}
	}
	if (!dscp_valid && !pcp_valid) {
		dev_warn_ratelimited(rdev_to_dev(qp->rdev),
				     "Given DSCP %d and/or SL %d not mapping to lossless queue",
				     dscp, pri);
		dev_warn_ratelimited(rdev_to_dev(qp->rdev),
				     "Changing to default roce traffic class DSCP %d and SL %d",
				     rdev->tc_rec[0].roce_dscp, rdev->tc_rec[0].roce_prio);
	}

default_queue:
	qp->sp_qp.ah.traffic_class = rdev->tc_rec[0].roce_dscp;
	qp->sp_qp.ah.sl = rdev->tc_rec[0].roce_prio;
	return 0;
}

static void bng_re_manage_flush_qp(struct bng_re_qp *qp)
{
	struct bng_re_dev *rdev;
	unsigned long flags;

	if (qp->sumem)
		return;

	rdev = qp->rdev;

	/*
	 * No CQ notification is raised for the outstanding WQEs here:
	 * bng_re_poll_cq() does not yet consume kernel CQEs or the flush
	 * lists, so a ULP woken up now would find nothing to poll.
	 */
	if (qp->sp_qp.state == CMDQ_MODIFY_QP_NEW_STATE_ERR) {
		dev_dbg(rdev_to_dev(rdev),
			"Move QP = %p to flush list\n", qp);
		flags = bng_re_lock_cqs(qp);
		bng_re_add_flush_qp(&qp->sp_qp);
		bng_re_unlock_cqs(qp, flags);
	}

	if (qp->sp_qp.state == CMDQ_MODIFY_QP_NEW_STATE_RESET) {
		dev_dbg(rdev_to_dev(rdev),
			"Move QP = %p out of flush list\n", qp);
		flags = bng_re_lock_cqs(qp);
		bng_re_clean_qp(&qp->sp_qp);
		bng_re_unlock_cqs(qp, flags);
	}
}

static void bng_post_recv_db(struct bng_sp_qp *qp)
{
	struct bng_re_q *rq = &qp->rq;

	if (unlikely(qp->cur_qp_state != CMDQ_MODIFY_QP_NEW_STATE_INIT))
		bng_ring_prod_db(&rq->dbinfo, DBC_DBC_TYPE_RQ);
}

static bool bng_re_is_qp_valid(struct bng_re_res  *res, struct bng_sp_qp *qp)
{
	bool is_valid = false;

	if (qp)
		is_valid = true;

	return is_valid;
}

static int __bng_re_modify_qp(struct ib_qp *ib_qp, struct ib_qp_attr *qp_attr,
		     int qp_attr_mask, struct ib_udata *udata)
{
	struct bng_re_qp *qp = container_of(ib_qp, struct bng_re_qp, ib_qp);
	enum ib_qp_state curr_qp_state, new_qp_state;
	struct bng_re_modify_qp_ex_resp resp = {};
	struct bng_re_modify_qp_ex_req ureq = {};
	struct bng_re_dev *rdev = qp->rdev;
	struct bng_re_dev_attr *dev_attr;
	union ib_gid *gid_ptr = NULL;
	int rc = 0, status;
	bool update_fw = true;
	unsigned long flags;
	u8 prev_state = 0;
	u8 nw_type;

	dev_attr = rdev->dev_attr;

	if (qp_attr_mask & ~IB_QP_ATTR_STANDARD_BITS)
		return -EOPNOTSUPP;

	/* The queues cannot be resized after creation, so reject IB_QP_CAP up front. */
	if (qp_attr_mask & IB_QP_CAP)
		return -EOPNOTSUPP;

	if (!bng_re_init_fw_state_rtr_enabled(rdev->chip_ctx))
		qp->sp_qp.modify_flags = 0;

	qp->sp_qp.udcc_exclude = true;

	if (udata && ib_copy_from_udata(&ureq, udata, min(udata->inlen, sizeof(ureq)))) {
		dev_err(rdev_to_dev(rdev), "qp %#x udata copy failed",
			qp->sp_qp.id);
		return -EINVAL;
	}

	if (qp_attr_mask & IB_QP_STATE) {
		curr_qp_state = bng_re_cmdq_new_state_to_ib(qp->sp_qp.cur_qp_state);
		new_qp_state = qp_attr->qp_state;

		if (bng_re_init_fw_state_rtr_enabled(rdev->chip_ctx)) {
			/* don't update fw; as we want to hold
			 * the parameters until we move to rtr.
			 *
			 * Also- only reset the modify flags if we've at least
			 *  sent the initial create; as we're accumulating flags until then
			 */
			if (qp->sp_qp.rtr_transition_pending && new_qp_state != IB_QPS_RTR)
				update_fw = false;
			else if (test_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT, &qp->sp_qp.flags))
				qp->sp_qp.modify_flags = 0;
		}

		if (!ib_modify_qp_is_ok(curr_qp_state, new_qp_state,
					ib_qp->qp_type, qp_attr_mask)) {
			ibdev_err(&rdev->ibdev,
				  "Invalid attribute mask: %#x specified ",
				  qp_attr_mask);
			ibdev_err(&rdev->ibdev,
				  "for qpn: %#x type: %#x",
				  ib_qp->qp_num, ib_qp->qp_type);
			ibdev_err(&rdev->ibdev,
				  "curr_qp_state=0x%x, new_qp_state=0x%x\n",
				  curr_qp_state, new_qp_state);
			return -EINVAL;
		}

		if (!bng_re_init_fw_state_rtr_enabled(rdev->chip_ctx)) {
			if (curr_qp_state == IB_QPS_RESET && new_qp_state == IB_QPS_RESET) {
				if (!test_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT,
					      &qp->sp_qp.flags)) {
					dev_warn(rdev_to_dev(rdev),
						 "%s -%s:%d,%s:0x%x,%s:0x%x,%s:0x%x,%s:0x%x,%s:0x%x\n",
						 "FirstModify Not Sent: NoStateChange",
						 "is_valid:",
						 bng_re_is_qp_valid(&rdev->bng_res, &qp->sp_qp),
								       "attribute mask:",
								       qp_attr_mask,
								       "qpn:",
								       ib_qp->qp_num,
								       "type:",
								       ib_qp->qp_type,
								       "current_qp_st",
								       curr_qp_state,
								       "new_qp_st",
								       new_qp_state);
					return 0;
				}
			}
		}

		/* MTU settings allowed only during INIT -> RTR */
		if (qp_attr->qp_state == IB_QPS_RTR &&
		    qp->sp_qp.type != CMDQ_CREATE_QP_TYPE_GSI &&
		    qp->sp_qp.type != CMDQ_CREATE_QP_TYPE_UD) {
			rc = bng_re_init_qpmtu(qp, rdev->netdev->mtu, qp_attr_mask, qp_attr);
			if (rc) {
				dev_err(rdev_to_dev(rdev), "qp %#x invalid mtu %d\n",
					qp->sp_qp.id, ib_mtu_enum_to_int(qp_attr->path_mtu));
				return rc;
			}
		}
		/*
		 * if we're moving from init => rtr, then for non user and with posted
		 *   rx buffers and not srq, set eq buffer coount
		 */
		if (bng_re_init_fw_state_rtr_enabled(rdev->chip_ctx)) {
			u32 indx;
			struct bng_re_db_info *info;

			if (!qp->sp_qp.is_user && !qp->sp_qp.srq &&
			    new_qp_state == IB_QPS_RTR && qp->sp_qp.rq.hwq.prod) {
				spin_lock_irqsave(&qp->rq_lock, flags);

				info = &qp->sp_qp.rq.dbinfo;
				indx = (((info->hwq->prod / info->max_slot) & DBC_DBC_INDEX_MASK) |
						((info->flags & BNG_RE_FLAG_EPOCH_PROD_MASK) <<
						BNG_RE_DB_EPOCH_PROD_SHIFT));

				qp->sp_qp.req_buffer_count = indx;
				spin_unlock_irqrestore(&qp->rq_lock, flags);
			}
		}
	} else {
		curr_qp_state = __to_ib_qp_state(qp->sp_qp.cur_qp_state);
		/*
		 * IB_QP_STATE is not in the mask, so qp_attr->qp_state is not
		 * valid and must not be read; there is no state change.
		 */
		new_qp_state = curr_qp_state;

		if (bng_re_init_fw_state_rtr_enabled(rdev->chip_ctx)) {
			/* don't update fw; as we want to hold
			 * the parameters until we move to rtr.
			 * Without IB_QP_STATE this cannot be the RTR transition,
			 * so a pending RTR transition means keep accumulating.
			 * Also- only reset the modify flags if we've at least
			 *  sent the initial create; as we're accumulating flags until then
			 */
			if (qp->sp_qp.rtr_transition_pending)
				update_fw = false;
			else if (test_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT, &qp->sp_qp.flags))
				qp->sp_qp.modify_flags = 0;
		} else {
			/*
			 * Not created in firmware yet means the QP is in RESET. Without
			 * IB_QP_STATE the attributes cannot be applied, so fail the call.
			 */
			if ((!test_bit(BNG_SP_QP_FLAG_MPC_INITIAL_CREATE_SENT, &qp->sp_qp.flags))) {
				dev_warn(rdev_to_dev(rdev),
					 "%s -%s:%d,%s:0x%x,%s:0x%x,%s:0x%x,%s:0x%x,%s:0x%x\n",
					 "FirstModify Not Sent: NoStateChange",
					 "is_valid:",
					 bng_re_is_qp_valid(&rdev->bng_res, &qp->sp_qp),
					 "attribute mask:",
					 qp_attr_mask,
					 "qpn:",
					 ib_qp->qp_num,
					 "type:",
					 ib_qp->qp_type,
					 "current_qp_st",
					 curr_qp_state,
					 "new_qp_st",
					 new_qp_state);
				return -EINVAL;
			}
		}
	}

	if (qp_attr_mask & IB_QP_EN_SQD_ASYNC_NOTIFY) {
		qp->sp_qp.modify_flags |=
				CMDQ_MODIFY_QP_MODIFY_MASK_EN_SQD_ASYNC_NOTIFY;
		qp->sp_qp.en_sqd_async_notify = true;
	}
	if (qp_attr_mask & IB_QP_ACCESS_FLAGS) {
		qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_ACCESS;
		qp->sp_qp.access =
			__qp_access_flags_from_ib(qp->sp_qp.cctx,
						  qp_attr->qp_access_flags);
		/* LOCAL_WRITE access must be set to allow RC receive */
		qp->sp_qp.access |= CMDQ_MODIFY_QP_ACCESS_LOCAL_WRITE;
	}
	if (qp_attr_mask & IB_QP_PKEY_INDEX) {
		qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_PKEY;
		qp->sp_qp.pkey_index = qp_attr->pkey_index;
	}
	if (qp_attr_mask & IB_QP_QKEY) {
		qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_QKEY;
		qp->sp_qp.qkey = qp_attr->qkey;
	}
	if (qp_attr_mask & IB_QP_AV) {
		const struct ib_global_route *grh =
			rdma_ah_read_grh(&qp_attr->ah_attr);
		const struct ib_gid_attr *sgid_attr;
		struct bng_re_gid_ctx *ctx;

		qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_DGID |
				     CMDQ_MODIFY_QP_MODIFY_MASK_FLOW_LABEL |
				     CMDQ_MODIFY_QP_MODIFY_MASK_SGID_INDEX |
				     CMDQ_MODIFY_QP_MODIFY_MASK_HOP_LIMIT |
				     CMDQ_MODIFY_QP_MODIFY_MASK_TRAFFIC_CLASS |
				     CMDQ_MODIFY_QP_MODIFY_MASK_DEST_MAC |
				     CMDQ_MODIFY_QP_MODIFY_MASK_VLAN_ID;
		memcpy(qp->sp_qp.ah.dgid.data, qp_attr->ah_attr.grh.dgid.raw,
		       sizeof(qp->sp_qp.ah.dgid.data));

		qp->sp_qp.ah.flow_label = grh->flow_label;

		sgid_attr = qp_attr->ah_attr.grh.sgid_attr;

		/* Get the HW context of the GID. The reference
		 * of GID table entry is already taken by the caller.
		 */
		ctx = rdma_read_gid_hw_context(sgid_attr);
		qp->sp_qp.ah.sgid_index = ctx->idx;
		qp->sp_qp.ah.host_sgid_index = grh->sgid_index;
		qp->sp_qp.ah.hop_limit = grh->hop_limit;
		qp->sp_qp.ah.traffic_class = grh->traffic_class >> 2;

		status = bng_re_update_ah_dscp_sl(qp, qp_attr);
		if (status) {
			dev_err(rdev_to_dev(rdev), "%s: qp %d: error updating ah_dscp",
				__func__, qp->sp_qp.id);
			return status;
		}

		ether_addr_copy(qp->sp_qp.ah.dmac,
				qp_attr->ah_attr.roce.dmac);

		gid_ptr =  (union ib_gid *)&sgid_attr->gid;

		/* sgid_attr->ndev is RCU protected, so read the source MAC
		 * through the core helper, which takes the RCU read lock.
		 */
		status = rdma_read_gid_l2_fields(sgid_attr, NULL, qp->sp_qp.smac);
		if (status) {
			dev_err(rdev_to_dev(rdev), "%s: qp %d: sgid_attr has no netdev",
				__func__, qp->sp_qp.id);
			return status;
		}

		nw_type = rdma_gid_attr_network_type(sgid_attr);
		switch (nw_type) {
		case RDMA_NETWORK_IPV4:
			qp->sp_qp.nw_type =
					CMDQ_MODIFY_QP_NETWORK_TYPE_ROCEV2_IPV4;
			break;
		case RDMA_NETWORK_IPV6:
			qp->sp_qp.nw_type =
					CMDQ_MODIFY_QP_NETWORK_TYPE_ROCEV2_IPV6;
			break;
		default:
			qp->sp_qp.nw_type =
					CMDQ_MODIFY_QP_NETWORK_TYPE_ROCEV1;
			break;
		}
		memcpy(&qp->qp_info_entry.sgid, gid_ptr, sizeof(qp->qp_info_entry.sgid));
		qp->sp_qp.udcc_exclude = true;
	}

	if (qp_attr_mask & IB_QP_TIMEOUT) {
		qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_TIMEOUT;
		qp->sp_qp.timeout = qp_attr->timeout;
	}
	if (qp_attr_mask & IB_QP_RETRY_CNT) {
		qp->sp_qp.modify_flags |=
				CMDQ_MODIFY_QP_MODIFY_MASK_RETRY_CNT;
		qp->sp_qp.retry_cnt = qp_attr->retry_cnt;
	}
	if (qp_attr_mask & IB_QP_RNR_RETRY) {
		qp->sp_qp.modify_flags |=
				CMDQ_MODIFY_QP_MODIFY_MASK_RNR_RETRY;
		qp->sp_qp.rnr_retry = qp_attr->rnr_retry;
	}
	if (qp_attr_mask & IB_QP_MIN_RNR_TIMER) {
		qp->sp_qp.modify_flags |=
				CMDQ_MODIFY_QP_MODIFY_MASK_MIN_RNR_TIMER;
		qp->sp_qp.min_rnr_timer = qp_attr->min_rnr_timer;
	}
	if (qp_attr_mask & IB_QP_RQ_PSN) {
		qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_RQ_PSN;
		qp->sp_qp.rq.psn = qp_attr->rq_psn;
	}
	if (qp_attr_mask & IB_QP_MAX_QP_RD_ATOMIC) {
		qp->sp_qp.modify_flags |=
				CMDQ_MODIFY_QP_MODIFY_MASK_MAX_RD_ATOMIC;
		/* Cap the max_rd_atomic to device max */
		qp->sp_qp.max_rd_atomic = min_t(u32, qp_attr->max_rd_atomic,
						dev_attr->max_qp_rd_atom);
	}
	if (qp_attr_mask & IB_QP_SQ_PSN) {
		qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_SQ_PSN;
		qp->sp_qp.sq.psn = qp_attr->sq_psn;
	}
	if (qp_attr_mask & IB_QP_MAX_DEST_RD_ATOMIC) {
		if (qp_attr->max_dest_rd_atomic >
		    dev_attr->max_qp_init_rd_atom) {
			ibdev_err(&rdev->ibdev,
				  "max_dest_rd_atomic requested%d is > dev_max%d",
				  qp_attr->max_dest_rd_atomic,
				  dev_attr->max_qp_init_rd_atom);
			return -EINVAL;
		}

		qp->sp_qp.modify_flags |=
				CMDQ_MODIFY_QP_MODIFY_MASK_MAX_DEST_RD_ATOMIC;
		qp->sp_qp.max_dest_rd_atomic = qp_attr->max_dest_rd_atomic;
	}
	if (qp_attr_mask & IB_QP_DEST_QPN) {
		qp->sp_qp.modify_flags |=
				CMDQ_MODIFY_QP_MODIFY_MASK_DEST_QP_ID;
		qp->sp_qp.dest_qpn = qp_attr->dest_qp_num;
	}

	if (udata && (ureq.comp_mask & BNG_RE_MQP_REQ_BUFF_CNT)) {
		/* The firmware field is only 16 bits wide, do not truncate silently */
		if (ureq.req_buffer_count > U16_MAX)
			return -EINVAL;
		qp->sp_qp.req_buffer_count = ureq.req_buffer_count;
	}

	/* Stage the new state only now that every check above has passed. */
	if (qp_attr_mask & IB_QP_STATE) {
		prev_state = qp->sp_qp.state;
		qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_STATE;
		qp->sp_qp.state = __from_ib_qp_state(qp_attr->qp_state);
	}

	if (update_fw) {
		rc = bng_sp_mpc_modify_qp(&rdev->bng_res, &qp->sp_qp);
	} else {
		/* Transition the state ourselves if we're skipping the hw update */
		if (qp_attr_mask & IB_QP_STATE)
			qp->sp_qp.cur_qp_state = __from_ib_qp_state(new_qp_state);
	}

	if (rc) {
		ibdev_err(&rdev->ibdev, "Failed to modify HW QP");
		/* The firmware did not take the new state, so do not keep it. */
		if (qp_attr_mask & IB_QP_STATE)
			qp->sp_qp.state = prev_state;
		return rc;
	}

	if (qp_attr_mask & IB_QP_STATE) {
		/*
		 * When the QP moves to INIT to RTR in the modify_qp
		 * call, firmware has a workaround to update the context
		 * field with CDUDMA read/write. During the QP INIT
		 * state in the post_receive driver needs to ensure
		 * no doorbell is rung to work this properly. And once
		 * QP moves to RTR ring the doorbell if the producer
		 * index is present.
		 */
		if (qp_attr->qp_state == IB_QPS_RTR && !qp->sp_qp.srq) {
			if (qp->sp_qp.rq.hwq.prod) {
				spin_lock_irqsave(&qp->rq_lock, flags);
				bng_post_recv_db(&qp->sp_qp);
				spin_unlock_irqrestore(&qp->rq_lock, flags);
			}
		}

		if (bng_re_init_fw_state_rtr_enabled(rdev->chip_ctx)) {
			/* Turn off rtr pending after we've transitioned to rtr; or,
			 * ; when back to reset.
			 */
			if (qp_attr->qp_state == IB_QPS_RTR)
				qp->sp_qp.rtr_transition_pending = false;
			else if (qp_attr->qp_state == IB_QPS_RESET)
				qp->sp_qp.rtr_transition_pending = true;
		}

		bng_re_manage_flush_qp(qp);
	}

	/* Refresh the cached QP info after the modify has been applied. */
	bng_re_update_qp_info(rdev, qp);

	if (udata) {
		rc = bng_re_copy_to_udata(rdev, &resp,
					  min(udata->outlen, sizeof(resp)),
					  udata);
		if (rc) {
			dev_err(rdev_to_dev(rdev), "%s: qp:%d error copying user data:%d\n",
				__func__, qp->sp_qp.id, rc);
			return rc;
		}
	}

	return rc;
}

int bng_re_modify_qp(struct ib_qp *ib_qp, struct ib_qp_attr *qp_attr,
		     int qp_attr_mask, struct ib_udata *udata)
{
	struct bng_re_qp *qp = to_bng_re(ib_qp, struct bng_re_qp, ib_qp);
	int rc;

	mutex_lock(&qp->state_lock);
	rc = __bng_re_modify_qp(ib_qp, qp_attr, qp_attr_mask, udata);
	mutex_unlock(&qp->state_lock);

	return rc;
}

/**
 * qp_destroy_qp_mpc - destroy a QP w/mpc / rca
 *
 * @res: resource info
 * @qp: qp to destroy
 *
 * Return: 0 for success, anything else; error
 */
static int qp_destroy_qp_mpc(struct bng_re_res *res, struct bng_re_qp *qp)
{
	int rc = 0;

	/* Reset modify flags during QP destroy and set only the required mask */
	qp->sp_qp.modify_flags = 0;
	qp->sp_qp.modify_flags |= CMDQ_MODIFY_QP_MODIFY_MASK_STATE;

	/* Set state to RESET to take QP back to first state */
	qp->sp_qp.state = CMDQ_MODIFY_QP_NEW_STATE_RESET;

	if (test_bit(BNG_SP_QP_FLAG_MPC_ALLOW_QP_DESTROY, &qp->sp_qp.flags)) {
		/* Set the QP Free flag for actual QP destroy */
		set_bit(BNG_SP_QP_FLAG_MPC_QP_FREE, &qp->sp_qp.flags);
		rc = bng_sp_fill_and_send_mpc_qp_modify(res, qp);
	} else {
		dev_warn(&res->pdev->dev,
			 "MPC-skip destroy qp- not yet created to FW. id:%d.State:%d,%d\n",
			 qp->sp_qp.id,
			 qp->sp_qp.cur_qp_state,
			 qp->sp_qp.state);
	}

	/*
	 * Release the XID only after firmware destroyed the QP. On failure the
	 * HW context may still be live, so the XID must not be handed to a new QP.
	 */
	if (!rc && qp->sp_qp.id != 1 && res->qp_xids)
		bng_re_qp_free_xid_and_iqm(res, qp->sp_qp.type, (int)qp->sp_qp.id,
					   &qp->iqm_res, true);

	return rc;
}

int bng_re_destroy_qp(struct ib_qp *ib_qp, struct ib_udata *udata)
{
	struct bng_re_qp *qp = container_of(ib_qp, struct bng_re_qp, ib_qp);
	struct bng_re_dev *rdev = qp->rdev;
	struct bng_sp_qp *fp = &qp->sp_qp;
	struct bng_re_reftbl *tbl;
	unsigned long flags;
	u32 qp_idx;
	int rc;

	rc = qp_destroy_qp_mpc(&rdev->bng_res, qp);
	if (rc) {
		/*
		 * Firmware may still own the QP and DMA to its rings and umems.
		 * Keep every resource and report the failure so the QP can be
		 * destroyed again, instead of freeing memory the HW can touch.
		 */
		ibdev_err(&rdev->ibdev, "Failed to destroy HW QP, rc %d", rc);
		return rc;
	}

	if (rdma_is_kernel_res(&qp->ib_qp.res)) {
		flags = bng_re_lock_cqs(qp);
		bng_re_clean_qp(&qp->sp_qp);
		bng_re_unlock_cqs(qp, flags);
	}

	bng_re_free_qp_res(&rdev->bng_res, &qp->sp_qp);

	mutex_destroy(&qp->state_lock);
	mutex_lock(&rdev->qp_lock);
	list_del(&qp->list);
	if (rdev->gsi_ctx.gsi_qp == qp)
		rdev->gsi_ctx.gsi_qp = NULL;
	mutex_unlock(&rdev->qp_lock);

	tbl = &rdev->bng_res.reftbl.qpref;
	qp_idx = map_qp_id_to_reftbl_indx(fp->id, tbl);
	/*
	 * The XID may already be released by qp_destroy_qp_mpc(), so a new QP
	 * can own this slot by now. Only clear the entry if it is still ours.
	 */
	spin_lock_irqsave(&tbl->lock, flags);
	if (tbl->rec[qp_idx].xid == fp->id && tbl->rec[qp_idx].handle == fp) {
		tbl->rec[qp_idx].xid = BNG_RE_IQM_INVALID_IDX;
		tbl->rec[qp_idx].handle = NULL;
	}
	spin_unlock_irqrestore(&tbl->lock, flags);

	ib_umem_release(qp->rumem);
	ib_umem_release(qp->sumem);

	return 0;
}
