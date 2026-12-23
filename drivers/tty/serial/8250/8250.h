/* SPDX-License-Identifier: GPL-2.0+ */
/*
 *  Driver for 8250/16550-type serial ports
 *
 *  Based on drivers/char/serial.c, by Linus Torvalds, Theodore Ts'o.
 *
 *  Copyright (C) 2001 Russell King.
 */

#include <linux/bits.h>
#include <linux/overflow.h>
#include <linux/serial_8250.h>
#include <linux/serial_core.h>
#include <linux/dmaengine.h>
#include <linux/tty.h>
#include <linux/workqueue.h>

#include "../serial_mctrl_gpio.h"

/*
 * TX DMA under the port lock. Only IDLE admits a new descriptor.
 *
 * RUNNING <-> PAUSED: the descriptor still owns the buffer.
 * STOP_FAILED -> SYNCING: even a successful async stop needs a barrier.
 * RESTART: DMA is quiescent, but the setter or worker owes a restart.
 */
enum uart_8250_tx_state {
	UART8250_TX_IDLE,
	UART8250_TX_RUNNING,
	UART8250_TX_PAUSED,
	UART8250_TX_STOP_FAILED,
	UART8250_TX_SYNCING,
	UART8250_TX_RESTART,
};

struct uart_8250_dma {
	int (*tx_dma)(struct uart_8250_port *p);
	int (*rx_dma)(struct uart_8250_port *p);
	int (*flush_rx_dma)(struct uart_8250_port *p);
	void (*prepare_tx_dma)(struct uart_8250_port *p);
	void (*finish_tx_dma)(struct uart_8250_port *p);
	void (*prepare_rx_dma)(struct uart_8250_port *p);
	void (*finish_rx_dma)(struct uart_8250_port *p);
	void (*rx_recovered)(struct uart_8250_port *p);
	void (*rx_retired)(struct uart_8250_port *p);
	void (*rx_config)(struct uart_8250_port *p);
	void (*set_sleep)(struct uart_8250_port *p, int sleep);
	/* Completion processing with the port lock held. */
	void (*rx_complete)(struct uart_8250_port *p);
	struct serial8250_dma_ctx *ctx;

	/* Filter function */
	dma_filter_fn		fn;
	/* Parameter to the filter function */
	void			*rx_param;
	void			*tx_param;

	struct dma_slave_config	rxconf;
	struct dma_slave_config	txconf;

	struct dma_chan		*rxchan;
	struct dma_chan		*txchan;

	/* Device address base for DMA operations */
	phys_addr_t		rx_dma_addr;
	phys_addr_t		tx_dma_addr;

	/* DMA address of the buffer in memory */
	dma_addr_t		rx_addr;
	dma_addr_t		tx_addr;

	dma_cookie_t		rx_cookie;
	dma_cookie_t		tx_cookie;
	struct task_struct	*tx_query;
	struct task_struct	*rx_query;

	void			*rx_buf;

	size_t			rx_size;
	size_t			tx_size;
	size_t			tx_offset;
	u8			*tx_spare;

	struct uart_8250_port	*port;
	struct delayed_work	tx_flush_work;
	struct delayed_work	rx_flush_work;
	struct work_struct	rx_retire_work;
	unsigned long		rx_pause_deadline;
	unsigned long		rx_retry_delay;
	u8			rx_ier_mask;
	unsigned char		tx_err;
	/* RX DMA may access the FIFO; independent of callback retirement. */
	unsigned char		rx_running;
	/* A private ring retains FIFO ownership between descriptors. */
	bool			rx_ring;
	/* Protected by the UART port lock. */
	enum uart_8250_tx_state	tx_state;
	bool			tx_paused;
	bool			tx_check_cookie;
	bool			tx_pio;
	bool			tx_flushed;
	bool			setting_termios;
	bool			termios_pending;
	bool			termios_rejected;
	/* The variant's setter does not alias the DMA destination. */
	bool			live_termios;
	bool			shutting_down;
	/* Do not recover an LCR write by resetting a DMA-owned FIFO. */
	bool			stop_failed;
	bool			break_clear_failed;
	bool			rx_terminating;
	/* Keep RX masked until the pending flush is retired. */
	bool			rx_pause_pending;
	bool			rx_clear_pending;
	bool			rx_tx_pending;
	bool			divisor_pending;
	bool			rx_err;
};

