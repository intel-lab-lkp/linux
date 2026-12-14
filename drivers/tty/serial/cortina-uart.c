// SPDX-License-Identifier: GPL-2.0
/*
 * UART driver for Cortina SoCs (Cortina Systems CS75xx "Goldengate G2")
 *
 * Copyright (C) 2026 Fil Dunsky <filipp.dunsky@gmail.com>
 *
 * Based on serial_cortina.c from the Cortina Systems vendor kernel.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/console.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/serial.h>
#include <linux/serial_core.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>

#define CORTINA_UART_CFG			0x00
#define   CORTINA_UART_CFG_BAUD		GENMASK(31, 8)
#define   CORTINA_UART_CFG_EN		BIT(7)
#define   CORTINA_UART_CFG_RX_EN		BIT(6)
#define   CORTINA_UART_CFG_TX_EN		BIT(5)
#define   CORTINA_UART_CFG_PARITY_EN	BIT(4)
#define   CORTINA_UART_CFG_PARITY_EVEN	BIT(3)
#define   CORTINA_UART_CFG_STOP_2BIT	BIT(2)
#define   CORTINA_UART_CFG_CHAR		GENMASK(1, 0)
#define CORTINA_UART_RX_SAMPLE		0x08
#define CORTINA_UART_TXDAT		0x10
#define CORTINA_UART_RXDAT		0x14
#define   CORTINA_UART_RXDAT_VALID	BIT(8)
#define   CORTINA_UART_RXDAT_DATA	GENMASK(7, 0)
#define CORTINA_UART_INFO		0x18
#define   CORTINA_UART_INFO_TX_EMPTY	BIT(3)
#define   CORTINA_UART_INFO_TX_FULL	BIT(2)
#define   CORTINA_UART_INFO_RX_EMPTY	BIT(1)
#define CORTINA_UART_IE			0x1c
#define CORTINA_UART_INT			0x24

/* Interrupt bits, shared by the IE and INT registers */
#define CORTINA_UART_IRQ_RX_NONEMPTY	BIT(6)
#define CORTINA_UART_IRQ_TX_EMPTY	BIT(5)
#define CORTINA_UART_IRQ_RX_OVERRUN	BIT(3)
#define CORTINA_UART_IRQ_RX_PARITY	BIT(2)
#define CORTINA_UART_IRQ_RX_STOP		BIT(1)
#define CORTINA_UART_IRQ_ALL		GENMASK(6, 0)
#define CORTINA_UART_IRQ_RX_ERR		(CORTINA_UART_IRQ_RX_PARITY | \
					 CORTINA_UART_IRQ_RX_STOP)

#define CORTINA_UART_DIV_MIN		16
#define CORTINA_UART_DIV_MAX		FIELD_MAX(CORTINA_UART_CFG_BAUD)

#define CORTINA_UART_NR_PORTS		4
#define CORTINA_UART_FIFO_SIZE		16
#define CORTINA_UART_POLL_TIMEOUT_US	10000
#define CORTINA_UART_RX_BUDGET		256

struct cortina_uart_port {
	struct uart_port port;
	struct clk *clk;
};

static struct cortina_uart_port *cortina_uart_ports[CORTINA_UART_NR_PORTS];
static DEFINE_MUTEX(cortina_uart_ports_lock);

static void cortina_uart_ie_update(struct uart_port *port, u32 clear, u32 set)
{
	u32 ie = readl(port->membase + CORTINA_UART_IE);

	writel((ie & ~clear) | set, port->membase + CORTINA_UART_IE);
}

static void __maybe_unused cortina_uart_putchar(struct uart_port *port,
						unsigned char ch)
{
	u64 timeout_us;
	u32 info;

	/* Wait for one character to leave the FIFO, which is slow at low rates */
	timeout_us = max_t(u64, CORTINA_UART_POLL_TIMEOUT_US,
			   div_u64((u64)port->frame_time * 2, NSEC_PER_USEC));
	if (readl_poll_timeout_atomic(port->membase + CORTINA_UART_INFO, info,
				      !(info & CORTINA_UART_INFO_TX_FULL), 1,
				      timeout_us))
		return;

	writel(ch, port->membase + CORTINA_UART_TXDAT);
}

