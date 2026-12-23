// SPDX-License-Identifier: GPL-2.0+
/*
 * 8250_dma.c - DMA Engine API support for 8250.c
 *
 * Copyright (C) 2013 Intel Corporation
 */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/ioport.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/serial_reg.h>
#include <linux/dma-mapping.h>
#include <linux/wait_bit.h>
#include <linux/xarray.h>

#include "8250.h"

/* Descriptors can outlive both the port and its low-level driver. */
struct serial8250_dma_ctx {
	unsigned long id;
	refcount_t refs;
	struct completion drained;
	struct rcu_head rcu;
	struct uart_8250_port *owner;
	struct uart_8250_dma *dma;
	struct uart_state *state;

	/* State needed to release each mapping even after port removal. */
	struct list_head node;
	struct delayed_work retry;
	unsigned long delay;
	struct device *dev;
	resource_size_t mapbase;
	unsigned long iobase;
	unsigned int port_size;
	bool region_held;
	bool detaching;
	struct dma_chan *rxchan;
	struct dma_chan *txchan;
	void *rx_buf;
	size_t rx_size;
	dma_addr_t rx_addr;
	u8 *tx_buf;
	dma_addr_t tx_addr;
};

/*
 * A provider can have copied callback_param without entering the callback
 * yet. Pass an opaque, per-open ID, never an address that close can free.
 * Readers pin the owner before leaving RCU; close waits only for those
 * readers, not a global grace period. A line ID can be reused only if
 * both providers drain callbacks before the line can be reopened.
 */
static DEFINE_XARRAY(serial8250_dma_contexts);
static atomic_long_t serial8250_dma_next = ATOMIC_LONG_INIT(UART_NR + 1);

static int serial8250_dma_publish(struct uart_8250_port *up)
{
	struct uart_8250_dma *dma = up->dma;
	struct serial8250_dma_ctx *ctx = dma->ctx;

	/* A failed stop excludes the line until the retry synchronizes it. */
	if (dma->rxchan->device->device_synchronize &&
	    dma->txchan->device->device_synchronize) {
		ctx->id = up->port.line + 1;
	} else {
		/* No barrier for callbacks copied but not yet entered. */
		ctx->id = atomic_long_fetch_add_unless(&serial8250_dma_next, 1, -1);
		if (ctx->id == ULONG_MAX)
			return -EOVERFLOW;
	}

	return xa_insert(&serial8250_dma_contexts, ctx->id, ctx, GFP_KERNEL);
}

static struct serial8250_dma_ctx *serial8250_dma_get(void *param)
{
	struct serial8250_dma_ctx *ctx;

	guard(rcu)();
	ctx = xa_load(&serial8250_dma_contexts, (unsigned long)param);
	if (!ctx || !refcount_inc_not_zero(&ctx->refs))
		return NULL;
	return ctx;
}

static void serial8250_dma_put(struct serial8250_dma_ctx *ctx)
{
	if (ctx && refcount_dec_and_test(&ctx->refs))
		complete(&ctx->drained);
}
DEFINE_FREE(serial8250_dma_put, struct serial8250_dma_ctx *, serial8250_dma_put(_T))

/* A FIFO transfer can wrap once. Return only the ranges given to DMA. */
static void serial8250_tx_dma_sync_for_cpu(struct uart_8250_dma *dma)
{
	struct device *dev = dmaengine_get_dma_device(dma->txchan);
	size_t len = min(dma->tx_size, UART_XMIT_SIZE - dma->tx_offset);

	dma_sync_single_range_for_cpu(dev, dma->tx_addr, dma->tx_offset, len,
				      DMA_TO_DEVICE);
	if (len < dma->tx_size)
		dma_sync_single_range_for_cpu(dev, dma->tx_addr, 0, dma->tx_size - len,
					      DMA_TO_DEVICE);
}

/*
 * A flush can race a writer that has already sampled write_room(). Keep
 * the full FIFO available on separate storage until DMA releases its
 * mapping, then move only the post-flush bytes back, in FIFO order.
 */
static void serial8250_tx_dma_restore(struct uart_8250_port *p)
{
	struct tty_port *tport = &p->port.state->port;
	struct uart_8250_dma *dma = p->dma;
	unsigned int count;

	lockdep_assert_held_once(&p->port.lock);
	if (!dma->tx_flushed)
		return;

	count = kfifo_out_peek(&tport->xmit_fifo, tport->xmit_buf, UART_XMIT_SIZE);
	kfifo_init(&tport->xmit_fifo, tport->xmit_buf, UART_XMIT_SIZE);
	kfifo_dma_in_finish(&tport->xmit_fifo, count);
	dma->tx_flushed = false;
}

static void serial8250_tx_dma_callback(void *param)
{
	struct serial8250_dma_ctx *ctx __free(serial8250_dma_put) = serial8250_dma_get(param);
	struct uart_8250_port *p;
	struct uart_8250_dma *dma;

	if (!ctx)
		return;
	p = ctx->owner;
	dma = p->dma;
	if (READ_ONCE(dma->tx_query) == current)
		return;

	guard(uart_port_lock_irqsave)(&p->port);

	if (!serial8250_tx_dma_active(dma) && dma->tx_state != UART8250_TX_STOP_FAILED)
		return;

	/*
	 * A provider without a synchronize hook may have detached an old
	 * completion before termination. Only account the current transfer
	 * once its cookie is complete. As on RX, a status query can invoke
	 * the callback inline while we already hold the port lock.
	 */
	if (dma->tx_check_cookie) {
		enum dma_status status;

		WRITE_ONCE(dma->tx_query, current);
		status = dmaengine_tx_status(dma->txchan, dma->tx_cookie, NULL);
		WRITE_ONCE(dma->tx_query, NULL);
		if (status != DMA_COMPLETE)
			return;
	}

	/* The provider may have queued completion just before our pause. */
	if (dma->tx_paused && !dma->shutting_down) {
		int ret = dmaengine_resume(dma->txchan);

		/* Providers such as stm32-dma and omap-dma reject resume once idle. */
		if (ret && ret != -EINVAL && ret != -EPERM)
			/* Retire this descriptor but never submit to a halted channel. */
			dma->tx_pio = true;
		dma->tx_paused = false;
	}

	if (dma->tx_state == UART8250_TX_STOP_FAILED) {
		/* A normal completion can race a failed termination. */
		p->port.icount.tx += dma->tx_size;
		dma->tx_state = UART8250_TX_SYNCING;
		return;
	}
	serial8250_tx_dma_sync_for_cpu(dma);
	dma->tx_state = UART8250_TX_IDLE;

	if (dma->tx_flushed) {
		p->port.icount.tx += dma->tx_size;
		serial8250_tx_dma_restore(p);
	} else {
		uart_xmit_advance(&p->port, dma->tx_size);
		uart_write_wakeup_if_needed(&p->port);
	}

	serial8250_tx_dma_restart(p, dma->tx_dma == serial8250_tx_dma);
}

