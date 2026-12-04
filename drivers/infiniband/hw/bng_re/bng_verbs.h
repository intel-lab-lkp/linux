/* SPDX-License-Identifier: GPL-2.0 */
// Copyright (c) 2026 Broadcom.

#ifndef __BNG_RE_VERBS_H__
#define __BNG_RE_VERBS_H__

#include <linux/refcount.h>
#include <rdma/ib_verbs.h>
#include <rdma/ib_addr.h>
#include <rdma/bng_re-abi.h>

#include "bng_sp.h"
#include "bng_re.h"

#define BNG_RE_COMP_MASK_REQ_UCNTX_SUPPORTED		\
	(BNG_RE_COMP_MASK_REQ_UCNTX_POW2_SUPPORT |	\
	 BNG_RE_COMP_MASK_REQ_UCNTX_RSVD_WQE)

#define BNG_RE_RESERVED_QP_WRS	128
#define BNG_RE_XID_AVOID_REUSE		false
#define BNG_RE_MIN_KERNEL_QP_TX_DEPTH	4096
#define BNG_RE_MAX_P2COS		IEEE_8021QAZ_MAX_TCS

/* GSI QP mode enum */
enum bng_re_gsi_mode {
	BNG_RE_GSI_MODE_INVALID = 0,
	BNG_RE_GSI_MODE_ALL = 1,
	BNG_RE_GSI_MODE_ROCE_V1,
	BNG_RE_GSI_MODE_ROCE_V2_IPV4,
	BNG_RE_GSI_MODE_ROCE_V2_IPV6,
	BNG_RE_GSI_MODE_UD
};

struct bng_re_ucontext {
	struct ib_ucontext      ib_uctx;
	struct bng_re_dev	*rdev;
	struct bng_re_dpi	dpi;
	struct rdma_user_mmap_entry *uc_db_mmap;
	u64			cmask;
};

struct bng_re_user_mmap_entry {
	struct rdma_user_mmap_entry rdma_entry;
	u64 cpu_addr;
	u8 mmap_flag;
};

struct bng_re_pd {
	struct ib_pd		ib_pd;
	struct bng_re_dev	*rdev;
	struct bng_sp_pd	sp_pd;
};

struct bng_re_mr {
	struct bng_re_dev	*rdev;
	struct ib_mr		ib_mr;
	struct ib_umem		*ib_umem;
	struct bng_re_mrw	sp_mr;
	u32			npages;
	u64			*pages;
	struct bng_re_frpl	sp_frpl;
};

struct bng_re_cq {
	struct ib_cq		ib_cq;
	struct bng_re_dev	*rdev;
	/* Protects sp_cq.dbinfo/toggle and the sp_cq.hwq switch */
	spinlock_t		cq_lock;
	struct bng_sp_cq	sp_cq;
	struct ib_umem		*umem;
	struct ib_umem		*resize_umem;
	int			resize_cqe;
	/* RESIZE_CQ timed out: the resize stays pending until destroy */
	bool			resize_timedout;
	/* Protects umem and the resize_* fields between resize and poll_cq */
	struct mutex		resize_lock;
};

struct bng_re_srq {
	struct ib_srq		ib_srq;
	struct bng_re_dev	*rdev;
	u32			max_wr;
	struct bng_sp_srq	sp_srq;
	struct ib_umem		*umem;
	spinlock_t		lock;		/* protect srq */
};

/* AH destroy deferred out of atomic context */
struct bng_destroy_ah {
	struct work_struct	work;
	struct bng_re_dev	*rdev;
	struct bng_sp_ah	sp_ah;
};

struct bng_re_ah {
	struct ib_ah		ib_ah;
	struct bng_re_dev	*rdev;
	struct bng_sp_ah	sp_ah;
};

union ip_addr {
	u32 ipv4_addr;
	u8  ipv6_addr[16];
};