/* Suspend and live port reconfiguration retain the receiving tty. */
static inline bool serial8250_keep_rx(struct uart_port *port)
{
	struct tty_port *tport = &port->state->port;
	struct tty_struct *tty = tty_port_tty_get(tport);
	bool keep;

	/* Final close drops the last user before invoking the driver shutdown. */
	scoped_guard(spinlock_irqsave, &tport->lock)
		keep = tport->count > 0;
	keep = keep && tty && !test_bit(TTY_HUPPING, &tty->flags) &&
	       !test_bit(TTY_HUPPED, &tty->flags);

	tty_kref_put(tty);
	return keep;
}

struct old_serial_port {
	unsigned int uart;
	unsigned int baud_base;
	unsigned int port;
	unsigned int irq;
	upf_t        flags;
	unsigned char io_type;
	unsigned char __iomem *iomem_base;
	unsigned short iomem_reg_shift;
};

struct serial8250_config {
	const char	*name;
	unsigned short	fifo_size;
	unsigned short	tx_loadsz;
	unsigned char	fcr;
	u16		rxtrig_bytes[UART_FCR_R_TRIG_MAX_STATE];
	unsigned int	flags;
};

int serial8250_bytes_to_fcr(const u16 *rxtrig_bytes, u16 bytes);

enum uart_port_type {
	/* Internal 8250 only */
	UART_PORT_AIROHA		= 124,
	UART_PORT_AIROHA_HS		= 125,
};

#define UART_CAP_FIFO	BIT(8)	/* UART has FIFO */
#define UART_CAP_EFR	BIT(9)	/* UART has EFR */
#define UART_CAP_SLEEP	BIT(10)	/* UART has IER sleep */
#define UART_CAP_AFE	BIT(11)	/* MCR-based hw flow control */
#define UART_CAP_UUE	BIT(12)	/* UART needs IER bit 6 set (Xscale) */
#define UART_CAP_RTOIE	BIT(13)	/* UART needs IER bit 4 set (Xscale, Tegra) */
#define UART_CAP_HFIFO	BIT(14)	/* UART has a "hidden" FIFO */
#define UART_CAP_RPM	BIT(15)	/* Runtime PM is active while idle */
#define UART_CAP_IRDA	BIT(16)	/* UART supports IrDA line discipline */
#define UART_CAP_MINI	BIT(17)	/* Mini UART on BCM283X family lacks:
					 * STOP PARITY EPAR SPAR WLEN5 WLEN6
					 */
#define UART_CAP_NOTEMT	BIT(18)	/* UART without interrupt on TEMT available */

#define UART_BUG_QUOT	BIT(0)	/* UART has buggy quot LSB */
#define UART_BUG_TXEN	BIT(1)	/* UART has buggy TX IIR status */
#define UART_BUG_NOMSR	BIT(2)	/* UART has buggy MSR status bits (Au1x00) */
#define UART_BUG_THRE	BIT(3)	/* UART has buggy THRE reassertion */
#define UART_BUG_TXRACE	BIT(5)	/* UART Tx fails to set remote DR */

/* Module parameters */
#define UART_NR	CONFIG_SERIAL_8250_NR_UARTS

extern unsigned int nr_uarts;

#define SERIAL8250_PORT_FLAGS(_base, _irq, _flags)		\
	{							\
		.iobase		= _base,			\
		.irq		= _irq,				\
		.uartclk	= 1843200,			\
		.iotype		= UPIO_PORT,			\
		.flags		= UPF_BOOT_AUTOCONF | (_flags),	\
	}

#define SERIAL8250_PORT(_base, _irq) SERIAL8250_PORT_FLAGS(_base, _irq, 0)

extern struct uart_driver serial8250_reg;
void serial8250_register_ports(struct uart_driver *drv, struct device *dev);

