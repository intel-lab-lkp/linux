// SPDX-License-Identifier: GPL-2.0+
/*
 * 8250_dma.c - DMA Engine API support for 8250.c
 *
 * Copyright (C) 2013 Intel Corporation
 */
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/serial_reg.h>
#include <linux/dma-mapping.h>

#include "8250.h"

void serial8250_tx_dma_callback(void *param)
{
	struct uart_8250_port	*p = param;
	struct uart_8250_dma	*dma = p->dma;
	struct tty_port		*tport = &p->port.state->port;

	dma_sync_single_for_cpu(dmaengine_get_dma_device(dma->txchan), dma->tx_addr,
				UART_XMIT_SIZE, DMA_TO_DEVICE);

	guard(uart_port_lock_irqsave)(&p->port);

	if (dma->tx_terminating)
		return;

	dma->tx_running = 0;

	uart_xmit_advance(&p->port, dma->tx_size);

	if (kfifo_len(&tport->xmit_fifo) < WAKEUP_CHARS)
		uart_write_wakeup(&p->port);

	serial8250_tx_dma_restart(p, dma->tx_dma == serial8250_tx_dma);
}
EXPORT_SYMBOL_GPL(serial8250_tx_dma_callback);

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

	dma->tx_running = 1;
	dmaengine_desc_set_callback(desc, serial8250_tx_dma_callback, NULL, p);

	dma_sync_single_for_device(dmaengine_get_dma_device(dma->txchan), dma->tx_addr,
				   UART_XMIT_SIZE, DMA_TO_DEVICE);
	serial8250_do_prepare_tx_dma(p);

	dma->tx_cookie = dmaengine_submit(desc);
	dma_async_issue_pending(dma->txchan);
	serial8250_clear_THRI(p);
	dma->tx_err = 0;

	return 0;
err:
	dma->tx_err = 1;
	return ret;
}

static void serial8250_tx_dma_flush_work(struct work_struct *work)
{
	struct uart_8250_dma *dma = container_of(work, struct uart_8250_dma, tx_flush_work);
	struct uart_8250_port *p = dma->port;

	dmaengine_synchronize(dma->txchan);

	guard(serial8250_rpm)(p);
	guard(uart_port_lock_irqsave)(&p->port);
	dma->tx_terminating = false;
	dma->tx_paused_for_flush = false;
	/* Only direction control and TX runtime PM need a final idle IRQ. */
	serial8250_tx_dma_restart(p, p->em485 || (p->capabilities & UART_CAP_RPM));
}

void serial8250_tx_dma_flush(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;
	bool paused;
	int ret;

	if (!dma->tx_running)
		return;

	/*
	 * kfifo_reset() has been called by the serial core, avoid
	 * advancing and underflowing in serial8250_tx_dma_callback().
	 */
	dma->tx_size = 0;

	/*
	 * We can't use `dmaengine_terminate_sync` because `uart_flush_buffer` is
	 * holding the uart port spinlock.
	 */
	if (p->rs485_start_tx && !dma->shutting_down && !p->tx_shutdown) {
		/* A paused channel cannot write THR while DLAB selects DLL. */
		paused = !dmaengine_pause(dma->txchan);

		/*
		 * Cancellation can suppress the callback that requests the
		 * final TX interrupt. Don't change direction or submit more
		 * data until DMA can no longer refill the FIFO. TIOCSRS485
		 * can enable emulation after the flush even on a port
		 * without RS-485 GPIOs.
		 */
		ret = dmaengine_terminate_async(dma->txchan);
		if (ret) {
			if (paused)
				dmaengine_resume(dma->txchan);
			return;
		}
		dma->tx_running = 0;
		dma->tx_paused_for_flush = paused;
		dma->tx_terminating = true;
		schedule_work(&dma->tx_flush_work);
		return;
	}

	dmaengine_terminate_async(dma->txchan);

	/*
	 * The callback might or might not run. If it doesn't run, we need to ensure
	 * that `tx_running` is cleared so that we can schedule new transactions.
	 * If it does run, then the zombie callback will clear `tx_running` again
	 * and perform a no-op since `tx_size` was cleared above.
	 *
	 * In either case, we ASSUME the DMA transaction will terminate before we
	 * issue a new `serial8250_tx_dma`.
	 */
	dma->tx_running = 0;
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

	/* TX buffer */
	dma->tx_addr = dma_map_single(tx_dev, p->port.state->port.xmit_buf,
				      UART_XMIT_SIZE, DMA_TO_DEVICE);
	if (dma_mapping_error(tx_dev, dma->tx_addr)) {
		dma_free_coherent(rx_dev, dma->rx_size,
				  dma->rx_buf, dma->rx_addr);
		ret = -ENOMEM;
		goto err;
	}

	dma->port = p;
	INIT_WORK(&dma->tx_flush_work, serial8250_tx_dma_flush_work);
	scoped_guard(uart_port_lock_irqsave, &p->port)
		dma->shutting_down = false;
	dev_dbg_ratelimited(p->port.dev, "got both dma channels\n");

	return 0;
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

	flush_work(&dma->tx_flush_work);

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
	dma->tx_running = 0;

	dev_dbg_ratelimited(p->port.dev, "dma channels released\n");
}
EXPORT_SYMBOL_GPL(serial8250_release_dma);
