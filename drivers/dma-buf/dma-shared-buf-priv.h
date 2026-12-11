/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Helpers for the DMA-buf core to support legacy importers which use
 * sg_tables. Not for use by exporters or importers.
 */
#ifndef _DMA_SHARED_BUF_PRIV_H
#define _DMA_SHARED_BUF_PRIV_H

#include <linux/dma-shared-buf.h>

struct sg_table;

struct sg_table *dma_shared_buf_sgt(struct dma_shared_buf *shared_buf);
struct dma_shared_buf *dma_shared_buf_from_sgt(struct sg_table *sgt);

#endif /* _DMA_SHARED_BUF_PRIV_H */
