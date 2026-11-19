// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2015, Marvell International Ltd.
 *
 * Inspired (hugely) by HCI LDISC implementation in Bluetooth.
 *
 *  Copyright (C) 2000-2001  Qualcomm Incorporated
 *  Copyright (C) 2002-2003  Maxim Krasnyansky <maxk@qualcomm.com>
 *  Copyright (C) 2004-2005  Marcel Holtmann <marcel@holtmann.org>
 */

#include <linux/module.h>

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/fcntl.h>
#include <linux/interrupt.h>
#include <linux/ptrace.h>
#include <linux/poll.h>

#include <linux/slab.h>
#include <linux/tty.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/signal.h>
#include <linux/ioctl.h>
#include <linux/skbuff.h>

#include <net/nfc/nci.h>
#include <net/nfc/nci_core.h>

/* TX states  */
#define NCI_UART_SENDING	1
#define NCI_UART_TX_WAKEUP	2
#define NCI_UART_CLOSING	3
#define NCI_UART_TX_STARTED	4

/* UART flags */
#define NCI_UART_DRIVER_SET	0
#define NCI_UART_READY		1

static struct nci_uart *nci_uart_drivers[NCI_UART_DRIVER_MAX];
static DEFINE_MUTEX(nci_uart_drivers_lock);

static struct sk_buff *nci_uart_dequeue_locked(struct nci_uart *nu)
{
	struct sk_buff *skb = nu->tx_skb;

	if (!skb)
		skb = skb_dequeue(&nu->tx_q);
	else
		nu->tx_skb = NULL;

	return skb;
}

static bool nci_uart_queue_empty_locked(struct nci_uart *nu)
{
	if (nu->tx_skb)
		return false;

	return skb_queue_empty(&nu->tx_q);
}

static bool nci_uart_tx_idle(struct nci_uart *nu)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&nu->tx_lock, flags);
	idle = nci_uart_queue_empty_locked(nu) &&
	       !test_bit(NCI_UART_SENDING, &nu->tx_state);
	spin_unlock_irqrestore(&nu->tx_lock, flags);

	return idle;
}

static int nci_uart_tx_wakeup(struct nci_uart *nu)
{
	unsigned long flags;

	spin_lock_irqsave(&nu->tx_lock, flags);
	if (test_bit(NCI_UART_CLOSING, &nu->tx_state) ||
	    !test_bit_acquire(NCI_UART_READY, &nu->flags))
		goto unlock;

	if (test_bit(NCI_UART_SENDING, &nu->tx_state)) {
		set_bit(NCI_UART_TX_WAKEUP, &nu->tx_state);
		goto unlock;
	}
	if (nci_uart_queue_empty_locked(nu))
		goto unlock;

	set_bit(NCI_UART_SENDING, &nu->tx_state);
	schedule_work(&nu->write_work);

unlock:
	spin_unlock_irqrestore(&nu->tx_lock, flags);

	return 0;
}

/**
 * nci_uart_tx_stop - stop UART transmit callbacks
 * @nu: NCI UART transport
 *
 * Prevent new transmit work, wait for an active worker, and balance an
 * outstanding tx_start() callback.  This function may sleep and the caller
 * must keep @nu->tty and transport-private state valid until it returns.
 * Queued skbs are left for the caller to release and the closing state stays
 * set until the transport instance is either freed or explicitly unwound.
 */
void nci_uart_tx_stop(struct nci_uart *nu)
{
	unsigned long flags;
	bool tx_started;

	spin_lock_irqsave(&nu->tx_lock, flags);
	set_bit(NCI_UART_CLOSING, &nu->tx_state);
	spin_unlock_irqrestore(&nu->tx_lock, flags);

	cancel_work_sync(&nu->write_work);
	clear_bit(TTY_DO_WRITE_WAKEUP, &nu->tty->flags);

	spin_lock_irqsave(&nu->tx_lock, flags);
	tx_started = test_and_clear_bit(NCI_UART_TX_STARTED,
					&nu->tx_state);
	clear_bit(NCI_UART_SENDING, &nu->tx_state);
	clear_bit(NCI_UART_TX_WAKEUP, &nu->tx_state);
	spin_unlock_irqrestore(&nu->tx_lock, flags);

	if (tx_started && nu->ops.tx_done)
		nu->ops.tx_done(nu);
	wake_up_all(&nu->tx_wait);
}
EXPORT_SYMBOL_GPL(nci_uart_tx_stop);

