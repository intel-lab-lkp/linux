// SPDX-License-Identifier: GPL-2.0+
/*
 * 8250_dma.c - DMA Engine API support for 8250.c
 *
 * Copyright (C) 2013 Intel Corporation
 */
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/serial_reg.h>
#include <linux/dma-mapping.h>

#include "8250.h"

/* Descriptors can outlive both the port and its low-level driver. */
struct serial8250_dma_ctx {
	struct uart_8250_port __rcu *port;

	/* State needed to release each mapping even after port removal. */
	struct list_head node;
	unsigned long next_retry;
	unsigned long delay;
	struct device *dev;
	resource_size_t mapbase;
	unsigned long iobase;
	struct dma_chan *rxchan;
	struct dma_chan *txchan;
	void *rx_buf;
	size_t rx_size;
	dma_addr_t rx_addr;
	u8 *tx_buf;
	dma_addr_t tx_addr;
};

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
	struct serial8250_dma_ctx *ctx = param;
	struct uart_8250_port *p;
	struct uart_8250_dma *dma;

	guard(rcu)();
	p = rcu_dereference(ctx->port);
	if (!p)
		return;
	dma = p->dma;

	guard(uart_port_lock_irqsave)(&p->port);

	if (dma->tx_terminating) {
		/* A normal completion can race a failed termination. */
		if (dma->tx_retry) {
			p->port.icount.tx += dma->tx_size;
			dma->tx_retry = false;
		}
		return;
	}
	if (!dma->tx_running)
		return;

	serial8250_tx_dma_sync_for_cpu(dma);
	dma->tx_running = 0;

	if (dma->tx_flushed) {
		p->port.icount.tx += dma->tx_size;
		serial8250_tx_dma_restore(p);
	} else {
		uart_xmit_advance(&p->port, dma->tx_size);
		uart_write_wakeup_if_needed(&p->port);
	}

	serial8250_tx_dma_restart(p, dma->tx_dma == serial8250_tx_dma);
}

int serial8250_tx_dma_submit(struct uart_8250_port *p, struct dma_async_tx_descriptor *desc)
{
	struct uart_8250_dma *dma = p->dma;
	int ret;

	dma->tx_running = 1;
	dmaengine_desc_set_callback(desc, serial8250_tx_dma_callback, NULL, dma->ctx);
	dma->tx_cookie = dmaengine_submit(desc);
	ret = dma_submit_error(dma->tx_cookie);
	if (ret) {
		serial8250_tx_dma_sync_for_cpu(dma);
		dma->tx_running = 0;
		return ret;
	}

	dma_async_issue_pending(dma->txchan);
	return 0;
}
EXPORT_SYMBOL_GPL(serial8250_tx_dma_submit);

void serial8250_tx_dma_sync_buffer(struct uart_8250_port *p,
				   struct scatterlist *sgl, unsigned int nents)
{
	struct uart_8250_dma *dma = p->dma;
	struct device *dev = dmaengine_get_dma_device(dma->txchan);
	struct scatterlist *sg;
	unsigned int i;

	/* DMA reads the FIFO directly; its occupied ranges remain reserved. */
	dma->tx_offset = sg_dma_address(sgl) - dma->tx_addr;
	for_each_sg(sgl, sg, nents, i) {
		size_t offset = sg_dma_address(sg) - dma->tx_addr;

		dma_sync_single_range_for_device(dev, dma->tx_addr, offset,
						 sg_dma_len(sg), DMA_TO_DEVICE);
	}
}
EXPORT_SYMBOL_GPL(serial8250_tx_dma_sync_buffer);

/*
 * Some controllers (notably classic DW DMA) can invoke the callback
 * inline from tx_status(). The caller already owns the port lock and
 * handles that completion. A callback on another CPU must still wait.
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

static void serial8250_dma_synchronize(struct dma_chan *chan)
{
	if (chan->device->device_synchronize)
		dmaengine_synchronize(chan);
	else
		/* A tasklet may have detached a completion before termination. */
		synchronize_rcu();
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
		if (!dma->rx_pause_pending) {
			dma->rx_pause_pending = true;
			dma->rx_pause_deadline = jiffies + HZ;
			serial8250_out_IER(p, p->ier);
		}
		return ret;
	}
	/* Some providers still report IN_PROGRESS after a successful pause. */
	serial8250_rx_dma_copy(p, &state);
	dma->rx_terminating = true;
	ret = dmaengine_terminate_async(dma->rxchan);
	if (ret)
		goto recover;

	/* DMA released the FIFO; retain the buffer until callbacks retire. */
	dma->rx_running = 0;
	return 0;

