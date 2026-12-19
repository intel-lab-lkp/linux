// SPDX-License-Identifier: GPL-2.0+
/*
 * Mediatek 8250 driver.
 *
 * Copyright (c) 2014 MundoReader S.L.
 * Author: Matthias Brugger <matthias.bgg@gmail.com>
 */
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/serial_8250.h>
#include <linux/serial_reg.h>
#include <linux/slab.h>
#include <linux/console.h>
#include <linux/dma-mapping.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/units.h>

#include "8250.h"

#define MTK_UART_HIGHS		0x09	/* Highspeed register */
#define MTK_UART_SAMPLE_COUNT	0x0a	/* Sample count register */
#define MTK_UART_SAMPLE_POINT	0x0b	/* Sample point register */
#define MTK_UART_RATE_FIX	0x0d	/* UART Rate Fix Register */
#define MTK_UART_ESCAPE_DAT	0x10	/* Escape Character register */
#define MTK_UART_ESCAPE_EN	0x11	/* Escape Enable register */
#define MTK_UART_DMA_EN		0x13	/* DMA Enable register */
#define MTK_UART_RXTRI_AD	0x14	/* RX Trigger address */
#define MTK_UART_FRACDIV_L	0x15	/* Fractional divider LSB address */
#define MTK_UART_FRACDIV_M	0x16	/* Fractional divider MSB address */
#define MTK_UART_DEBUG0	0x18
#define MTK_UART_IER_XOFFI	0x20	/* Enable XOFF character interrupt */
#define MTK_UART_IER_RTSI	0x40	/* Enable RTS Modem status interrupt */
#define MTK_UART_IER_CTSI	0x80	/* Enable CTS Modem status interrupt */

#define MTK_UART_EFR		38	/* I/O: Extended Features Register */
#define MTK_UART_EFR_EN		0x10	/* Enable enhancement feature */
#define MTK_UART_EFR_RTS	0x40	/* Enable hardware rx flow control */
#define MTK_UART_EFR_CTS	0x80	/* Enable hardware tx flow control */
#define MTK_UART_EFR_NO_SW_FC	0x0	/* no sw flow control */
#define MTK_UART_EFR_XON1_XOFF1	0xa	/* XON1/XOFF1 as sw flow control */
#define MTK_UART_EFR_XON2_XOFF2	0x5	/* XON2/XOFF2 as sw flow control */
#define MTK_UART_EFR_SW_FC_MASK	0xf	/* Enable CTS Modem status interrupt */
#define MTK_UART_EFR_HW_FC	(MTK_UART_EFR_RTS | MTK_UART_EFR_CTS)
#define MTK_UART_DMA_EN_TX	0x2
#define MTK_UART_DMA_EN_RX	0x5

#define MTK_UART_ESCAPE_CHAR	0x77	/* Escape char added under sw fc */
#define MTK_UART_RX_SIZE	0x8000
#define MTK_UART_TX_TRIGGER	1
#define MTK_UART_RX_TRIGGER	MTK_UART_RX_SIZE

#define MTK_UART_XON1		40	/* I/O: Xon character 1 */
#define MTK_UART_XOFF1		42	/* I/O: Xoff character 1 */

#ifdef CONFIG_SERIAL_8250_DMA
enum dma_rx_status {
	DMA_RX_START = 0,
	DMA_RX_RUNNING = 1,
	DMA_RX_SHUTDOWN = 2,
	DMA_RX_PIO,
};
#endif

struct mtk8250_data {
	struct uart_8250_port	*uport;
	unsigned int		rx_pos;
	unsigned int		clk_count;
	struct clk		*uart_clk;
	struct clk		*bus_clk;
	struct uart_8250_dma	*dma;
#ifdef CONFIG_SERIAL_8250_DMA
	enum dma_rx_status	rx_status;
	unsigned int		rx_delivered;
	struct delayed_work	rx_retry;
	unsigned long		rx_retry_delay;
	u8			rx_masked;
#endif
	int			rx_wakeup_irq;
};

/* flow control mode */
enum {
	MTK_UART_FC_NONE,
	MTK_UART_FC_SW,
	MTK_UART_FC_HW,
};

#ifdef CONFIG_SERIAL_8250_DMA
static void mtk8250_rx_dma(struct uart_8250_port *up);