/* The caller supplies room for one contiguous range or a FIFO wrap. */
int serial8250_tx_dma_submit(struct uart_8250_port *p, struct scatterlist *sgl,
			      unsigned int nents, unsigned int count)
{
	struct tty_port *tport = &p->port.state->port;
	struct uart_8250_dma *dma = p->dma;
	struct device *dev = dmaengine_get_dma_device(dma->txchan);
	struct dma_async_tx_descriptor *desc;
	struct scatterlist *sg;
	unsigned int i;
	int ret;

	lockdep_assert_held_once(&p->port.lock);
	sg_init_table(sgl, nents);
	nents = kfifo_dma_out_prepare_mapped(&tport->xmit_fifo, sgl, nents, count, dma->tx_addr);
	if (!nents)
		return -EINVAL;

	desc = dmaengine_prep_slave_sg(dma->txchan, sgl, nents, DMA_MEM_TO_DEV,
				       DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc)
		return -EBUSY;

	/* A provider can start reading the FIFO as soon as we submit. */
	dma->tx_size = 0;
	dma->tx_offset = sg_dma_address(sgl) - dma->tx_addr;
	for_each_sg(sgl, sg, nents, i) {
		size_t offset = sg_dma_address(sg) - dma->tx_addr;

		dma->tx_size += sg_dma_len(sg);
		dma_sync_single_range_for_device(dev, dma->tx_addr, offset,
						 sg_dma_len(sg), DMA_TO_DEVICE);
	}
	serial8250_do_prepare_tx_dma(p);

	dma->tx_state = UART8250_TX_RUNNING;
	dmaengine_desc_set_callback(desc, serial8250_tx_dma_callback, NULL, (void *)dma->ctx->id);
	dma->tx_cookie = dmaengine_submit(desc);
	ret = dma_submit_error(dma->tx_cookie);
	if (ret) {
		serial8250_tx_dma_sync_for_cpu(dma);
		dma->tx_state = UART8250_TX_IDLE;
		return ret;
	}

	dma_async_issue_pending(dma->txchan);
	return 0;
}
EXPORT_SYMBOL_GPL(serial8250_tx_dma_submit);

/*
 * Some controllers (notably classic DW DMA) can invoke the callback
 * inline from tx_status(). The caller already owns the port lock and
 * handles that completion. Another task must wait, even on the same
 * CPU when the port lock is preemptible on PREEMPT_RT.
 */
static enum dma_status serial8250_rx_dma_status(struct uart_8250_port *p,
					       struct dma_tx_state *state)
{
	struct uart_8250_dma *dma = p->dma;
	enum dma_status status;

	lockdep_assert_held_once(&p->port.lock);
	WRITE_ONCE(dma->rx_query, current);
	status = dmaengine_tx_status(dma->rxchan, dma->rx_cookie, state);
	WRITE_ONCE(dma->rx_query, NULL);
	return status;
}

static void serial8250_rx_dma_copy(struct uart_8250_port *p,
				   const struct dma_tx_state *state)
{
	struct uart_8250_dma *dma = p->dma;
	struct tty_port *tty_port = &p->port.state->port;
	size_t count, copied;

	if (WARN_ON_ONCE(state->residue > dma->rx_size))
		return;
	count = dma->rx_size - state->residue;
	copied = tty_insert_flip_string(tty_port, dma->rx_buf, count);
	p->port.icount.buf_overrun += count - copied;
	p->port.icount.rx += count;

	tty_flip_buffer_push(tty_port);
}

static void serial8250_rx_dma_recover(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;

	/* Keep PIO and new descriptors out until the worker stops the channel. */
	dma->rx_err = true;
	dma->rx_terminating = true;
	if (!dma->rx_pause_pending)
		serial8250_out_IER(p, p->ier);
}

/* Try to obtain a stable residue before retiring the current descriptor. */
static int serial8250_rx_dma_try_flush(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;
	struct dma_tx_state state;
	enum dma_status status;
	int ret;

	lockdep_assert_held_once(&p->port.lock);
	if (dma->flush_rx_dma) {
		ret = dma->flush_rx_dma(p);
		if (ret == -EAGAIN)
			goto retry;
		if (ret)
			goto recover;
		dma->rx_terminating = true;
		/* K3 can access the FIFO until the provider barrier returns. */
		if (dma->rx_pause_pending) {
			serial8250_out_IER(p, p->ier);
			return -EINPROGRESS;
		}
		return 0;
	}

	ret = dmaengine_pause(dma->rxchan);
	status = serial8250_rx_dma_status(p, &state);
	if (status == DMA_ERROR) {
		ret = -EIO;
		goto recover;
	}
	if (ret && status != DMA_COMPLETE) {
		if (ret == -ENOSYS || ret == -EOPNOTSUPP)
			goto recover;
		/*
		 * Hardware may be idle before the provider publishes completion.
		 * Leave the descriptor alive and retry outside interrupt context;
		 * copying its buffer is not safe until it stops.
		 */
		goto retry;
	}
	/* Some providers still report IN_PROGRESS after a successful pause. */
	serial8250_rx_dma_copy(p, &state);
	if (dma->shutting_down) {
		/* Release will terminate the paused channel outside the lock. */
		dma->rx_running = 0;
		return 0;
	}
	dma->rx_terminating = true;
	ret = dmaengine_terminate_async(dma->rxchan);
	if (ret)
		goto recover;

	/* DMA released the FIFO; retain the buffer until callbacks retire. */
	dma->rx_running = 0;
	return 0;

retry:
	if (!dma->rx_pause_pending) {
		dma->rx_pause_pending = true;
		dma->rx_pause_deadline = jiffies + HZ;
		serial8250_out_IER(p, p->ier);
	}
	return ret;

recover:
	serial8250_rx_dma_recover(p);
	return ret;
}