static unsigned int cortina_uart_tx_empty(struct uart_port *port)
{
	u32 info = readl(port->membase + CORTINA_UART_INFO);

	return (info & CORTINA_UART_INFO_TX_EMPTY) ? TIOCSER_TEMT : 0;
}

/*
 * There are no modem control lines, but serial_core calls ->set_mctrl()
 * unconditionally.
 */
static void cortina_uart_set_mctrl(struct uart_port *port, unsigned int mctrl)
{
}

static unsigned int cortina_uart_get_mctrl(struct uart_port *port)
{
	return TIOCM_CTS | TIOCM_DSR | TIOCM_CAR;
}

static void cortina_uart_stop_tx(struct uart_port *port)
{
	cortina_uart_ie_update(port, CORTINA_UART_IRQ_TX_EMPTY, 0);
}

static void cortina_uart_tx_chars(struct uart_port *port)
{
	u8 ch;

	/* A priority byte still needs the IRQ if the FIFO is full. */
	if (port->x_char && (readl(port->membase + CORTINA_UART_INFO) &
			     CORTINA_UART_INFO_TX_FULL))
		return;

	uart_port_tx(port, ch,
		     !(readl(port->membase + CORTINA_UART_INFO) &
		       CORTINA_UART_INFO_TX_FULL),
		     writel(ch, port->membase + CORTINA_UART_TXDAT));
}

static void cortina_uart_start_tx(struct uart_port *port)
{
	/*
	 * The TX empty interrupt only fires when the FIFO drains, so prime
	 * the FIFO here. Drop a stale TX empty event first: it would fire
	 * at once while the FIFO is being filled.
	 */
	writel(CORTINA_UART_IRQ_TX_EMPTY, port->membase + CORTINA_UART_INT);
	cortina_uart_ie_update(port, 0, CORTINA_UART_IRQ_TX_EMPTY);
	cortina_uart_tx_chars(port);
}

static void cortina_uart_stop_rx(struct uart_port *port)
{
	cortina_uart_ie_update(port, CORTINA_UART_IRQ_RX_NONEMPTY, 0);
}

static void cortina_uart_rx_chars(struct uart_port *port, u32 status)
{
	struct tty_port *tport = &port->state->port;
	unsigned int budget = CORTINA_UART_RX_BUDGET;
	u32 data, err;

	if (status & CORTINA_UART_IRQ_RX_OVERRUN)
		port->icount.overrun++;
	if (status & CORTINA_UART_IRQ_RX_PARITY)
		port->icount.parity++;
	if (status & CORTINA_UART_IRQ_RX_STOP)
		port->icount.frame++;

	/*
	 * The parity and framing error status is only latched in the interrupt
	 * register, not per character, so charge it to the first character
	 * read in this pass.
	 */
	err = status & port->read_status_mask & CORTINA_UART_IRQ_RX_ERR;

	while (budget-- && !(readl(port->membase + CORTINA_UART_INFO) &
			     CORTINA_UART_INFO_RX_EMPTY)) {
		u8 ch, flag = TTY_NORMAL;
		u32 ch_err = err;

		data = readl(port->membase + CORTINA_UART_RXDAT);
		if (!(data & CORTINA_UART_RXDAT_VALID))
			continue;

		port->icount.rx++;
		ch = FIELD_GET(CORTINA_UART_RXDAT_DATA, data);
		err = 0;

		if (ch_err & CORTINA_UART_IRQ_RX_PARITY)
			flag = TTY_PARITY;
		else if (ch_err & CORTINA_UART_IRQ_RX_STOP)
			flag = TTY_FRAME;

		uart_insert_char(port, ch_err | CORTINA_UART_RXDAT_VALID, 0,
				 ch, flag);
	}

	/* The characters left in the FIFO were received before the lost ones */
	if (status & CORTINA_UART_IRQ_RX_OVERRUN)
		uart_insert_char(port, CORTINA_UART_IRQ_RX_OVERRUN, 0, 0,
				 TTY_OVERRUN);

	tty_flip_buffer_push(tport);
}

