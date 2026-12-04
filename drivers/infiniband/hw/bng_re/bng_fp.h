/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2026 Broadcom. */

#ifndef __BNG_FP_H__
#define __BNG_FP_H__

struct bng_re_dev;
struct bng_sp_cq;

int bng_fp_alloc_nq_res(struct bng_re_dev *rdev);
void bng_fp_free_nq_res(struct bng_re_dev *rdev);

void bng_fp_req_notify_cq(struct bng_sp_cq *cq, u32 arm_type);
#endif /* __BNG_FP_H__ */
