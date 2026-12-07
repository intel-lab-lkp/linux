/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2025 Google LLC
 */

#ifndef _GOOG_MBA_PRIV_H_
#define _GOOG_MBA_PRIV_H_

#include <linux/mailbox_controller.h>
#include <linux/mutex.h>
#include <linux/spinlock_types.h>
#include <linux/types.h>

struct device;
struct device_node;
struct goog_mba_info;

#define GOOG_MBA_MAX_MSG_WORDS		256

/**
 * struct goog_mbox_info - Per-mailbox state for a single mailbox in an MBA
 */
struct goog_mbox_info {
	/** @mbox: Mailbox controller structure. */
	struct mbox_controller mbox;

	/** @np: Device tree node. */
	struct device_node *np;

	/** @mba: Pointer to the mailbox array containing this mailbox. */
	struct goog_mba_info *mba;

	/** @iomem: IO memory associated with this mailbox. */
	void __iomem *iomem;

	/** @irq: Linux IRQ associated with this mailbox. */
	int irq;

	/** @irq_config: Value written to CLIENT_IRQ_CONFIG on startup. */
	u32 irq_config;

	/** @irq_status_mask: CLIENT_IRQ_STATUS bits handled by this mailbox. */
	u32 irq_status_mask;

	/** @startup_lock: Protects active_chans during startup/shutdown. */
	struct mutex startup_lock;

	/** @active_chans: Number of channels currently started up. */
	unsigned int active_chans;

	/** @lock: Protects TX submission, active_chan_mask, and queue state. */
	spinlock_t lock;

	/**
	 * @active_chan_mask: Bitmap of channels currently started up, indexed
	 *		      by offset in @chans.
	 */
	DECLARE_BITMAP(active_chan_mask, GOOG_MBA_MAX_MSG_WORDS);

	/** @msg_buffer_words: Number of 32-bit words present in hardware. */
	unsigned int msg_buffer_words;

	/** @rx_payload_words: Number of 32-bit words in an rx mailbox message. */
	unsigned int rx_payload_words;

	/**
	 * @rx_buffer: Memory storage for payload when receiving.
	 *
	 * When we get a message from the other side we copy it here before
	 * acknowledging the message and passing it to the client. Buffer
	 * is `rx_payload_words * 4` bytes big.
	 */
	u32 *rx_buffer;

	/**
	 * @queue_mode: If true, the other side uses the "queue mode" protocol.
	 *
	 * In the "queue mode" protocol, we can send more than one message at
	 * once and we treat the message buffer like a circular queue, with
	 * each entry being `tx_payload_words` or `rx_payload_words` big.
	 */
	bool queue_mode;

	/* QUEUE MODE ONLY BELOW */

	/** @tx_payload_words: For queue mode, number of 32-bit words in a tx mailbox message. */
	unsigned int tx_payload_words;

	/**
	 * @tx_idx: For queue mode, index into msg buffer to write the next msg.
	 *
	 * Always between 0 and msg_buffer_words - 1. Increments by
	 * tx_payload_words after each transmission and wraps to 0 if it's ==
	 * msg_buffer_words.
	 */
	unsigned int tx_idx;

	/**
	 * @rx_idx: For queue mode, index into msg buffer to read the next msg.
	 *
	 * Always between 0 and msg_buffer_words - 1. Increments by
	 * rx_payload_words after each reception and wraps to 0 if it's ==
	 * msg_buffer_words.
	 */
	unsigned int rx_idx;

	/**
	 * @tx_fifo: Dynamically allocated circular FIFO of channels with
	 *	     outstanding TX messages (sized to @num_chans).
	 */
	struct mbox_chan **tx_fifo;

	/**
	 * @tx_done_chans: Staging array for completed channels popped from
	 *		   @tx_fifo in the TX ISR (sized to @num_chans).
	 */
	struct mbox_chan **tx_done_chans;

	/**
	 * @tx_fifo_wr_idx: Write index into @tx_fifo for the next TX message.
	 */
	unsigned int tx_fifo_wr_idx;

	/**
	 * @tx_fifo_rd_idx: Read index into @tx_fifo for the next TX completion.
	 */
	unsigned int tx_fifo_rd_idx;

	/**
	 * @outstanding_msgs: For queue mode, num msgs we've written but not acked.
	 *
	 * Incremented under @lock when each transmission is queued in
	 * goog_mba_send_data(). In the TX interrupt handler, when hardware
	 * reports fewer outstanding messages, this is decreased and the
	 * corresponding channels are completed.
	 */
	unsigned int outstanding_msgs;

	/**
	 * @init_in_flight: True while a TX queue init message is in flight.
	 */
	bool init_in_flight;

	/* CHANNELS (BOTH MODES) */

	/**
	 * @num_chans: Number of channels in @chans (1 for non-queue/RX queue
	 *	       mode, or msg_buffer_words / tx_payload_words for TX
	 *	       queue mode).
	 */
	unsigned int num_chans;

	/** @chans: Mailbox channels for this mailbox. */
	struct mbox_chan chans[] __counted_by(num_chans);
};

/**
 * struct goog_mba_info - Per-device state for a Google MailBox Array (MBA)
 */
struct goog_mba_info {
	/** @dev: Pointer to the `struct device`. */
	struct device *dev;

	/** @global_iomem: Pointer to global IO memory. */
	void __iomem *global_iomem;

	/** @global_size: Size in bytes of the global IO memory region. */
	resource_size_t global_size;
};

#endif /* _GOOG_MBA_PRIV_H_ */