struct bng_re_iqm_res {
	u32 irrq_addr;
	u32 irrq_size;
	u32 orrq_addr;
	u32 orrq_size;
	u32 msn_addr;
	u32 msn_size;
};

struct bng_re_qp_info_entry {
	union ib_gid		sgid;
	union ib_gid		dgid;
	union ip_addr		s_ip;
	union ip_addr		d_ip;
	u16			s_port;
#define BNG_RE_QP_DEST_PORT	4791
	u16			d_port;
	u32			rate_limit;
};

struct bng_re_qp {
	struct ib_qp		ib_qp;
	struct list_head	list;
	struct bng_re_dev	*rdev;
	spinlock_t		sq_lock;	/* SQ queue lock */
	spinlock_t		rq_lock;	/* RQ queue lock */
	struct mutex		state_lock;	/* serialize modify and query of sp_qp */
	struct bng_sp_qp	sp_qp;
	struct bng_re_iqm_res	iqm_res;
	struct ib_umem		*sumem;
	struct ib_umem		*rumem;
	u32			send_psn;
	struct bng_re_cq	*scq;
	struct bng_re_cq	*rcq;
	struct dentry		*dentry;
	struct bng_re_qp_info_entry qp_info_entry;
};

static inline struct bng_re_ah *to_bng_re_ah(struct ib_ah *ibah)
{
	return container_of(ibah, struct bng_re_ah, ib_ah);
}

static inline u32 bng_re_init_depth(u32 ent, struct bng_re_ucontext *uctx)
{
	/* @ent must be non-zero: roundup_pow_of_two(0) is undefined */
	return uctx ? (uctx->cmask & BNG_RE_UCNTX_CMASK_POW2_DISABLED) ?
				   ent : roundup_pow_of_two(ent) : ent;
}

static inline u16 bng_re_get_rwqe_size(int nsge)
{
	/* RQ WQE header + SGEs */
	return 16 + (nsge * 16); /* header=16, each sge=16 bytes */
}

static inline u16 __get_swqe_size(int nsge)
{
	u16 wqe_size;

	wqe_size = sizeof(struct sq_atomic_hdr) + nsge * sizeof(struct sq_sge);
	return wqe_size;
}

static inline u32 bng_re_get_diff(struct bng_re_ucontext *uctx,
				  struct bng_re_chip_ctx *cctx)
{
	if (!uctx)
		return 0;
	else if (uctx->cmask & BNG_RE_UCNTX_CMASK_RSVD_WQE_DISABLED)
		return 0;

	/* old lib */
	return BNG_RE_RESERVED_QP_WRS;
}

static inline enum ib_qp_state __to_ib_qp_state(u8 state)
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

static inline enum ib_mtu __to_ib_mtu(u32 mtu)
{
	switch (mtu) {
	case CMDQ_MODIFY_QP_PATH_MTU_MTU_256:
		return IB_MTU_256;
	case CMDQ_MODIFY_QP_PATH_MTU_MTU_512:
		return IB_MTU_512;
	case CMDQ_MODIFY_QP_PATH_MTU_MTU_1024:
		return IB_MTU_1024;
	case CMDQ_MODIFY_QP_PATH_MTU_MTU_2048:
		return IB_MTU_2048;
	case CMDQ_MODIFY_QP_PATH_MTU_MTU_4096:
		return IB_MTU_4096;
	default:
		return IB_MTU_1024;
	}
}

static inline u8 __to_ib_port_num(u16 port_id)
{
	/* Typically Broadcom driver has a 1-based port number mapped to port_id 0 */
	return (u8)(port_id + 1);
}

