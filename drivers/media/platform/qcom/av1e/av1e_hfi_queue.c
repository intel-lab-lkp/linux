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
 *   | sync buffer        |  sync_buffer_size
 *   +--------------------+
 *
 * Read/write indexes are byte offsets from the start of each queue.
 */

#include <linux/dma-mapping.h>
#include <linux/slab.h>

#include "av1e_core.h"
#include "av1e_hfi_queue.h"
#include "av1e_vpu_common.h"

static int av1e_hfi_queue_try_read(struct av1e_iface_q_info *q, u32 buf_size, u8 *buf,
				   bool *tx_req_set, u32 *read_len)
{
	struct av1e_hfi_queue_header *qhdr = q->qhdr;
	u32 read_idx, write_idx, pkt_size, new_read_idx, queued, i;
	u8 *size_bytes = (u8 *)&pkt_size;
	u32 q_size = q->q_size;
	u8 *qstart = q->kva;

	*read_len = 0;
	*tx_req_set = false;

	read_idx = READ_ONCE(qhdr->qheader_read_idx);
	write_idx = READ_ONCE(qhdr->qheader_write_idx);

	/* Queue is empty: ask for an interrupt with the next packet, then look again */
	if (read_idx == write_idx) {
		WRITE_ONCE(qhdr->qheader_rx_req, 1);
		/* The FW sees rx_req before the write_idx read, a packet it adds is not missed */
		mb();
		write_idx = READ_ONCE(qhdr->qheader_write_idx);
		if (read_idx == write_idx)
			return -ENODATA;
	}

	if (read_idx >= q_size || write_idx >= q_size)
		return -EINVAL;

	/* Order the payload reads after the write_idx read. */
	rmb();

	/*
	 * The first u32 of a packet is its size. Handle the size word itself
	 * wrapping around the end of the queue; with 4-byte aligned packets it
	 * never wraps.
	 */
	if (read_idx + sizeof(u32) > q_size) {
		for (i = 0; i < sizeof(u32); i++)
			size_bytes[i] = qstart[(read_idx + i) % q_size];
	} else {
		pkt_size = *(u32 *)(qstart + read_idx);
	}

	/* A packet never runs past what the firmware has queued */
	queued = write_idx > read_idx ? write_idx - read_idx : q_size - read_idx + write_idx;
	if (pkt_size < sizeof(u32) || pkt_size > buf_size || pkt_size > queued) {
		/* The bad packet would stay at the head, drop what is queued */
		WRITE_ONCE(qhdr->qheader_read_idx, write_idx);
		return -EBADMSG;
	}

	new_read_idx = read_idx + pkt_size;
	if (new_read_idx < q_size) {
		memcpy(buf, qstart + read_idx, pkt_size);
	} else {
		new_read_idx -= q_size;
		memcpy(buf, qstart + read_idx, pkt_size - new_read_idx);
		memcpy(buf + pkt_size - new_read_idx, qstart, new_read_idx);
	}

	/* Payload reads are done before the slot is released. */
	mb();
	WRITE_ONCE(qhdr->qheader_read_idx, new_read_idx);

	/* clear qheader_rx_req since the queue is not empty */
	if (new_read_idx != READ_ONCE(qhdr->qheader_write_idx))
		WRITE_ONCE(qhdr->qheader_rx_req, 0);

	*tx_req_set = READ_ONCE(qhdr->qheader_tx_req) == 1;
	*read_len = pkt_size;

	return 0;
}

static int av1e_hfi_queue_try_write(struct av1e_iface_q_info *q, const u8 *pkt)
{
	struct av1e_hfi_queue_header *qhdr = q->qhdr;
	u32 pkt_size, read_idx, write_idx, empty_space, new_write_idx;
	u32 q_size = q->q_size;
	u8 *qstart = q->kva;

	pkt_size = *(const u32 *)pkt;
	if (!pkt_size)
		return -EINVAL;

	read_idx = READ_ONCE(qhdr->qheader_read_idx);
	write_idx = qhdr->qheader_write_idx;

	if (read_idx >= q_size || write_idx >= q_size)
		return -EINVAL;

	empty_space = (write_idx >= read_idx) ?
		      (q_size - (write_idx - read_idx)) : (read_idx - write_idx);
	if (empty_space <= pkt_size) {
		/* No room: ask the FW for an interrupt once it reads from the queue */
		WRITE_ONCE(qhdr->qheader_tx_req, 1);
		return -ENOSPC;
	}

	/* There is room, the FW need not interrupt the host when it reads */
	WRITE_ONCE(qhdr->qheader_tx_req, 0);

	new_write_idx = write_idx + pkt_size;
	if (new_write_idx < q_size) {
		memcpy(qstart + write_idx, pkt, pkt_size);
	} else {
		new_write_idx -= q_size;
		memcpy(qstart + write_idx, pkt, pkt_size - new_write_idx);
		memcpy(qstart, pkt + pkt_size - new_write_idx, new_write_idx);
	}

	/* The packet is written before the write index */
	wmb();
	WRITE_ONCE(qhdr->qheader_write_idx, new_write_idx);

	return 0;
}