/**
 * nci_uart_tx_flush - finish queued UART frames before a controller reset
 * @nu: NCI UART transport
 *
 * Wait until the transport queue and the tty driver have transmitted every
 * complete frame.  The caller must first prevent producers from submitting
 * new frames and must keep the tty valid.  Return an error instead of
 * discarding a partial frame, so the NCI core can skip its reset exchange
 * rather than append the reset bytes to that frame.
 */
int nci_uart_tx_flush(struct nci_uart *nu)
{
	long timeout = msecs_to_jiffies(NCI_RESET_TIMEOUT);
	long retry = max_t(long, 1, msecs_to_jiffies(20));
	unsigned long deadline = jiffies + timeout;
	unsigned long flags;
	bool closing;

	spin_lock_irqsave(&nu->tx_lock, flags);
	closing = test_bit(NCI_UART_CLOSING, &nu->tx_state);
	spin_unlock_irqrestore(&nu->tx_lock, flags);
	if (closing)
		return -ESHUTDOWN;

	for (;;) {
		long remaining;

		nci_uart_tx_wakeup(nu);
		if (nci_uart_tx_idle(nu))
			break;
		remaining = deadline - jiffies;
		if (remaining <= 0)
			return -ETIMEDOUT;

		/*
		 * Line-discipline close holds ldisc_sem write-locked, so the tty
		 * cannot deliver write_wakeup.  Retry a partial write here rather
		 * than depending on that callback to reschedule write_work.
		 */
		wait_event_timeout(nu->tx_wait, nci_uart_tx_idle(nu),
				   min(retry, remaining));
	}

	timeout = deadline - jiffies;
	if (tty_chars_in_buffer(nu->tty) && timeout > 0)
		tty_wait_until_sent(nu->tty, timeout);
	if (tty_chars_in_buffer(nu->tty))
		return -ETIMEDOUT;

	return 0;
}
EXPORT_SYMBOL_GPL(nci_uart_tx_flush);

/**
 * nci_uart_tx_abort - discard a transport which cannot preserve framing
 * @nu: NCI UART transport
 *
 * Stop the writer, flush the tty driver's output buffer, and release the
 * unsent suffix and queued frames.  Transmit remains stopped so a later NCI
 * open cannot append bytes to the incomplete frame.  Recovery requires the
 * line discipline to be closed and selected again.
 */
void nci_uart_tx_abort(struct nci_uart *nu)
{
	struct sk_buff *skb;
	unsigned long flags;

	nci_uart_tx_stop(nu);
	tty_driver_flush_buffer(nu->tty);

	spin_lock_irqsave(&nu->tx_lock, flags);
	skb = nu->tx_skb;
	nu->tx_skb = NULL;
	spin_unlock_irqrestore(&nu->tx_lock, flags);
	kfree_skb(skb);
	skb_queue_purge(&nu->tx_q);
	wake_up_all(&nu->tx_wait);
}
EXPORT_SYMBOL_GPL(nci_uart_tx_abort);