/* APDMA has no per-character status. Never tag an arbitrary ring byte. */
static void mtk8250_rx_status(struct uart_8250_port *up)
{
	u16 status = up->lsr_saved_flags;

	up->lsr_saved_flags &= ~UART_LSR_BRK_ERROR_BITS;
	if (status & UART_LSR_BI) {
		up->port.icount.brk++;
		uart_handle_break(&up->port);
	} else if (status & UART_LSR_PE) {
		up->port.icount.parity++;
	} else if (status & UART_LSR_FE) {
		up->port.icount.frame++;
	}
	if (status & UART_LSR_OE)
		up->port.icount.overrun++;
}

static void mtk8250_mask_rx_irq(struct uart_8250_port *up)
{
	struct mtk8250_data *data = up->port.private_data;

	data->rx_masked |= up->ier & (UART_IER_RDI | UART_IER_RLSI);
	up->ier &= ~data->rx_masked;
	serial_out(up, UART_IER, serial_in(up, UART_IER) & ~data->rx_masked);
}

static void mtk8250_restore_rx_irq(struct uart_8250_port *up)
{
	struct mtk8250_data *data = up->port.private_data;

	if (!data->rx_masked)
		return;
	if (!up->rx_stopped) {
		up->ier |= data->rx_masked;
		serial_out(up, UART_IER, serial_in(up, UART_IER) | data->rx_masked);
	}
	data->rx_masked = 0;
}

static void mtk8250_rx_drain(struct uart_8250_port *up)
{
	struct uart_8250_dma *dma = up->dma;
	struct mtk8250_data *data = up->port.private_data;
	struct tty_port *tty_port = &up->port.state->port;
	struct dma_tx_state state;
	unsigned int copied, total, pending, cnt;
	u8 *buf = dma->rx_buf;

	lockdep_assert_held_once(&up->port.lock);

	dmaengine_tx_status(dma->rxchan, dma->rx_cookie, &state);
	if (state.residue > dma->rx_size)
		return;
	total = dma->rx_size - state.residue;

	/* The same descriptor can span several PIO intervals. */
	if (total <= data->rx_delivered)
		return;
	pending = total - data->rx_delivered;
	data->rx_delivered = total;
	if (up->port.ignore_status_mask & UART_LSR_DR) {
		data->rx_pos = (data->rx_pos + pending) % MTK_UART_RX_SIZE;
		return;
	}

	cnt = min_t(unsigned int, pending, MTK_UART_RX_SIZE - data->rx_pos);
	copied = tty_insert_flip_string(tty_port, buf + data->rx_pos, cnt);
	if (pending > cnt)
		copied += tty_insert_flip_string(tty_port, buf, pending - cnt);
	data->rx_pos = (data->rx_pos + pending) % MTK_UART_RX_SIZE;
	up->port.icount.rx += copied;

	tty_flip_buffer_push(tty_port);
}

static void mtk8250_dma_rx_complete(struct uart_8250_port *up)
{
	struct uart_8250_dma *dma = up->dma;
	struct mtk8250_data *data = up->port.private_data;

	lockdep_assert_held_once(&up->port.lock);

	if (data->rx_status == DMA_RX_SHUTDOWN)
		return;
	if (data->rx_status == DMA_RX_RUNNING)
		mtk8250_rx_status(up);
	mtk8250_rx_drain(up);
	dma->rx_cookie = 0;
	if (data->rx_status == DMA_RX_RUNNING)
		mtk8250_rx_dma(up);
}