/* Legacy ISA bus related APIs */
typedef void (*serial8250_isa_config_fn)(int, struct uart_port *, u32 *);
extern serial8250_isa_config_fn serial8250_isa_config;

void serial8250_isa_init_ports(void);

extern struct platform_device *serial8250_isa_devs;

static inline int serial_in(struct uart_8250_port *up, int offset)
{
	return up->port.serial_in(&up->port, offset);
}

static inline void serial_out(struct uart_8250_port *up, int offset, int value)
{
	up->port.serial_out(&up->port, offset, value);
}

static inline bool serial8250_rx_dma_running(struct uart_8250_port *up)
{
	return up->dma && up->dma->rx_running;
}

static inline bool serial8250_rx_dma_recovering(struct uart_8250_port *up)
{
	return up->dma &&
	       (up->dma->rx_pause_pending ||
		((up->dma->rx_err || up->dma->rx_running) && up->dma->rx_terminating));
}

void serial8250_ring_status(struct uart_8250_port *up, unsigned int iir, u16 status);
void serial8250_dma_errors(struct uart_8250_port *up, u16 status);

/* Keep the desired enables in up->ier while RX DMA recovery masks hardware. */
static inline void serial8250_out_IER(struct uart_8250_port *up, u8 ier)
{
	lockdep_assert_held_once(&up->port.lock);

	if (up->dma && up->dma->shutting_down)
		ier = 0;
	else if (serial8250_rx_dma_recovering(up))
		ier &= ~(UART_IER_RDI | UART_IER_RLSI | UART_IER_RTOIE | up->dma->rx_ier_mask);
	else if (up->dma && up->dma->rx_ring)
		ier &= ~up->dma->rx_ier_mask;
	serial_out(up, UART_IER, ier);
}

/**
 *	serial_lsr_in - Read LSR register and preserve flags across reads
 *	@up:	uart 8250 port
 *
 *	Read LSR register and handle saving non-preserved flags across reads.
 *	The flags that are not preserved across reads are stored into
 *	up->lsr_saved_flags.
 *
 *	Returns LSR value or'ed with the preserved flags (if any).
 */
static inline u16 serial_lsr_in(struct uart_8250_port *up)
{
	u16 lsr = up->lsr_saved_flags;

	lsr |= serial_in(up, UART_LSR);
	up->lsr_saved_flags = lsr & up->lsr_save_mask;

	return lsr;
}

/*
 * For the 16C950
 */
static void serial_icr_write(struct uart_8250_port *up, int offset, int value)
{
	serial_out(up, UART_SCR, offset);
	serial_out(up, UART_ICR, value);
}

static unsigned int __maybe_unused serial_icr_read(struct uart_8250_port *up,
						   int offset)
{
	unsigned int value;

	serial_icr_write(up, UART_ACR, up->acr | UART_ACR_ICRRD);
	serial_out(up, UART_SCR, offset);
	value = serial_in(up, UART_ICR);
	serial_icr_write(up, UART_ACR, up->acr);

	return value;
}

void serial8250_clear_fifos(struct uart_8250_port *p);
void serial8250_clear_and_reinit_fifos(struct uart_8250_port *p);
void serial8250_fifo_wait_for_lsr_thre(struct uart_8250_port *up,
				       struct nbcon_write_context *wctxt,
				       unsigned int count);
void serial8250_wait_for_xmitr(struct uart_8250_port *up, int bits);

void serial8250_rpm_get(struct uart_8250_port *p);
void serial8250_rpm_put(struct uart_8250_port *p);
void serial8250_console_tty_busy(struct uart_8250_port *up, bool busy);
DEFINE_GUARD(serial8250_rpm, struct uart_8250_port *,
	     serial8250_rpm_get(_T), serial8250_rpm_put(_T));

/* Throttle, overrun backoff and half duplex only mask RX temporarily. */
static inline bool serial8250_rx_backoff(struct uart_8250_port *up)
{
	return up->overrun_backoff_time_ms && delayed_work_pending(&up->overrun_backoff);
}

