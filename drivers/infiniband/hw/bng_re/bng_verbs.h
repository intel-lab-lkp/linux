/* SPDX-License-Identifier: GPL-2.0 */
// Copyright (c) 2026 Broadcom.

#ifndef __BNG_RE_VERBS_H__
#define __BNG_RE_VERBS_H__

#include <linux/refcount.h>
#include <rdma/ib_verbs.h>

#include "bng_sp.h"
#include "bng_re.h"

#define BNG_RE_COMP_MASK_REQ_UCNTX_SUPPORTED		\
	(BNG_RE_COMP_MASK_REQ_UCNTX_POW2_SUPPORT |	\
	 BNG_RE_COMP_MASK_REQ_UCNTX_RSVD_WQE)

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

#endif /* __BNG_RE_VERBS_H__ */
