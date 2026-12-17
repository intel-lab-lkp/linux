// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * HFI queue transport: CmdQ (host to FW), MsgQ and DbgQ (FW to host).
 *
 * Memory layout (single DMA allocation):
 *
 *   +--------------------+ alloc_daddr
 *   | queue table header |
 *   | 3 x queue header   |  qtable_size = AV1E_IFACEQ_TABLE_SIZE
 *   +--------------------+
 *   | CmdQ               |  max_pkt_size_per_cmd * max_dma_queue_entries
 *   | MsgQ               |
 *   | DbgQ               |
 *   +--------------------+ alloc_daddr + sfr_offset
 *   | SFR                |  sfr_buffer_size
 *   +--------------------+
 *
 * Read/write indexes are byte offsets from the start of each queue.
 */

#include <linux/dma-mapping.h>

#include "av1e_core.h"
#include "av1e_hfi_queue.h"

#define AV1E_SFR_BUFFER_SIZE			0x1000

/*
 * The queue depth is set by the host: the firmware reads the size of each
 * queue from its queue header. 8 entries of the largest packet take 128 KiB
 * per queue.
 */
#define AV1E_MAX_DMA_QUEUE_ENTRIES		8

int av1e_hfi_queues_allocate(struct av1e_core *core)
{
	struct av1e_hfi_queue_info *qinfo = &core->hfi.queue_info;
	struct av1e_hfi_data *hfi = &core->hfi;

	qinfo->num_queues = AV1E_IFACEQ_NUMQ;
	qinfo->max_pkt_size_per_cmd = AV1E_HFI_MAX_PKT_SIZE_PER_CMD;
	qinfo->max_dma_queue_entries = AV1E_MAX_DMA_QUEUE_ENTRIES;
	qinfo->sfr_buffer_size = AV1E_SFR_BUFFER_SIZE;
	qinfo->qtable_size = AV1E_IFACEQ_TABLE_SIZE;
	qinfo->sfr_offset = qinfo->qtable_size +
			    qinfo->max_pkt_size_per_cmd * qinfo->max_dma_queue_entries *
			    qinfo->num_queues;

	hfi->alloc_size = qinfo->sfr_offset + qinfo->sfr_buffer_size;

	/*
	 * The firmware is given the queue table and SFR addresses through
	 * INIT_QTABLE_BASE/INIT_SFR_BASE, so any 32 bit IOVA works.
	 */
	hfi->alloc_kva = dma_alloc_attrs(core->dev, hfi->alloc_size, &hfi->alloc_daddr,
					 GFP_KERNEL, DMA_ATTR_WRITE_COMBINE);
	if (!hfi->alloc_kva)
		return -ENOMEM;

	return 0;
}

void av1e_hfi_queues_init(struct av1e_core *core)
{
	struct av1e_hfi_queue_info *qinfo = &core->hfi.queue_info;
	struct av1e_hfi_data *hfi = &core->hfi;
	struct av1e_hfi_queue_table_header *qtbl_hdr;
	struct av1e_iface_q_info *q;
	u32 q_size, offset, i;

	q_size = qinfo->max_pkt_size_per_cmd * qinfo->max_dma_queue_entries;

	/* Version 0, empty queues, CmdQ type HOST_TO_ENGINE: only the rest is set below */
	memset(hfi->alloc_kva, 0, hfi->alloc_size);

	qtbl_hdr = hfi->alloc_kva;
	qtbl_hdr->qtable_size = qinfo->qtable_size;
	qtbl_hdr->qtable_num_queues = qinfo->num_queues;

	for (i = 0; i < qinfo->num_queues; i++) {
		q = &hfi->queue[i];
		offset = qinfo->qtable_size + i * q_size;

		q->engine_addr = hfi->alloc_daddr + offset;
		q->kva = hfi->alloc_kva + offset;
		q->qhdr = hfi->alloc_kva + sizeof(*qtbl_hdr) + i * sizeof(*q->qhdr);
		q->q_size = q_size;

		q->qhdr->qheader_size = sizeof(*q->qhdr);
		q->qhdr->qheader_qstart_addr = q->engine_addr;
		q->qhdr->qheader_q_size = q_size;
		q->qhdr->qheader_rx_req = 1;
	}

	hfi->queue[AV1E_IFACEQ_MSGQ].qhdr->qheader_q_type = AV1E_IFACEQ_ENGINE_TO_HOST;
	hfi->queue[AV1E_IFACEQ_DBGQ].qhdr->qheader_q_type = AV1E_IFACEQ_ENGINE_TO_HOST;

	/* The first u32 of the SFR is the buffer size */
	hfi->sfr_buffer.engine_addr = hfi->alloc_daddr + qinfo->sfr_offset;
	hfi->sfr_buffer.buffer_size = qinfo->sfr_buffer_size;
	hfi->sfr_buffer.kva = hfi->alloc_kva + qinfo->sfr_offset;
	*(u32 *)hfi->sfr_buffer.kva = qinfo->sfr_buffer_size;

	/* Queue headers must be visible before the address is given to the VPU */
	wmb();
}

void av1e_hfi_queues_deallocate(struct av1e_core *core)
{
	struct av1e_hfi_data *hfi = &core->hfi;

	if (hfi->alloc_kva)
		dma_free_attrs(core->dev, hfi->alloc_size, hfi->alloc_kva,
			       hfi->alloc_daddr, DMA_ATTR_WRITE_COMBINE);
	hfi->alloc_kva = NULL;
}