recover:
	serial8250_rx_dma_recover(p);
	return ret;
}

void serial8250_rx_dma_callback(void *param)
{
	struct serial8250_dma_ctx *ctx = param;
	struct uart_8250_port *p;

	guard(rcu)();
	p = rcu_dereference(ctx->port);
	if (!p)
		return;

	guard(uart_port_lock_check_sysrq_irqsave)(&p->port);

	if (!p->dma->shutting_down)
		p->dma->rx_complete(p);
}
EXPORT_SYMBOL_GPL(serial8250_rx_dma_callback);

static void dma_rx_complete(void *param)
{
	struct serial8250_dma_ctx *ctx = param;
	struct uart_8250_port *p;
	struct uart_8250_dma *dma;
	struct dma_tx_state state;
	enum dma_status status;

	guard(rcu)();
	p = rcu_dereference(ctx->port);
	if (!p)
		return;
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

static void serial8250_rx_dma_flush_work(struct work_struct *work)
{
	struct uart_8250_dma *dma = container_of(to_delayed_work(work),
						struct uart_8250_dma, rx_flush_work);
	struct uart_8250_port *p = dma->port;
	bool recover, restore_rx;
	int ret;

	scoped_guard(uart_port_lock_irqsave, &p->port) {
		/* Shutdown cancels this work and drains both channels. */
		if (dma->shutting_down || (!dma->rx_pause_pending && !dma->rx_terminating))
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
				dev_warn_ratelimited(p->port.dev,
						     "RX DMA pause timed out: %d; discarding pending data\n",
						     ret);
			}
			dma->rx_retry_delay = 0;
		}

		recover = dma->rx_running;
		restore_rx = recover || dma->rx_pause_pending;
	}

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
	serial8250_dma_synchronize(dma->rxchan);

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
		if (dma->rx_tx_pending) {
			dma->rx_tx_pending = false;
			if (p->port.x_char || (!uart_tx_stopped(&p->port) &&
			    !kfifo_is_empty(&p->port.state->port.xmit_fifo)))
				p->port.ops->start_tx(&p->port);
		}
		if (dma->rx_err)
			dev_warn(p->port.dev, "RX DMA failed, using PIO\n");
	}
	if (restore_rx)
		serial8250_rpm_put(p);
}

int serial8250_tx_dma(struct uart_8250_port *p)
{
	struct uart_8250_dma		*dma = p->dma;
	struct tty_port			*tport = &p->port.state->port;
	struct dma_async_tx_descriptor	*desc;
	struct uart_port		*up = &p->port;
	struct scatterlist		*sg;
	struct scatterlist		sgl[2];
	unsigned int			nents;
	int i;
	int ret;

	if (dma->shutting_down || dma->tx_terminating)
		return 0;

	if (dma->tx_running) {
		if (up->x_char) {
			dmaengine_pause(dma->txchan);
			uart_xchar_out(up, UART_TX);
			dmaengine_resume(dma->txchan);
		}
		return 0;
	} else if (up->x_char) {
		uart_xchar_out(up, UART_TX);
	}

	/* A delayed start can expire after TX is stopped or emptied. */
	if (uart_tx_stopped(&p->port) || kfifo_is_empty(&tport->xmit_fifo))
		return p->em485 ? -EBUSY : 0;

	/* The RZ/N1 UART signals the end of one DMA block at a time. */
	nents = dma->txconf.device_fc ? 1 : ARRAY_SIZE(sgl);
	sg_init_table(sgl, nents);
	ret = kfifo_dma_out_prepare_mapped(&tport->xmit_fifo, sgl, nents,
					   UART_XMIT_SIZE, dma->tx_addr);

	dma->tx_size = 0;

	for_each_sg(sgl, sg, ret, i)
		dma->tx_size += sg_dma_len(sg);

	desc = dmaengine_prep_slave_sg(dma->txchan, sgl, ret,
				       DMA_MEM_TO_DEV,
				       DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc) {
		ret = -EBUSY;
		goto err;
	}

	/* The provider may start a queued transfer as soon as we submit it. */
	serial8250_tx_dma_sync_buffer(p, sgl, ret);
	serial8250_do_prepare_tx_dma(p);

	ret = serial8250_tx_dma_submit(p, desc);
	if (ret)
		goto err;
	serial8250_clear_THRI(p);
	dma->tx_err = 0;

	return 0;
err:
	dma->tx_err = 1;
	return ret;
}

