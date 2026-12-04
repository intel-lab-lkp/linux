/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2025 Broadcom. */

#ifndef __BNG_XID_H__
#define __BNG_XID_H__

#include <linux/kernel.h>

#include "bng_roce_hsi.h"
#include "xid_allocator.h"

struct bng_re_dev;
struct bng_re_res;

#define ROUND_UP_SIZE_BNG(n, sz) round_up(n, sz)

int bng_re_qp_alloc_xid_and_iqm(struct bng_re_res *res, u8 qp_type,
				int num_xids, u32 max_wqe, int vf_id,
				void *iqm_res, int *xid);
void bng_re_qp_free_xid_and_iqm(struct bng_re_res *res, u8 qp_type, int xid,
				void *iqm_res, bool free_qp_xid);

int bng_re_init_xid_tables(struct bng_re_dev *rdev);
void bng_re_free_xid_tables(struct bng_re_res *res);

#endif /* __BNG_XID_H__ */
