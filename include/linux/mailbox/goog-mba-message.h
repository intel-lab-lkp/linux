/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Google MailBox Array (MBA) Mailbox Message
 *
 * Copyright (c) 2025 Google LLC
 */

#ifndef _LINUX_MAILBOX_GOOG_MBA_MESSAGE_H_
#define _LINUX_MAILBOX_GOOG_MBA_MESSAGE_H_

#include <linux/types.h>

/**
 * struct goog_mba_tx_msg - Transmit message passed to mbox_send_message()
 *
 * Passed as the @mssg pointer to mbox_send_message() for a goog-mba mailbox.
 * Clients sending a 0-word doorbell-only message may pass NULL instead.
 */
struct goog_mba_tx_msg {
	/** @payload: The contents of the message to send. */
	const u32 *payload;

	/** @payload_words: The number of 32-bit words in the payload. */
	u16 payload_words;

	/**
	 * @init: Send as a queue initialization message.
	 *
	 * Tell the mailbox driver that this is a special "initialize"
	 * message for a queue-based mailbox. The driver writes the message
	 * at the start of the queue (index 0) and leaves the queue index at
	 * 0 afterward so the next regular message also starts at index 0.
	 * Callers must ensure no other TX messages are in flight when sending
	 * an init message and must wait for its TX completion before sending
	 * regular messages.
	 */
	bool init;
};

/**
 * struct goog_mba_rx_msg - Receive message passed to client rx_callback()
 *
 * Passed as the @mssg pointer to the client's rx_callback() when a message
 * is received on a goog-mba mailbox.
 */
struct goog_mba_rx_msg {
	/** @payload: The contents of the message received. */
	const u32 *payload;

	/** @payload_words: The number of 32-bit words in the payload. */
	u16 payload_words;

	/**
	 * @reset_queue: Reset the RX queue index to 0 after this message.
	 *
	 * Initialized to false by the mailbox driver before invoking
	 * rx_callback(). For a queue-based mailbox, the client may set this
	 * to true if the received message indicates that the remote side
	 * reset its queue without advancing its queue index, telling the
	 * driver to reset its RX index to 0 instead of advancing it.
	 */
	bool reset_queue;
};

#endif /* _LINUX_MAILBOX_GOOG_MBA_MESSAGE_H_ */