static void serial8250_tx_dma_flush_work(struct work_struct *work)
{
	struct uart_8250_dma *dma = container_of(to_delayed_work(work), struct uart_8250_dma,
						 tx_flush_work);
	struct uart_8250_port *p = dma->port;
	bool replay;

	/* A failed stop may have discarded the descriptor and its callback. */
	scoped_guard(uart_port_lock_irqsave, &p->port) {
		if (dma->shutting_down)
			return;
		if (dma->tx_retry && dmaengine_terminate_async(dma->txchan)) {
			dev_err_ratelimited(p->port.dev, "retrying TX DMA termination\n");
			schedule_delayed_work(&dma->tx_flush_work, msecs_to_jiffies(100));
			return;
		}
		dma->tx_retry = false;
	}

	serial8250_dma_synchronize(dma->txchan);

	/* Keep TX fenced, but DLAB is safe once the channel is quiescent. */
	scoped_guard(uart_port_lock_irqsave, &p->port) {
		if (dma->shutting_down)
			return;
		dma->tx_paused_for_flush = true;
		replay = dma->termios_pending;
	}
	if (replay && !uart_try_reapply_termios(&p->port)) {
		schedule_delayed_work(&dma->tx_flush_work, msecs_to_jiffies(10));
		return;
	}
	serial8250_tx_dma_sync_for_cpu(dma);

	guard(serial8250_rpm)(p);
	guard(uart_port_lock_irqsave)(&p->port);
	dma->termios_pending = false;
	dma->tx_terminating = false;
	dma->tx_paused_for_flush = false;
	serial8250_tx_dma_restore(p);

	/* Only direction control and TX runtime PM need a final idle IRQ. */
	serial8250_tx_dma_restart(p, p->em485 || (p->capabilities & UART_CAP_RPM));
}

void serial8250_tx_dma_flush(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;
	bool paused;

	if (!dma->tx_running)
		return;

	/* The core reset the FIFO indices, but DMA may still read its storage. */
	if (!dma->tx_flushed) {
		kfifo_init(&p->port.state->port.xmit_fifo, dma->tx_spare, UART_XMIT_SIZE);
		dma->tx_flushed = true;
	}
	if (dma->shutting_down || p->tx_shutdown || dma->setting_termios)
		return;

	/* Keep the divisor latch accessible while cancellation drains. */
	paused = p->rs485_start_tx && !dmaengine_pause(dma->txchan);
	dma->tx_retry = dmaengine_terminate_async(dma->txchan) != 0;
	if (dma->tx_retry && paused) {
		dmaengine_resume(dma->txchan);
		paused = false;
	}

	/* Synchronization can sleep, but the caller holds the port lock. */
	dma->tx_running = 0;
	dma->tx_paused_for_flush = paused;
	dma->tx_terminating = true;
	schedule_delayed_work(&dma->tx_flush_work, 0);
}

