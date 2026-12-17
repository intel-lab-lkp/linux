// SPDX-License-Identifier: GPL-2.0 OR MIT
/* Google virtual Ethernet (gve) driver
 *
 * Copyright (C) 2026 Google LLC
 */

#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include "gve.h"
#include "gve_mailbox.h"

static struct gve_mbx_desc *gve_mbx_get_desc(struct gve_mbx_queue *mbx_q,
					     u16 idx)
{
	struct gve_mbx_desc *desc_ring = mbx_q->desc_ring.va;

	return &desc_ring[idx];
}

static void gve_mbx_enable_queue(struct gve_mbx_queue *mbx_q, u32 tail)
{
	iowrite32(tail, &mbx_q->reg->queue_tail);
	iowrite32(0, &mbx_q->reg->queue_head);
	iowrite32(lower_32_bits(mbx_q->desc_ring.pa),
		  &mbx_q->reg->base_addr_low);
	iowrite32(upper_32_bits(mbx_q->desc_ring.pa),
		  &mbx_q->reg->base_addr_high);

	/* Enabling the queue must be the last write */
	iowrite32((mbx_q->ring_size | GVE_MBX_Q_ENABLE_M),
		  &mbx_q->reg->queue_len);
}

static void gve_mbx_prep_rx_desc(struct gve_mailbox *mailbox, u16 idx)
{
	struct gve_mbx_desc *desc = gve_mbx_get_desc(&mailbox->mbx_rx, idx);
	dma_addr_t pa = mailbox->rx_bufs[idx].pa;

	memset(desc, 0, sizeof(*desc));
	desc->flags = cpu_to_le16(GVE_MBX_FLAG_BUF | GVE_MBX_FLAG_RD);
	desc->buf_len = cpu_to_le16(GVE_MBX_BUF_SIZE);
	desc->addr_high = cpu_to_le32(upper_32_bits(pa));
	desc->addr_low = cpu_to_le32(lower_32_bits(pa));
}

static int gve_mbx_alloc_msg_idx(struct gve_mailbox *mailbox, u16 *idx)
{
	struct gve_mbx_msg_pool *mbx_msg_pool = &mailbox->msg_pool;
	unsigned long bit;

	lockdep_assert_held(&mailbox->lock);

	bit = find_first_zero_bit(mbx_msg_pool->map,
				  GVE_MBX_MSG_POOL_SIZE);
	if (bit >= GVE_MBX_MSG_POOL_SIZE)
		return -EBUSY;

	set_bit(bit, mbx_msg_pool->map);
	*idx = bit;
	return 0;
}

static bool gve_mbx_reset_detected(struct gve_mailbox *mailbox)
{
	u32 len = ioread32(&mailbox->mbx_rx.reg->queue_len);

	return len == U32_MAX || !(len & GVE_PF_MBX_RX_LEN_M);
}

static void gve_mbx_clean_send_queue(struct gve_mailbox *mailbox)
{
	struct gve_mbx_queue *mbx_tx = &mailbox->mbx_tx;
	u16 ntc = mbx_tx->next_to_clean;

	/* Only descriptors between next_to_clean and next_to_use are posted */
	while (ntc != mbx_tx->next_to_use) {
		struct gve_mbx_desc *desc = gve_mbx_get_desc(mbx_tx, ntc);

		/* check if desc is marked as done */
		if (!(le16_to_cpu(READ_ONCE(desc->flags)) & GVE_MBX_FLAG_DD))
			break;

		memset(desc, 0, sizeof(*desc));

		ntc++;
		if (ntc == mbx_tx->ring_size)
			ntc = 0;
	}

	mbx_tx->next_to_clean = ntc;
}

