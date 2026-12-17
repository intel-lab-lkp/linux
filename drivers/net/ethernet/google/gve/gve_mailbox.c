// SPDX-License-Identifier: GPL-2.0 OR MIT
/* Google virtual Ethernet (gve) driver
 *
 * Copyright (C) 2026 Google LLC
 */

#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include "gve.h"
#include "gve_mailbox.h"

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

	return 0;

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
 * Resets the device so that it no longer accesses the rings. Safe to call
 * on an already stopped mailbox.
 *
 * Return: 0, or the error from the device reset.
 */
int gve_mbx_stop(struct gve_mailbox *mailbox)
{
	return gve_pf_reset(mailbox->pdev, mailbox->reg_bar0);
}

/**
 * gve_mbx_start - bring the mailbox up after gve_mbx_stop()
 * @mailbox: mailbox to start
 *
 * Re-initializes the existing rings and enables the queues. Must only
 * be called on a stopped mailbox.
 *
 * Return: 0.
 */
int gve_mbx_start(struct gve_mailbox *mailbox)
{
	gve_mbx_reset_queue(&mailbox->mbx_tx);
	gve_mbx_reset_queue(&mailbox->mbx_rx);

	gve_mbx_enable_queue(&mailbox->mbx_tx, 0);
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

	err = gve_mbx_alloc_rings(mailbox);
	if (err) {
		dev_err(&pdev->dev, "Failed to alloc mailbox queues\n");
		return err;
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
	if (WARN_ON(gve_mbx_stop(mailbox)))
		return;

	gve_mbx_free_rings(mailbox);
}
