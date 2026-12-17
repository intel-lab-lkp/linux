/* SPDX-License-Identifier: GPL-2.0 OR MIT
 * Google virtual Ethernet (gve) driver
 *
 * Copyright (C) 2026 Google LLC
 */

#ifndef _GVE_MAILBOX_H
#define _GVE_MAILBOX_H

#include <linux/io.h>
#include <linux/kernel.h>

#define GVE_PF_MBX_RESET_TRIGGER	BIT(0)
#define GVE_PF_MBX_RESET_CTRL		0x0840700C
#define GVE_PF_MBX_RESET_STATUS		0x08407008
#define GVE_PF_MBX_RESET_COMPLETE	0x1

#define GVE_MBX_RESET_POLL_US		10000
#define GVE_MBX_RESET_TIMEOUT_US	(10 * USEC_PER_SEC)

#define GVE_PF_MBX_RX_BASE		0x08400000
#define GVE_PF_MBX_RX_LEN_M		GENMASK(12, 0)
#define GVE_PF_MBX_TX_BASE		0x08400014

#define GVE_MBX_Q_ENABLE_M		BIT(31)

/* No. of descriptors in the MBX queue, max the HW supports is 1023 */
#define GVE_MBX_RING_SIZE		64

/* The device can own at most ring_size - 1 RX buffers; the spec requires
 * 16 of them to be kept for async events.
 */
#define GVE_MBX_EVENT_RX_RESERVE	16
#define GVE_MBX_MSG_POOL_SIZE \
	(GVE_MBX_RING_SIZE - 1 - GVE_MBX_EVENT_RX_RESERVE)

/* cmd_cookie = salt (bits 15:6) | msg pool index (bits 5:0) */
#define GVE_MBX_COOKIE_INDEX_BITS	6
#define GVE_MBX_COOKIE_INDEX_M		GENMASK(GVE_MBX_COOKIE_INDEX_BITS - 1, 0)
#define GVE_MBX_COOKIE_SALT_M		GENMASK(15, GVE_MBX_COOKIE_INDEX_BITS)
static_assert(BIT(GVE_MBX_COOKIE_INDEX_BITS) >= GVE_MBX_MSG_POOL_SIZE);

#define GVE_MBX_BUF_SIZE		4096
#define GVE_MBX_CONTROL_PLANE		0x0801

#define GVE_MBX_FLAG_DD_S		0
#define GVE_MBX_FLAG_ERR_S		2
#define GVE_MBX_FLAG_RD_S		10
#define GVE_MBX_FLAG_BUF_S		12

#define GVE_MBX_FLAG_DD			BIT(GVE_MBX_FLAG_DD_S)
#define GVE_MBX_FLAG_ERR		BIT(GVE_MBX_FLAG_ERR_S)
#define GVE_MBX_FLAG_RD			BIT(GVE_MBX_FLAG_RD_S)
#define GVE_MBX_FLAG_BUF		BIT(GVE_MBX_FLAG_BUF_S)

#define GVE_MBX_MSG_TIMEOUT_MSEC	60000

struct gve_mailbox;

struct gve_dma_mem {
	void *va;
	dma_addr_t pa;
	size_t size;
};

/* Registers controlling the PF mailbox queue as laid out in BAR0 */
struct gve_pf_mbx_registers {
	/* Descriptor ring base address must be 256-byte aligned */
	u32 base_addr_low;
	u32 base_addr_high;
	u32 queue_len;
	u32 queue_head;
	u32 queue_tail;
};

static_assert(sizeof(struct gve_pf_mbx_registers) == 20);