static void nci_uart_write_work(struct work_struct *work)
{
	struct nci_uart *nu = container_of(work, struct nci_uart, write_work);
	struct tty_struct *tty = nu->tty;
	struct sk_buff *skb;
	unsigned long flags;
	bool tx_started;

restart:
	spin_lock_irqsave(&nu->tx_lock, flags);
	if (test_bit(NCI_UART_CLOSING, &nu->tx_state)) {
		tx_started = test_and_clear_bit(NCI_UART_TX_STARTED,
						&nu->tx_state);
		clear_bit(NCI_UART_SENDING, &nu->tx_state);
		clear_bit(NCI_UART_TX_WAKEUP, &nu->tx_state);
		spin_unlock_irqrestore(&nu->tx_lock, flags);
		if (tx_started && nu->ops.tx_done)
			nu->ops.tx_done(nu);
		wake_up_all(&nu->tx_wait);
		return;
	}
	clear_bit(NCI_UART_TX_WAKEUP, &nu->tx_state);
	tx_started = !test_and_set_bit(NCI_UART_TX_STARTED,
					&nu->tx_state);
	spin_unlock_irqrestore(&nu->tx_lock, flags);

	if (tx_started && nu->ops.tx_start)
		nu->ops.tx_start(nu);

	for (;;) {
		int len;

		spin_lock_irqsave(&nu->tx_lock, flags);
		skb = nci_uart_dequeue_locked(nu);
		spin_unlock_irqrestore(&nu->tx_lock, flags);
		if (!skb)
			break;

		set_bit(TTY_DO_WRITE_WAKEUP, &tty->flags);
		len = tty->ops->write(tty, skb->data, skb->len);
		skb_pull(skb, len);
		if (skb->len) {
			spin_lock_irqsave(&nu->tx_lock, flags);
			nu->tx_skb = skb;
			spin_unlock_irqrestore(&nu->tx_lock, flags);
			break;
		}
		kfree_skb(skb);
	}

	spin_lock_irqsave(&nu->tx_lock, flags);
	if (test_bit(NCI_UART_CLOSING, &nu->tx_state)) {
		tx_started = test_and_clear_bit(NCI_UART_TX_STARTED,
						&nu->tx_state);
		clear_bit(NCI_UART_SENDING, &nu->tx_state);
		clear_bit(NCI_UART_TX_WAKEUP, &nu->tx_state);
		spin_unlock_irqrestore(&nu->tx_lock, flags);
		if (tx_started && nu->ops.tx_done)
			nu->ops.tx_done(nu);
		wake_up_all(&nu->tx_wait);
		return;
	}
	if (test_and_clear_bit(NCI_UART_TX_WAKEUP, &nu->tx_state)) {
		spin_unlock_irqrestore(&nu->tx_lock, flags);
		goto restart;
	}
	if (!nci_uart_queue_empty_locked(nu)) {
		clear_bit(NCI_UART_SENDING, &nu->tx_state);
		spin_unlock_irqrestore(&nu->tx_lock, flags);
		wake_up_all(&nu->tx_wait);
		return;
	}
	tx_started = test_and_clear_bit(NCI_UART_TX_STARTED,
					&nu->tx_state);
	spin_unlock_irqrestore(&nu->tx_lock, flags);

	if (tx_started && nu->ops.tx_done)
		nu->ops.tx_done(nu);

	spin_lock_irqsave(&nu->tx_lock, flags);
	if (test_bit(NCI_UART_CLOSING, &nu->tx_state)) {
		clear_bit(NCI_UART_SENDING, &nu->tx_state);
		clear_bit(NCI_UART_TX_WAKEUP, &nu->tx_state);
		spin_unlock_irqrestore(&nu->tx_lock, flags);
		wake_up_all(&nu->tx_wait);
		return;
	}
	if (test_and_clear_bit(NCI_UART_TX_WAKEUP, &nu->tx_state) ||
	    !nci_uart_queue_empty_locked(nu)) {
		spin_unlock_irqrestore(&nu->tx_lock, flags);
		goto restart;
	}
	clear_bit(NCI_UART_SENDING, &nu->tx_state);
	clear_bit(NCI_UART_TX_WAKEUP, &nu->tx_state);
	spin_unlock_irqrestore(&nu->tx_lock, flags);
	wake_up_all(&nu->tx_wait);
}

/**
 * nci_uart_set_ready - admit UART callbacks after transport setup
 * @nu: NCI UART transport
 *
 * Publish fully initialized transport state and schedule any frame queued
 * while the transport was opening.  The line discipline and transmit locks
 * must already be initialized.
 */
void nci_uart_set_ready(struct nci_uart *nu)
{
	/* Publish transport fields before callbacks observe READY. */
	smp_mb__before_atomic();
	set_bit(NCI_UART_READY, &nu->flags);
	nci_uart_tx_wakeup(nu);
}
EXPORT_SYMBOL_GPL(nci_uart_set_ready);

/**
 * nci_uart_rx_clear - discard an incomplete UART receive frame
 * @nu: NCI UART transport
 *
 * Clear parser state without changing callback admission.  The caller may
 * use this immediately before a framed close-time exchange.
 */
void nci_uart_rx_clear(struct nci_uart *nu)
{
	spin_lock(&nu->rx_lock);
	kfree_skb(nu->rx_skb);
	nu->rx_skb = NULL;
	nu->rx_packet_len = -1;
	spin_unlock(&nu->rx_lock);
}
EXPORT_SYMBOL_GPL(nci_uart_rx_clear);

/**
 * nci_uart_rx_stop - stop UART receive callbacks
 * @nu: NCI UART transport
 *
 * Withdraw receive callback admission and discard an incomplete frame before
 * transport-private state is released.  The caller must keep @nu valid until
 * any line-discipline callback already holding rx_lock has completed.
 */
