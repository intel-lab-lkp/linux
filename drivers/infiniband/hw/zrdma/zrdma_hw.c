// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * ZTE DingHai Rdma driver
 * Copyright (c) 2022-2026, ZTE Corporation
 */

#include <linux/vmalloc.h>
#include "zrdma_hw.h"
#include "zrdma_ctrl.h"
#include "zrdma_main.h"

static void zxdh_set_hw_rsrc(struct zxdh_pci_f *rf)
{
	/* The layout is walked with a byte pointer, so that every step
	 * matches the size that zxdh_calc_mem_rsrc_size() accounted for.
	 * Both functions use the same order of the resources.
	 */
	u8 *ptr = rf->mem_rsrc;

	rf->allocated_srqs = (unsigned long *)ptr;
	ptr += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_srq);
	rf->allocated_qps = (unsigned long *)ptr;
	ptr += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_qp);
	rf->allocated_cqs = (unsigned long *)ptr;
	ptr += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_cq);
	rf->allocated_mrs = (unsigned long *)ptr;
	ptr += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_mr);
	rf->allocated_pds = (unsigned long *)ptr;
	ptr += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_pd);
	rf->allocated_ahs = (unsigned long *)ptr;
	ptr += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_ah);
	rf->allocated_mcgs = (unsigned long *)ptr;
	ptr += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_mcg);
	rf->allocated_pris = (unsigned long *)ptr;
	ptr += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_pri);
	rf->allocated_8k_idx = (unsigned long *)ptr;
	ptr += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_8k_idx);
	rf->qp_table = (struct zxdh_qp **)ptr;
	ptr += sizeof(struct zxdh_qp *) * rf->max_qp;
	rf->cq_table = (struct zxdh_cq **)ptr;
	ptr += sizeof(struct zxdh_cq *) * rf->max_cq;
	rf->srq_table = (struct zxdh_srq **)ptr;

	spin_lock_init(&rf->rsrc_lock);
	spin_lock_init(&rf->qptable_lock);
	spin_lock_init(&rf->cqtable_lock);
	spin_lock_init(&rf->srqtable_lock);
}

static u32 zxdh_calc_mem_rsrc_size(struct zxdh_pci_f *rf)
{
	u32 rsrc_size;

	rsrc_size = sizeof(unsigned long) * BITS_TO_LONGS(rf->max_srq);
	rsrc_size += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_qp);
	rsrc_size += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_cq);
	rsrc_size += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_mr);
	rsrc_size += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_pd);
	rsrc_size += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_ah);
	rsrc_size += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_mcg);
	rsrc_size += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_pri);
	rsrc_size += sizeof(unsigned long) * BITS_TO_LONGS(rf->max_8k_idx);
	rsrc_size += sizeof(struct zxdh_qp **) * rf->max_qp;
	rsrc_size += sizeof(struct zxdh_cq **) * rf->max_cq;
	rsrc_size += sizeof(struct zxdh_srq **) * rf->max_srq;

	return rsrc_size;
}

static int zxdh_initialize_hw_rsrc(struct zxdh_pci_f *rf)
{
	u32 rsrc_size;
	int ret;

	rf->max_cqe = ZXDH_MAX_CQE;
	rf->max_qp = ZXDH_MAX_QP;
	rf->max_mr = ZXDH_MAX_MR;
	rf->max_cq = ZXDH_MAX_CQ;
	rf->max_srq = ZXDH_MAX_SRQ;
	rf->max_pd = ZXDH_MAX_PD;
	rf->max_ah = ZXDH_MAX_AH;
	rf->max_mcg = ZXDH_MAX_MCG;
	rf->max_pri = ZXDH_MAX_USER_PRIORITY;
	rf->max_8k_idx = ZXDH_MAX_8K_IDX;

	rf->qp_cnt_8k_idxs = vzalloc(rf->max_8k_idx * sizeof(u32));
	if (!rf->qp_cnt_8k_idxs) {
		ret = -ENOMEM;
		goto mem_8k_qp_cnt_vmalloc_fail;
	}

	rsrc_size = zxdh_calc_mem_rsrc_size(rf);
	rf->mem_rsrc = vzalloc(rsrc_size);
	if (!rf->mem_rsrc) {
		ret = -ENOMEM;
		goto mem_rsrc_vmalloc_fail;
	}

	zxdh_set_hw_rsrc(rf);

	/* The first entry of the pools that are already in use is
	 * reserved, so that a resource number of zero is not handed out.
	 * The pools of the completion queues, the shared receive queues,
	 * the user priorities and the 8K indices do not reserve an entry
	 * yet, they are not allocated from yet.
	 */
	set_bit(0, rf->allocated_mrs);
	set_bit(1, rf->allocated_mrs);
	set_bit(0, rf->allocated_pds);
	set_bit(0, rf->allocated_qps);
	set_bit(0, rf->allocated_ahs);
	set_bit(0, rf->allocated_mcgs);

	return 0;

mem_rsrc_vmalloc_fail:
	vfree(rf->qp_cnt_8k_idxs);
	/* Clear the pointer, the dealloc hook releases the very same
	 * allocation again when the probe path unwinds.
	 */
	rf->qp_cnt_8k_idxs = NULL;
mem_8k_qp_cnt_vmalloc_fail:
	return ret;
}

int zxdh_ctrl_init_hw(struct zxdh_pci_f *rf)
{
	return zxdh_initialize_hw_rsrc(rf);
}