static int gve_mbx_send_msg(struct gve_mailbox *mailbox, u32 opcode,
			    u16 msg_size, const void *msg, u16 cookie)
{
	struct gve_mbx_queue *mbx_tx = &mailbox->mbx_tx;
	struct gve_mbx_desc *send_desc;
	struct gve_dma_mem *send_msg;
	struct gve_priv *priv;

	lockdep_assert_held(&mailbox->lock);

	if (gve_mbx_reset_detected(mailbox)) {
		dev_err_ratelimited(&mailbox->pdev->dev,
				    "Mailbox reset detected, cannot send mbx msg\n");
		priv = READ_ONCE(mailbox->priv);
		if (priv && !gve_get_reset_in_progress(priv))
			gve_schedule_reset(priv);
		return -EIO;
	}

	/* reclaim TX mbx descriptors */
	gve_mbx_clean_send_queue(mailbox);

	if (((mbx_tx->next_to_use + 1) % mbx_tx->ring_size) ==
	     mbx_tx->next_to_clean)
		return -EBUSY;

	send_desc = gve_mbx_get_desc(mbx_tx, mbx_tx->next_to_use);
	send_msg = &mailbox->tx_bufs[mbx_tx->next_to_use];

	send_desc->destination = cpu_to_le16(GVE_MBX_CONTROL_PLANE);
	send_desc->pfid_vfid = 0;
	send_desc->buf_len = cpu_to_le16(msg_size);
	send_desc->cmd_opcode = cpu_to_le32(opcode);
	send_desc->cmd_cookie = cpu_to_le16(cookie);
	send_desc->addr_high = cpu_to_le32(upper_32_bits(send_msg->pa));
	send_desc->addr_low = cpu_to_le32(lower_32_bits(send_msg->pa));
	send_desc->flags = cpu_to_le16(GVE_MBX_FLAG_BUF | GVE_MBX_FLAG_RD);

	if (msg_size)
		memcpy(send_msg->va, msg, msg_size);

	mbx_tx->next_to_use++;
	if (mbx_tx->next_to_use == mbx_tx->ring_size)
		mbx_tx->next_to_use = 0;

	dma_wmb();
	iowrite32(mbx_tx->next_to_use, &mailbox->mbx_tx.reg->queue_tail);
	return 0;
}

static int gve_mbx_status_to_errno(int status)
{
	switch (status) {
	case GVE_MBX_STATUS_PASSED:
		return 0;
	case GVE_MBX_STATUS_ABORTED_ERROR:
	case GVE_MBX_STATUS_CANCELLED_ERROR:
	case GVE_MBX_STATUS_FAILED_PRECONDITION_ERROR:
	case GVE_MBX_STATUS_UNAVAILABLE_ERROR:
		return -EAGAIN;
	case GVE_MBX_STATUS_INVALID_ARGUMENT_ERROR:
	case GVE_MBX_STATUS_OUT_OF_RANGE_ERROR:
		return -EINVAL;
	case GVE_MBX_STATUS_ALREADY_EXISTS_ERROR:
		return -EEXIST;
	case GVE_MBX_STATUS_NOT_FOUND_ERROR:
		return -ENOENT;
	case GVE_MBX_STATUS_DEADLINE_EXCEEDED_ERROR:
		return -ETIME;
	case GVE_MBX_STATUS_PERMISSION_DENIED_ERROR:
	case GVE_MBX_STATUS_UNAUTHENTICATED_ERROR:
		return -EACCES;
	case GVE_MBX_STATUS_RESOURCE_EXHAUSTED_ERROR:
		return -ENOMEM;
	case GVE_MBX_STATUS_UNIMPLEMENTED_ERROR:
	case GVE_MBX_STATUS_UNSUPPORTED_ERROR:
		return -EOPNOTSUPP;
	default:
		return -EIO;
	}
}

/**
 * gve_mbx_send_msg_wait - send a mailbox message and wait for the response
 * @mailbox: mailbox to send the message on
 * @opcode: message opcode
 * @send_buf_size: size of @send_buf in bytes
 * @send_buf: message payload, may be NULL if @send_buf_size is 0
 * @recv_buf_size: size of @recv_buf in bytes
 * @recv_buf: buffer for the response payload, may be NULL
 * @resp_len: set to the number of bytes written to @recv_buf on success,
 *	      which may be less than @recv_buf_size. Required if @recv_buf
 *	      is not NULL.
 *
 * If the response is longer than @recv_buf_size, only the first
 * @recv_buf_size bytes are copied.
 *
 * Must not be called while the mailbox is stopped. Callers are serialized
 * against gve_mbx_stop() and gve_mbx_start() by the reset path.
 *
 * Return: 0 on success, negative errno on failure.
 */