static void serial8250_rx_dma_callback(void *param)
{
	struct serial8250_dma_ctx *ctx __free(serial8250_dma_put) = serial8250_dma_get(param);
	struct uart_8250_port *p;

	if (!ctx)
		return;
	p = ctx->owner;

	guard(uart_port_lock_check_sysrq_irqsave)(&p->port);

	if (p->dma->shutting_down)
		return;
	if (p->dma->rx_ring && (p->dma->rx_ier_mask & UART_IER_RLSI))
		serial8250_ring_status(p, UART_IIR_NO_INT, serial_lsr_in(p));
	p->dma->rx_complete(p);
}

static void dma_rx_complete(void *param)
{
	struct serial8250_dma_ctx *ctx __free(serial8250_dma_put) = serial8250_dma_get(param);
	struct uart_8250_port *p;
	struct uart_8250_dma *dma;
	struct dma_tx_state state;
	enum dma_status status;

	if (!ctx)
		return;
	p = ctx->owner;
	dma = p->dma;
	if (READ_ONCE(dma->rx_query) == current)
		return;

	guard(uart_port_lock_irqsave)(&p->port);

	if (dma->shutting_down)
		return;
	if (dma->rx_pause_pending && !dma->rx_terminating) {
		/* Completion can resolve a failed pause before the next retry. */
		mod_delayed_work(system_freezable_wq, &dma->rx_flush_work, 0);
		return;
	}
	if (dma->rx_terminating)
		return;
	if (dma->rx_running) {
		status = serial8250_rx_dma_status(p, &state);
		if (status == DMA_ERROR) {
			if (dma->finish_rx_dma)
				dma->finish_rx_dma(p);
			serial8250_rx_dma_recover(p);
			queue_delayed_work(system_freezable_wq, &dma->rx_flush_work, 0);
			return;
		}
		if (status != DMA_COMPLETE)
			return;
		serial8250_rx_dma_copy(p, &state);
		dma->rx_running = 0;
	}

	/* A deferred bank change may have dropped the port lock to wait for BUSY. */
	if (dma->setting_termios)
		return;
	/* Preserve LSR read side effects when stop_rx() has disabled resubmission. */
	if ((serial_lsr_in(p) & UART_LSR_DR) && (p->ier & UART_IER_RDI))
		dma->rx_dma(p);
}

static void serial8250_rx_dma_retry(struct uart_8250_dma *dma, unsigned long limit)
{
	unsigned long delay = dma->rx_retry_delay ?: 1;

	dma->rx_retry_delay = min(delay * 2, (unsigned long)HZ);
	queue_delayed_work(system_freezable_wq, &dma->rx_flush_work, min(delay, limit));
}

static void serial8250_rx_dma_restart_tx(struct uart_8250_port *p)
{
	struct uart_port *port = &p->port;
	struct uart_8250_dma *dma = p->dma;

	if (!dma->rx_tx_pending)
		return;
	dma->rx_tx_pending = false;
	if (serial8250_tx_ready(port))
		port->ops->start_tx(port);
}

/* PIO may service the FIFO, but wait for teardown before changing direction. */
static void serial8250_rx_dma_retire_work(struct work_struct *work)
{
	struct uart_8250_dma *dma = container_of(work, struct uart_8250_dma, rx_retire_work);
	struct uart_8250_port *p = dma->port;

	dmaengine_synchronize(dma->rxchan);
	scoped_guard(uart_port_lock_irqsave, &p->port) {
		dma->rx_terminating = false;
		if (dma->shutting_down)
			return;
		if (!dma->rx_tx_pending) {
			if (dma->rx_retired)
				dma->rx_retired(p);
			return;
		}
	}

	guard(serial8250_rpm)(p);
	guard(uart_port_lock_irqsave)(&p->port);
	if (!dma->shutting_down)
		serial8250_rx_dma_restart_tx(p);
}

static void serial8250_rx_dma_flush_work(struct work_struct *work)
{
	struct uart_8250_dma *dma = container_of(to_delayed_work(work),
						struct uart_8250_dma, rx_flush_work);
	struct uart_8250_port *p = dma->port;
	bool recover, restore_rx, timed_out = false, warn_pio = false;
	int pause_error = 0;
	int ret;

	scoped_guard(uart_port_lock_irqsave, &p->port) {
		/* Shutdown cancels this work and drains both channels. */
		if (dma->shutting_down || (!dma->rx_pause_pending &&
					   !(dma->rx_terminating && dma->rx_running)))
			return;

		if (!dma->rx_terminating) {
			ret = serial8250_rx_dma_try_flush(p);
			if (!dma->rx_terminating) {
				unsigned long now = jiffies;

				if (time_before(now, dma->rx_pause_deadline)) {
					serial8250_rx_dma_retry(dma, dma->rx_pause_deadline - now);
					return;
				}

				dma->rx_terminating = true;
				pause_error = ret;
				timed_out = true;
			}
			dma->rx_retry_delay = 0;
		}

		recover = dma->rx_running;
		restore_rx = recover || dma->rx_pause_pending;
	}
	if (timed_out)
		dev_warn(p->port.dev, "RX DMA pause timed out: %d; discarding pending data\n",
			 pause_error);

	if (recover) {
		ret = dmaengine_terminate_async(dma->rxchan);
		if (ret) {
			dev_err_ratelimited(p->port.dev, "failed to stop RX DMA: %d\n", ret);
			guard(uart_port_lock_irqsave)(&p->port);
			dma->rx_err = true;
			if (!dma->shutting_down)
				serial8250_rx_dma_retry(dma, HZ);
			return;
		}
	}
	dmaengine_synchronize(dma->rxchan);

	if (restore_rx)
		serial8250_rpm_get(p);
	scoped_guard(uart_port_lock_irqsave, &p->port) {
		dma->rx_pause_pending = false;
		dma->rx_terminating = false;
		dma->rx_running = 0;
		dma->rx_retry_delay = 0;
		if (dma->shutting_down || !restore_rx)
			break;

		if (dma->rx_clear_pending) {
			/* New output may already be in the transmit FIFO. */
			serial_out(p, UART_FCR, (p->fcr & ~UART_FCR_CLEAR_XMIT) |
						UART_FCR_CLEAR_RCVR);
			dma->rx_clear_pending = false;
		}

		/* Apply current enables, including any intervening stop_rx(). */
		if (dma->rx_recovered)
			dma->rx_recovered(p);
		serial8250_out_IER(p, p->ier);
		serial8250_rx_dma_restart_tx(p);
		warn_pio = dma->rx_err;
	}
	if (restore_rx)
		serial8250_rpm_put(p);
	if (warn_pio)
		dev_warn(p->port.dev, "RX DMA failed, using PIO\n");
}