void nci_uart_rx_stop(struct nci_uart *nu)
{
	spin_lock(&nu->rx_lock);
	clear_bit(NCI_UART_READY, &nu->flags);
	kfree_skb(nu->rx_skb);
	nu->rx_skb = NULL;
	nu->rx_packet_len = -1;
	spin_unlock(&nu->rx_lock);
}
EXPORT_SYMBOL_GPL(nci_uart_rx_stop);

static int nci_uart_set_driver(struct nci_uart *nu, unsigned int driver)
{
	struct nci_uart *template;
	unsigned long flags;
	int ret;

	if (driver >= NCI_UART_DRIVER_MAX)
		return -EINVAL;

	if (test_and_set_bit_lock(NCI_UART_DRIVER_SET, &nu->flags))
		return -EBUSY;

	mutex_lock(&nci_uart_drivers_lock);
	template = nci_uart_drivers[driver];
	if (!template || !try_module_get(template->owner)) {
		ret = -ENOENT;
		goto err_unlock;
	}

	nu->owner = template->owner;
	nu->ops = template->ops;
	nu->name = template->name;
	nu->driver = template->driver;
	mutex_unlock(&nci_uart_drivers_lock);

	ret = nu->ops.open(nu);
	if (ret)
		goto err_module;

	nci_uart_set_ready(nu);

	return 0;

err_module:
	nci_uart_rx_stop(nu);
	nci_uart_tx_stop(nu);
	kfree_skb(nu->tx_skb);
	nu->tx_skb = NULL;
	skb_queue_purge(&nu->tx_q);
	spin_lock_irqsave(&nu->tx_lock, flags);
	clear_bit(NCI_UART_CLOSING, &nu->tx_state);
	spin_unlock_irqrestore(&nu->tx_lock, flags);
	module_put(nu->owner);
	nu->owner = NULL;
	goto err_clear;
err_unlock:
	mutex_unlock(&nci_uart_drivers_lock);
err_clear:
	clear_bit_unlock(NCI_UART_DRIVER_SET, &nu->flags);
	return ret;
}

/* ------ LDISC part ------ */

static int nci_uart_tty_alloc(struct tty_struct *tty)
{
	struct nci_uart *nu = kzalloc_obj(*nu);

	if (!nu)
		return -ENOMEM;

	nu->tty = tty;
	skb_queue_head_init(&nu->tx_q);
	INIT_WORK(&nu->write_work, nci_uart_write_work);
	init_waitqueue_head(&nu->tx_wait);
	spin_lock_init(&nu->tx_lock);
	spin_lock_init(&nu->rx_lock);

	tty->disc_data = nu;
	tty->receive_room = 65536;

	/* Flush any pending characters in the driver */
	tty_driver_flush_buffer(tty);

	return 0;
}

/* nci_uart_tty_open
 *
 *     Called when line discipline changed to NCI_UART.
 *
 * Arguments:
 *     tty    pointer to tty info structure
 * Return Value:
 *     0 if success, otherwise error code
 */
static int nci_uart_tty_open(struct tty_struct *tty)
{
	/* Error if the tty has no write op instead of leaving an exploitable
	 * hole
	 */
	if (!tty->ops->write)
		return -EOPNOTSUPP;

	return nci_uart_tty_alloc(tty);
}

/* nci_uart_tty_close()
 *
 *    Called when the line discipline is changed to something
 *    else, the tty is closed, or the tty detects a hangup.
 */
static void nci_uart_tty_close(struct tty_struct *tty)
{
	struct nci_uart *nu = tty->disc_data;

	if (!nu)
		return;

	if (test_bit(NCI_UART_DRIVER_SET, &nu->flags)) {
		nu->ops.close(nu);

		nci_uart_rx_stop(nu);
		nci_uart_tx_stop(nu);

		kfree_skb(nu->tx_skb);
		nu->tx_skb = NULL;
		skb_queue_purge(&nu->tx_q);

		module_put(nu->owner);
	}

	tty->disc_data = NULL;
	nu->tty = NULL;

	kfree(nu);
}

/* nci_uart_tty_wakeup()
 *
 *    Callback for transmit wakeup. Called when low level
 *    device driver can accept more send data.
 *
 * Arguments:        tty    pointer to associated tty instance data
 * Return Value:    None
 */
static void nci_uart_tty_wakeup(struct tty_struct *tty)
{
	struct nci_uart *nu = tty->disc_data;

	if (!nu)
		return;

	clear_bit(TTY_DO_WRITE_WAKEUP, &tty->flags);

	if (tty != nu->tty ||
	    !test_bit_acquire(NCI_UART_READY, &nu->flags))
		return;

	nci_uart_tx_wakeup(nu);
}