static irqreturn_t cortina_uart_isr(int irq, void *dev_id)
{
	struct uart_port *port = dev_id;
	u32 status, pending;

	guard(uart_port_lock_irqsave)(port);

	status = readl(port->membase + CORTINA_UART_INT);
	pending = status & readl(port->membase + CORTINA_UART_IE);
	if (!pending)
		return IRQ_NONE;

	/*
	 * The RX error bits are not enabled as interrupts. Leave them latched
	 * until the characters they belong to are read.
	 */
	if (pending & CORTINA_UART_IRQ_RX_NONEMPTY)
		pending |= status & (CORTINA_UART_IRQ_RX_OVERRUN |
				     CORTINA_UART_IRQ_RX_ERR);
	writel(pending, port->membase + CORTINA_UART_INT);

	if (pending & CORTINA_UART_IRQ_RX_NONEMPTY)
		cortina_uart_rx_chars(port, status);
	if (pending & CORTINA_UART_IRQ_TX_EMPTY)
		cortina_uart_tx_chars(port);

	return IRQ_HANDLED;
}

static void cortina_uart_rx_flush(struct uart_port *port)
{
	unsigned int n = CORTINA_UART_RX_BUDGET;

	while (n-- && !(readl(port->membase + CORTINA_UART_INFO) &
			CORTINA_UART_INFO_RX_EMPTY))
		readl(port->membase + CORTINA_UART_RXDAT);
}

static int cortina_uart_startup(struct uart_port *port)
{
	u32 cfg;
	int ret;

	scoped_guard(uart_port_lock_irqsave, port) {
		writel(0, port->membase + CORTINA_UART_IE);
		writel(CORTINA_UART_IRQ_ALL, port->membase + CORTINA_UART_INT);
	}

	ret = request_irq(port->irq, cortina_uart_isr, 0, dev_name(port->dev),
			  port);
	if (ret)
		return ret;

	guard(uart_port_lock_irqsave)(port);

	cfg = readl(port->membase + CORTINA_UART_CFG);
	cfg |= CORTINA_UART_CFG_EN | CORTINA_UART_CFG_RX_EN | CORTINA_UART_CFG_TX_EN;
	writel(cfg, port->membase + CORTINA_UART_CFG);

	/* Drop whatever was received while the port was closed */
	cortina_uart_rx_flush(port);
	writel(CORTINA_UART_IRQ_ALL, port->membase + CORTINA_UART_INT);

	writel(CORTINA_UART_IRQ_RX_NONEMPTY, port->membase + CORTINA_UART_IE);

	return 0;
}

static void cortina_uart_shutdown(struct uart_port *port)
{
	scoped_guard(uart_port_lock_irqsave, port) {
		writel(0, port->membase + CORTINA_UART_IE);
		/* Polling can still receive characters after the last TTY close. */
		if (!IS_ENABLED(CONFIG_CONSOLE_POLL))
			writel(readl(port->membase + CORTINA_UART_CFG) &
			       ~CORTINA_UART_CFG_RX_EN,
			       port->membase + CORTINA_UART_CFG);
	}

	free_irq(port->irq, port);
}