enum gve_mbx_status {
	GVE_MBX_STATUS_UNSET				= 0,
	GVE_MBX_STATUS_PASSED				= 1,
	GVE_MBX_STATUS_UNSUPPORTED_ERROR		= 0xFFEF,
	GVE_MBX_STATUS_ABORTED_ERROR			= 0xFFF0,
	GVE_MBX_STATUS_ALREADY_EXISTS_ERROR		= 0xFFF1,
	GVE_MBX_STATUS_CANCELLED_ERROR			= 0xFFF2,
	GVE_MBX_STATUS_DATA_LOSS_ERROR			= 0xFFF3,
	GVE_MBX_STATUS_DEADLINE_EXCEEDED_ERROR		= 0xFFF4,
	GVE_MBX_STATUS_FAILED_PRECONDITION_ERROR	= 0xFFF5,
	GVE_MBX_STATUS_INTERNAL_ERROR			= 0xFFF6,
	GVE_MBX_STATUS_INVALID_ARGUMENT_ERROR		= 0xFFF7,
	GVE_MBX_STATUS_NOT_FOUND_ERROR			= 0xFFF8,
	GVE_MBX_STATUS_OUT_OF_RANGE_ERROR		= 0xFFF9,
	GVE_MBX_STATUS_PERMISSION_DENIED_ERROR		= 0xFFFA,
	GVE_MBX_STATUS_UNAUTHENTICATED_ERROR		= 0xFFFB,
	GVE_MBX_STATUS_RESOURCE_EXHAUSTED_ERROR		= 0xFFFC,
	GVE_MBX_STATUS_UNAVAILABLE_ERROR		= 0xFFFD,
	GVE_MBX_STATUS_UNIMPLEMENTED_ERROR		= 0xFFFE,
	GVE_MBX_STATUS_UNKNOWN_ERROR			= 0xFFFF,
};

struct gve_mbx_queue {
	struct gve_dma_mem desc_ring;
	struct gve_pf_mbx_registers __iomem *reg;
	u16 ring_size;
	u16 next_to_use;
	u16 next_to_clean;
	u16 next_to_post;
};

/* Requests sent to the device that are waiting for a response. Each one
 * holds a slot until it completes or times out. The slot index and salt
 * form the cookie the device echoes back, so responses can arrive in any
 * order. The pool size caps the number of requests in flight. Slots are
 * released only by their owner, so the pool is not reset when the mailbox
 * is restarted: a request outstanding across a device reset times out and
 * frees its own slot.
 */
struct gve_mbx_msg_pool {
	u16 salt;
	DECLARE_BITMAP(map, GVE_MBX_MSG_POOL_SIZE);
	struct gve_mbx_msg *msgs[GVE_MBX_MSG_POOL_SIZE];
};

struct gve_mbx_msg {
	struct completion work;
	void *recv_buf; /* caller's response buffer, may be NULL */
	u32 opcode;
	int status;
	u16 sw_cookie;
	u16 recv_buf_size;
	u16 resp_len;
};

/* MBX queue descriptor format */
struct gve_mbx_desc {
	__le16 flags;			/* DD bit, extra payload etc */
	__le16 destination;
	__le16 buf_len;			/* 0 when no payload, max is 4k */
	union {
		__le16 retval;
		__le16 pfid_vfid;	/* MBX TX: func_id, 0 for PF */
	};
	__le32 cmd_opcode;
	__le16 cmd_retval;		/* MBX RX: message status */
	__le16 reserved1;
	__le32 function_id;
	__le16 reserved2;
	__le16 cmd_cookie;
	__le32 addr_high;
	__le32 addr_low;
};

struct gve_mailbox {
	struct pci_dev *pdev;
	/* Set by probe once the net_device exists and cleared before
	 * it is freed. Asynchronous events and device resets are dropped
	 * while it is NULL.
	 */
	struct gve_priv *priv;
	void __iomem *reg_bar0;
	struct gve_mbx_queue mbx_rx;
	struct gve_mbx_queue mbx_tx;
	struct dma_pool *buf_pool;
	struct gve_dma_mem *rx_bufs;
	struct gve_dma_mem *tx_bufs;
	/* Protects msg_pool and serializes senders on mbx_tx */
	spinlock_t lock;
	struct gve_mbx_msg_pool msg_pool;
	struct workqueue_struct *wq;
	struct delayed_work task;
	/* True between gve_mbx_start() and gve_mbx_stop(), which are
	 * serialized by the caller. The task is enabled only while set.
	 */
	bool started;
};

static_assert(sizeof(struct gve_mbx_desc) == 32);

int gve_mbx_init(struct gve_mailbox *mailbox, struct pci_dev *pdev,
		 void __iomem *reg_bar0);
void gve_mbx_teardown(struct gve_mailbox *mailbox);
int gve_mbx_stop(struct gve_mailbox *mailbox);
int gve_mbx_start(struct gve_mailbox *mailbox);
int gve_mbx_send_msg_wait(struct gve_mailbox *mailbox, u32 opcode,
			  u16 send_buf_size, const void *send_buf,
			  u16 recv_buf_size, void *recv_buf, u16 *resp_len);
#endif /* _GVE_MAILBOX_H */