int gve_mbx_send_msg_wait(struct gve_mailbox *mailbox, u32 opcode,
			  u16 send_buf_size, const void *send_buf,
			  u16 recv_buf_size, void *recv_buf, u16 *resp_len)
{
	struct gve_mbx_msg_pool *mbx_msg_pool = &mailbox->msg_pool;
	struct gve_mbx_msg mbx_msg = {};
	unsigned long timeout;
	u16 idx;
	int err;

	if (send_buf_size > GVE_MBX_BUF_SIZE || (send_buf_size && !send_buf))
		return -EINVAL;
	if (recv_buf_size > GVE_MBX_BUF_SIZE || (recv_buf && !resp_len))
		return -EINVAL;

	init_completion(&mbx_msg.work);
	mbx_msg.recv_buf = recv_buf;
	mbx_msg.recv_buf_size = recv_buf_size;

	spin_lock(&mailbox->lock);

	err = gve_mbx_alloc_msg_idx(mailbox, &idx);
	if (err)
		goto err_unlock;

	mbx_msg_pool->salt++;
	mbx_msg.sw_cookie =
		FIELD_PREP(GVE_MBX_COOKIE_SALT_M, mbx_msg_pool->salt) |
		FIELD_PREP(GVE_MBX_COOKIE_INDEX_M, idx);

	mbx_msg.opcode = opcode;
	mbx_msg_pool->msgs[idx] = &mbx_msg;

	err = gve_mbx_send_msg(mailbox, opcode, send_buf_size, send_buf,
			       mbx_msg.sw_cookie);
	if (err)
		goto err_unmap_cookie;

	spin_unlock(&mailbox->lock);

	timeout = msecs_to_jiffies(GVE_MBX_MSG_TIMEOUT_MSEC);
	if (!wait_for_completion_timeout(&mbx_msg.work, timeout)) {
		err = -ETIMEDOUT;
		goto err_lock_free_cookie;
	}

	err = gve_mbx_status_to_errno(mbx_msg.status);
	if (!err && recv_buf)
		*resp_len = mbx_msg.resp_len;

err_lock_free_cookie:
	spin_lock(&mailbox->lock);

err_unmap_cookie:
	clear_bit(idx, mbx_msg_pool->map);
	mbx_msg_pool->msgs[idx] = NULL;

err_unlock:
	spin_unlock(&mailbox->lock);
	return err;
}

static void gve_mbx_post_rx_bufs(struct gve_mailbox *mailbox)
{
	struct gve_mbx_queue *mbx_rx = &mailbox->mbx_rx;
	u16 ntc = mbx_rx->next_to_clean;
	u16 ntp = mbx_rx->next_to_post;
	u16 last;

	if (ntc == 0)
		last = mbx_rx->ring_size - 1;
	else
		last = ntc - 1;

	while (ntp != last) {
		gve_mbx_prep_rx_desc(mailbox, ntp);
		if (++ntp == mbx_rx->ring_size)
			ntp = 0;
	}
	mbx_rx->next_to_post = ntp;

	dma_wmb();
	iowrite32(ntp, &mbx_rx->reg->queue_tail);
}

static void gve_mbx_process_err_resp(struct gve_mailbox *mailbox,
				     u16 retval, u32 opcode)
{
	struct gve_priv *priv;

	dev_err_ratelimited(&mailbox->pdev->dev,
			    "Mailbox error 0x%04x for opcode 0x%x\n",
			    retval, opcode);

	/* GVE_MBX_STATUS_UNAVAILABLE_ERROR means that the device is in
	 * an unrecoverable state. Trigger reset, unless one is already
	 * running.
	 */
	priv = READ_ONCE(mailbox->priv);
	if (retval == GVE_MBX_STATUS_UNAVAILABLE_ERROR && priv &&
	    !gve_get_reset_in_progress(priv))
		gve_schedule_reset(priv);
}

static void gve_mbx_process_resp_completion(struct gve_mailbox *mailbox,
					    struct gve_mbx_desc *recv_desc,
					    const struct gve_dma_mem *rx_buf)
{
	struct gve_mbx_msg_pool *mbx_msg_pool = &mailbox->msg_pool;
	u16 cookie, idx, retval, len;
	struct gve_mbx_msg *mbx_msg;
	u32 opcode;

	retval = le16_to_cpu(recv_desc->cmd_retval);
	cookie = le16_to_cpu(recv_desc->cmd_cookie);
	opcode = le32_to_cpu(recv_desc->cmd_opcode);
	len = le16_to_cpu(recv_desc->buf_len);

	idx = FIELD_GET(GVE_MBX_COOKIE_INDEX_M, cookie);
	if (idx >= GVE_MBX_MSG_POOL_SIZE) {
		dev_err_ratelimited(&mailbox->pdev->dev,
				    "Received invalid cookie = 0x%x\n", cookie);
		return;
	}

	spin_lock(&mailbox->lock);
	mbx_msg = mbx_msg_pool->msgs[idx];

	if (mbx_msg && mbx_msg->sw_cookie == cookie &&
	    mbx_msg->opcode == opcode) {
		mbx_msg->status = retval;

		if (retval == GVE_MBX_STATUS_PASSED && mbx_msg->recv_buf) {
			mbx_msg->resp_len = min(len, mbx_msg->recv_buf_size);
			memcpy(mbx_msg->recv_buf, rx_buf->va,
			       mbx_msg->resp_len);
		}

		complete(&mbx_msg->work);
	} else {
		dev_err_ratelimited(&mailbox->pdev->dev,
				    "Stale mailbox response cookie 0x%x opcode 0x%x\n",
				    cookie, opcode);
	}
	spin_unlock(&mailbox->lock);
}