static void cortina_uart_set_termios(struct uart_port *port,
				     struct ktermios *termios,
				     const struct ktermios *old)
{
	unsigned int baud, div;
	u32 cfg;

	/* No hardware flow control or mark/space parity support */
	termios->c_cflag &= ~(CRTSCTS | CMSPAR);

	baud = uart_get_baud_rate(port, termios, old,
				  DIV_ROUND_UP(port->uartclk, CORTINA_UART_DIV_MAX),
				  port->uartclk / CORTINA_UART_DIV_MIN);
	div = DIV_ROUND_CLOSEST(port->uartclk, baud);
	baud = DIV_ROUND_CLOSEST(port->uartclk, div);

	cfg = FIELD_PREP(CORTINA_UART_CFG_BAUD, div) | CORTINA_UART_CFG_EN |
	      CORTINA_UART_CFG_RX_EN | CORTINA_UART_CFG_TX_EN;
	cfg |= FIELD_PREP(CORTINA_UART_CFG_CHAR,
			  tty_get_char_size(termios->c_cflag) - 5);
	if (termios->c_cflag & CSTOPB)
		cfg |= CORTINA_UART_CFG_STOP_2BIT;
	if (termios->c_cflag & PARENB) {
		cfg |= CORTINA_UART_CFG_PARITY_EN;
		if (!(termios->c_cflag & PARODD))
			cfg |= CORTINA_UART_CFG_PARITY_EVEN;
	}

	guard(uart_port_lock_irqsave)(port);

	port->read_status_mask = CORTINA_UART_IRQ_RX_OVERRUN;
	if (termios->c_iflag & INPCK)
		port->read_status_mask |= CORTINA_UART_IRQ_RX_ERR;

	port->ignore_status_mask = 0;
	if (termios->c_iflag & IGNPAR) {
		port->ignore_status_mask |= CORTINA_UART_IRQ_RX_ERR;
		if (termios->c_iflag & IGNBRK)
			port->ignore_status_mask |= CORTINA_UART_IRQ_RX_OVERRUN;
	}
	/* Without CREAD everything received is dropped, overruns included */
	if (!(termios->c_cflag & CREAD))
		port->ignore_status_mask |= CORTINA_UART_RXDAT_VALID |
					    CORTINA_UART_IRQ_RX_OVERRUN;

	uart_update_timeout(port, termios->c_cflag, baud);

	writel(cfg, port->membase + CORTINA_UART_CFG);
	/* Sample the received bits in the middle of the bit time */
	writel(div / 2, port->membase + CORTINA_UART_RX_SAMPLE);

	if (tty_termios_baud_rate(termios))
		tty_termios_encode_baud_rate(termios, baud, baud);
}

static const char *cortina_uart_type(struct uart_port *port)
{
	return port->type == PORT_GENERIC ? "CORTINA" : NULL;
}

static void cortina_uart_config_port(struct uart_port *port, int flags)
{
	if (flags & UART_CONFIG_TYPE)
		port->type = PORT_GENERIC;
}

static int cortina_uart_verify_port(struct uart_port *port,
				    struct serial_struct *serinfo)
{
	if (serinfo->type != PORT_UNKNOWN && serinfo->type != PORT_GENERIC)
		return -EINVAL;
	if (serinfo->irq != port->irq)
		return -EINVAL;
	if (serinfo->xmit_fifo_size && serinfo->xmit_fifo_size != port->fifosize)
		return -EINVAL;

	return 0;
}

#ifdef CONFIG_CONSOLE_POLL
static int cortina_uart_poll_init(struct uart_port *port)
{
	u32 cfg, div;

	guard(uart_port_lock_irqsave)(port);

	cfg = readl(port->membase + CORTINA_UART_CFG);
	div = FIELD_GET(CORTINA_UART_CFG_BAUD, cfg);
	if (div < CORTINA_UART_DIV_MIN) {
		/* Start an unconfigured debug port at the serial core default. */
		div = DIV_ROUND_CLOSEST(port->uartclk, 9600);
		cfg = FIELD_PREP(CORTINA_UART_CFG_BAUD, div) |
		      FIELD_PREP(CORTINA_UART_CFG_CHAR, 3);
		writel(div / 2, port->membase + CORTINA_UART_RX_SAMPLE);
	}
	cfg |= CORTINA_UART_CFG_EN | CORTINA_UART_CFG_RX_EN | CORTINA_UART_CFG_TX_EN;
	writel(cfg, port->membase + CORTINA_UART_CFG);
	return 0;
}

static int cortina_uart_poll_get_char(struct uart_port *port)
{
	u32 data;

	if (readl(port->membase + CORTINA_UART_INFO) & CORTINA_UART_INFO_RX_EMPTY)
		return NO_POLL_CHAR;

	data = readl(port->membase + CORTINA_UART_RXDAT);
	if (!(data & CORTINA_UART_RXDAT_VALID))
		return NO_POLL_CHAR;

	return FIELD_GET(CORTINA_UART_RXDAT_DATA, data);
}