static void mtk8250_rx_dma(struct uart_8250_port *up)
{
	struct uart_8250_dma *dma = up->dma;
	struct mtk8250_data *data = up->port.private_data;
	struct dma_async_tx_descriptor	*desc;

	if (up->rx_stopped)
		return;

	/* A PIO interval can leave a descriptor posted with requests off. */
	if (dma->rx_cookie)
		goto enable;

	desc = dmaengine_prep_slave_single(dma->rxchan, dma->rx_addr,
					   dma->rx_size, DMA_DEV_TO_MEM,
					   DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc) {
		dev_err_ratelimited(up->port.dev, "failed to prepare RX DMA\n");
		goto retry;
	}

	dmaengine_desc_set_callback(desc, serial8250_rx_dma_callback, NULL, dma->ctx);

	dma->rx_cookie = dmaengine_submit(desc);
	if (dma_submit_error(dma->rx_cookie))
		goto retry;

	data->rx_delivered = 0;
	dma_async_issue_pending(dma->rxchan);
enable:
	mtk8250_restore_rx_irq(up);
	data->rx_retry_delay = 0;
	if (data->rx_status == DMA_RX_START) {
		serial_out(up, MTK_UART_DMA_EN,
			   MTK_UART_DMA_EN_RX | MTK_UART_DMA_EN_TX);
		data->rx_status = DMA_RX_RUNNING;
	}
	return;

retry:
	/* A stopped ring can leave a level interrupt asserted until rearm. */
	if (data->rx_status == DMA_RX_RUNNING)
		mtk8250_mask_rx_irq(up);
	dma->rx_cookie = 0;
	data->rx_retry_delay = min(data->rx_retry_delay ?
		data->rx_retry_delay * 2 : msecs_to_jiffies(10), HZ);
	mod_delayed_work(system_freezable_wq, &data->rx_retry,
			 data->rx_retry_delay);
}

static void mtk8250_rx_retry(struct work_struct *work)
{
	struct mtk8250_data *data = container_of(to_delayed_work(work),
						 struct mtk8250_data, rx_retry);
	struct uart_8250_port *up = data->dma->port;

	guard(uart_port_lock_irqsave)(&up->port);
	if ((data->rx_status == DMA_RX_START || data->rx_status == DMA_RX_RUNNING) &&
	    !up->dma->rx_cookie)
		mtk8250_rx_dma(up);
}

static bool mtk8250_use_rx_pio(struct uart_8250_port *up)
{
	struct mtk8250_data *data = up->port.private_data;

	/* A failed rearm does not switch the UART to PIO. */
	lockdep_assert_held_once(&up->port.lock);
	if (up->rx_stopped)
		return false;
	if (data->rx_status == DMA_RX_RUNNING)
		mtk8250_rx_status(up);

	return data->rx_status == DMA_RX_START || data->rx_status == DMA_RX_PIO;
}

static bool mtk8250_needs_pio(struct uart_port *port, const struct ktermios *termios)
{
	return uart_console(port) || !(termios->c_cflag & CREAD) ||
	       (termios->c_iflag & (IGNBRK | BRKINT | PARMRK | INPCK | IGNPAR));
}

static void mtk8250_rx_mode(struct uart_8250_port *up, bool pio)
{
	struct mtk8250_data *data = up->port.private_data;

	lockdep_assert_held_once(&up->port.lock);
	if (!up->dma || !up->dma->rxchan || data->rx_status == DMA_RX_SHUTDOWN)
		return;

	if (pio) {
		if (data->rx_status == DMA_RX_RUNNING) {
			/*
			 * Gate requests before sampling the ring. Bytes can
			 * precede the DMA IRQ and must precede any RBR reads.
			 */
			serial_out(up, MTK_UART_DMA_EN, MTK_UART_DMA_EN_TX);
			serial_in(up, MTK_UART_DMA_EN);
			mtk8250_rx_status(up);
			if (up->dma->rx_cookie)
				mtk8250_rx_drain(up);
		}
		data->rx_status = DMA_RX_PIO;
		mtk8250_restore_rx_irq(up);
	} else if (data->rx_status == DMA_RX_PIO) {
		data->rx_status = DMA_RX_START;
		mtk8250_rx_dma(up);
	}
}

/*
 * APDMA takes the first TX descriptor's address as the base of a full
 * UART_XMIT_SIZE ring. On resume even an empty FIFO can have a nonzero
 * output offset. Rebase it before mapping, preserving any unsent bytes.
 */