/* Only called from gve_mbx_task(). A work item never runs concurrently
 * with itself, so no locking is needed.
 */
static void gve_mbx_clean_rx_ring(struct gve_mailbox *mailbox)
{
	struct gve_mbx_queue *mbx_rx = &mailbox->mbx_rx;
	u16 ntc = mbx_rx->next_to_clean;
	u16 cleaned = 0;

	/* The slot at next_to_post is not posted to the device, so this
	 * cleans at most ring_size - 1 descriptors.
	 */
	while (ntc != mbx_rx->next_to_post) {
		struct gve_mbx_desc *recv_desc;
		struct gve_dma_mem *rx_buf;
		u32 opcode;
		u16 retval;

		recv_desc = gve_mbx_get_desc(mbx_rx, ntc);

		/* check if desc is marked as done */
		if (!(le16_to_cpu(READ_ONCE(recv_desc->flags)) &
		      GVE_MBX_FLAG_DD))
			break;
		/* Read the descriptor only after seeing DD */
		dma_rmb();

		retval = le16_to_cpu(recv_desc->cmd_retval);
		opcode = le32_to_cpu(recv_desc->cmd_opcode);

		/* check for error status code in response */
		if (retval != GVE_MBX_STATUS_PASSED)
			gve_mbx_process_err_resp(mailbox, retval, opcode);

		rx_buf = &mailbox->rx_bufs[ntc];
		gve_mbx_process_resp_completion(mailbox, recv_desc, rx_buf);

		ntc++;
		if (ntc == mbx_rx->ring_size)
			ntc = 0;
		cleaned++;
	}

	if (!cleaned)
		return;

	mbx_rx->next_to_clean = ntc;
	gve_mbx_post_rx_bufs(mailbox);
}

static void gve_mbx_task(struct work_struct *work)
{
	struct gve_mailbox *mailbox = container_of(work, struct gve_mailbox,
						   task.work);

	gve_mbx_clean_rx_ring(mailbox);

	queue_delayed_work(mailbox->wq, &mailbox->task,
			   msecs_to_jiffies(1));
}

static void gve_mbx_free_bufs(struct gve_mailbox *mailbox,
			      struct gve_dma_mem *bufs, u16 count)
{
	int i;

	if (!bufs)
		return;

	for (i = 0; i < count; i++)
		if (bufs[i].va)
			dma_pool_free(mailbox->buf_pool, bufs[i].va,
				      bufs[i].pa);
	kfree(bufs);
}

static struct gve_dma_mem *gve_mbx_alloc_bufs(struct gve_mailbox *mailbox,
					      u16 count)
{
	struct gve_dma_mem *bufs;
	int i;

	bufs = kcalloc(count, sizeof(*bufs), GFP_KERNEL);
	if (!bufs)
		return NULL;

	for (i = 0; i < count; i++) {
		bufs[i].va = dma_pool_zalloc(mailbox->buf_pool, GFP_KERNEL,
					     &bufs[i].pa);
		if (!bufs[i].va) {
			gve_mbx_free_bufs(mailbox, bufs, count);
			return NULL;
		}
		bufs[i].size = GVE_MBX_BUF_SIZE;
	}

	return bufs;
}