static void cortina_uart_poll_put_char(struct uart_port *port, unsigned char c)
{
	cortina_uart_putchar(port, c);
}
#endif

static const struct uart_ops cortina_uart_ops = {
	.tx_empty	= cortina_uart_tx_empty,
	.set_mctrl	= cortina_uart_set_mctrl,
	.get_mctrl	= cortina_uart_get_mctrl,
	.stop_tx	= cortina_uart_stop_tx,
	.start_tx	= cortina_uart_start_tx,
	.stop_rx	= cortina_uart_stop_rx,
	.startup	= cortina_uart_startup,
	.shutdown	= cortina_uart_shutdown,
	.set_termios	= cortina_uart_set_termios,
	.type		= cortina_uart_type,
	.config_port	= cortina_uart_config_port,
	.verify_port	= cortina_uart_verify_port,
#ifdef CONFIG_CONSOLE_POLL
	.poll_init	= cortina_uart_poll_init,
	.poll_get_char	= cortina_uart_poll_get_char,
	.poll_put_char	= cortina_uart_poll_put_char,
#endif
};

#ifdef CONFIG_SERIAL_CORTINA_CONSOLE
static void cortina_uart_console_write(struct console *co, const char *s,
				       unsigned int count)
{
	struct cortina_uart_port *up = cortina_uart_ports[co->index];
	struct uart_port *port;
	unsigned long flags;
	bool locked = true;
	u64 timeout_us;
	u32 ie, info;

	if (!up)
		return;
	port = &up->port;

	if (oops_in_progress)
		locked = uart_port_trylock_irqsave(port, &flags);
	else
		uart_port_lock_irqsave(port, &flags);

	ie = readl(port->membase + CORTINA_UART_IE);
	writel(ie & ~CORTINA_UART_IRQ_TX_EMPTY, port->membase + CORTINA_UART_IE);

	uart_console_write(port, s, count, cortina_uart_putchar);

	/* Wait for the whole FIFO to drain, which is slow at low rates */
	timeout_us = max_t(u64, CORTINA_UART_POLL_TIMEOUT_US,
			   div_u64((u64)port->frame_time * (port->fifosize + 1),
				   NSEC_PER_USEC));
	readl_poll_timeout_atomic(port->membase + CORTINA_UART_INFO, info,
				  info & CORTINA_UART_INFO_TX_EMPTY, 1, timeout_us);
	writel(ie, port->membase + CORTINA_UART_IE);

	if (locked)
		uart_port_unlock_irqrestore(port, flags);
}

static int cortina_uart_console_setup(struct console *co, char *options)
{
	struct cortina_uart_port *up;
	int baud = 115200;
	int bits = 8;
	int parity = 'n';
	int flow = 'n';

	if (co->index < 0 || co->index >= CORTINA_UART_NR_PORTS)
		return -ENODEV;

	up = cortina_uart_ports[co->index];
	if (!up)
		return -ENODEV;

	if (options)
		uart_parse_options(options, &baud, &parity, &bits, &flow);

	return uart_set_options(&up->port, co, baud, parity, bits, flow);
}

static struct uart_driver cortina_uart_driver;

static struct console cortina_uart_console = {
	.name	= "ttyCS",
	.write	= cortina_uart_console_write,
	.device	= uart_console_device,
	.setup	= cortina_uart_console_setup,
	.flags	= CON_PRINTBUFFER,
	.index	= -1,
	.data	= &cortina_uart_driver,
};

static void cortina_uart_earlycon_write(struct console *co, const char *s,
					unsigned int count)
{
	struct earlycon_device *dev = co->data;

	uart_console_write(&dev->port, s, count, cortina_uart_putchar);
}

static int __init cortina_uart_earlycon_setup(struct earlycon_device *dev,
					      const char *options)
{
	if (!dev->port.membase)
		return -ENODEV;

	dev->con->write = cortina_uart_earlycon_write;

	return 0;
}

