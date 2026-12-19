// SPDX-License-Identifier: GPL-2.0+
/*
 * 8250_dma.c - DMA Engine API support for 8250.c
 *
 * Copyright (C) 2013 Intel Corporation
 */
#include <linux/rcupdate.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/serial_reg.h>
#include <linux/dma-mapping.h>

#include "8250.h"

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
	struct uart_8250_port *p = param;
	struct uart_8250_dma *dma = p->dma;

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
	dmaengine_desc_set_callback(desc, serial8250_tx_dma_callback, NULL, p);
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

static void __dma_rx_complete(struct uart_8250_port *p, bool flush)
{
	struct uart_8250_dma	*dma = p->dma;
	struct tty_port		*tty_port = &p->port.state->port;
	struct dma_tx_state	state;
	enum dma_status		dma_status;
	int			count, copied;

	/*
	 * New DMA Rx can be started during the completion handler before it
	 * could acquire port's lock and it might still be ongoing. Don't to
	 * anything in such case.
	 */
	dma_status = serial8250_rx_dma_status(p, &state);
	if (dma_status == DMA_IN_PROGRESS)
		return;

	/* Only an explicit flush can consume a paused transfer at shutdown. */
	if (dma->shutting_down && dma_status != DMA_COMPLETE &&
	    !(flush && dma_status == DMA_PAUSED))
		return;

	count = dma->rx_size - state.residue;

	copied = tty_insert_flip_string(tty_port, dma->rx_buf, count);
	p->port.icount.buf_overrun += count - copied;
	p->port.icount.rx += count;
	dma->rx_running = 0;

	tty_flip_buffer_push(tty_port);
}

static void dma_rx_complete(void *param)
{
	struct uart_8250_port *p = param;
	struct uart_8250_dma *dma = p->dma;
	unsigned long flags;

	if (READ_ONCE(dma->rx_query) == current)
		return;

	uart_port_lock_irqsave(&p->port, &flags);
	if (dma->rx_running)
		__dma_rx_complete(p, false);

	/* Deliver a completed block on suspend, but don't rearm the UART. */
	if (!dma->shutting_down && !dma->rx_running && (serial_lsr_in(p) & UART_LSR_DR))
		p->dma->rx_dma(p);
	uart_port_unlock_irqrestore(&p->port, flags);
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

static void serial8250_dma_synchronize(struct dma_chan *chan)
{
	if (chan->device->device_synchronize)
		dmaengine_synchronize(chan);
	else
		/* A tasklet may have detached a completion before termination. */
		synchronize_rcu();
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

	serial8250_do_prepare_rx_dma(p);

	desc = dmaengine_prep_slave_single(dma->rxchan, dma->rx_addr,
					   dma->rx_size, DMA_DEV_TO_MEM,
					   DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc)
		return -EBUSY;

	dma->rx_running = 1;
	dmaengine_desc_set_callback(desc, dma_rx_complete, NULL, p);

	dma->rx_cookie = dmaengine_submit(desc);

	dma_async_issue_pending(dma->rxchan);

	return 0;
}

void serial8250_rx_dma_flush(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;

	if (!dma || !dma->rxchan || !dma->rx_running)
		return;

	dmaengine_pause(dma->rxchan);
	__dma_rx_complete(p, true);
	/* A terminated cookie may later report COMPLETE with no valid residue. */
	dma->rx_running = 0;
	dmaengine_terminate_async(dma->rxchan);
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

	/* RX buffer */
	if (!dma->rx_size)
		dma->rx_size = PAGE_SIZE;

	dma->rx_buf = dma_alloc_coherent(rx_dev, dma->rx_size, &dma->rx_addr,
					 GFP_KERNEL);
	if (!dma->rx_buf) {
		ret = -ENOMEM;
		goto err;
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

	scoped_guard(uart_port_lock_irqsave, &p->port) {
		dma->tx_terminating = false;
		dma->tx_retry = false;
		dma->tx_paused_for_flush = false;
		dma->tx_flushed = false;
		dma->termios_pending = false;
		dma->shutting_down = false;
	}
	dev_dbg_ratelimited(p->port.dev, "got both dma channels\n");

	return 0;
free_rx:
	dma_free_coherent(rx_dev, dma->rx_size, dma->rx_buf, dma->rx_addr);
err:
	dma_release_channel(dma->txchan);
release_rx:
	dma_release_channel(dma->rxchan);
	return ret;
}
EXPORT_SYMBOL_GPL(serial8250_request_dma);

void serial8250_release_dma(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;

	if (!dma)
		return;

	cancel_delayed_work_sync(&dma->tx_flush_work);

	/* Release RX resources */
	dmaengine_terminate_sync(dma->rxchan);
	dma->rx_running = 0;
	dma_free_coherent(dmaengine_get_dma_device(dma->rxchan), dma->rx_size,
			  dma->rx_buf, dma->rx_addr);
	dma_release_channel(dma->rxchan);
	dma->rxchan = NULL;

	/* Release TX resources */
	dmaengine_terminate_sync(dma->txchan);
	dma_unmap_single(dmaengine_get_dma_device(dma->txchan), dma->tx_addr,
			 UART_XMIT_SIZE, DMA_TO_DEVICE);
	dma_release_channel(dma->txchan);
	dma->txchan = NULL;
	scoped_guard(uart_port_lock_irqsave, &p->port) {
		dma->tx_running = 0;
		dma->tx_terminating = false;
		dma->tx_retry = false;
		dma->tx_paused_for_flush = false;
		serial8250_tx_dma_restore(p);
	}

	kfree(dma->tx_spare);
	dma->tx_spare = NULL;

	dev_dbg_ratelimited(p->port.dev, "dma channels released\n");
}
EXPORT_SYMBOL_GPL(serial8250_release_dma);