/* -- Default recv_buf handler --
 *
 * This handler supposes that NCI frames are sent over UART link without any
 * framing. It reads NCI header, retrieve the packet size and once all packet
 * bytes are received it passes it to nci_uart driver for processing.
 */
static int nci_uart_default_recv_buf(struct nci_uart *nu, const u8 *data,
				     int count)
{
	int chunk_len;

	if (!nu->ndev) {
		nfc_err(nu->tty->dev,
			"receive data from tty but no NCI dev is attached yet, drop buffer\n");
		return 0;
	}

	/* Decode all incoming data in packets
	 * and enqueue then for processing.
	 */
	while (count > 0) {
		/* If this is the first data of a packet, allocate a buffer */
		if (!nu->rx_skb) {
			nu->rx_packet_len = -1;
			nu->rx_skb = nci_skb_alloc(nu->ndev,
						   NCI_MAX_PACKET_SIZE,
						   GFP_ATOMIC);
			if (!nu->rx_skb)
				return -ENOMEM;
		}

		/* Eat byte after byte till full packet header is received */
		if (nu->rx_skb->len < NCI_CTRL_HDR_SIZE) {
			skb_put_u8(nu->rx_skb, *data++);
			--count;
			continue;
		}

		/* Header was received but packet len was not read */
		if (nu->rx_packet_len < 0)
			nu->rx_packet_len = NCI_CTRL_HDR_SIZE +
				nci_plen(nu->rx_skb->data);

		/* Compute how many bytes are missing and how many bytes can
		 * be consumed.
		 */
		chunk_len = nu->rx_packet_len - nu->rx_skb->len;
		if (count < chunk_len)
			chunk_len = count;
		skb_put_data(nu->rx_skb, data, chunk_len);
		data += chunk_len;
		count -= chunk_len;

		/* Check if packet is fully received */
		if (nu->rx_packet_len == nu->rx_skb->len) {
			/* Pass RX packet to driver */
			if (nu->ops.recv(nu, nu->rx_skb) != 0)
				nfc_err(nu->tty->dev, "corrupted RX packet\n");
			/* Next packet will be a new one */
			nu->rx_skb = NULL;
		}
	}

	return 0;
}

static bool nci_uart_rx_active(struct nci_uart *nu)
{
	if (!nu->ndev)
		return false;

	/* Firmware and close-time reset responses bypass the normal UP gate. */
	return READ_ONCE(nu->ndev->nfc_dev->fw_download_in_progress) ||
	       test_bit(NCI_UP, &nu->ndev->flags) ||
	       test_bit(NCI_INIT, &nu->ndev->flags);
}

/* nci_uart_tty_receive()
 *
 *     Called by tty low level driver when receive data is
 *     available.
 *
 * Arguments:  tty          pointer to tty instance data
 *             data         pointer to received data
 *             flags        pointer to flags for data
 *             count        count of received data in bytes
 *
 * Return Value:    None
 */
static void nci_uart_tty_receive(struct tty_struct *tty, const u8 *data,
				 const u8 *flags, size_t count)
{
	struct nci_uart *nu = tty->disc_data;

	if (!nu || tty != nu->tty ||
	    !test_bit_acquire(NCI_UART_READY, &nu->flags))
		goto unthrottle;

	spin_lock(&nu->rx_lock);
	if (!test_bit(NCI_UART_READY, &nu->flags) ||
	    !nci_uart_rx_active(nu)) {
		kfree_skb(nu->rx_skb);
		nu->rx_skb = NULL;
		nu->rx_packet_len = -1;
		spin_unlock(&nu->rx_lock);
		goto unthrottle;
	}
	nci_uart_default_recv_buf(nu, data, count);
	spin_unlock(&nu->rx_lock);

unthrottle:
	tty_unthrottle(tty);
}

/* nci_uart_tty_ioctl()
 *
 *    Process IOCTL system call for the tty device.
 *
 * Arguments:
 *
 *    tty        pointer to tty instance data
 *    cmd        IOCTL command code
 *    arg        argument for IOCTL call (cmd dependent)
 *
 * Return Value:    Command dependent
 */
static int nci_uart_tty_ioctl(struct tty_struct *tty, unsigned int cmd,
			      unsigned long arg)
{
	struct nci_uart *nu = tty->disc_data;
	int err = 0;

	if (!nu)
		return -EBADF;

	switch (cmd) {
	case NCIUARTSETDRIVER:
		return nci_uart_set_driver(nu, (unsigned int)arg);
	default:
		err = n_tty_ioctl_helper(tty, cmd, arg);
		break;
	}

	return err;
}