OF_EARLYCON_DECLARE(cortina, "cortina,cs7542-uart", cortina_uart_earlycon_setup);

#define CORTINA_UART_CONSOLE	(&cortina_uart_console)
#else
#define CORTINA_UART_CONSOLE	NULL
#endif

static struct uart_driver cortina_uart_driver = {
	.owner		= THIS_MODULE,
	.driver_name	= "cortina-uart",
	.dev_name	= "ttyCS",
	.nr		= CORTINA_UART_NR_PORTS,
	.cons		= CORTINA_UART_CONSOLE,
};

static int cortina_uart_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cortina_uart_port *up;
	struct uart_port *port;
	struct resource *res;
	int id, ret;

	up = devm_kzalloc(dev, sizeof(*up), GFP_KERNEL);
	if (!up)
		return -ENOMEM;

	port = &up->port;

	port->membase = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(port->membase))
		return PTR_ERR(port->membase);

	ret = platform_get_irq(pdev, 0);
	if (ret < 0)
		return ret;
	port->irq = ret;

	up->clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(up->clk))
		return dev_err_probe(dev, PTR_ERR(up->clk), "failed to get clock\n");

	port->uartclk = clk_get_rate(up->clk);
	if (port->uartclk < CORTINA_UART_DIV_MIN * 9600)
		return dev_err_probe(dev, -EINVAL, "clock rate %u Hz is too low\n",
				     port->uartclk);

	port->dev = dev;
	port->mapbase = res->start;
	port->mapsize = resource_size(res);
	port->iotype = UPIO_MEM32;
	port->ops = &cortina_uart_ops;
	port->fifosize = CORTINA_UART_FIFO_SIZE;
	port->flags = UPF_BOOT_AUTOCONF | UPF_FIXED_PORT;

	platform_set_drvdata(pdev, up);

	guard(mutex)(&cortina_uart_ports_lock);

	id = of_alias_get_id(dev->of_node, "serial");
	if (id < 0) {
		for (id = 0; id < CORTINA_UART_NR_PORTS; id++)
			if (!cortina_uart_ports[id])
				break;
	}
	if (id >= CORTINA_UART_NR_PORTS)
		return dev_err_probe(dev, -EINVAL, "invalid port index %d\n", id);
	if (cortina_uart_ports[id])
		return dev_err_probe(dev, -EBUSY, "port %d already in use\n", id);

	port->line = id;
	cortina_uart_ports[id] = up;

	ret = uart_add_one_port(&cortina_uart_driver, port);
	if (ret)
		cortina_uart_ports[id] = NULL;

	return ret;
}

static void cortina_uart_remove(struct platform_device *pdev)
{
	struct cortina_uart_port *up = platform_get_drvdata(pdev);

	guard(mutex)(&cortina_uart_ports_lock);
	uart_remove_one_port(&cortina_uart_driver, &up->port);
	cortina_uart_ports[up->port.line] = NULL;
}

static const struct of_device_id cortina_uart_of_match[] = {
	{ .compatible = "cortina,cs7542-uart" },
	{ }
};
MODULE_DEVICE_TABLE(of, cortina_uart_of_match);

static struct platform_driver cortina_uart_platform_driver = {
	.probe	= cortina_uart_probe,
	.remove	= cortina_uart_remove,
	.driver	= {
		.name		= "cortina-uart",
		.of_match_table	= cortina_uart_of_match,
	},
};

static int __init cortina_uart_init(void)
{
	int ret;

	ret = uart_register_driver(&cortina_uart_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&cortina_uart_platform_driver);
	if (ret)
		uart_unregister_driver(&cortina_uart_driver);

	return ret;
}
module_init(cortina_uart_init);

static void __exit cortina_uart_exit(void)
{
	platform_driver_unregister(&cortina_uart_platform_driver);
	uart_unregister_driver(&cortina_uart_driver);
}
module_exit(cortina_uart_exit);

MODULE_AUTHOR("Fil Dunsky <filipp.dunsky@gmail.com>");
MODULE_DESCRIPTION("Cortina UART driver");
MODULE_LICENSE("GPL");