int serial8250_tx_dma(struct uart_8250_port *p)
{
	struct uart_8250_dma		*dma = p->dma;
	struct tty_port			*tport = &p->port.state->port;
	struct uart_port		*up = &p->port;
	struct scatterlist		sgl[2];
	unsigned int			nents;
	int ret;

	if (dma->tx_state == UART8250_TX_PAUSED) {
		serial8250_tx_dma_resume(p);
		return 0;
	}

	if (up->x_char && dma->tx_state == UART8250_TX_RUNNING) {
		/* If DMA can't pause, completion will retry the priority byte. */
		if (!dma->shutting_down && !dma->divisor_pending && !dma->setting_termios &&
		    serial8250_tx_dma_pause(p))
			serial8250_tx_dma_resume(p);
		return 0;
	}

	if (serial8250_tx_dma_blocked(dma))
		return 0;
	/* Leave priority output and flow control to the ordinary THRE path. */
	if (dma->tx_pio && serial8250_tx_ready(up)) {
		ret = -EBUSY;
		goto err;
	}
	if (up->x_char && !(serial_lsr_in(p) & UART_LSR_THRE)) {
		/* Completion can leave the UART FIFO full after DMA goes idle. */
		dma->tx_err = 1;
		return -EBUSY;
	}
	if (up->x_char)
		uart_xchar_out(up, UART_TX);

	/* A delayed start can expire after TX is stopped or emptied. */
	if (uart_tx_stopped(&p->port) || kfifo_is_empty(&tport->xmit_fifo))
		return (p->em485 || (p->capabilities & UART_CAP_RPM)) ? -EBUSY : 0;

	/* The RZ/N1 UART signals the end of one DMA block at a time. */
	nents = dma->txconf.device_fc ? 1 : ARRAY_SIZE(sgl);
	ret = serial8250_tx_dma_submit(p, sgl, nents, UART_XMIT_SIZE);
	if (ret)
		goto err;
	serial8250_clear_THRI(p);
	dma->tx_err = 0;

	return 0;
err:
	dma->tx_err = 1;
	return ret;
}

/* The port lock protects the descriptor, but the barrier can sleep. */
static void serial8250_tx_dma_flush_work(struct work_struct *work)
{
	struct uart_8250_dma *dma = container_of(to_delayed_work(work), struct uart_8250_dma,
						 tx_flush_work);
	struct uart_8250_port *p = dma->port;
	bool sync, replay;
	int pm_err;

	scoped_guard(uart_port_lock_irqsave, &p->port) {
		if (dma->shutting_down)
			return;

		switch (dma->tx_state) {
		case UART8250_TX_IDLE:
		case UART8250_TX_RUNNING:
			return;
		case UART8250_TX_PAUSED:
			serial8250_tx_dma_resume(p);
			return;
		case UART8250_TX_STOP_FAILED:
			/* Termination may have lost the completion callback. */
			if (dmaengine_terminate_async(dma->txchan)) {
				schedule_delayed_work(&dma->tx_flush_work, msecs_to_jiffies(100));
				dev_err_ratelimited(p->port.dev, "retrying TX DMA termination\n");
				return;
			}
			dma->tx_paused = false;
			dma->tx_state = UART8250_TX_SYNCING;
			break;
		case UART8250_TX_SYNCING:
		case UART8250_TX_RESTART:
			break;
		}
		sync = dma->tx_state == UART8250_TX_SYNCING;
	}

	if (sync) {
		dmaengine_synchronize(dma->txchan);
		serial8250_tx_dma_sync_for_cpu(dma);
	}

	scoped_guard(uart_port_lock_irqsave, &p->port) {
		if (dma->shutting_down)
			return;
		if (sync) {
			serial8250_tx_dma_restore(p);
			dma->tx_state = UART8250_TX_RESTART;
		}
		if (dma->setting_termios)
			return;
		replay = dma->termios_pending;
	}

	if (replay && !uart_try_reapply_termios(&p->port)) {
		schedule_delayed_work(&dma->tx_flush_work, msecs_to_jiffies(10));
		return;
	}

	PM_RUNTIME_ACQUIRE_AUTOSUSPEND(p->port.dev, pm);
	pm_err = PM_RUNTIME_ACQUIRE_ERR(&pm);
	if (pm_err) {
		/* Keep the restart pending until registers are accessible. */
		guard(uart_port_lock_irqsave)(&p->port);
		if (!dma->shutting_down &&
		    (pm_err == -EAGAIN || pm_err == -EBUSY || pm_err == -EACCES))
			mod_delayed_work(system_percpu_wq, &dma->tx_flush_work,
					 msecs_to_jiffies(100));
		return;
	}
	scoped_guard(uart_port_lock_irqsave, &p->port) {
		if (dma->shutting_down || dma->setting_termios)
			return;
		if (p->rpm_suspended) {
			p->rpm_tx_pending = true;
			return;
		}

		dma->termios_pending = false;
		dma->tx_state = UART8250_TX_IDLE;
		/* Only direction control and TX runtime PM need a final idle IRQ. */
		serial8250_tx_dma_restart(p, p->em485 || (p->capabilities & UART_CAP_RPM));
	}

}

void serial8250_tx_dma_flush(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;
	int ret;

	if (!dma)
		return;

	/* A flush also cancels a start waiting for RX turnaround. */
	if (!p->port.x_char && kfifo_is_empty(&p->port.state->port.xmit_fifo))
		dma->rx_tx_pending = false;
	if (!serial8250_tx_dma_active(dma))
		return;

	/* The core reset the FIFO indices, but DMA may still read its storage. */
	if (!dma->tx_flushed) {
		kfifo_init(&p->port.state->port.xmit_fifo, dma->tx_spare, UART_XMIT_SIZE);
		dma->tx_flushed = true;
	}
	/* Terminating a paused transfer may remove the pause before it stops. */
	if (dma->shutting_down || p->tx_shutdown || dma->setting_termios)
		return;

	/* Termination can return before the transfer actually stops. */
	ret = dmaengine_terminate_async(dma->txchan);
	if (!ret)
		dma->tx_paused = false;
	dma->tx_state = ret ? UART8250_TX_STOP_FAILED : UART8250_TX_SYNCING;
	/* THRE cannot service TX while the worker owns cancellation. */
	serial8250_clear_THRI(p);

	/* Synchronization can sleep, but the caller holds the port lock. */
	dma->tx_check_cookie = !dma->txchan->device->device_synchronize;
	mod_delayed_work(system_percpu_wq, &dma->tx_flush_work, 0);
}