static inline bool serial8250_rx_masked(struct uart_8250_port *up)
{
	return up->rx_stopped || up->rx_throttled || serial8250_rx_backoff(up);
}

static inline bool serial8250_rx_blocked(struct uart_8250_port *up)
{
	return serial8250_rx_masked(up) ||
	       (up->dma && up->dma->shutting_down) ||
	       serial8250_rx_dma_recovering(up) ||
	       (up->em485 && !up->em485->tx_stopped &&
		!(up->port.rs485.flags & SER_RS485_RX_DURING_TX));
}

static inline void serial8250_mask_rx(struct uart_8250_port *up)
{
	lockdep_assert_held_once(&up->port.lock);

	up->ier &= ~(UART_IER_RLSI | UART_IER_RDI);
	/* OMAP restores the shadow under this lock before allowing access. */
	if (!up->rpm_suspended)
		serial8250_out_IER(up, up->ier);
}

static inline u32 serial_dl_read(struct uart_8250_port *up)
{
	return up->dl_read(up);
}

static inline void serial_dl_write(struct uart_8250_port *up, u32 value)
{
	up->dl_write(up, value);
}

static inline void serial8250_set_THRI(struct uart_8250_port *up)
{
	/* Port locked to synchronize UART_IER access against the console. */
	lockdep_assert_held_once(&up->port.lock);

	if (up->ier & UART_IER_THRI)
		return;
	up->ier |= UART_IER_THRI;
	serial8250_out_IER(up, up->ier);

	/* Some UARTs miss the interrupt if THRE is already asserted. */
	if ((up->bugs & UART_BUG_TXEN) && (serial_lsr_in(up) & UART_LSR_THRE))
		serial8250_tx_chars(up);
}

static inline bool serial8250_clear_THRI(struct uart_8250_port *up)
{
	/* Port locked to synchronize UART_IER access against the console. */
	lockdep_assert_held_once(&up->port.lock);

	if (!(up->ier & UART_IER_THRI))
		return false;
	up->ier &= ~UART_IER_THRI;
	if (!up->rpm_suspended)
		serial8250_out_IER(up, up->ier);
	return true;
}

struct uart_8250_port *serial8250_setup_port(int index);
struct uart_8250_port *serial8250_get_port(int line);
int serial8250_suspend_owned_port(struct uart_8250_port *up, struct device *dev);
void serial8250_resume_owned_port(struct uart_8250_port *up, struct device *dev);
void serial8250_unregister_owned_port(struct uart_8250_port *up, struct device *dev);

int serial8250_em485_config(struct uart_port *port, struct ktermios *termios,
			    struct serial_rs485 *rs485);
void serial8250_em485_start_tx(struct uart_8250_port *p, bool toggle_ier);
void serial8250_em485_stop_tx(struct uart_8250_port *p, bool toggle_ier);
void serial8250_em485_destroy(struct uart_8250_port *p);
void serial8250_em485_finish_shutdown(struct uart_8250_port *up);
extern struct serial_rs485 serial8250_em485_supported;

/* MCR <-> TIOCM conversion */
static inline int serial8250_TIOCM_to_MCR(int tiocm)
{
	int mcr = 0;

	if (tiocm & TIOCM_RTS)
		mcr |= UART_MCR_RTS;
	if (tiocm & TIOCM_DTR)
		mcr |= UART_MCR_DTR;
	if (tiocm & TIOCM_OUT1)
		mcr |= UART_MCR_OUT1;
	if (tiocm & TIOCM_OUT2)
		mcr |= UART_MCR_OUT2;
	if (tiocm & TIOCM_LOOP)
		mcr |= UART_MCR_LOOP;

	return mcr;
}

static inline int serial8250_MCR_to_TIOCM(int mcr)
{
	int tiocm = 0;

	if (mcr & UART_MCR_RTS)
		tiocm |= TIOCM_RTS;
	if (mcr & UART_MCR_DTR)
		tiocm |= TIOCM_DTR;
	if (mcr & UART_MCR_OUT1)
		tiocm |= TIOCM_OUT1;
	if (mcr & UART_MCR_OUT2)
		tiocm |= TIOCM_OUT2;
	if (mcr & UART_MCR_LOOP)
		tiocm |= TIOCM_LOOP;

	return tiocm;
}