static int gve_mbx_alloc_desc_ring(struct gve_mailbox *mailbox,
				   struct gve_mbx_queue *mbx_q,
				   u32 reg_offset)
{
	struct gve_dma_mem *desc_ring = &mbx_q->desc_ring;
	size_t size;

	mbx_q->ring_size = GVE_MBX_RING_SIZE;
	mbx_q->reg = mailbox->reg_bar0 + reg_offset;

	size = GVE_MBX_RING_SIZE * sizeof(struct gve_mbx_desc);
	desc_ring->va = dma_alloc_coherent(&mailbox->pdev->dev, size,
					   &desc_ring->pa, GFP_KERNEL);
	if (!desc_ring->va)
		return -ENOMEM;

	desc_ring->size = size;
	return 0;
}

static void gve_mbx_free_desc_ring(struct gve_mailbox *mailbox,
				   struct gve_mbx_queue *mbx_q)
{
	struct gve_dma_mem *desc_ring = &mbx_q->desc_ring;

	dma_free_coherent(&mailbox->pdev->dev, desc_ring->size, desc_ring->va,
			  desc_ring->pa);
	desc_ring->size = 0;
	desc_ring->va = NULL;
	desc_ring->pa = 0;
}

static void gve_mbx_free_rings(struct gve_mailbox *mailbox)
{
	gve_mbx_free_bufs(mailbox, mailbox->rx_bufs, mailbox->mbx_rx.ring_size);
	mailbox->rx_bufs = NULL;
	gve_mbx_free_bufs(mailbox, mailbox->tx_bufs, mailbox->mbx_tx.ring_size);
	mailbox->tx_bufs = NULL;
	gve_mbx_free_desc_ring(mailbox, &mailbox->mbx_rx);
	gve_mbx_free_desc_ring(mailbox, &mailbox->mbx_tx);
}

static void gve_mbx_reset_queue(struct gve_mbx_queue *mbx_q)
{
	memset(mbx_q->desc_ring.va, 0, mbx_q->desc_ring.size);
	mbx_q->next_to_use = 0;
	mbx_q->next_to_clean = 0;
	mbx_q->next_to_post = 0;
}

static int gve_mbx_alloc_rings(struct gve_mailbox *mailbox)
{
	int err;

	err = gve_mbx_alloc_desc_ring(mailbox, &mailbox->mbx_tx,
				      GVE_PF_MBX_TX_BASE);
	if (err)
		return err;

	err = gve_mbx_alloc_desc_ring(mailbox, &mailbox->mbx_rx,
				      GVE_PF_MBX_RX_BASE);
	if (err)
		goto free_mbx_tx_desc_ring;

	mailbox->tx_bufs = gve_mbx_alloc_bufs(mailbox,
					      mailbox->mbx_tx.ring_size);
	if (!mailbox->tx_bufs) {
		err = -ENOMEM;
		goto free_mbx_rx_desc_ring;
	}

	mailbox->rx_bufs = gve_mbx_alloc_bufs(mailbox,
					      mailbox->mbx_rx.ring_size);
	if (!mailbox->rx_bufs) {
		err = -ENOMEM;
		goto free_mbx_tx_bufs;
	}

	return 0;

free_mbx_tx_bufs:
	gve_mbx_free_bufs(mailbox, mailbox->tx_bufs, mailbox->mbx_tx.ring_size);
	mailbox->tx_bufs = NULL;
free_mbx_rx_desc_ring:
	gve_mbx_free_desc_ring(mailbox, &mailbox->mbx_rx);
free_mbx_tx_desc_ring:
	gve_mbx_free_desc_ring(mailbox, &mailbox->mbx_tx);
	return err;
}

static bool gve_pf_reset_done(u32 status)
{
	return status != U32_MAX && (status & GVE_PF_MBX_RESET_COMPLETE);
}

/* HW reset of the entire device, which also stops the mailbox queues. */
static int gve_pf_reset(struct pci_dev *pdev, void __iomem *reg_bar0)
{
	void __iomem *status_reg = reg_bar0 + GVE_PF_MBX_RESET_STATUS;
	void __iomem *reset_reg = reg_bar0 + GVE_PF_MBX_RESET_CTRL;
	u32 status;
	int err;

	iowrite32(ioread32(reset_reg) | GVE_PF_MBX_RESET_TRIGGER, reset_reg);

	err = readx_poll_timeout(ioread32, status_reg, status,
				 gve_pf_reset_done(status),
				 GVE_MBX_RESET_POLL_US,
				 GVE_MBX_RESET_TIMEOUT_US);
	if (err)
		dev_warn(&pdev->dev, "Device reset timeout!\n");

	return err;
}