/* Preserve independent line discipline changes when the UART cannot switch. */
static void serial8250_restore_termios(struct uart_8250_port *up,
				       struct ktermios *termios, const struct ktermios *old)
{
	tcflag_t mask = IGNBRK | BRKINT | IGNPAR | PARMRK | INPCK;

	if (!old)
		return;

	termios->c_ispeed = old->c_ispeed;
	termios->c_ospeed = old->c_ospeed;
	termios->c_cflag = (termios->c_cflag & HUPCL) | (old->c_cflag & ~HUPCL);
	if (up->port.flags & UPF_SOFT_FLOW) {
		mask |= IXON | IXOFF | IXANY;
		termios->c_cc[VSTART] = old->c_cc[VSTART];
		termios->c_cc[VSTOP] = old->c_cc[VSTOP];
	}
	termios->c_iflag = (termios->c_iflag & ~mask) | (old->c_iflag & mask);
}

/*
 * A tty request must be validated now, using the immediately preceding
 * settings, without draining a transfer that may be waiting for CTS.
 * A clock or custom divisor update has no old settings to restore.
 */
bool serial8250_begin_termios(struct uart_8250_port *up, struct ktermios *termios,
			      const struct ktermios *old, bool clock_update)
{
	struct uart_8250_dma *dma = up->dma;

	if (!dma)
		return true;

	scoped_guard(uart_port_lock_irqsave, &up->port) {
		dma->termios_rejected = false;
		if (dma->shutting_down && (dma->ctx || dma->stop_failed)) {
			dma->termios_rejected = true;
			goto restore;
		}
		if (!dma->ctx)
			return true;
		if (clock_update && dma->termios_pending)
			return false;

		/* Clock-only updates bypass the variant's live setter. */
		if (!old && serial8250_tx_dma_running(up) &&
		    (clock_update || !dma->live_termios || serial8250_tx_dma_stopping(dma))) {
			dma->termios_pending = true;
			return false;
		}

		/* DLAB turns THR into the divisor latch on a shared register bank. */
		if (!dma->live_termios && serial8250_tx_dma_active(dma) &&
		    !serial8250_tx_dma_pause(up)) {
			dma->termios_rejected = true;
			goto restore;
		}
		dma->setting_termios = true;
		/* A PIO retry must also wait for the new software CTS state. */
		if (serial8250_clear_THRI(up))
			serial8250_tx_dma_defer(dma);
		if (!serial8250_tx_dma_stopping(dma)) {
			dma->termios_pending = false;
			return true;
		}
	}

	/* Wait for one stop attempt. The worker leaves the restart to us. */
	flush_delayed_work(&dma->tx_flush_work);
	scoped_guard(uart_port_lock_irqsave, &up->port) {
		if (dma->tx_state == UART8250_TX_RESTART) {
			dma->termios_pending = false;
			return true;
		}
		dma->setting_termios = false;
		dma->termios_rejected = true;
	}
restore:
	serial8250_restore_termios(up, termios, old);
	return false;
}

void serial8250_end_termios(struct uart_8250_port *up)
{
	struct uart_8250_dma *dma = up->dma;

	if (!dma)
		return;

	guard(uart_port_lock_irqsave)(&up->port);
	if (!dma->setting_termios)
		return;
	dma->setting_termios = false;

	/* A flush while paused redirected writers but could not unpause DMA. */
	if (dma->tx_flushed) {
		serial8250_tx_dma_flush(up);
	} else if (dma->tx_state == UART8250_TX_RESTART) {
		/* During replay the worker itself continues to the restart. */
		if (current_work() != &dma->tx_flush_work.work)
			mod_delayed_work(system_percpu_wq, &dma->tx_flush_work, 0);
	} else {
		serial8250_tx_dma_resume(up);
	}
}
EXPORT_SYMBOL_NS_GPL(serial8250_end_termios, "SERIAL_8250");

int serial8250_rx_dma_submit(struct uart_8250_dma *dma,
			     struct dma_async_tx_descriptor *desc)
{
	dma_async_tx_callback callback = dma_rx_complete;

	if (dma->rx_complete)
		callback = serial8250_rx_dma_callback;
	dmaengine_desc_set_callback(desc, callback, NULL, (void *)dma->ctx->id);
	dma->rx_cookie = dmaengine_submit(desc);
	return dma_submit_error(dma->rx_cookie);
}
EXPORT_SYMBOL_GPL(serial8250_rx_dma_submit);

int serial8250_rx_dma(struct uart_8250_port *p)
{
	struct uart_8250_dma		*dma = p->dma;
	struct dma_async_tx_descriptor	*desc;
	int				ret;

	if (dma->shutting_down || p->rx_stopped || dma->rx_running ||
	    serial8250_rx_dma_recovering(p))
		return 0;
	/* Keep draining via PIO until a half-duplex direction change starts. */
	if (dma->rx_err || dma->rx_terminating || dma->rx_tx_pending)
		return -EIO;

	desc = dmaengine_prep_slave_single(dma->rxchan, dma->rx_addr,
					   dma->rx_size, DMA_DEV_TO_MEM,
					   DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc)
		return -EBUSY;

	serial8250_do_prepare_rx_dma(p);
	ret = serial8250_rx_dma_submit(dma, desc);
	if (ret) {
		if (dma->finish_rx_dma)
			dma->finish_rx_dma(p);
		return ret;
	}

	dma->rx_running = 1;
	dma_async_issue_pending(dma->rxchan);

	return 0;
}

int serial8250_rx_dma_flush(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;
	int ret;

	lockdep_assert_held_once(&p->port.lock);

	if (!dma || !dma->rxchan ||
	    (dma->rx_dma != serial8250_rx_dma && !dma->flush_rx_dma))
		return 0;
	if (!serial8250_rx_dma_running(p))
		return serial8250_rx_dma_recovering(p) ? -EINPROGRESS : 0;
	/* A late interrupt must not hand a still-active receiver to PIO. */
	if (dma->shutting_down)
		return -ESHUTDOWN;
	if (dma->rx_terminating)
		return -EIO;
	if (dma->rx_pause_pending) {
		/* Suspend owns the last chance to collect a completed transfer. */
		if (READ_ONCE(p->port.suspended))
			return serial8250_rx_dma_try_flush(p);
		return -EAGAIN;
	}

	if (dma->finish_rx_dma)
		dma->finish_rx_dma(p);
	ret = serial8250_rx_dma_try_flush(p);
	if (ret) {
		queue_delayed_work(system_freezable_wq, &dma->rx_flush_work, 0);
	} else if (dma->rxchan->device->device_synchronize) {
		queue_work(system_freezable_wq, &dma->rx_retire_work);
	} else {
		/* No sleepable provider barrier. Callbacks check the live cookie. */
		dma->rx_terminating = false;
	}
	return ret;
}
EXPORT_SYMBOL_GPL(serial8250_rx_dma_flush);