static int mtk8250_realign_tx(struct uart_port *port)
{
	struct tty_port *tport = &port->state->port;
	u8 *buf;
	unsigned int count;

	scoped_guard(uart_port_lock_irqsave, port) {
		if (kfifo_is_empty(&tport->xmit_fifo)) {
			kfifo_reset(&tport->xmit_fifo);
			return 0;
		}
	}

	buf = kmalloc(UART_XMIT_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	scoped_guard(uart_port_lock_irqsave, port) {
		count = kfifo_out_peek(&tport->xmit_fifo, buf, UART_XMIT_SIZE);
		kfifo_reset(&tport->xmit_fifo);
		kfifo_in(&tport->xmit_fifo, buf, count);
	}
	kfree(buf);
	return 0;
}

static int mtk8250_dma_enable(struct uart_8250_port *up)
{
	struct uart_8250_dma *dma = up->dma;
	struct mtk8250_data *data = up->port.private_data;
	int ret, lcr;

	dma->rxconf.src_port_window_size	= dma->rx_size;
	dma->rxconf.src_addr				= dma->rx_addr;

	dma->txconf.dst_port_window_size	= UART_XMIT_SIZE;
	dma->txconf.dst_addr				= dma->tx_addr;

	ret = dmaengine_slave_config(dma->rxchan, &dma->rxconf);
	if (ret)
		return ret;
	ret = dmaengine_slave_config(dma->txchan, &dma->txconf);
	if (ret)
		return ret;

	guard(uart_port_lock_irqsave)(&up->port);
	lcr = serial_in(up, UART_LCR);
	serial_out(up, UART_FCR, UART_FCR_ENABLE_FIFO | UART_FCR_CLEAR_RCVR |
		UART_FCR_CLEAR_XMIT);

	serial_out(up, UART_LCR, UART_LCR_CONF_MODE_B);
	serial_out(up, MTK_UART_EFR, UART_EFR_ECB);
	serial_out(up, UART_LCR, lcr);

	/* A failed first RX submission leaves TX working and RX in PIO. */
	serial_out(up, MTK_UART_DMA_EN, MTK_UART_DMA_EN_TX);
	data->rx_retry_delay = 0;
	data->rx_pos = 0;
	data->rx_masked = 0;
	dma->rx_cookie = 0;
	data->rx_status = DMA_RX_PIO;
	return 0;
}
#endif

static int mtk8250_startup(struct uart_port *port)
{
	int ret;
#ifdef CONFIG_SERIAL_8250_DMA
	struct uart_8250_port *up = up_to_u8250p(port);
	struct mtk8250_data *data = port->private_data;

	if (up->dma) {
		/* A previous open may have left DMA requests enabled. */
		serial_out(up, MTK_UART_DMA_EN, 0);
		data->rx_status = DMA_RX_PIO;
		/* As with channel allocation failure, keep the port usable in PIO. */
		if (!uart_console(port) && mtk8250_realign_tx(port))
			up->dma = NULL;
	}
#endif
	memset(&port->icount, 0, sizeof(port->icount));

	ret = serial8250_do_startup(port);
#ifdef CONFIG_SERIAL_8250_DMA
	/* Only startup acquires channels; console setup and polling do not. */
	if (!ret && up->dma) {
		ret = mtk8250_dma_enable(up);
		if (ret)
			serial8250_do_shutdown(port);
	}
#endif
	return ret;
}

static void mtk8250_shutdown(struct uart_port *port)
{
	struct uart_8250_port *up = up_to_u8250p(port);
	struct mtk8250_data *data = port->private_data;
	int irq = data->rx_wakeup_irq;

#ifdef CONFIG_SERIAL_8250_DMA
	if (data->dma) {
		scoped_guard(uart_port_lock_irqsave, port)
			data->rx_status = DMA_RX_SHUTDOWN;
		cancel_delayed_work_sync(&data->rx_retry);
	}
#endif

	serial8250_do_shutdown(port);

	if (irq >= 0)
		serial8250_do_set_mctrl(&up->port, TIOCM_RTS);
}

static void mtk8250_disable_intrs(struct uart_8250_port *up, int mask)
{
	/* Port locked to synchronize UART_IER access against the console. */
	lockdep_assert_held_once(&up->port.lock);

	serial_out(up, UART_IER, serial_in(up, UART_IER) & (~mask));
}

static void mtk8250_enable_intrs(struct uart_8250_port *up, int mask)
{
	/* Port locked to synchronize UART_IER access against the console. */
	lockdep_assert_held_once(&up->port.lock);

	serial_out(up, UART_IER, serial_in(up, UART_IER) | mask);
}

static void mtk8250_set_flow_ctrl(struct uart_8250_port *up, int mode)
{
	struct uart_port *port = &up->port;
	int lcr = serial_in(up, UART_LCR);

	/* Port locked to synchronize UART_IER access against the console. */
	lockdep_assert_held_once(&port->lock);

	serial_out(up, UART_LCR, UART_LCR_CONF_MODE_B);
	serial_out(up, MTK_UART_EFR, UART_EFR_ECB);
	serial_out(up, UART_LCR, lcr);
	lcr = serial_in(up, UART_LCR);

	switch (mode) {
	case MTK_UART_FC_NONE:
		serial_out(up, MTK_UART_ESCAPE_DAT, MTK_UART_ESCAPE_CHAR);
		serial_out(up, MTK_UART_ESCAPE_EN, 0x00);
		serial_out(up, UART_LCR, UART_LCR_CONF_MODE_B);
		serial_out(up, MTK_UART_EFR, serial_in(up, MTK_UART_EFR) &
			(~(MTK_UART_EFR_HW_FC | MTK_UART_EFR_SW_FC_MASK)));
		serial_out(up, UART_LCR, lcr);
		mtk8250_disable_intrs(up, MTK_UART_IER_XOFFI |
			MTK_UART_IER_RTSI | MTK_UART_IER_CTSI);
		break;

	case MTK_UART_FC_HW:
		serial_out(up, MTK_UART_ESCAPE_DAT, MTK_UART_ESCAPE_CHAR);
		serial_out(up, MTK_UART_ESCAPE_EN, 0x00);
		serial_out(up, UART_MCR, UART_MCR_RTS);
		serial_out(up, UART_LCR, UART_LCR_CONF_MODE_B);

		/*enable hw flow control*/
		serial_out(up, MTK_UART_EFR, MTK_UART_EFR_HW_FC |
			(serial_in(up, MTK_UART_EFR) &
			(~(MTK_UART_EFR_HW_FC | MTK_UART_EFR_SW_FC_MASK))));

		serial_out(up, UART_LCR, lcr);
		mtk8250_disable_intrs(up, MTK_UART_IER_XOFFI);
		mtk8250_enable_intrs(up, MTK_UART_IER_CTSI | MTK_UART_IER_RTSI);
		break;

	case MTK_UART_FC_SW:	/*MTK software flow control */
		serial_out(up, MTK_UART_ESCAPE_DAT, MTK_UART_ESCAPE_CHAR);
		serial_out(up, MTK_UART_ESCAPE_EN, 0x01);
		serial_out(up, UART_LCR, UART_LCR_CONF_MODE_B);

		/*enable sw flow control */
		serial_out(up, MTK_UART_EFR, MTK_UART_EFR_XON1_XOFF1 |
			(serial_in(up, MTK_UART_EFR) &
			(~(MTK_UART_EFR_HW_FC | MTK_UART_EFR_SW_FC_MASK))));

		serial_out(up, MTK_UART_XON1, START_CHAR(port->state->port.tty));
		serial_out(up, MTK_UART_XOFF1, STOP_CHAR(port->state->port.tty));
		serial_out(up, UART_LCR, lcr);
		mtk8250_disable_intrs(up, MTK_UART_IER_CTSI|MTK_UART_IER_RTSI);
		mtk8250_enable_intrs(up, MTK_UART_IER_XOFFI);
		break;
	default:
		break;
	}
}

static void
mtk8250_set_termios(struct uart_port *port, struct ktermios *termios,
		    const struct ktermios *old)
{
	static const unsigned short fraction_L_mapping[] = {
		0, 1, 0x5, 0x15, 0x55, 0x57, 0x57, 0x77, 0x7F, 0xFF, 0xFF
	};
	static const unsigned short fraction_M_mapping[] = {
		0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 3
	};
	struct uart_8250_port *up = up_to_u8250p(port);
	unsigned int baud, quot, fraction;
	unsigned long flags;
	int mode;

	/*
	 * Store the requested baud rate before calling the generic 8250
	 * set_termios method. Standard 8250 port expects bauds to be
	 * no higher than (uartclk / 16) so the baud will be clamped if it
	 * gets out of that bound. Mediatek 8250 port supports speed
	 * higher than that, therefore we'll get original baud rate back
	 * after calling the generic set_termios method and recalculate
	 * the speed later in this method.
	 */
	baud = tty_termios_baud_rate(termios);

#ifdef CONFIG_SERIAL_8250_DMA
	/* Gate RX before installing masks that require byte-level status. */
	if (mtk8250_needs_pio(port, termios)) {
		guard(uart_port_lock_irqsave)(port);
		mtk8250_rx_mode(up, true);
	}
#endif
	serial8250_do_set_termios(port, termios, NULL);

	tty_termios_encode_baud_rate(termios, baud, baud);

	/*
	 * Mediatek UARTs use an extra highspeed register (MTK_UART_HIGHS)
	 *
	 * We need to recalculate the quot register, as the calculation depends
	 * on the value in the highspeed register.
	 *
	 * Some baudrates are not supported by the chip, so we use the next
	 * lower rate supported and update termios c_flag.
	 *
	 * If highspeed register is set to 3, we need to specify sample count
	 * and sample point to increase accuracy. If not, we reset the
	 * registers to their default values.
	 */
	baud = uart_get_baud_rate(port, termios, old,
				  port->uartclk / 16 / UART_DIV_MAX,
				  port->uartclk);

	if (baud < 115200) {
		serial_port_out(port, MTK_UART_HIGHS, 0x0);
		quot = uart_get_divisor(port, baud);
	} else {
		serial_port_out(port, MTK_UART_HIGHS, 0x3);
		quot = DIV_ROUND_UP(port->uartclk, 256 * baud);
	}

	/*
	 * Ok, we're now changing the port state.  Do it with
	 * interrupts disabled.
	 */
	uart_port_lock_irqsave(port, &flags);

	/*
	 * Update the per-port timeout.
	 */
	uart_update_timeout(port, termios->c_cflag, baud);

	/* set DLAB we have cval saved in up->lcr from the call to the core */
	serial_port_out(port, UART_LCR, up->lcr | UART_LCR_DLAB);
	serial_dl_write(up, quot);

	/* reset DLAB */
	serial_port_out(port, UART_LCR, up->lcr);

	if (baud >= 115200) {
		unsigned int tmp;

		tmp = (port->uartclk / (baud *  quot)) - 1;
		serial_port_out(port, MTK_UART_SAMPLE_COUNT, tmp);
		serial_port_out(port, MTK_UART_SAMPLE_POINT,
					(tmp >> 1) - 1);

		/*count fraction to set fractoin register */
		fraction = ((port->uartclk  * 100) / baud / quot) % 100;
		fraction = DIV_ROUND_CLOSEST(fraction, 10);
		serial_port_out(port, MTK_UART_FRACDIV_L,
						fraction_L_mapping[fraction]);
		serial_port_out(port, MTK_UART_FRACDIV_M,
						fraction_M_mapping[fraction]);
	} else {
		serial_port_out(port, MTK_UART_SAMPLE_COUNT, 0x00);
		serial_port_out(port, MTK_UART_SAMPLE_POINT, 0xff);
		serial_port_out(port, MTK_UART_FRACDIV_L, 0x00);
		serial_port_out(port, MTK_UART_FRACDIV_M, 0x00);
	}

	if ((termios->c_cflag & CRTSCTS) && (!(termios->c_iflag & CRTSCTS)))
		mode = MTK_UART_FC_HW;
	else if (termios->c_iflag & CRTSCTS)
		mode = MTK_UART_FC_SW;
	else
		mode = MTK_UART_FC_NONE;

#ifdef CONFIG_SERIAL_8250_DMA
	if (!mtk8250_needs_pio(port, termios))
		mtk8250_rx_mode(up, false);
#endif
	mtk8250_set_flow_ctrl(up, mode);

	if (uart_console(port))
		up->port.cons->cflag = termios->c_cflag;

	uart_port_unlock_irqrestore(port, flags);
	/* Don't rewrite B0 */
	if (tty_termios_baud_rate(termios))
		tty_termios_encode_baud_rate(termios, baud, baud);
}

static int __maybe_unused mtk8250_runtime_suspend(struct device *dev)
{
	struct mtk8250_data *data = dev_get_drvdata(dev);
	struct uart_8250_port *up = data->uport;

	/* wait until UART in idle status */
	while
		(serial_in(up, MTK_UART_DEBUG0));

	clk_disable_unprepare(data->uart_clk);
	clk_disable_unprepare(data->bus_clk);

	return 0;
}

static int __maybe_unused mtk8250_runtime_resume(struct device *dev)
{
	struct mtk8250_data *data = dev_get_drvdata(dev);

	clk_prepare_enable(data->bus_clk);
	clk_prepare_enable(data->uart_clk);

	return 0;
}

static void
mtk8250_do_pm(struct uart_port *port, unsigned int state, unsigned int old)
{
	if (!state)
		pm_runtime_get_sync(port->dev);

	serial8250_do_pm(port, state, old);

	if (state)
		pm_runtime_put_sync_suspend(port->dev);
}

#ifdef CONFIG_SERIAL_8250_DMA
static bool mtk8250_dma_filter(struct dma_chan *chan, void *param)
{
	return false;
}
#endif

static int mtk8250_probe_of(struct platform_device *pdev, struct uart_port *p,
			   struct mtk8250_data *data)
{
#ifdef CONFIG_SERIAL_8250_DMA
	int dmacnt;
#endif

	data->uart_clk = devm_clk_get_enabled(&pdev->dev, "baud");
	if (IS_ERR(data->uart_clk)) {
		/*
		 * For compatibility with older device trees try unnamed
		 * clk when no baud clk can be found.
		 */
		data->uart_clk = devm_clk_get_enabled(&pdev->dev, NULL);
		if (IS_ERR(data->uart_clk)) {
			dev_warn(&pdev->dev, "Can't get uart clock\n");
			return PTR_ERR(data->uart_clk);
		}

		return 0;
	}

	data->bus_clk = devm_clk_get_enabled(&pdev->dev, "bus");
	if (IS_ERR(data->bus_clk))
		return PTR_ERR(data->bus_clk);

	data->dma = NULL;
#ifdef CONFIG_SERIAL_8250_DMA
	dmacnt = of_property_count_strings(pdev->dev.of_node, "dma-names");
	if (dmacnt == 2) {
		data->dma = devm_kzalloc_obj(&pdev->dev, *data->dma);
		if (!data->dma)
			return -ENOMEM;

		data->dma->fn = mtk8250_dma_filter;
		INIT_DELAYED_WORK(&data->rx_retry, mtk8250_rx_retry);
		data->dma->use_rx_pio = mtk8250_use_rx_pio;
		data->dma->rx_complete = mtk8250_dma_rx_complete;
		data->dma->rx_size = MTK_UART_RX_SIZE;
		data->dma->rxconf.src_maxburst = MTK_UART_RX_TRIGGER;
		data->dma->txconf.dst_maxburst = MTK_UART_TX_TRIGGER;
	}
#endif

	return 0;
}

static int mtk8250_probe(struct platform_device *pdev)
{
	struct uart_8250_port uart = {};
	struct mtk8250_data *data;
	struct resource *regs;
	int irq, err, line;
	struct fwnode_handle *fwnode = dev_fwnode(&pdev->dev);

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	regs = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!regs) {
		dev_err(&pdev->dev, "no registers defined\n");
		return -EINVAL;
	}

	uart.port.membase = devm_ioremap(&pdev->dev, regs->start,
					 resource_size(regs));
	if (!uart.port.membase)
		return -ENOMEM;

	data = devm_kzalloc_obj(&pdev->dev, *data);
	if (!data)
		return -ENOMEM;

	data->clk_count = 0;

	if (is_of_node(fwnode)) {
		err = mtk8250_probe_of(pdev, &uart.port, data);
		if (err)
			return err;
	} else if (!fwnode) {
		return -ENODEV;
	}

	spin_lock_init(&uart.port.lock);
	uart.port.mapbase = regs->start;
	uart.port.irq = irq;
	uart.port.pm = mtk8250_do_pm;
	uart.port.type = PORT_16550;
	uart.port.flags = UPF_BOOT_AUTOCONF | UPF_FIXED_PORT;
	uart.port.dev = &pdev->dev;
	uart.port.iotype = UPIO_MEM32;
	uart.port.regshift = 2;
	uart.port.private_data = data;
	uart.port.shutdown = mtk8250_shutdown;
	uart.port.startup = mtk8250_startup;
	uart.port.set_termios = mtk8250_set_termios;
	uart.port.uartclk = clk_get_rate(data->uart_clk);
	if (!uart.port.uartclk)
		uart.port.uartclk = 26 * HZ_PER_MHZ;
#ifdef CONFIG_SERIAL_8250_DMA
	if (data->dma)
		uart.dma = data->dma;
#endif

	if (is_of_node(fwnode)) {
		line = of_alias_get_id(pdev->dev.of_node, "serial");
		if (line >= 0)
			uart.port.line = line;

		/* Disable Rate Fix function */
		writel(0x0, uart.port.membase +
			(MTK_UART_RATE_FIX << uart.port.regshift));
	}

	platform_set_drvdata(pdev, data);

	data->uport = serial8250_register_8250_port(&uart);
	if (IS_ERR(data->uport))
		return PTR_ERR(data->uport);

	data->rx_wakeup_irq = platform_get_irq_optional(pdev, 1);

	pm_runtime_set_active(&pdev->dev);
	pm_runtime_enable(&pdev->dev);

	return 0;
}

