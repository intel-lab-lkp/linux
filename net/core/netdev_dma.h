/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __NET_CORE_NETDEV_DMA_H
#define __NET_CORE_NETDEV_DMA_H

struct page_pool;

void netdev_dma_attach(struct page_pool *pool);

#endif /* __NET_CORE_NETDEV_DMA_H */