static struct workqueue_struct *serial8250_dma_wq;

static void serial8250_dma_reset_state(struct uart_8250_dma *dma)
{
	dma->tx_state = UART8250_TX_IDLE;
	dma->tx_paused = false;
	dma->tx_check_cookie = false;
	dma->tx_flushed = false;
	dma->termios_pending = false;
	dma->termios_rejected = false;
	dma->setting_termios = false;
	dma->rx_running = 0;
	dma->rx_terminating = false;
	dma->rx_pause_pending = false;
	dma->rx_retry_delay = 0;
	dma->rx_clear_pending = false;
	dma->rx_tx_pending = false;
	dma->rx_err = false;
}

int serial8250_request_dma(struct uart_8250_port *p)
{
	struct uart_8250_dma	*dma = p->dma;
	struct device *rx_dev;
	struct device *tx_dev;
	phys_addr_t rx_dma_addr = dma->rx_dma_addr ?
				  dma->rx_dma_addr : p->port.mapbase;
	phys_addr_t tx_dma_addr = dma->tx_dma_addr ?
				  dma->tx_dma_addr : p->port.mapbase;
	dma_cap_mask_t		mask;
	struct dma_slave_caps	caps;
	int			ret;

	if (!serial8250_dma_wq)
		return -ENODEV;

	/* Default slave configuration parameters */
	dma->rxconf.direction		= DMA_DEV_TO_MEM;
	dma->rxconf.src_addr_width	= DMA_SLAVE_BUSWIDTH_1_BYTE;
	dma->rxconf.src_addr		= rx_dma_addr + UART_RX;

	dma->txconf.direction		= DMA_MEM_TO_DEV;
	dma->txconf.dst_addr_width	= DMA_SLAVE_BUSWIDTH_1_BYTE;
	dma->txconf.dst_addr		= tx_dma_addr + UART_TX;

	dma_cap_zero(mask);
	dma_cap_set(DMA_SLAVE, mask);

	/* Get a channel for RX */
	dma->rxchan = dma_request_slave_channel_compat(mask,
						       dma->fn, dma->rx_param,
						       p->port.dev, "rx");
	if (!dma->rxchan)
		return -ENODEV;

	/* 8250 rx dma requires dmaengine driver to support pause/terminate */
	ret = dma_get_slave_caps(dma->rxchan, &caps);
	if (ret)
		goto release_rx;
	if (!caps.cmd_pause || !caps.cmd_terminate ||
	    caps.residue_granularity == DMA_RESIDUE_GRANULARITY_DESCRIPTOR) {
		ret = -EINVAL;
		goto release_rx;
	}

	ret = dmaengine_slave_config(dma->rxchan, &dma->rxconf);
	if (ret)
		goto release_rx;

	/* Get a channel for TX */
	dma->txchan = dma_request_slave_channel_compat(mask,
						       dma->fn, dma->tx_param,
						       p->port.dev, "tx");
	if (!dma->txchan) {
		ret = -ENODEV;
		goto release_rx;
	}

	/* 8250 tx dma requires dmaengine driver to support terminate */
	ret = dma_get_slave_caps(dma->txchan, &caps);
	if (ret)
		goto err;
	if (!caps.cmd_terminate) {
		ret = -EINVAL;
		goto err;
	}

	/*
	 * A shared register bank needs reversible pause for line changes.
	 * Live-bank variants can keep TX DMA and defer priority output until
	 * the current descriptor completes when pause is unavailable.
	 */
	dma->tx_pio = !dma->live_termios && (!caps.cmd_pause || !caps.cmd_resume);

	ret = dmaengine_slave_config(dma->txchan, &dma->txconf);
	if (ret)
		goto err;

	rx_dev = dmaengine_get_dma_device(dma->rxchan);
	tx_dev = dmaengine_get_dma_device(dma->txchan);

	dma->ctx = kzalloc_obj(*dma->ctx);
	if (!dma->ctx) {
		ret = -ENOMEM;
		goto err;
	}
	dma->ctx->owner = p;
	refcount_set(&dma->ctx->refs, 1);
	init_completion(&dma->ctx->drained);

	/* RX buffer */
	if (!dma->rx_size)
		dma->rx_size = PAGE_SIZE;

	dma->rx_buf = dma_alloc_coherent(rx_dev, dma->rx_size, &dma->rx_addr,
					 GFP_KERNEL);
	if (!dma->rx_buf) {
		ret = -ENOMEM;
		goto free_ctx;
	}

	/* flush_buffer cannot allocate under the port lock. */
	dma->tx_spare = kmalloc(UART_XMIT_SIZE, GFP_KERNEL);
	if (!dma->tx_spare) {
		ret = -ENOMEM;
		goto free_rx;
	}

	dma->tx_addr = dma_map_single(tx_dev, p->port.state->port.xmit_buf,
				      UART_XMIT_SIZE, DMA_TO_DEVICE);
	if (dma_mapping_error(tx_dev, dma->tx_addr)) {
		kfree(dma->tx_spare);
		dma->tx_spare = NULL;
		ret = -ENOMEM;
		goto free_rx;
	}
	dma_sync_single_for_cpu(tx_dev, dma->tx_addr, UART_XMIT_SIZE, DMA_TO_DEVICE);

	ret = serial8250_dma_publish(p);
	if (ret) {
		dma_unmap_single(tx_dev, dma->tx_addr, UART_XMIT_SIZE, DMA_TO_DEVICE);
		kfree(dma->tx_spare);
		dma->tx_spare = NULL;
		goto free_rx;
	}

	dma->port = p;
	INIT_DELAYED_WORK(&dma->tx_flush_work, serial8250_tx_dma_flush_work);
	INIT_DELAYED_WORK(&dma->rx_flush_work, serial8250_rx_dma_flush_work);
	INIT_WORK(&dma->rx_retire_work, serial8250_rx_dma_retire_work);

	scoped_guard(uart_port_lock_irqsave, &p->port) {
		serial8250_dma_reset_state(dma);
		dma->shutting_down = false;
		dma->stop_failed = false;
	}
	dev_dbg_ratelimited(p->port.dev, "got both dma channels\n");

	return 0;
free_rx:
	dma_free_coherent(rx_dev, dma->rx_size, dma->rx_buf, dma->rx_addr);
free_ctx:
	kfree(dma->ctx);
	dma->ctx = NULL;
err:
	dma_release_channel(dma->txchan);
release_rx:
	dma_release_channel(dma->rxchan);
	dma->rxchan = NULL;
	dma->txchan = NULL;
	dma->rx_buf = NULL;
	return ret;
}
EXPORT_SYMBOL_GPL(serial8250_request_dma);