/* Read one packet, then tell the firmware if it waits for space */
static int av1e_hfi_iface_read(struct av1e_core *core, u32 qidx, void *buf, u32 buf_size,
			       u32 *read_len)
{
	bool tx_req_set;
	int ret;

	ret = av1e_hfi_queue_try_read(&core->hfi.queue[qidx], buf_size, buf, &tx_req_set,
				      read_len);
	if (!ret && tx_req_set)
		av1e_vpu_host_int_req(core);

	return ret;
}

int av1e_hfi_msgq_read(struct av1e_core *core, void *buf, u32 buf_size, u32 *read_len)
{
	return av1e_hfi_iface_read(core, AV1E_IFACEQ_MSGQ, buf, buf_size, read_len);
}

int av1e_hfi_dbgq_read(struct av1e_core *core, void *buf, u32 buf_size, u32 *read_len)
{
	return av1e_hfi_iface_read(core, AV1E_IFACEQ_DBGQ, buf, buf_size, read_len);
}

/* Free bytes in the CmdQ, as av1e_hfi_queue_try_write() counts them */
u32 av1e_hfi_cmdq_space(struct av1e_core *core)
{
	struct av1e_iface_q_info *q = &core->hfi.queue[AV1E_IFACEQ_CMDQ];
	u32 read_idx = READ_ONCE(q->qhdr->qheader_read_idx);
	u32 write_idx = q->qhdr->qheader_write_idx;

	lockdep_assert_held(&core->lock);

	if (read_idx >= q->q_size || write_idx >= q->q_size)
		return 0;

	return write_idx >= read_idx ? q->q_size - (write_idx - read_idx) : read_idx - write_idx;
}

/*
 * This does not ring the doorbell; callers raise HOST_INT_REQ once after
 * queueing all packets of a command (e.g. av1e_hfi_send_sys_init()).
 */
int av1e_hfi_cmdq_write(struct av1e_core *core, const void *pkt)
{
	lockdep_assert_held(&core->lock);

	return av1e_hfi_queue_try_write(&core->hfi.queue[AV1E_IFACEQ_CMDQ], pkt);
}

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
	qinfo->sync_buffer_size = AV1E_HFI_SYNC_BUFFER_SIZE;

	hfi->alloc_size = qinfo->sfr_offset + qinfo->sfr_buffer_size + qinfo->sync_buffer_size;

	/*
	 * The firmware is given the queue table and SFR addresses through
	 * INIT_QTABLE_BASE/INIT_SFR_BASE, so any 32 bit IOVA works.
	 */
	hfi->alloc_kva = dma_alloc_attrs(core->dev, hfi->alloc_size, &hfi->alloc_daddr,
					 GFP_KERNEL, DMA_ATTR_WRITE_COMBINE);
	if (!hfi->alloc_kva)
		return -ENOMEM;

	hfi->cmd_scratch = kzalloc(AV1E_HFI_SCRATCH_SIZE, GFP_KERNEL);
	hfi->msg_scratch = kzalloc(AV1E_HFI_SCRATCH_SIZE, GFP_KERNEL);
	hfi->dbg_scratch = kzalloc(AV1E_HFI_SCRATCH_SIZE, GFP_KERNEL);
	if (!hfi->cmd_scratch || !hfi->msg_scratch || !hfi->dbg_scratch) {
		av1e_hfi_queues_deallocate(core);
		return -ENOMEM;
	}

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

	hfi->sync_buffer.engine_addr = hfi->sfr_buffer.engine_addr + hfi->sfr_buffer.buffer_size;
	hfi->sync_buffer.buffer_size = qinfo->sync_buffer_size;
	hfi->sync_buffer.kva = hfi->sfr_buffer.kva + hfi->sfr_buffer.buffer_size;

	hfi->curr_header_id = 0;
	hfi->curr_packet_id = 0;

	/* Queue headers must be visible before the address is given to the VPU */
	wmb();
}

void av1e_hfi_queues_deallocate(struct av1e_core *core)
{
	struct av1e_hfi_data *hfi = &core->hfi;

	kfree(hfi->cmd_scratch);
	kfree(hfi->msg_scratch);
	kfree(hfi->dbg_scratch);
	hfi->cmd_scratch = NULL;
	hfi->msg_scratch = NULL;
	hfi->dbg_scratch = NULL;

	if (hfi->alloc_kva)
		dma_free_attrs(core->dev, hfi->alloc_size, hfi->alloc_kva,
			       hfi->alloc_daddr, DMA_ATTR_WRITE_COMBINE);
	hfi->alloc_kva = NULL;
}