static inline u32 __from_ib_mtu(enum ib_mtu mtu)
{
	switch (mtu) {
	case IB_MTU_256:
		return CMDQ_MODIFY_QP_PATH_MTU_MTU_256;
	case IB_MTU_512:
		return CMDQ_MODIFY_QP_PATH_MTU_MTU_512;
	case IB_MTU_1024:
		return CMDQ_MODIFY_QP_PATH_MTU_MTU_1024;
	case IB_MTU_2048:
		return CMDQ_MODIFY_QP_PATH_MTU_MTU_2048;
	case IB_MTU_4096:
		return CMDQ_MODIFY_QP_PATH_MTU_MTU_4096;
	default:
		return CMDQ_MODIFY_QP_PATH_MTU_MTU_2048;
	}
}

static inline enum ib_qp_type  __from_hw_to_ib_qp_type(u8 type)
{
	switch (type) {
	case CMDQ_CREATE_QP1_TYPE_GSI:
	case CMDQ_CREATE_QP_TYPE_GSI:
		return IB_QPT_GSI;
	case CMDQ_CREATE_QP_TYPE_RC:
		return IB_QPT_RC;
	case CMDQ_CREATE_QP_TYPE_UD:
		return IB_QPT_UD;
	case CMDQ_CREATE_QP_TYPE_RAW_ETHERTYPE:
		return IB_QPT_RAW_ETHERTYPE;
	default:
		return IB_QPT_MAX;
	}
}

/* Extract IPv4 from last 4 bytes of IPv4-mapped GID (bytes 12-15, host order). */
static inline u32 ipv4_from_gid(u8 *gid)
{
#ifdef CONFIG_CPU_BIG_ENDIAN
	return (u32)(gid[12] << 24 | gid[13] << 16 | gid[14] << 8 | gid[15]);
#else
	return (u32)(gid[15] << 24 | gid[14] << 16 | gid[13] << 8 | gid[12]);
#endif
}

static inline int bng_re_init_qpmtu(struct bng_re_qp *qp, int mtu,
				    int mask, struct ib_qp_attr *qp_attr)
{
	int qpmtu, qpmtu_int;
	int ifmtu, ifmtu_int;

	ifmtu = iboe_get_mtu(mtu);
	ifmtu_int = ib_mtu_enum_to_int(ifmtu);
	qpmtu = ifmtu;
	qpmtu_int = ifmtu_int;
	if (mask & IB_QP_PATH_MTU) {
		qpmtu = qp_attr->path_mtu;
		qpmtu_int = ib_mtu_enum_to_int(qpmtu);
		if (qpmtu_int > ifmtu_int)
			return -EINVAL;
	}
	qp->sp_qp.path_mtu = __from_ib_mtu(qpmtu);
	qp->sp_qp.mtu = qpmtu_int;
	qp->sp_qp.modify_flags |=
		CMDQ_MODIFY_QP_MODIFY_MASK_PATH_MTU;

	return 0;
}

#define to_bng_re(ptr, type, member)	\
	container_of(ptr, type, member)

int bng_re_query_device(struct ib_device *ibdev, struct ib_device_attr *ib_attr,
			struct ib_udata *udata);
int bng_re_modify_device(struct ib_device *ibdev, int device_modify_mask,
			 struct ib_device_modify *device_modify);
void bng_re_query_fw_str(struct ib_device *ibdev, char *str);
int bng_re_query_port(struct ib_device *ibdev, u32 port_num,
		      struct ib_port_attr *port_attr);
int bng_re_get_port_immutable(struct ib_device *ibdev, u32 port_num,
			      struct ib_port_immutable *immutable);
int bng_re_query_pkey(struct ib_device *ibdev, u32 port_num, u16 index, u16 *pkey);
enum rdma_link_layer bng_re_get_link_layer(struct ib_device *ibdev, u32 port_num);

int bng_re_alloc_ucontext(struct ib_ucontext *ctx, struct ib_udata *udata);
void bng_re_dealloc_ucontext(struct ib_ucontext *context);
void bng_re_disassociate_ucontext(struct ib_ucontext *context);
int bng_re_mmap(struct ib_ucontext *context, struct vm_area_struct *vma);
void bng_re_mmap_free(struct rdma_user_mmap_entry *rdma_entry);
int bng_re_add_gid(const struct ib_gid_attr *attr, void **context);
int bng_re_del_gid(const struct ib_gid_attr *attr, void **context);
int bng_re_alloc_pd(struct ib_pd *ib_pd, struct ib_udata *udata);
int bng_re_dealloc_pd(struct ib_pd *ib_pd, struct ib_udata *udata);