static LIST_HEAD(serial8250_dma_pending);
static DEFINE_SPINLOCK(serial8250_dma_lock);

/* TIOCSSERIAL can leave a stale value in the unused address field. */
static resource_size_t serial8250_dma_mapbase(const struct uart_port *port)
{
	return uart_iotype_mmio(port->iotype) ? port->mapbase : 0;
}

static unsigned long serial8250_dma_iobase(const struct uart_port *port)
{
	return uart_iotype_io(port->iotype) ? port->iobase : 0;
}

/* Compare distances so the end of a range cannot wrap. */
static bool serial8250_dma_overlap(u64 a, unsigned int size_a, u64 b, unsigned int size_b)
{
	if (!a || !b)
		return false;
	return a < b ? b - a < size_a : a - b < size_b;
}

bool serial8250_dma_busy(const struct uart_port *port)
{
	resource_size_t mapbase = serial8250_dma_mapbase(port);
	unsigned long iobase = serial8250_dma_iobase(port);
	struct serial8250_dma_ctx *ctx;
	unsigned int size;

	/* No failed stops is the common case, including on PIO-only ports. */
	if (list_empty(&serial8250_dma_pending))
		return false;

	size = serial8250_port_size(port);
	guard(spinlock)(&serial8250_dma_lock);
	list_for_each_entry(ctx, &serial8250_dma_pending, node) {
		if (!ctx->owner)
			continue;
		if (&ctx->owner->port == port)
			return true;
		if (serial8250_dma_overlap(mapbase, size, ctx->mapbase, ctx->port_size))
			return true;
		if (serial8250_dma_overlap(iobase, size, ctx->iobase, ctx->port_size))
			return true;
		if (!mapbase && !iobase && port->dev == ctx->dev)
			return true;
	}
	return false;
}
EXPORT_SYMBOL_GPL(serial8250_dma_busy);

/*
 * ->release_port() can run before a failed stop completes. Hand off the
 * physical reservation under the same lock that disconnects the owner.
 * The CPU mapping can go away as soon as serial core detaches the port.
 */
bool serial8250_dma_hold_region(struct uart_8250_port *up)
{
	struct serial8250_dma_ctx *ctx;

	if (!READ_ONCE(up->dma_pending))
		return false;

	guard(spinlock)(&serial8250_dma_lock);
	list_for_each_entry(ctx, &serial8250_dma_pending, node) {
		if (ctx->owner == up) {
			ctx->region_held = true;
			return true;
		}
	}
	return false;
}

static bool serial8250_dma_device_busy(struct device *dev)
{
	struct serial8250_dma_ctx *ctx;

	guard(spinlock)(&serial8250_dma_lock);
	list_for_each_entry(ctx, &serial8250_dma_pending, node)
		if (ctx->dev == dev)
			return true;
	return false;
}

void serial8250_dma_wait(struct device *dev)
{
	struct serial8250_dma_ctx *ctx;
	bool pending = false;

	/* Don't inherit a long close-time retry delay on removal. */
	scoped_guard(spinlock, &serial8250_dma_lock) {
		list_for_each_entry(ctx, &serial8250_dma_pending, node) {
			if (ctx->dev != dev)
				continue;
			pending = true;
			if (ctx->detaching)
				continue;
			ctx->detaching = true;
			/* A running or finished worker must not be queued again. */
			if (cancel_delayed_work(&ctx->retry))
				queue_delayed_work(serial8250_dma_wq, &ctx->retry, 0);
		}
	}
	if (!pending)
		return;

	/* A device reference alone does not pin its managed resources. */
	while (!wait_var_event_timeout(dev, !serial8250_dma_device_busy(dev), 60 * HZ))
		dev_warn(dev, "Waiting for DMA to stop before removing UART\n");
}
EXPORT_SYMBOL_GPL(serial8250_dma_wait);

/* Release each direction as soon as the provider has drained it. */
static bool serial8250_dma_stop(struct serial8250_dma_ctx *ctx, struct device *dev)
{
	int rx = ctx->rxchan ? dmaengine_terminate_sync(ctx->rxchan) : 0;
	int tx = ctx->txchan ? dmaengine_terminate_sync(ctx->txchan) : 0;

	/*
	 * Let completed TX advance the FIFO retained across suspend. On
	 * the first stop disconnect both directions before freeing either.
	 * Retries have no published callback target.
	 */
	if (dev) {
		xa_erase(&serial8250_dma_contexts, ctx->id);
		serial8250_dma_put(ctx);
		wait_for_completion(&ctx->drained);
	}

	if (ctx->rxchan && !rx) {
		dma_free_coherent(dmaengine_get_dma_device(ctx->rxchan), ctx->rx_size,
				  ctx->rx_buf, ctx->rx_addr);
		dma_release_channel(ctx->rxchan);
		ctx->rxchan = NULL;
	}

	if (ctx->txchan && !tx) {
		dma_unmap_single(dmaengine_get_dma_device(ctx->txchan), ctx->tx_addr,
				 UART_XMIT_SIZE, DMA_TO_DEVICE);
		dma_release_channel(ctx->txchan);
		ctx->txchan = NULL;
		kfree(ctx->tx_buf);
	}

	if ((rx || tx) && dev)
		dev_err(dev, "DMA stop failed (RX %d, TX %d), deferring cleanup\n", rx, tx);
	return !rx && !tx;
}