/* MSR <-> TIOCM conversion */
static inline int serial8250_MSR_to_TIOCM(int msr)
{
	int tiocm = 0;

	if (msr & UART_MSR_DCD)
		tiocm |= TIOCM_CAR;
	if (msr & UART_MSR_RI)
		tiocm |= TIOCM_RNG;
	if (msr & UART_MSR_DSR)
		tiocm |= TIOCM_DSR;
	if (msr & UART_MSR_CTS)
		tiocm |= TIOCM_CTS;

	return tiocm;
}

static inline void serial8250_out_MCR(struct uart_8250_port *up, int value)
{
	serial_out(up, UART_MCR, value);

	if (up->gpios)
		mctrl_gpio_set(up->gpios, serial8250_MCR_to_TIOCM(value));
}

static inline int serial8250_in_MCR(struct uart_8250_port *up)
{
	int mctrl;

	mctrl = serial_in(up, UART_MCR);

	if (up->gpios) {
		unsigned int mctrl_gpio = 0;

		mctrl_gpio = mctrl_gpio_get_outputs(up->gpios, &mctrl_gpio);
		mctrl |= serial8250_TIOCM_to_MCR(mctrl_gpio);
	}

	return mctrl;
}

#ifdef CONFIG_SERIAL_8250_PNP
int serial8250_pnp_init(void);
void serial8250_pnp_exit(void);
#else
static inline int serial8250_pnp_init(void) { return 0; }
static inline void serial8250_pnp_exit(void) { }
#endif

#ifdef CONFIG_SERIAL_8250_FINTEK
int fintek_8250_probe(struct uart_8250_port *uart);
#else
static inline int fintek_8250_probe(struct uart_8250_port *uart) { return 0; }
#endif

#ifdef CONFIG_ARCH_OMAP1
#include <linux/soc/ti/omap1-soc.h>
static inline int is_omap1_8250(const struct uart_port *port)
{
	int res;

	switch (port->mapbase) {
	case OMAP1_UART1_BASE:
	case OMAP1_UART2_BASE:
	case OMAP1_UART3_BASE:
		res = 1;
		break;
	default:
		res = 0;
		break;
	}

	return res;
}

static inline int is_omap1510_8250(struct uart_8250_port *pt)
{
	if (!cpu_is_omap1510())
		return 0;

	return is_omap1_8250(&pt->port);
}
#else
static inline int is_omap1_8250(const struct uart_port *port)
{
	return 0;
}
static inline int is_omap1510_8250(struct uart_8250_port *pt)
{
	return 0;
}
#endif

static inline unsigned int serial8250_port_size(const struct uart_port *port)
{
	unsigned int size;

	if (port->mapsize)
		return port->mapsize;
	if (check_shl_overflow(is_omap1_8250(port) ? 0x16U : 8U, port->regshift, &size))
		return 0;
	return size;
}

static inline bool serial8250_tx_dma_active(const struct uart_8250_dma *dma)
{
	return dma->tx_state == UART8250_TX_RUNNING || dma->tx_state == UART8250_TX_PAUSED;
}

static inline bool serial8250_tx_dma_stopping(const struct uart_8250_dma *dma)
{
	return dma->tx_state == UART8250_TX_STOP_FAILED ||
	       dma->tx_state == UART8250_TX_SYNCING;
}

/*
 * Only IDLE can hand the FIFO to DMA. The setter can release the
 * register bank before serial core commits software CTS. Keep one
 * restart until both parts of the change are complete.
 */
static inline bool serial8250_tx_ready(struct uart_port *port)
{
	return port->x_char ||
	       (!uart_tx_stopped(port) &&
		!kfifo_is_empty(&port->state->port.xmit_fifo));
}