static void mtk8250_remove(struct platform_device *pdev)
{
	struct mtk8250_data *data = platform_get_drvdata(pdev);

	pm_runtime_get_sync(&pdev->dev);

	serial8250_unregister_port(data->uport);

	pm_runtime_disable(&pdev->dev);
	pm_runtime_put_noidle(&pdev->dev);
}

static int __maybe_unused mtk8250_suspend(struct device *dev)
{
	struct mtk8250_data *data = dev_get_drvdata(dev);
	int irq = data->rx_wakeup_irq;
	int err;

	err = serial8250_suspend_port(data->uport);
	if (err)
		return err;

	pinctrl_pm_select_sleep_state(dev);
	if (irq >= 0) {
		err = enable_irq_wake(irq);
		if (err) {
			dev_err(dev,
				"failed to enable irq wake on IRQ %d: %d\n",
				irq, err);
			pinctrl_pm_select_default_state(dev);
			serial8250_resume_port(data->uport);
			return err;
		}
	}

	return 0;
}

static int __maybe_unused mtk8250_resume(struct device *dev)
{
	struct mtk8250_data *data = dev_get_drvdata(dev);
	int irq = data->rx_wakeup_irq;

	if (irq >= 0)
		disable_irq_wake(irq);
	pinctrl_pm_select_default_state(dev);

	serial8250_resume_port(data->uport);

	return 0;
}