/* We don't provide read/write/poll interface for user space. */
static ssize_t nci_uart_tty_read(struct tty_struct *tty, struct file *file,
				 u8 *buf, size_t nr, void **cookie,
				 unsigned long offset)
{
	return 0;
}

static ssize_t nci_uart_tty_write(struct tty_struct *tty, struct file *file,
				  const u8 *data, size_t count)
{
	return 0;
}

static int nci_uart_send(struct nci_uart *nu, struct sk_buff *skb)
{
	unsigned long flags;
	int ret = 0;

	/* Queue TX packet */
	spin_lock_irqsave(&nu->tx_lock, flags);
	if (test_bit(NCI_UART_CLOSING, &nu->tx_state) ||
	    !test_bit(NCI_UART_READY, &nu->flags))
		ret = -ESHUTDOWN;
	else
		skb_queue_tail(&nu->tx_q, skb);
	spin_unlock_irqrestore(&nu->tx_lock, flags);
	if (ret) {
		kfree_skb(skb);
		return ret;
	}

	/* Try to start TX (if possible) */
	nci_uart_tx_wakeup(nu);

	return 0;
}

int nci_uart_register(struct nci_uart *nu)
{
	int ret = 0;

	if (!nu || !nu->ops.open ||
	    !nu->ops.recv || !nu->ops.close ||
	    (unsigned int)nu->driver >= NCI_UART_DRIVER_MAX)
		return -EINVAL;

	/* Add this driver in the driver list */
	mutex_lock(&nci_uart_drivers_lock);
	if (nci_uart_drivers[nu->driver]) {
		pr_err("driver %d is already registered\n", nu->driver);
		ret = -EBUSY;
		goto unlock;
	}

	/* Set the send callback */
	nu->ops.send = nci_uart_send;
	nci_uart_drivers[nu->driver] = nu;

	pr_info("NCI uart driver '%s [%d]' registered\n", nu->name, nu->driver);

unlock:
	mutex_unlock(&nci_uart_drivers_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nci_uart_register);

void nci_uart_unregister(struct nci_uart *nu)
{
	mutex_lock(&nci_uart_drivers_lock);

	pr_info("NCI uart driver '%s [%d]' unregistered\n", nu->name,
		nu->driver);

	/* Remove this driver from the driver list */
	if ((unsigned int)nu->driver < NCI_UART_DRIVER_MAX &&
	    nci_uart_drivers[nu->driver] == nu)
		nci_uart_drivers[nu->driver] = NULL;

	mutex_unlock(&nci_uart_drivers_lock);
}
EXPORT_SYMBOL_GPL(nci_uart_unregister);

void nci_uart_set_config(struct nci_uart *nu, int baudrate, int flow_ctrl)
{
	struct ktermios new_termios;

	if (!nu->tty)
		return;

	down_read(&nu->tty->termios_rwsem);
	new_termios = nu->tty->termios;
	up_read(&nu->tty->termios_rwsem);
	tty_termios_encode_baud_rate(&new_termios, baudrate, baudrate);

	if (flow_ctrl)
		new_termios.c_cflag |= CRTSCTS;
	else
		new_termios.c_cflag &= ~CRTSCTS;

	tty_set_termios(nu->tty, &new_termios);
}
EXPORT_SYMBOL_GPL(nci_uart_set_config);

static const struct tty_ldisc_ops nci_uart_ldisc = {
	.owner		= THIS_MODULE,
	.num		= N_NCI,
	.name		= "n_nci",
	.open		= nci_uart_tty_open,
	.close		= nci_uart_tty_close,
	.read		= nci_uart_tty_read,
	.write		= nci_uart_tty_write,
	.receive_buf	= nci_uart_tty_receive,
	.write_wakeup	= nci_uart_tty_wakeup,
	.ioctl		= nci_uart_tty_ioctl,
	.compat_ioctl	= nci_uart_tty_ioctl,
};

static int __init nci_uart_init(void)
{
	return tty_register_ldisc(&nci_uart_ldisc);
}

static void __exit nci_uart_exit(void)
{
	tty_unregister_ldisc(&nci_uart_ldisc);
}

module_init(nci_uart_init);
module_exit(nci_uart_exit);

MODULE_AUTHOR("Marvell International Ltd.");
MODULE_DESCRIPTION("NFC NCI UART driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS_LDISC(N_NCI);