static inline bool serial8250_tx_dma_defer(struct uart_8250_dma *dma)
{
	if (dma->tx_state != UART8250_TX_IDLE)
		return true;
	if (!dma->setting_termios && !dma->termios_pending &&
	    !READ_ONCE(dma->port->port.state->changing_termios))
		return false;

	dma->tx_state = UART8250_TX_RESTART;
	serial8250_clear_THRI(dma->port);
	if (!dma->setting_termios)
		mod_delayed_work(system_percpu_wq, &dma->tx_flush_work,
				 dma->termios_pending ? 0 : 1);
	return true;
}

#ifdef CONFIG_SERIAL_8250_DMA
bool serial8250_begin_termios(struct uart_8250_port *up, struct ktermios *termios,
			      const struct ktermios *old, bool clock_update);
void serial8250_end_termios(struct uart_8250_port *up);
extern int serial8250_tx_dma(struct uart_8250_port *);
int serial8250_rx_dma_submit(struct uart_8250_dma *dma,
			     struct dma_async_tx_descriptor *desc);
extern void serial8250_tx_dma_flush(struct uart_8250_port *);
int serial8250_tx_dma_submit(struct uart_8250_port *p, struct scatterlist *sgl,
			      unsigned int nents, unsigned int count);
extern int serial8250_rx_dma(struct uart_8250_port *);
int serial8250_rx_dma_flush(struct uart_8250_port *p);
extern int serial8250_request_dma(struct uart_8250_port *);
bool serial8250_dma_busy(const struct uart_port *port);
bool serial8250_dma_hold_region(struct uart_8250_port *up);
void serial8250_dma_wait(struct device *dev);
bool serial8250_release_dma(struct uart_8250_port *p, bool keep_rx);

static inline void serial8250_do_prepare_tx_dma(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;

	if (dma->prepare_tx_dma)
		dma->prepare_tx_dma(p);
}

static inline void serial8250_do_prepare_rx_dma(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;

	if (dma->prepare_rx_dma)
		dma->prepare_rx_dma(p);
}

/* Includes a cancelled descriptor until the worker completes its barrier. */
static inline bool serial8250_tx_dma_running(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;

	return dma && (serial8250_tx_dma_active(dma) || serial8250_tx_dma_stopping(dma));
}

static inline bool serial8250_tx_dma_blocked(struct uart_8250_dma *dma)
{
	return dma->shutting_down || dma->divisor_pending || serial8250_tx_dma_defer(dma);
}

/* Called with the port locked after DMA completion or cancellation. */
static inline void serial8250_tx_dma_restart(struct uart_8250_port *p,
					     bool force_thri)
{
	struct uart_8250_em485 *em485 = p->em485;
	struct uart_port *port = &p->port;

	if (p->dma->shutting_down || p->tx_shutdown || serial8250_tx_dma_defer(p->dma))
		return;
	if (p->rpm_suspended) {
		p->rpm_tx_pending = true;
		return;
	}

	/* Apply deferred register changes even if TX stays idle. */
	if (p->dma->finish_tx_dma)
		p->dma->finish_tx_dma(p);
	if (p->dma->divisor_pending)
		return;

	/*
	 * RS-485 may have been reconfigured since the previous transfer.
	 * Leave a pending start to the timer, otherwise use the current
	 * direction and pre-send delay for any new data.
	 */
	if (em485 && em485->active_timer == &em485->start_tx_timer)
		return;

	if (serial8250_tx_ready(port)) {
		port->ops->start_tx(port);
		return;
	}

	/* The stop timer owns the last TX reference and direction change. */
	if (em485 && em485->active_timer == &em485->stop_tx_timer)
		return;

	/* A stop can consume the TX reference while a restart is pending. */
	if ((p->capabilities & UART_CAP_RPM) && !p->rpm_tx_active)
		return;

	if (p->dma->tx_dma(p) || (force_thri && p->dma->tx_state == UART8250_TX_IDLE))
		serial8250_set_THRI(p);
}