static void serial8250_dma_finish(struct serial8250_dma_ctx *ctx)
{
	struct uart_state *state = ctx->state;
	struct uart_8250_port *up = ctx->owner;

	/*
	 * Unregister waits for the pending entry before releasing the driver.
	 * The line may already have been detached or returned to ISA, though.
	 * Serialize with uart_change_pm() until the busy check can pass.
	 */
	bool same_port;

	guard(mutex)(&state->port.mutex);
	same_port = state->uart_port == &up->port && up->port.dev == ctx->dev &&
		    !(up->port.flags & UPF_DEAD);
	if (same_port) {
		scoped_guard(uart_port_lock_irqsave, &up->port)
			ctx->dma->stop_failed = false;

		/* Replay only the skipped register write, not the PM put. */
		if (state->pm_state == UART_PM_STATE_OFF) {
			if (ctx->dma->set_sleep)
				ctx->dma->set_sleep(up, 1);
			/* EFR bank changes can raise BUSY after IRQ teardown. */
			else if (!(up->capabilities & UART_CAP_EFR))
				serial8250_set_sleep(up, 1);
		}
	}

	pm_runtime_put(ctx->dev);

	/* Allow PM changes, but keep unregister waiting for the mutex release. */
	spin_lock(&serial8250_dma_lock);
	if (ctx->region_held) {
		/* Keep the slot and its address busy through resource release. */
		spin_unlock(&serial8250_dma_lock);
		if (ctx->mapbase)
			release_mem_region(ctx->mapbase, ctx->port_size);
		else
			release_region(ctx->iobase, ctx->port_size);
		spin_lock(&serial8250_dma_lock);
	}
	WRITE_ONCE(up->dma_pending, false);
	ctx->owner = NULL;
	spin_unlock(&serial8250_dma_lock);

	/* Retry a console attach that close or failed suspend had to defer. */
	if (same_port && !tty_port_initialized(&state->port) &&
	    !tty_port_suspended(&state->port))
		serial8250_console_tty_busy(up, false);
}

static void serial8250_dma_retry(struct work_struct *work)
{
	struct serial8250_dma_ctx *ctx;

	ctx = container_of(to_delayed_work(work), struct serial8250_dma_ctx, retry);
	if (!serial8250_dma_stop(ctx, NULL)) {
		guard(spinlock)(&serial8250_dma_lock);
		ctx->delay = ctx->detaching ? HZ : min(ctx->delay * 2, 60UL * HZ);
		queue_delayed_work(serial8250_dma_wq, &ctx->retry, ctx->delay);
		return;
	}

	dev_info(ctx->dev, "DMA channels released after retry\n");
	serial8250_dma_finish(ctx);
	scoped_guard(spinlock, &serial8250_dma_lock)
		list_del(&ctx->node);
	/* Pair with prepare_to_wait_event() in wait_var_event_timeout(). */
	smp_mb();
	wake_up_var(ctx->dev);
	put_device(ctx->dev);
	kfree_rcu(ctx, rcu);
	module_put(THIS_MODULE);
}

static int __init serial8250_dma_init(void)
{
	serial8250_dma_wq = alloc_workqueue("8250_dma", WQ_UNBOUND, 0);
	return serial8250_dma_wq ? 0 : -ENOMEM;
}
subsys_initcall(serial8250_dma_init);

/* Wait for the worker which dropped the last 8250_base reference. */
static void __exit serial8250_dma_exit(void)
{
	destroy_workqueue(serial8250_dma_wq);
}
module_exit(serial8250_dma_exit);

static void serial8250_rx_dma_final_flush(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;
	ktime_t deadline = ktime_add_ms(ktime_get(), 20);
	s64 remaining;
	int ret = -ETIMEDOUT;

	/* The worker is stopped; a still-live tty needs its completed prefix. */
	for (;;) {
		{
			guard(uart_port_lock_irqsave)(&p->port);

			if (!dma->rx_running || dma->rx_terminating)
				return;
			if (ktime_compare(ktime_get(), deadline) >= 0)
				break;
			ret = serial8250_rx_dma_try_flush(p);
			if (!dma->rx_running || dma->rx_terminating)
				return;
			if (time_after_eq(jiffies, dma->rx_pause_deadline))
				break;
		}
		remaining = ktime_us_delta(deadline, ktime_get());
		if (remaining <= 0)
			break;
		usleep_range(min_t(s64, 5000, remaining), min_t(s64, 10000, remaining));
	}

	dev_warn(p->port.dev,
		 "RX DMA pause timed out during shutdown: %d; pending data may be lost\n",
		 ret);
}

bool serial8250_release_dma(struct uart_8250_port *p, bool keep_rx)
{
	struct uart_8250_dma *dma = p->dma;
	struct serial8250_dma_ctx *ctx;
	bool done;

	if (!dma || !dma->ctx)
		return true;

	cancel_delayed_work_sync(&dma->tx_flush_work);
	cancel_delayed_work_sync(&dma->rx_flush_work);
	cancel_work_sync(&dma->rx_retire_work);
	if (keep_rx)
		serial8250_rx_dma_final_flush(p);

	ctx = dma->ctx;
	ctx->dma = dma;
	ctx->rxchan = dma->rxchan;
	ctx->rx_addr = dma->rx_addr;
	ctx->rx_buf = dma->rx_buf;
	ctx->rx_size = dma->rx_size;
	ctx->txchan = dma->txchan;
	ctx->tx_addr = dma->tx_addr;

	done = serial8250_dma_stop(ctx, p->port.dev);

	scoped_guard(uart_port_lock_irqsave, &p->port) {
		dma->stop_failed = !done;
		dma->ctx = NULL;
		dma->rxchan = NULL;
		dma->rx_buf = NULL;
		dma->txchan = NULL;
		if (ctx->txchan)
			ctx->tx_buf = uart_xmit_detach(&p->port);
		else
			serial8250_tx_dma_restore(p);
		serial8250_dma_reset_state(dma);
	}

	kfree(dma->tx_spare);
	dma->tx_spare = NULL;

	if (done) {
		kfree_rcu(ctx, rcu);
		return true;
	}

	/* Pin the DMA slave and callback code until the last retry. */
	ctx->dev = get_device(p->port.dev);
	ctx->state = p->port.state;
	pm_runtime_get_noresume(ctx->dev);
	ctx->mapbase = serial8250_dma_mapbase(&p->port);
	ctx->iobase = serial8250_dma_iobase(&p->port);
	ctx->port_size = serial8250_port_size(&p->port);
	__module_get(THIS_MODULE);
	ctx->delay = HZ;
	INIT_DELAYED_WORK(&ctx->retry, serial8250_dma_retry);
	scoped_guard(spinlock, &serial8250_dma_lock) {
		WRITE_ONCE(p->dma_pending, true);
		list_add(&ctx->node, &serial8250_dma_pending);
		queue_delayed_work(serial8250_dma_wq, &ctx->retry, ctx->delay);
	}
	return false;
}
EXPORT_SYMBOL_GPL(serial8250_release_dma);
