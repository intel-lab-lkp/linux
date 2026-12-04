// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Broadcom.

#include <linux/interrupt.h>
#include <linux/types.h>
#include <linux/pci.h>
#include <linux/io.h>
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

	bng_sp_dealloc_pd(&rdev->bng_res, &pd->sp_pd);
	return 0;
}