/* A nested register update can share the setter's pause, not end it. */
static inline bool serial8250_tx_dma_pause(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;
	int ret;

	lockdep_assert_held_once(&p->port.lock);
	if (dma->tx_state != UART8250_TX_RUNNING)
		return dma->tx_state == UART8250_TX_PAUSED;

	if (!dma->txchan->device->device_resume)
		return false;
	ret = dmaengine_pause(dma->txchan);
	if (ret) {
		/* DW AXI leaves the suspend request set on timeout. */
		if (ret == -EAGAIN)
			dmaengine_resume(dma->txchan);
		return false;
	}
	dma->tx_paused = true;
	dma->tx_state = UART8250_TX_PAUSED;
	return true;
}

static inline void serial8250_tx_dma_resume(struct uart_8250_port *p)
{
	struct uart_8250_dma *dma = p->dma;

	lockdep_assert_held_once(&p->port.lock);
	if (dma->tx_state != UART8250_TX_PAUSED || dma->setting_termios ||
	    dma->shutting_down || p->tx_shutdown || dma->divisor_pending)
		return;

	/* The driver setter returns before serial core publishes software CTS. */
	if (READ_ONCE(p->port.state->changing_termios)) {
		p->port.state->restart_after_termios = true;
		return;
	}

	/* Pausing DMA does not drain the UART FIFO, especially with CTS low. */
	if (p->port.x_char && !(serial_lsr_in(p) & UART_LSR_THRE)) {
		serial8250_set_THRI(p);
		return;
	}
	serial8250_clear_THRI(p);
	/* A priority character bypasses the stop, the descriptor does not. */
	if (p->port.x_char)
		uart_xchar_out(&p->port, UART_TX);
	if (uart_tx_stopped(&p->port))
		return;

	if (dmaengine_resume(dma->txchan)) {
		mod_delayed_work(system_percpu_wq, &dma->tx_flush_work, msecs_to_jiffies(100));
		return;
	}
	dma->tx_paused = false;
	dma->tx_state = UART8250_TX_RUNNING;
}
#else
static inline bool serial8250_begin_termios(struct uart_8250_port *up, struct ktermios *termios,
					    const struct ktermios *old, bool clock_update)
{
	return true;
}
static inline void serial8250_end_termios(struct uart_8250_port *up) { }
static inline int serial8250_tx_dma(struct uart_8250_port *p)
{
	return -1;
}
static inline void serial8250_tx_dma_flush(struct uart_8250_port *p) { }
static inline int serial8250_rx_dma(struct uart_8250_port *p)
{
	return -1;
}

static inline int serial8250_rx_dma_flush(struct uart_8250_port *p)
{
	return 0;
}

static inline int serial8250_request_dma(struct uart_8250_port *p)
{
	return -1;
}
static inline bool serial8250_release_dma(struct uart_8250_port *p, bool keep_rx)
{
	return true;
}
static inline bool serial8250_dma_busy(const struct uart_port *port) { return false; }
static inline bool serial8250_dma_hold_region(struct uart_8250_port *up)
{
	return false;
}
static inline void serial8250_dma_wait(struct device *dev) { }

static inline bool serial8250_tx_dma_running(struct uart_8250_port *p)
{
	return false;
}
static inline bool serial8250_tx_dma_blocked(struct uart_8250_dma *dma)
{
	return false;
}

static inline bool serial8250_tx_dma_pause(struct uart_8250_port *p) { return false; }
static inline void serial8250_tx_dma_resume(struct uart_8250_port *p) { }
#endif

void serial8250_set_sleep(struct uart_8250_port *p, int sleep);

static inline int ns16550a_goto_highspeed(struct uart_8250_port *up)
{
	unsigned char status;

	status = serial_in(up, 0x04); /* EXCR2 */
#define PRESL(x) ((x) & 0x30)
	if (PRESL(status) == 0x10) {
		/* already in high speed mode */
		return 0;
	} else {
		status &= ~0xB0; /* Disable LOCK, mask out PRESL[01] */
		status |= 0x10;  /* 1.625 divisor for baud_base --> 921600 */
		serial_out(up, 0x04, status);
	}
	return 1;
}

static inline int serial_index(struct uart_port *port)
{
	return port->minor - 64;
}