int serial8250_rx_dma(struct uart_8250_port *p)
{
	struct uart_8250_dma		*dma = p->dma;
	struct dma_async_tx_descriptor	*desc;

	if (dma->shutting_down || dma->rx_running)
		return 0;
	/* A retiring transfer has released the FIFO, but not its buffer. */
	if (dma->rx_err || dma->rx_terminating)
		return -EIO;

	desc = dmaengine_prep_slave_single(dma->rxchan, dma->rx_addr,
					   dma->rx_size, DMA_DEV_TO_MEM,
					   DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc)
		return -EBUSY;

	serial8250_do_prepare_rx_dma(p);
	dmaengine_desc_set_callback(desc, dma_rx_complete, NULL, dma->ctx);

	dma->rx_cookie = dmaengine_submit(desc);
	if (dma_submit_error(dma->rx_cookie)) {
		if (dma->finish_rx_dma)
			dma->finish_rx_dma(p);
		return dma->rx_cookie;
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

	if (!serial8250_rx_dma_running(p))
		return 0;
	/* A late interrupt must not hand a still-active receiver to PIO. */
	if (dma->shutting_down)
		return -ESHUTDOWN;
	if (dma->rx_terminating)
		return -EIO;
	if (dma->flush_rx_dma) {
		ret = dma->flush_rx_dma(p);
		if (ret)
			serial8250_rx_dma_recover(p);
		else
			dma->rx_terminating = true;
		queue_delayed_work(system_freezable_wq, &dma->rx_flush_work, 0);
		return ret;
	}
	if (dma->rx_pause_pending) {
		/* Suspend owns the last chance to collect a completed transfer. */
		if (p->port.suspended)
			return serial8250_rx_dma_try_flush(p);
		return -EAGAIN;
	}

	if (dma->finish_rx_dma)
		dma->finish_rx_dma(p);
	ret = serial8250_rx_dma_try_flush(p);
	queue_delayed_work(system_freezable_wq, &dma->rx_flush_work, 0);
	return ret;
}
EXPORT_SYMBOL_GPL(serial8250_rx_dma_flush);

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
	RCU_INIT_POINTER(dma->ctx->port, p);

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

	dma->port = p;
	INIT_DELAYED_WORK(&dma->tx_flush_work, serial8250_tx_dma_flush_work);
	INIT_DELAYED_WORK(&dma->rx_flush_work, serial8250_rx_dma_flush_work);

	scoped_guard(uart_port_lock_irqsave, &p->port) {
		dma->tx_terminating = false;
		dma->tx_retry = false;
		dma->tx_paused_for_flush = false;
		dma->tx_flushed = false;
		dma->termios_pending = false;
		dma->rx_terminating = false;
		dma->rx_pause_pending = false;
		dma->rx_retry_delay = 0;
		dma->rx_clear_pending = false;
		dma->rx_tx_pending = false;
		dma->rx_err = false;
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
	return ret;
}
EXPORT_SYMBOL_GPL(serial8250_request_dma);

static LIST_HEAD(serial8250_dma_pending);
static DEFINE_SPINLOCK(serial8250_dma_lock);
static DECLARE_WAIT_QUEUE_HEAD(serial8250_dma_waiters);

bool serial8250_dma_busy(const struct uart_port *port)
{
	struct serial8250_dma_ctx *ctx;

	guard(spinlock)(&serial8250_dma_lock);
	list_for_each_entry(ctx, &serial8250_dma_pending, node) {
		if (port->mapbase && port->mapbase == ctx->mapbase)
			return true;
		if (port->iobase && port->iobase == ctx->iobase)
			return true;
		if (!port->mapbase && !port->iobase && port->dev == ctx->dev)
			return true;
	}
	return false;
}
EXPORT_SYMBOL_GPL(serial8250_dma_busy);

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
	/* A device reference alone does not pin its managed resources. */
	wait_event(serial8250_dma_waiters, !serial8250_dma_device_busy(dev));
}
EXPORT_SYMBOL_GPL(serial8250_dma_wait);