struct ib_mr *bng_re_alloc_mr(struct ib_pd *ib_pd, enum ib_mr_type type,
			      u32 max_num_sg);
int bng_re_map_mr_sg(struct ib_mr *ib_mr, struct scatterlist *sg, int sg_nents,
		     unsigned int *sg_offset);
int bng_re_dereg_mr(struct ib_mr *ib_mr, struct ib_udata *udata);
struct ib_mr *bng_re_get_dma_mr(struct ib_pd *ib_pd, int mr_access_flags);
struct ib_mr *bng_re_reg_user_mr(struct ib_pd *ib_pd, u64 start, u64 length,
				 u64 virt_addr, int mr_access_flags,
				 struct ib_dmah *dmah,
				 struct ib_udata *udata);
struct ib_mr *bng_re_reg_user_mr_dmabuf(struct ib_pd *ib_pd, u64 start,
					u64 length, u64 virt_addr,
					int fd, int mr_access_flags,
					struct ib_dmah *dmah,
					struct uverbs_attr_bundle *attrs);
int bng_re_create_cq(struct ib_cq *ibcq, const struct ib_cq_init_attr *attr,
		     struct uverbs_attr_bundle *attrs);
int bng_re_create_user_cq(struct ib_cq *ibcq, const struct ib_cq_init_attr *attr,
			  struct uverbs_attr_bundle *attrs);
int bng_re_resize_cq(struct ib_cq *ibcq, unsigned int cqe, struct ib_udata *udata);
int bng_re_req_notify_cq(struct ib_cq *ib_cq,
			 enum ib_cq_notify_flags ib_cqn_flags);
int bng_re_pre_destroy_cq(struct ib_cq *cq);
int bng_re_destroy_cq(struct ib_cq *cq, struct ib_udata *udata);
int bng_re_poll_cq(struct ib_cq *ib_cq, int num_entries, struct ib_wc *wc);

int bng_re_create_srq(struct ib_srq *ib_srq,
		      struct ib_srq_init_attr *srq_init_attr,
		      struct ib_udata *udata);
int bng_re_modify_srq(struct ib_srq *ib_srq, struct ib_srq_attr *srq_attr,
		      enum ib_srq_attr_mask srq_attr_mask,
		      struct ib_udata *udata);
int bng_re_query_srq(struct ib_srq *ib_srq, struct ib_srq_attr *srq_attr);
int bng_re_destroy_srq(struct ib_srq *ib_srq, struct ib_udata *udata);
int bng_re_create_ah(struct ib_ah *ib_ah, struct rdma_ah_init_attr *init_attr,
		     struct ib_udata *udata);
int bng_re_destroy_ah(struct ib_ah *ib_ah, u32 flags);
int bng_re_query_ah(struct ib_ah *ib_ah, struct rdma_ah_attr *ah_attr);
void bng_re_posted_destroy_ah(struct work_struct *work);
int bng_re_query_qp(struct ib_qp *qp, struct ib_qp_attr *qp_attr,
		    int qp_attr_mask, struct ib_qp_init_attr *qp_init_attr);
int bng_re_create_qp(struct ib_qp *ib_qp, struct ib_qp_init_attr *qp_init_attr,
		     struct ib_udata *udata);
int bng_re_modify_qp(struct ib_qp *ib_qp, struct ib_qp_attr *qp_attr,
		     int qp_attr_mask, struct ib_udata *udata);
int bng_re_destroy_qp(struct ib_qp *ib_qp, struct ib_udata *udata);

#endif /* __BNG_RE_VERBS_H__ */