/**
 * gve_mbx_stop - stop the mailbox and reset the device
 * @mailbox: mailbox to stop
 *
 * Stops the mailbox task and resets the device so that it no longer
 * accesses the rings. Safe to call on an already stopped mailbox, in
 * which case only the device reset is repeated.
 *
 * Return: 0, or the error from the device reset.
 */
int gve_mbx_stop(struct gve_mailbox *mailbox)
{
	if (mailbox->started) {
		disable_delayed_work_sync(&mailbox->task);
		mailbox->started = false;
	}
	return gve_pf_reset(mailbox->pdev, mailbox->reg_bar0);
}

/**
 * gve_mbx_start - bring the mailbox up after gve_mbx_stop()
 * @mailbox: mailbox to start
 *
 * Re-initializes the existing rings and enables the queues. Must only
 * be called on a stopped mailbox.
 *
 * Return: 0 on success, -EBUSY if the mailbox is already started.
 */
int gve_mbx_start(struct gve_mailbox *mailbox)
{
	if (WARN_ON(mailbox->started))
		return -EBUSY;

	gve_mbx_reset_queue(&mailbox->mbx_tx);
	gve_mbx_reset_queue(&mailbox->mbx_rx);
	gve_mbx_post_rx_bufs(mailbox);

	gve_mbx_enable_queue(&mailbox->mbx_tx, 0);
	gve_mbx_enable_queue(&mailbox->mbx_rx, mailbox->mbx_rx.ring_size - 1);

	mailbox->started = true;
	enable_delayed_work(&mailbox->task);
	queue_delayed_work(mailbox->wq, &mailbox->task, 0);
	return 0;
}

/**
 * gve_mbx_init - initialize a mailbox in caller-provided zeroed memory
 * @mailbox: zeroed mailbox memory
 * @pdev: PCI device the mailbox belongs to
 * @reg_bar0: mapped register BAR of @pdev
 *
 * Allocates the descriptor rings for the lifetime of the mailbox, resets
 * the device and brings the mailbox up.
 *
 * Return: 0 on success, negative errno on failure.
 */
int gve_mbx_init(struct gve_mailbox *mailbox, struct pci_dev *pdev,
		 void __iomem *reg_bar0)
{
	int err;

	mailbox->pdev = pdev;
	mailbox->reg_bar0 = reg_bar0;
	spin_lock_init(&mailbox->lock);
	INIT_DELAYED_WORK(&mailbox->task, gve_mbx_task);
	/* The task is disabled whenever the mailbox is stopped */
	disable_delayed_work(&mailbox->task);

	mailbox->buf_pool = dma_pool_create("gve_mbx", &pdev->dev,
					    GVE_MBX_BUF_SIZE, GVE_MBX_BUF_SIZE,
					    0);
	if (!mailbox->buf_pool)
		return -ENOMEM;

	mailbox->wq = alloc_ordered_workqueue("gve-mbx-%s", 0,
					      pci_name(pdev));
	if (!mailbox->wq) {
		dev_err(&pdev->dev, "Failed to allocate mailbox workqueue\n");
		err = -ENOMEM;
		goto destroy_buf_pool;
	}

	err = gve_mbx_alloc_rings(mailbox);
	if (err) {
		dev_err(&pdev->dev, "Failed to alloc mailbox queues\n");
		goto destroy_wq;
	}

	/* The device must be reset before the mailbox is started */
	err = gve_pf_reset(pdev, reg_bar0);
	if (err)
		goto free_rings;

	err = gve_mbx_start(mailbox);
	if (err)
		goto free_rings;

	return 0;

free_rings:
	gve_mbx_free_rings(mailbox);
destroy_wq:
	destroy_workqueue(mailbox->wq);
destroy_buf_pool:
	dma_pool_destroy(mailbox->buf_pool);
	return err;
}

/**
 * gve_mbx_teardown - stop the mailbox and free ring memory
 * @mailbox: mailbox to tear down
 *
 * The caller frees the gve_mailbox memory. Must be called once per
 * successful gve_mbx_init().
 */
void gve_mbx_teardown(struct gve_mailbox *mailbox)
{
	int err = gve_mbx_stop(mailbox);

	destroy_workqueue(mailbox->wq);

	/* If reset failed, leak ring memory to avoid DMA use-after-free */
	if (err)
		return;

	gve_mbx_free_rings(mailbox);
	dma_pool_destroy(mailbox->buf_pool);
}