/* Release each direction as soon as the provider has drained it. */
static bool serial8250_dma_stop(struct serial8250_dma_ctx *ctx, struct device *dev)
{
	int rx = ctx->rxchan ? dmaengine_terminate_sync(ctx->rxchan) : 0;
	int tx = ctx->txchan ? dmaengine_terminate_sync(ctx->txchan) : 0;
	bool disconnect = dev && (rx || tx);

	/* Let completed TX advance the FIFO retained across suspend. */
	if (disconnect)
		RCU_INIT_POINTER(ctx->port, NULL);

	/*
	 * A failed stop can leave readers of ctx->port. Providers without
	 * device_synchronize can also have a tasklet between dropping the
	 * channel lock and entering the callback, even on a successful stop.
	 * Wait before releasing channels, callback storage or module text.
	 */
	if (disconnect ||
	    (ctx->rxchan && !rx && !ctx->rxchan->device->device_synchronize) ||
	    (ctx->txchan && !tx && !ctx->txchan->device->device_synchronize))
		synchronize_rcu();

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

static void serial8250_dma_retry(struct work_struct *work);
static DECLARE_DELAYED_WORK(serial8250_dma_work, serial8250_dma_retry);

static void serial8250_dma_retry(struct work_struct *work)
{
	struct serial8250_dma_ctx *ctx, *next;
	unsigned long now, delay = 60 * HZ;

	/*
	 * Only this worker removes entries. Shutdown adds at the head.
	 * Never hold the list lock across a provider operation.
	 */
	spin_lock(&serial8250_dma_lock);
	list_for_each_entry_safe(ctx, next, &serial8250_dma_pending, node) {
		if (time_before(jiffies, ctx->next_retry))
			continue;
		spin_unlock(&serial8250_dma_lock);
		if (!serial8250_dma_stop(ctx, NULL)) {
			spin_lock(&serial8250_dma_lock);
			ctx->delay = min(ctx->delay * 2, 60UL * HZ);
			ctx->next_retry = jiffies + ctx->delay;
			continue;
		}
		dev_info(ctx->dev, "DMA channels released after retry\n");
		pm_runtime_put(ctx->dev);
		spin_lock(&serial8250_dma_lock);
		list_del(&ctx->node);
		spin_unlock(&serial8250_dma_lock);
		wake_up_all(&serial8250_dma_waiters);
		put_device(ctx->dev);
		kfree(ctx);
		module_put(THIS_MODULE);
		spin_lock(&serial8250_dma_lock);
	}

	/* A new failure must neither postpone nor accelerate other retries. */
	now = jiffies;
	list_for_each_entry(ctx, &serial8250_dma_pending, node) {
		if (time_after_eq(now, ctx->next_retry)) {
			delay = 0;
			break;
		}
		delay = min(delay, ctx->next_retry - now);
	}
	if (!list_empty(&serial8250_dma_pending))
		queue_delayed_work(system_freezable_wq, &serial8250_dma_work, delay);
	spin_unlock(&serial8250_dma_lock);
}

/* Wait for the worker which dropped the last 8250_base reference. */
static void __exit serial8250_dma_exit(void)
{
	cancel_delayed_work_sync(&serial8250_dma_work);
}
module_exit(serial8250_dma_exit);

bool serial8250_release_dma(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;
	struct serial8250_dma_ctx *ctx;
	bool done;

	if (!dma || !dma->ctx)
		return true;

	cancel_delayed_work_sync(&dma->tx_flush_work);
	cancel_delayed_work_sync(&dma->rx_flush_work);

	ctx = dma->ctx;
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
		dma->rx_running = 0;
		dma->rx_terminating = false;
		dma->rx_pause_pending = false;
		dma->rx_tx_pending = false;
		dma->txchan = NULL;
		dma->tx_running = 0;
		dma->tx_terminating = false;
		dma->tx_retry = false;
		dma->tx_paused_for_flush = false;
		if (ctx->txchan)
			ctx->tx_buf = uart_xmit_detach(&p->port);
		else
			serial8250_tx_dma_restore(p);
	}

	kfree(dma->tx_spare);
	dma->tx_spare = NULL;

	if (done) {
		kfree(ctx);
		return true;
	}

	/* Pin the DMA slave and callback code until the last retry. */
	ctx->dev = get_device(p->port.dev);
	pm_runtime_get_noresume(ctx->dev);
	ctx->mapbase = p->port.mapbase;
	ctx->iobase = p->port.iobase;
	__module_get(THIS_MODULE);
	ctx->delay = HZ;
	ctx->next_retry = jiffies + ctx->delay;
	guard(spinlock)(&serial8250_dma_lock);
	list_add(&ctx->node, &serial8250_dma_pending);
	mod_delayed_work(system_freezable_wq, &serial8250_dma_work, 0);
	return false;
}
EXPORT_SYMBOL_GPL(serial8250_release_dma);