static const struct dev_pm_ops mtk8250_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(mtk8250_suspend, mtk8250_resume)
	SET_RUNTIME_PM_OPS(mtk8250_runtime_suspend, mtk8250_runtime_resume,
				NULL)
};

static const struct of_device_id mtk8250_of_match[] = {
	{ .compatible = "mediatek,mt6577-uart" },
	{ /* Sentinel */ }
};
MODULE_DEVICE_TABLE(of, mtk8250_of_match);

static const struct acpi_device_id mtk8250_acpi_match[] = {
	{ "MTKI0511" },
	{ "NVDA0240" },
	{}
};
MODULE_DEVICE_TABLE(acpi, mtk8250_acpi_match);

static struct platform_driver mtk8250_platform_driver = {
	.driver = {
		.name		= "mt6577-uart",
		.pm		= &mtk8250_pm_ops,
		.of_match_table	= mtk8250_of_match,
		.acpi_match_table = mtk8250_acpi_match,
	},
	.probe			= mtk8250_probe,
	.remove			= mtk8250_remove,
};
module_platform_driver(mtk8250_platform_driver);

#ifdef CONFIG_SERIAL_8250_CONSOLE
static int __init early_mtk8250_setup(struct earlycon_device *device,
					const char *options)
{
	if (!device->port.membase)
		return -ENODEV;

	device->port.iotype = UPIO_MEM32;
	device->port.regshift = 2;

	return early_serial8250_setup(device, NULL);
}

OF_EARLYCON_DECLARE(mtk8250, "mediatek,mt6577-uart", early_mtk8250_setup);
#endif

MODULE_AUTHOR("Matthias Brugger");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Mediatek 8250 serial port driver");
