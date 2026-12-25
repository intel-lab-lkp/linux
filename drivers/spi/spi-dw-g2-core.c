// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/bitfield.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "spi-dw-g2.h"

/* Register block and native line used for @spi */
static u8 dw_spi_g2_hw_cs(struct spi_device *spi)
{
	if (spi_get_csgpiod(spi, 0))
		return spi->controller->unused_native_cs;
	return spi_get_chipselect(spi, 0);
}

static bool dw_spi_g2_mode0(struct spi_device *spi)
{
	return !(spi->mode & (SPI_CPOL | SPI_CPHA));
}

/**
 * dw_spi_g2_baudr - Compute the BAUDR value for a target SCLK rate
 * @dws: Driver state
 * @speed: Target SPI clock frequency in Hz
 *
 * BAUDR is an even divisor of ssi_clk, except for 1 (passthrough).
 *
 * Return: BAUDR value, clamped to the hardware maximum
 */
static u32 dw_spi_g2_baudr(struct dw_spi_g2 *dws, u32 speed)
{
	u32 div;

	if (!speed)
		return DW_SPI_G2_MAX_BAUDR;

	div = DIV_ROUND_UP(dws->clk_rate, speed);
	if (div <= 1)
		return 1;

	return min(round_up(div, 2), DW_SPI_G2_MAX_BAUDR);
}

/**
 * dw_spi_g2_op_freq - Choose the SPI clock frequency for a given op
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Prefer op->max_freq. If unset, fall back to the target device's
 * spi-max-frequency and clamp to that cap.
 *
 * Return: Frequency in Hz to program into BAUDR.
 */
static u32 dw_spi_g2_op_freq(struct dw_spi_g2 *dws,
			     const struct spi_mem_op *op)
{
	u32 f = op->max_freq;
	u32 cap = dws->curr_spi ? dws->curr_spi->max_speed_hz : 0;

	if (!f) {
		if (cap)
			f = cap;
		else if (dws->max_freq)
			f = dws->max_freq;
	}

	if (cap && f > cap)
		f = cap;

	return f;
}

/**
 * dw_spi_g2_program_baudr - Program per-CS BAUDR for a given target freq
 * @dws: Driver state
 * @freq: Target SPI clock frequency in Hz
 * @step: Smallest legal divider for the frame format, which every
 *	programmed divider must also be a multiple of:
 *	DW_SPI_G2_BAUDR_STEP_ANY for Dual/Quad/Octal SDR transfers,
 *	DW_SPI_G2_BAUDR_STEP_STD for standard SPI with INST_L = ADDR_L = 0
 *	(a divider of 1 is not allowed there), and
 *	DW_SPI_G2_BAUDR_STEP_DDR for DDR transfers. A divider of 1 is
 *	also only allowed in SPI mode 0, so STEP_ANY falls back to STEP_STD
 *	for other modes.
 *
 * Must be called with SSI disabled. If @freq is 0, fall back to the
 * device or controller maximum. No-op if no valid frequency is available
 * or the active CS is out of range.
 */
static void dw_spi_g2_program_baudr(struct dw_spi_g2 *dws, u32 freq, u32 step)
{
	u32 baud;

	if (dws->cs >= DW_SPI_G2_MAX_CS)
		return;

	if (!freq) {
		if (dws->curr_spi && dws->curr_spi->max_speed_hz)
			freq = dws->curr_spi->max_speed_hz;
		else
			freq = dws->max_freq;
	}
	if (!freq)
		return;

	/* A divider of 1 requires SPI mode 0 */
	if (step == DW_SPI_G2_BAUDR_STEP_ANY && !dw_spi_g2_mode0(dws->curr_spi))
		step = DW_SPI_G2_BAUDR_STEP_STD;

	baud = dw_spi_g2_baudr(dws, freq);
	if (step > 1) {
		baud = max(round_up(baud, step), step);
		if (baud > DW_SPI_G2_MAX_BAUDR)
			baud = round_down(DW_SPI_G2_MAX_BAUDR, step);
	}

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_BAUDR(dws->cs), baud);
}

/* rx-sample-delay-ns in ssi_clk cycles, clamped to the RSD field */
static u8 dw_spi_g2_rx_sample_dly(struct dw_spi_g2 *dws,
				  struct spi_device *spi)
{
	u64 cycles = DIV_ROUND_CLOSEST_ULL((u64)spi->rx_sample_delay_ns *
					   dws->clk_rate, NSEC_PER_SEC);

	return min_t(u64, cycles, U8_MAX);
}

static void dw_spi_g2_update_rx_sample_dly(struct dw_spi_g2 *dws, u8 cs,
					   u8 dly)
{
	if (dws->cur_rx_sample_dly[cs] == dly)
		return;

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RX_SAMPLE_DELAY(cs), dly);
	dws->cur_rx_sample_dly[cs] = dly;
}

/**
 * dw_spi_g2_setup - Configure baud rate for a specific SPI device
 * @spi: SPI device being configured
 *
 * Called when a SPI device is added or its parameters change. Calculates
 * and programs the baud rate divider for the device's requested speed.
 *
 * The baud rate register (BAUDR) uses an even divisor:
 *   actual_speed = ssi_clk / BAUDR
 *   BAUDR = 1 is a special case (passthrough, no division)
 *   BAUDR must be even for values > 1
 *
 * Per-CS registers are written with the CS register block disabled
 * (DEDICATED_CS_EN bit cleared) to ensure the write takes effect.
 *
 * Return: 0 on success, negative error code on failure
 */
static int dw_spi_g2_setup(struct spi_device *spi)
{
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	bool native = !spi_get_csgpiod(spi, 0);
	u32 baud, speed, min_speed;

	/* The native chip select lines are active low */
	if (native && (spi->mode & SPI_CS_HIGH)) {
		dev_err(&spi->dev, "native chip select cannot be active high\n");
		return -EINVAL;
	}

	dws->cs = dw_spi_g2_hw_cs(spi);
	if (dws->cs >= DW_SPI_G2_MAX_CS)
		return -EINVAL;

	/*
	 * Calculate minimum achievable speed: slowest speed occurs at
	 * maximum baud divisor (clk_rate / MAX_BAUDR).
	 */
	min_speed = DIV_ROUND_UP(dws->clk_rate, DW_SPI_G2_MAX_BAUDR);

	/* Determine target speed (capped at controller maximum) */
	speed = spi->max_speed_hz;
	if (!speed || speed > dws->max_freq)
		speed = dws->max_freq;

	/*
	 * Clamp speed to achievable range. If requested speed is below
	 * hardware minimum, clamp to min_speed
	 */
	if (speed < min_speed) {
		dev_warn_once(&spi->dev,
			      "speed %u Hz below minimum %u Hz, clamping\n",
			      speed, min_speed);
		speed = min_speed;
	}

	baud = max(dw_spi_g2_baudr(dws, speed), DW_SPI_G2_BAUDR_STEP_STD);

	/* Write baud rate to per-CS register (with CS block disabled) */
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_BAUDR(dws->cs), baud);

	/*
	 * Devices on a GPIO chip select share the spare native register
	 * block and only use transfer_one(), which programs it per transfer.
	 */
	if (native) {
		dws->is_nand[dws->cs] = spi->dev.of_node &&
			of_device_is_compatible(spi->dev.of_node, "spi-nand");
		dws->rx_sample_dly[dws->cs] = dw_spi_g2_rx_sample_dly(dws, spi);
		dw_spi_g2_update_rx_sample_dly(dws, dws->cs,
					       dws->rx_sample_dly[dws->cs]);
	}

	dev_dbg(&spi->dev, "setup: CS=%u mode=%u speed=%u baud=%u\n",
		dws->cs, spi->mode, speed, baud);

	return 0;
}

static void dw_spi_g2_apply_sampling_fields(u32 *ctrlr0, u32 *spictrlr0,
					    enum dw_spi_g2_sampling_mode mode)
{
	switch (mode) {
	case DW_SPI_G2_SAMPLING_RX_DELAY:
		*ctrlr0 &= ~DW_SPI_G2_CTRLR0_CLK_LOOP_EN;
		*spictrlr0 &= ~DW_SPI_G2_SPI_CTRLR0_INST_RXDS_EN_MASK;
		break;
	case DW_SPI_G2_SAMPLING_DATA_STROBE:
		*ctrlr0 &= ~DW_SPI_G2_CTRLR0_CLK_LOOP_EN;
		*spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_INST_RXDS_EN_MASK;
		break;
	}
}

/**
 * dw_spi_g2_set_sampling_mode - Configure RX sampling mode
 * @dws: Driver state
 * @cs: Chip select
 * @mode: Sampling mode to enable
 *
 * RX_DELAY uses RX_SAMPLE_DELAY. DATA_STROBE uses the flash DQS/RXDS
 * input for DTR transfers. Must be called with SSI disabled.
 */
static void dw_spi_g2_set_sampling_mode(struct dw_spi_g2 *dws, u8 cs,
					enum dw_spi_g2_sampling_mode mode)
{
	u32 ctrlr0, spictrlr0;

	ctrlr0 = dw_spi_g2_readl(dws->regs, DW_SPI_G2_CTRLR0(cs));
	spictrlr0 = dw_spi_g2_readl(dws->regs, DW_SPI_G2_SPI_CTRLR0(cs));
	dw_spi_g2_apply_sampling_fields(&ctrlr0, &spictrlr0, mode);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(cs), spictrlr0);
}

static void dw_spi_g2_clear_xip_engine(struct dw_spi_g2 *dws, u32 cs)
{
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_SER, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, 0);
	if (cs >= DW_SPI_G2_MAX_CS)
		return;

	/* Per-CS registers only take writes while the CS block is disabled */
	dw_spi_g2_target_disable(dws, cs);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_CTRL(cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WRITE_CTRL(cs), 0);
}

/**
 * dw_spi_g2_build_ctrlr0 - Build CTRLR0 register value
 * @dws: Driver state
 * @tmod: Transfer mode (TR=0, TO=1, RO=2, EEPROM=3)
 * @frf: Frame format (Standard=0, Dual=1, Quad=2, Octal=3)
 *
 * Frames are always 8 bits (ctlr->bits_per_word_mask). The clock mode
 * comes from the current device.
 *
 * Return: Constructed CTRLR0 register value
 */
static u32 dw_spi_g2_build_ctrlr0(struct dw_spi_g2 *dws, u8 tmod, u8 frf)
{
	u32 ctrlr0;

	ctrlr0 = FIELD_PREP(DW_SPI_G2_CTRLR0_DFS_MASK,
			    DW_SPI_G2_DFS_ENCODE(DW_SPI_G2_DFS_8BIT + 1));
	ctrlr0 |= FIELD_PREP(DW_SPI_G2_CTRLR0_TMOD_MASK, tmod);
	ctrlr0 |= FIELD_PREP(DW_SPI_G2_CTRLR0_FRF_MASK, frf);
	if (dws->curr_spi->mode & SPI_CPOL)
		ctrlr0 |= DW_SPI_G2_CTRLR0_SCPOL;
	if (dws->curr_spi->mode & SPI_CPHA)
		ctrlr0 |= DW_SPI_G2_CTRLR0_SCPHA;

	return ctrlr0;
}

static void dw_spi_g2_controller_reset(struct dw_spi_g2 *dws)
{
	int drain = 0;

	dw_spi_g2_enable(dws, false);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SER, 0);
	/* Per-CS registers only accept writes with the target disabled */
	dw_spi_g2_target_disable(dws, dws->cs);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_IMR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, DW_SPI_G2_ICR_ALL);
	dws->irq_xfer = false;
	dw_spi_g2_clear_xip_engine(dws, dws->cs);

	/* Drain any stale RX data left from previous transfers */
	while (dw_spi_g2_readl(dws->regs, DW_SPI_G2_RXFLR) > 0 &&
	       drain < dws->fifo_len) {
		(void)dw_spi_g2_readl(dws->regs, DW_SPI_G2_DR0);
		drain++;
	}

	dw_spi_g2_update_rx_sample_dly(dws, dws->cs,
				       dws->rx_sample_dly[dws->cs]);
}

/* True if the access starts inside the XIP window and XIP is enabled */
static bool dw_spi_g2_dirmap_use_xip(struct dw_spi_g2 *dws,
				     struct spi_mem_dirmap_desc *desc, u64 offs)
{
	return dws->use_xip && dws->xip_mem &&
	       desc->info.offset + offs < dws->xip_len;
}

static int dw_spi_g2_dirmap_check_bounds(struct spi_mem_dirmap_desc *desc,
					 u64 offs, size_t len)
{
	if (offs >= desc->info.length || len > desc->info.length - offs)
		return -EINVAL;

	return 0;
}

/**
 * dw_spi_g2_get_frf - Determine frame format from operation bus widths
 * @op: SPI memory operation
 *
 * Examines the command, address, and data bus widths to determine the
 * widest mode in use, which defines the frame format.
 *
 * Return: Frame format
 */
static u32 dw_spi_g2_get_frf(const struct spi_mem_op *op)
{
	/* Use the widest bus mode across cmd/addr/data phases */
	u32 width = max3(op->cmd.buswidth,
			 op->addr.buswidth ? op->addr.buswidth : 1,
			 op->data.buswidth ? op->data.buswidth : 1);

	switch (width) {
	case 2:
		return DW_SPI_G2_FRF_DUAL;
	case 4:
		return DW_SPI_G2_FRF_QUAD;
	case 8:
		return DW_SPI_G2_FRF_OCTAL;
	default:
		return DW_SPI_G2_FRF_STANDARD;
	}
}

/**
 * dw_spi_g2_get_tt - Determine transfer type from operation bus widths
 * @op: SPI memory operation
 *
 * TRANS_TYPE in SPI_CTRLR0 / XIP_CTRL controls only the instruction and
 * address phases.  Data always uses the enhanced mode set by SPI_FRF in
 * CTRLR0 (or FRF in XIP_CTRL).
 *
 *   TT0 (0x0): instruction standard, address standard  (1-1-x)
 *   TT1 (0x1): instruction standard, address enhanced  (1-x-x)
 *   TT2 (0x2): instruction enhanced, address enhanced  (x-x-x, x-0-x)
 *
 * Return: Transfer type value (0-2), or -EOPNOTSUPP for unsupported patterns
 */
static int dw_spi_g2_get_tt(const struct spi_mem_op *op)
{
	bool cmd_m = (op->cmd.buswidth > 1);
	bool addr_m = (op->addr.nbytes && op->addr.buswidth > 1);

	if (!cmd_m && !addr_m)
		return DW_SPI_G2_TRANS_TYPE_TT0;	/* 1-1-x */
	if (!cmd_m && addr_m)
		return DW_SPI_G2_TRANS_TYPE_TT1;	/* 1-x-x */
	if (cmd_m && (addr_m || !op->addr.nbytes))
		return DW_SPI_G2_TRANS_TYPE_TT2;	/* x-x-x, x-0-x */

	return -EOPNOTSUPP;
}

/**
 * dw_spi_g2_op_is_std_spi - True if @op is single-line SDR SPI
 * @op: SPI memory operation
 *
 * reg_op() / cmd_only() program FRF_STANDARD and SPI_CTRLR0=0, so they
 * must not claim Dual/Quad/Octal or DTR operations.
 */
static bool dw_spi_g2_op_is_std_spi(const struct spi_mem_op *op)
{
	if (op->cmd.dtr || op->addr.dtr || op->dummy.dtr || op->data.dtr)
		return false;
	if (op->cmd.buswidth > 1)
		return false;
	if (op->addr.nbytes && op->addr.buswidth > 1)
		return false;
	if (op->dummy.nbytes && op->dummy.buswidth > 1)
		return false;
	/* dirmap templates carry data.nbytes == 0, so key off the direction */
	if (op->data.dir != SPI_MEM_NO_DATA && op->data.buswidth > 1)
		return false;

	return true;
}

/**
 * dw_spi_g2_is_reg_op - Check if operation fits in TR (transmit-receive) mode
 * @dws: Driver state (provides runtime fifo_len)
 * @op: SPI memory operation
 *
 * Routes short standard-SPI ops through TR/TO FIFO mode when the total
 * size fits the FIFO. Multi-wire / DTR ops must use the enhanced RO/TO
 * paths so they are not mis-executed as 1-1-1.
 *
 * Limit is min(fifo_len, compile-time buffer size) to stay within both
 * the hardware FIFO and the stack-allocated buffers in reg_op().
 */
static inline bool dw_spi_g2_is_reg_op(struct dw_spi_g2 *dws,
				       const struct spi_mem_op *op)
{
	u32 total = op->cmd.nbytes + op->addr.nbytes +
		    op->dummy.nbytes + op->data.nbytes;
	u32 limit = min_t(u32, dws->fifo_len, DW_SPI_G2_REG_OP_BUF_SIZE);

	return dw_spi_g2_op_is_std_spi(op) &&
	       op->data.nbytes > 0 && total <= limit;
}

/**
 * dw_spi_g2_dummy_cycles - Number of SCLK cycles in the dummy phase
 * @op: SPI memory operation
 *
 * Two bits per line are clocked per cycle in DTR, so the dummy phase
 * takes half as many cycles as in SDR.
 *
 * Return: dummy cycles, or -EINVAL if the phase is not a whole number of
 * cycles
 */
static int dw_spi_g2_dummy_cycles(const struct spi_mem_op *op)
{
	u32 bits;

	if (!op->dummy.nbytes)
		return 0;
	if (!op->dummy.buswidth || op->dummy.buswidth > 8)
		return -EINVAL;

	bits = op->dummy.nbytes * 8 / op->dummy.buswidth;
	if (op->dummy.dtr) {
		if (bits % 2)
			return -EINVAL;
		bits /= 2;
	}

	return bits;
}

/**
 * dw_spi_g2_bus_time_us - Twice the time to clock a number of bytes
 * @dws: Driver state
 * @len: Number of bytes on the bus
 *
 * Single-line bus time at the BAUDR programmed for the active chip select.
 *
 * Return: Time in microseconds, or DW_SPI_G2_TIMEOUT_US if the clock is unknown
 */
static u64 dw_spi_g2_bus_time_us(struct dw_spi_g2 *dws, u32 len)
{
	u32 baud = dw_spi_g2_readl(dws->regs, DW_SPI_G2_BAUDR(dws->cs)) & 0xFFFF;
	u32 hz = dws->clk_rate / max(baud, 1U);

	if (!hz)
		return DW_SPI_G2_TIMEOUT_US;

	return 2 * DIV_ROUND_UP_ULL((u64)len * BITS_PER_BYTE * USEC_PER_SEC, hz);
}

/**
 * dw_spi_g2_xfer_timeout_us - Timeout for clocking a number of bytes
 * @dws: Driver state
 * @len: Number of bytes on the bus
 *
 * Twice the bus time plus a fixed slack for FIFO and scheduling latency.
 *
 * Return: Timeout in microseconds
 */
static u64 dw_spi_g2_xfer_timeout_us(struct dw_spi_g2 *dws, u32 len)
{
	return dw_spi_g2_bus_time_us(dws, len) + DW_SPI_G2_XFER_SLACK_US;
}

/**
 * dw_spi_g2_wait_idle - Wait until the TX FIFO has drained and the bus is idle
 * @dws: Driver state
 *
 * Polling only !BUSY can return before the slave-enable write reaches ssi_clk
 * domain and the queued frames start shifting out, so also wait for TFE.
 * At most one FIFO fill is ever queued, so the timeout covers clocking
 * fifo_len bytes at the programmed bus speed.
 * Short register ops finish within a few microseconds, so spin briefly
 * before falling back to a sleeping poll for long FIFO fills.
 *
 * Return: 0 on success, -ETIMEDOUT on timeout
 */
static int dw_spi_g2_wait_idle(struct dw_spi_g2 *dws)
{
	u32 sr;

	if (!readl_poll_timeout_atomic(dws->regs + DW_SPI_G2_SR, sr,
				       (sr & DW_SPI_G2_SR_TFE) &&
				       !(sr & DW_SPI_G2_SR_BUSY),
				       0, DW_SPI_G2_IDLE_SPIN_US))
		return 0;

	return readl_poll_timeout(dws->regs + DW_SPI_G2_SR, sr,
				  (sr & DW_SPI_G2_SR_TFE) &&
				  !(sr & DW_SPI_G2_SR_BUSY),
				  DW_SPI_G2_IDLE_POLL_US,
				  dw_spi_g2_xfer_timeout_us(dws, dws->fifo_len));
}

/**
 * dw_spi_g2_xfer_fifo - Polled FIFO transfer
 * @dws: Driver state
 * @tx_buf: TX buffer, or NULL to send zeros
 * @tx_len: Number of bytes to transmit
 * @rx_buf: RX buffer, or NULL to discard received bytes
 * @rx_len: Number of bytes to receive
 *
 * Services the TX and RX FIFOs together so a full-duplex (TMOD=TR)
 * transfer of any length works. When both directions are active, the
 * number of frames in flight is bounded by the FIFO depth so the RX FIFO
 * cannot overflow. The whole transfer has a single deadline derived from
 * its length and the programmed bus speed.
 *
 * Return: 0 on success, -ETIMEDOUT on timeout
 */
static int dw_spi_g2_xfer_fifo(struct dw_spi_g2 *dws,
			       const u8 *tx_buf, u32 tx_len,
			       u8 *rx_buf, u32 rx_len)
{
	u32 tx_sent = 0;
	u32 rx_got = 0;
	ktime_t deadline;
	u32 sr;

	/* Bytes queued before CS was asserted add at most one FIFO fill */
	deadline = ktime_add_us(ktime_get(),
				dw_spi_g2_xfer_timeout_us(dws,
							  max(tx_len, rx_len) +
							  dws->fifo_len));

	while (tx_sent < tx_len || rx_got < rx_len) {
		sr = dw_spi_g2_readl(dws->regs, DW_SPI_G2_SR);

		if (rx_got < rx_len && (sr & DW_SPI_G2_SR_RFNE)) {
			u8 val = dw_spi_g2_readl(dws->regs, DW_SPI_G2_DR0);

			if (rx_buf)
				rx_buf[rx_got] = val;
			rx_got++;
			continue;
		}

		if (tx_sent < tx_len && (sr & DW_SPI_G2_SR_TFNF) &&
		    (rx_got == rx_len || tx_sent - rx_got < dws->fifo_len)) {
			dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0,
					 tx_buf ? tx_buf[tx_sent] : 0);
			tx_sent++;
			continue;
		}

		if (ktime_after(ktime_get(), deadline)) {
			dev_err(dws->dev,
				"FIFO timeout: tx %u/%u rx %u/%u SR=0x%08x\n",
				tx_sent, tx_len, rx_got, rx_len, sr);
			return -ETIMEDOUT;
		}
		/*
		 * Once all TX bytes are queued, preemption can no longer
		 * underflow the TX FIFO, and at most fifo_len frames are in
		 * flight, so the RX FIFO cannot overflow either.
		 */
		if (tx_sent == tx_len)
			cond_resched();
		cpu_relax();
	}

	return dw_spi_g2_wait_idle(dws);
}

static u32 dw_spi_g2_irq_rx_max(struct dw_spi_g2 *dws)
{
	u32 rxflr = dw_spi_g2_readl(dws->regs, DW_SPI_G2_RXFLR);

	return min(rxflr, dws->irq_rx_rem);
}

static u32 dw_spi_g2_irq_tx_max(struct dw_spi_g2 *dws)
{
	u32 txflr = dws->fifo_len - dw_spi_g2_readl(dws->regs, DW_SPI_G2_TXFLR);

	return min(txflr, dws->irq_tx_rem);
}

static void dw_spi_g2_irq_reader(struct dw_spi_g2 *dws)
{
	u32 max = dw_spi_g2_irq_rx_max(dws);

	while (max--) {
		u32 idx = dws->irq_len - dws->irq_rx_rem;
		u8 val = dw_spi_g2_readl(dws->regs, DW_SPI_G2_DR0);

		if (dws->irq_rx)
			dws->irq_rx[idx] = val;
		dws->irq_rx_rem--;
	}
}

static void dw_spi_g2_irq_writer(struct dw_spi_g2 *dws)
{
	u32 max = dw_spi_g2_irq_tx_max(dws);

	while (max--) {
		u32 tx_sent = dws->irq_len - dws->irq_tx_rem;
		u32 rx_got = dws->irq_len - dws->irq_rx_rem;

		if (dws->irq_rx_rem &&
		    tx_sent - rx_got >= dws->fifo_len)
			break;

		dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0,
				 dws->irq_tx ?
				 dws->irq_tx[dws->irq_len - dws->irq_tx_rem] : 0);
		dws->irq_tx_rem--;
	}
}

static void dw_spi_g2_irq_finalize(struct dw_spi_g2 *dws, int status)
{
	struct spi_controller *ctlr = dws->ctlr;
	u32 sr;

	dws->irq_xfer = false;
	dw_spi_g2_mask_intr(dws, DW_SPI_G2_IMR_XFER_ERR);

	/*
	 * The last RX byte can land before the final SCLK edge and the CS
	 * hold time, so let the shifter go idle before disabling the SSI.
	 */
	if (!status &&
	    readl_poll_timeout_atomic(dws->regs + DW_SPI_G2_SR, sr,
				      !(sr & DW_SPI_G2_SR_BUSY), 0,
				      dw_spi_g2_bus_time_us(dws, 1)))
		status = -ETIMEDOUT;

	dw_spi_g2_transfer_end(dws);

	if (status && ctlr->cur_msg)
		ctlr->cur_msg->status = status;

	spi_finalize_current_transfer(ctlr);
}

static void dw_spi_g2_irq_xfer_setup(struct dw_spi_g2 *dws)
{
	u32 level;

	level = min_t(u32, dws->fifo_len / 2, dws->irq_len);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, level);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR, level ? level - 1 : 0);
}

/**
 * dw_spi_g2_fill_tx_buf - Serialize command/address/data into TX buffer
 * @buf: Destination buffer
 * @op: SPI memory operation
 * @include_data: true to include data bytes, false for command+address only
 *
 * Builds a byte stream from a spi_mem_op structure:
 *   [opcode bytes MSB..LSB] [address bytes MSB..LSB] [data bytes (optional)].
 *
 * Return: Total number of bytes written to buf
 */
static u32 dw_spi_g2_fill_tx_buf(u8 *buf, const struct spi_mem_op *op,
				 bool include_data)
{
	u32 pos = 0;

	/* Serialize multi-byte opcode (MSB first) */
	for (u32 i = 0; i < op->cmd.nbytes; i++)
		buf[pos++] =
		    (op->cmd.opcode >> (8 * (op->cmd.nbytes - 1 - i))) & 0xff;

	/* Serialize address (MSB first) */
	for (u32 i = 0; i < op->addr.nbytes; i++)
		buf[pos++] =
		    (op->addr.val >> (8 * (op->addr.nbytes - 1 - i))) & 0xff;

	/* Optionally append data bytes for write operations */
	if (include_data && op->data.nbytes && op->data.dir == SPI_MEM_DATA_OUT) {
		memcpy(&buf[pos], op->data.buf.out, op->data.nbytes);
		pos += op->data.nbytes;
	}

	return pos;
}

/*
 * spi-mem operations are issued as a single FIFO stream: the native chip
 * select is de-asserted by the controller as soon as the TX FIFO drains,
 * so the opcode, address, dummy and data bytes cannot be sent as separate
 * spi_transfers. Each path below queues the whole stream (or as much as
 * the FIFO holds) with slave enable cleared, then asserts CS to start the transfer.
 */

/*
 * Command-only operations (WREN, WRDI, Chip Erase, Sector Erase, etc.)
 * TMOD=1 (TX-Only) — Send opcode + optional address, no data phase
 */

/**
 * dw_spi_g2_cmd_only_setup - Configure controller for command-only operation
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Configures TMOD=TO (transmit-only), standard SPI mode.
 */
static void dw_spi_g2_cmd_only_setup(struct dw_spi_g2 *dws,
				     const struct spi_mem_op *op)
{
	u32 ctrlr0 = dw_spi_g2_build_ctrlr0(dws, DW_SPI_G2_CTRLR0_TMOD_TO,
					    DW_SPI_G2_FRF_STANDARD);

	dw_spi_g2_controller_reset(dws);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), 0);
	dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op),
				DW_SPI_G2_BAUDR_STEP_STD);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR, 0);
}

/**
 * dw_spi_g2_cmd_only - Execute command-only operation
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Sends a command with optional address but no data payload.
 *
 * Return: 0 on success, negative error code on failure
 */
static int dw_spi_g2_cmd_only(struct dw_spi_g2 *dws,
			      const struct spi_mem_op *op)
{
	u8 buf[16];
	u32 len;
	u32 i;
	int ret;

	dev_dbg(dws->dev, "cmd_only: cmd=0x%02x addr=0x%llx\n",
		op->cmd.opcode, op->addr.val);

	dw_spi_g2_cmd_only_setup(dws, op);

	len = dw_spi_g2_fill_tx_buf(buf, op, false);

	dw_spi_g2_target_enable(dws, dws->cs);
	dw_spi_g2_enable(dws, true);

	for (i = 0; i < len; i++)
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0, buf[i]);

	dw_spi_g2_cs_assert(dws, dws->cs);
	ret = dw_spi_g2_wait_idle(dws);

	dw_spi_g2_transfer_end(dws);
	dw_spi_g2_controller_reset(dws);

	return ret;
}

static void dw_spi_g2_reg_op_setup(struct dw_spi_g2 *dws,
				   const struct spi_mem_op *op)
{
	u8 tmod;
	u32 ctrlr0;

	dw_spi_g2_controller_reset(dws);

	if (op->data.dir == SPI_MEM_DATA_IN) {
		tmod = DW_SPI_G2_CTRLR0_TMOD_TR;
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	} else {
		tmod = DW_SPI_G2_CTRLR0_TMOD_TO;
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	}

	ctrlr0 = dw_spi_g2_build_ctrlr0(dws, tmod, DW_SPI_G2_FRF_STANDARD);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), 0);
	dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op),
				DW_SPI_G2_BAUDR_STEP_STD);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR, 0);
}

static int dw_spi_g2_reg_op(struct dw_spi_g2 *dws, const struct spi_mem_op *op)
{
	u8 buf[DW_SPI_G2_REG_OP_BUF_SIZE];
	u32 len = 0;
	u32 echo_bytes;
	u32 i;
	int ret;

	if (op->cmd.nbytes + op->addr.nbytes + op->dummy.nbytes +
	    op->data.nbytes > sizeof(buf)) {
		dev_err(dws->dev, "reg_op transfer too large: cmd=%u addr=%u dummy=%u data=%u\n",
			op->cmd.nbytes, op->addr.nbytes, op->dummy.nbytes,
			op->data.nbytes);
		return -EINVAL;
	}

	dev_dbg(dws->dev, "reg_op: cmd=0x%02x dir=%d data_len=%u\n",
		op->cmd.opcode, op->data.dir, op->data.nbytes);

	/*
	 * Standard-SPI byte stream only (gated by is_reg_op). Use
	 * fill_tx_buf() so multi-byte opcodes are not truncated.
	 */
	if (op->data.dir == SPI_MEM_DATA_OUT) {
		if (!op->data.buf.out) {
			dev_err(dws->dev, "TX buffer is NULL\n");
			return -EINVAL;
		}
		len = dw_spi_g2_fill_tx_buf(buf, op, false);
		if (op->dummy.nbytes) {
			memset(&buf[len], 0x00, op->dummy.nbytes);
			len += op->dummy.nbytes;
		}
		memcpy(&buf[len], op->data.buf.out, op->data.nbytes);
		len += op->data.nbytes;
	} else {
		if (!op->data.buf.in) {
			dev_err(dws->dev, "RX buffer is NULL\n");
			return -EINVAL;
		}
		len = dw_spi_g2_fill_tx_buf(buf, op, false);
		memset(&buf[len], 0x00, op->dummy.nbytes + op->data.nbytes);
		len += op->dummy.nbytes + op->data.nbytes;
	}

	echo_bytes = op->cmd.nbytes + op->addr.nbytes + op->dummy.nbytes;

	dw_spi_g2_reg_op_setup(dws, op);

	dw_spi_g2_target_enable(dws, dws->cs);
	dw_spi_g2_enable(dws, true);

	/* dw_spi_g2_is_reg_op() guarantees the whole stream fits the FIFO */
	for (i = 0; i < len; i++)
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0, buf[i]);

	/*
	 * The command shifts out as soon as CS is asserted, so any extra
	 * deselect time has to come before it. Back-to-back register ops
	 * otherwise leave too little CS high time for SPI-NAND ID and
	 * feature commands on W25N01JW.
	 */
	if (dws->is_nand[dws->cs])
		usleep_range(10, 20);

	dw_spi_g2_cs_assert(dws, dws->cs);

	if (op->data.dir == SPI_MEM_DATA_IN) {
		/* TMOD=TR returns one byte per byte sent */
		ret = dw_spi_g2_xfer_fifo(dws, NULL, 0, buf, len);
		if (!ret)
			memcpy(op->data.buf.in, &buf[echo_bytes],
			       op->data.nbytes);
	} else {
		ret = dw_spi_g2_wait_idle(dws);
	}

	dw_spi_g2_transfer_end(dws);
	dw_spi_g2_controller_reset(dws);

	return ret;
}

/**
 * dw_spi_g2_update_ddr_drive_edge - Program per-CS DDR transmit drive edge
 * @dws: Driver state
 * @op: SPI memory operation (must have a DDR/DTR phase)
 *
 * At BAUDR 1 or 2 the drive edge is set for edge-aligned data so the TX
 * delay line can centre the clock; at higher divisors the register returns
 * to 0 (edge-aligned with sclk_out, default DDR behaviour).
 */
static void dw_spi_g2_update_ddr_drive_edge(struct dw_spi_g2 *dws,
					    const struct spi_mem_op *op)
{
	u32 baud;

	if (!op->cmd.dtr && !op->addr.dtr && !op->data.dtr)
		return;

	if (dws->cs >= DW_SPI_G2_MAX_CS)
		return;

	baud = dw_spi_g2_readl(dws->regs, DW_SPI_G2_BAUDR(dws->cs)) & 0xFFFF;
	if (!baud)
		baud = 1;

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_DDR_DRIVE_EDGE(dws->cs),
			 (baud <= 2) ? 1 : 0);
}

/*
 * Indirect read operations
 */

/**
 * dw_spi_g2_indirect_read_setup - Configure controller for indirect read
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Sets up TMOD=RO with enhanced SPI framing.
 *
 * Return: 0 on success, negative error code on failure
 */
static int dw_spi_g2_indirect_read_setup(struct dw_spi_g2 *dws,
					 const struct spi_mem_op *op)
{
	u32 ctrlr0 = dw_spi_g2_build_ctrlr0(dws, DW_SPI_G2_CTRLR0_TMOD_RO,
					    dw_spi_g2_get_frf(op));
	u32 spictrlr0 = 0;
	bool ddr = op->addr.dtr || op->data.dtr;
	/* Data strobe sampling is only defined for SPI mode 0 */
	bool strobe = op->data.dtr && dws->dqs &&
		      dw_spi_g2_mode0(dws->curr_spi);
	int dummy_cycles;
	int tt;

	dummy_cycles = dw_spi_g2_dummy_cycles(op);
	if (dummy_cycles < 0 ||
	    dummy_cycles > DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLES_MAX) {
		dev_err(dws->dev, "unsupported dummy phase: %u bytes on %u lines\n",
			op->dummy.nbytes, op->dummy.buswidth);
		return -EINVAL;
	}

	tt = dw_spi_g2_get_tt(op);
	if (tt < 0) {
		dev_err(dws->dev, "Unsupported transfer type: cmd=%u addr=%u data=%u\n",
			op->cmd.buswidth,
			op->addr.nbytes ? op->addr.buswidth : 0,
			op->data.nbytes ? op->data.buswidth : 0);
		return tt;
	}

	dw_spi_g2_controller_reset(dws);

	spictrlr0 |= FIELD_PREP(DW_SPI_G2_SPI_CTRLR0_TRANS_TYPE_MASK, tt);
	spictrlr0 |= FIELD_PREP(DW_SPI_G2_SPI_CTRLR0_INST_L_MASK,
				dw_spi_g2_inst_len(op->cmd.nbytes));
	spictrlr0 |= FIELD_PREP(DW_SPI_G2_SPI_CTRLR0_ADDR_L_MASK,
				dw_spi_g2_addr_len(op->addr.nbytes));
	spictrlr0 |= FIELD_PREP(DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLE_MASK,
				dummy_cycles);

	if (op->cmd.dtr)
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_INST_DDR_EN_MASK;
	if (ddr)
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_DDR_EN_MASK;

	/*
	 * Sample on the flash data strobe only when the device drives one;
	 * otherwise keep the RX sample delay, also for DTR reads.
	 */
	dw_spi_g2_apply_sampling_fields(&ctrlr0, &spictrlr0,
					strobe ? DW_SPI_G2_SAMPLING_DATA_STROBE :
						 DW_SPI_G2_SAMPLING_RX_DELAY);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs),
			 op->data.nbytes - 1);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), spictrlr0);

	/*
	 * Per-op BAUDR: tuned ops use op->max_freq, others cap to safe rate.
	 * A divider of 1 in receive-only mode needs data strobe sampling,
	 * which is only used for DTR reads, so SDR reads keep it >= 2.
	 */
	dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op),
				ddr ? DW_SPI_G2_BAUDR_STEP_DDR :
				      DW_SPI_G2_BAUDR_STEP_STD);
	dw_spi_g2_update_ddr_drive_edge(dws, op);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR,
			 min_t(u32, (dws->fifo_len / 2) - 1,
			       op->data.nbytes ? op->data.nbytes : 1));
	return 0;
}

/**
 * dw_spi_g2_indirect_read - Execute indirect read operation
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Reads data from flash using RO (receive-only) mode with enhanced SPI
 * framing via SPI_CTRLR0.
 * Return: 0 on success, negative error code on failure
 */
static int dw_spi_g2_indirect_read(struct dw_spi_g2 *dws,
				   const struct spi_mem_op *op)
{
	u8 dummy_buf = 0;
	int ret;

	if (!op->data.nbytes) {
		dev_err(dws->dev, "Zero-length read not allowed\n");
		return -EINVAL;
	}

	if (!op->data.buf.in) {
		dev_err(dws->dev, "RX buffer is NULL\n");
		return -EINVAL;
	}

	/*
	 * One CS assertion per op. Larger reads are clamped in
	 * adjust_mem_op_size() to fifo_len so spi-mem / spinand advance
	 * the address themselves (required for SPI-NAND continuous read).
	 */
	if (op->data.nbytes > dws->fifo_len) {
		dev_err(dws->dev,
			"indirect_read: len %u exceeds FIFO %u (adjust_op_size bug?)\n",
			op->data.nbytes, dws->fifo_len);
		return -EINVAL;
	}

	dev_dbg(dws->dev, "indirect_read: cmd=0x%02x addr=0x%llx len=%u\n",
		op->cmd.opcode, op->addr.val, op->data.nbytes);

	ret = dw_spi_g2_indirect_read_setup(dws, op);
	if (ret)
		return ret;

	dw_spi_g2_target_enable(dws, dws->cs);
	dw_spi_g2_enable(dws, true);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0, op->cmd.opcode);
	if (op->addr.nbytes)
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0, (u32)op->addr.val);

	dw_spi_g2_cs_assert(dws, dws->cs);

	ret = dw_spi_g2_xfer_fifo(dws, &dummy_buf, 0,
				  op->data.buf.in, op->data.nbytes);
	dw_spi_g2_transfer_end(dws);
	dw_spi_g2_controller_reset(dws);

	return ret;
}

/*
 * Indirect write operations (Page Program)
 * Uses TMOD=TO (Transmit-Only) mode
 */

/**
 * dw_spi_g2_indirect_write_setup - Configure controller for indirect write
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Sets up TMOD=TO (transmit-only)
 */
static void dw_spi_g2_indirect_write_setup(struct dw_spi_g2 *dws,
					   const struct spi_mem_op *op)
{
	u32 ctrlr0 = dw_spi_g2_build_ctrlr0(dws, DW_SPI_G2_CTRLR0_TMOD_TO,
					    DW_SPI_G2_FRF_STANDARD);
	u32 spictrlr0 = 0;

	dw_spi_g2_controller_reset(dws);

	/*
	 * Writes always use the standard frame format, where the DDR enable
	 * bits have no effect, so only the sampling mode is programmed.
	 */
	dw_spi_g2_apply_sampling_fields(&ctrlr0, &spictrlr0,
					DW_SPI_G2_SAMPLING_RX_DELAY);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), spictrlr0);

	/* Per-op BAUDR: tuned ops use op->max_freq, others cap to safe rate */
	dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op),
				DW_SPI_G2_BAUDR_STEP_STD);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR, 0);
}

/**
 * dw_spi_g2_indirect_write - Execute indirect write operation
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Writes data to flash using TMOD=TO (transmit-only).
 * The FIFO is filled with slave enable cleared and CS is asserted last, as in
 * reg_op(): enabling SSI with CS asserted and an empty FIFO can clock out a
 * spurious 0x00, and CS de-asserts as soon as the TX FIFO drains.
 *
 * Return: 0 on success, negative error code on failure
 */
static int dw_spi_g2_indirect_write(struct dw_spi_g2 *dws,
				    const struct spi_mem_op *op)
{
	u32 tx_total = op->cmd.nbytes + op->addr.nbytes + op->data.nbytes;
	u32 prefill, i;
	u8 *tx_buf;
	int ret = 0;

	if (!op->data.nbytes) {
		dev_err(dws->dev, "Zero-length write not allowed\n");
		return -EINVAL;
	}

	if (!op->data.buf.out) {
		dev_err(dws->dev, "TX buffer is NULL\n");
		return -EINVAL;
	}

	dev_dbg(dws->dev, "indirect_write: cmd=0x%02x addr=0x%llx len=%u\n",
		op->cmd.opcode, op->addr.val, op->data.nbytes);

	dw_spi_g2_indirect_write_setup(dws, op);

	tx_buf = kzalloc(tx_total, GFP_KERNEL);
	if (!tx_buf)
		return -ENOMEM;

	dw_spi_g2_fill_tx_buf(tx_buf, op, true);

	dw_spi_g2_target_enable(dws, dws->cs);
	dw_spi_g2_enable(dws, true);

	prefill = min(tx_total, dws->fifo_len);
	for (i = 0; i < prefill; i++)
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0, tx_buf[i]);

	dw_spi_g2_cs_assert(dws, dws->cs);

	ret = dw_spi_g2_xfer_fifo(dws, tx_buf + prefill, tx_total - prefill,
				  NULL, 0);
	if (ret) {
		dev_err(dws->dev,
			"indirect_write: xfer_fifo failed: %d\n", ret);
		dw_spi_g2_transfer_end(dws);
		dw_spi_g2_controller_reset(dws);
		kfree(tx_buf);
		return ret;
	}

	dw_spi_g2_transfer_end(dws);
	dw_spi_g2_controller_reset(dws);

	kfree(tx_buf);
	return ret;
}

/*
 * XIP (direct mapping) support
 */

static bool dw_spi_g2_supports_mem_ops(struct spi_mem *mem,
				       const struct spi_mem_op *op);

/**
 * dw_spi_g2_xip_setup - Configure XIP mode for direct memory access
 * @dws: Driver state
 * @op: SPI memory operation template
 * @is_write: true for write operations, false for read operations
 *
 * Configures the XIP registers to enable direct memory-mapped access.
 * This allows CPU to read/write flash directly via memory bus without
 * going through the SPI controller's data registers.
 *
 * Return: 0 on success, negative error code on failure
 */
static int dw_spi_g2_xip_setup(struct dw_spi_g2 *dws,
			       const struct spi_mem_op *op,
			       bool is_write)
{
	bool std = dw_spi_g2_get_frf(op) == DW_SPI_G2_FRF_STANDARD;
	u32 xip_ctrl = 0;
	int dummy_cycles;
	int tt;

	if (!dws->xip_mem) {
		dev_err(dws->dev, "XIP memory region not mapped\n");
		return -EINVAL;
	}

	tt = dw_spi_g2_get_tt(op);
	if (tt < 0) {
		dev_err(dws->dev, "Unsupported XIP transfer type\n");
		return tt;
	}

	dummy_cycles = dw_spi_g2_dummy_cycles(op);
	if (dummy_cycles < 0 ||
	    dummy_cycles > DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLES_MAX)
		return -EINVAL;

	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);

	if (!is_write) {
		/* Configure XIP read control */
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_CTRL_FRF_MASK,
				       dw_spi_g2_get_frf(op));
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_CTRL_TRANS_TYPE_MASK, tt);
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_CTRL_ADDR_L_MASK,
				       dw_spi_g2_addr_len(op->addr.nbytes));
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_CTRL_INST_L_MASK,
				       dw_spi_g2_inst_len(op->cmd.nbytes));
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_CTRL_WAIT_CYCLES_MASK,
				       dummy_cycles);
		/*
		 * DFS_HC (Data Frame Size - Hardware Controlled): let the
		 * XIP engine derive the frame size from the AHB transaction
		 * width instead of CTRLR0.DFS. With DFS_HC cleared the
		 * engine uses CTRLR0.DFS (which is 8, since
		 * ctlr->bits_per_word_mask = SPI_BPW_MASK(8)) and packs
		 * each AHB beat MSB-byte-first on the wire, which the
		 * little-endian AXI wrapper stores byte-reversed in memory
		 * (per-32-bit-word byte-swap on dirmap reads). Mirrors the
		 * XIP_WR_CTRL_DFS_HC bit already set on the write path.
		 */
		xip_ctrl |= DW_SPI_G2_XIP_CTRL_DFS_HC;

		if (op->data.dtr)
			xip_ctrl |= DW_SPI_G2_XIP_CTRL_DDR_EN;
		if (op->data.dtr && dws->dqs &&
		    dw_spi_g2_mode0(dws->curr_spi)) {
			xip_ctrl |= DW_SPI_G2_XIP_CTRL_RXDS_EN;
			dw_spi_g2_set_sampling_mode(dws, dws->cs,
						    DW_SPI_G2_SAMPLING_DATA_STROBE);
		} else {
			dw_spi_g2_set_sampling_mode(dws, dws->cs,
						    DW_SPI_G2_SAMPLING_RX_DELAY);
		}
		if (op->cmd.opcode != 0)
			xip_ctrl |= DW_SPI_G2_XIP_CTRL_INST_EN;

		/*
		 * Per-op BAUDR: matched ops at op->max_freq, else safe rate.
		 * XIP reads are receive-only, see indirect_read_setup().
		 */
		dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op),
					op->data.dtr ? DW_SPI_G2_BAUDR_STEP_DDR :
						       DW_SPI_G2_BAUDR_STEP_STD);
		dw_spi_g2_update_ddr_drive_edge(dws, op);

		/*
		 * XIP Performance Optimizations
		 *
		 * Continuous Transfer Mode (CONT_XFER_EN):
		 *   When enabled, the controller omits the command byte on
		 *   subsequent sequential reads from the same CS.
		 *
		 *   Requirements:
		 *   - Flash must support continuous read mode (e.g., 0xEB Fast
		 *     Read Quad I/O with mode bits)
		 *   - Must use consistent command across all accesses
		 *   - CS must remain asserted between transfers
		 *
		 *   The controller automatically re-sends the command when:
		 *   - CS is de-asserted (chip select change)
		 *   - Transfer type changes (e.g., switching from quad to single)
		 *
		 * Prefetch Mode (PREFETCH_EN):
		 *   The controller speculatively fetches the next cache line
		 *   when the current access completes, anticipating sequential
		 *   reads. This reduces latency for instruction fetches during
		 *   XIP code execution.
		 *
		 *   Best for: Sequential code execution, linear data reads
		 *
		 * Both features are disabled by default for maximum flash
		 * compatibility and are enabled through sysfs when supported.
		 */
		if (dws->xip_continuous_mode && op->cmd.opcode != 0) {
			xip_ctrl |= DW_SPI_G2_XIP_CTRL_CONT_XFER_EN;

			/*
			 * Program XIP_CNT_TIME_OUT
			 * In continuous mode, this hclk-cycle timeout deselects
			 * the target if no AHB request arrives within the
			 * window. Must be written while SSI is disabled.
			 */
			dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_CNT_TIME_OUT,
					 FIELD_PREP(DW_SPI_G2_XIP_XTOC_MASK,
						    DW_SPI_G2_XIP_XTOC_DEFAULT));
		}

		if (dws->xip_prefetch_mode)
			xip_ctrl |= DW_SPI_G2_XIP_CTRL_PREFETCH_EN;

		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_CTRL(dws->cs),
				 xip_ctrl);

		if (op->cmd.opcode != 0) {
			dw_spi_g2_writel(dws->regs,
					 DW_SPI_G2_XIP_INCR_INST(dws->cs),
					 op->cmd.opcode);
			dw_spi_g2_writel(dws->regs,
					 DW_SPI_G2_XIP_WRAP_INST(dws->cs),
					 op->cmd.opcode);
		}
	} else {
		/* Configure XIP write control */
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_WR_CTRL_FRF_MASK,
				       dw_spi_g2_get_frf(op));
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_WR_CTRL_TRANS_TYPE_MASK, tt);
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_WR_CTRL_ADDR_L_MASK,
				       dw_spi_g2_addr_len(op->addr.nbytes));
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_WR_CTRL_INST_L_MASK,
				       dw_spi_g2_inst_len(op->cmd.nbytes));
		xip_ctrl |= FIELD_PREP(DW_SPI_G2_XIP_WR_CTRL_WAIT_CYCLES_MASK,
				       dummy_cycles);
		xip_ctrl |= DW_SPI_G2_XIP_WR_CTRL_DFS_HC;

		/* Writes are never DTR, see dw_spi_g2_supports_mem_ops() */
		dw_spi_g2_set_sampling_mode(dws, dws->cs,
					    DW_SPI_G2_SAMPLING_RX_DELAY);

		/* Per-op BAUDR: matched ops at op->max_freq, else safe rate */
		dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op),
					std ? DW_SPI_G2_BAUDR_STEP_STD :
					      DW_SPI_G2_BAUDR_STEP_ANY);

		dw_spi_g2_writel(dws->regs,
				 DW_SPI_G2_XIP_WRITE_CTRL(dws->cs),
				 xip_ctrl);

		if (op->cmd.opcode != 0) {
			dw_spi_g2_writel(dws->regs,
					 DW_SPI_G2_XIP_WRITE_INCR_INST(dws->cs),
					 op->cmd.opcode);
			dw_spi_g2_writel(dws->regs,
					 DW_SPI_G2_XIP_WRITE_WRAP_INST(dws->cs),
					 op->cmd.opcode);
		}
	}

	dw_spi_g2_target_enable(dws, dws->cs);

	dev_dbg(dws->dev, "xip_setup: %s cmd=0x%02x addr_bytes=%u dummy=%u cs=%u\n",
		is_write ? "WRITE" : "READ",
		op->cmd.opcode, op->addr.nbytes, dummy_cycles, dws->cs);

	return 0;
}

/**
 * dw_spi_g2_dirmap_create - Create a direct mapping for XIP access
 * @desc: Direct mapping descriptor
 *
 * Sets up XIP mode configuration for the specified operation template.
 * The actual memory mapping is expected to be set up by the platform driver.
 *
 * This configures both CTRLR0 (for data frame size and SPI mode) and the
 * XIP-specific registers (for command, address, and transfer type).
 *
 * Return: 0 on success, negative error code on failure
 */
static int dw_spi_g2_dirmap_create(struct spi_mem_dirmap_desc *desc)
{
	struct spi_device *spi = desc->mem->spi;
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	const struct spi_mem_op *op = desc->info.op_tmpl;
	u32 ctrlr0;
	int ret;

	if (!dws->xip_mem) {
		dev_dbg(dws->dev, "XIP memory region not available\n");
		return -EOPNOTSUPP;
	}

	/* exec_op() is bypassed for GPIO chip selects, so is dirmap */
	if (spi_get_csgpiod(spi, 0))
		return -EOPNOTSUPP;

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;
	dws->dqs = spi_mem_has_dqs(desc->mem);

	if (dws->cs >= DW_SPI_G2_MAX_CS)
		return -EINVAL;

	if (!dw_spi_g2_supports_mem_ops(desc->mem, op))
		return -EOPNOTSUPP;

	/*
	 * A flash larger than the XIP window keeps its direct mapping;
	 * accesses beyond the window use the FIFO path.
	 */

	dev_dbg(dws->dev, "dirmap_create: cmd=0x%02x addr_width=%u dir=%s dummy=%u\n",
		op->cmd.opcode, op->addr.nbytes,
		op->data.dir == SPI_MEM_DATA_IN ? "READ" : "WRITE",
		op->dummy.nbytes);

	/*
	 * Configure CTRLR0 with data frame size and SPI mode settings.
	 * XIP mode uses these settings for all memory-mapped accesses.
	 */
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);

	ctrlr0 = dw_spi_g2_build_ctrlr0(dws, DW_SPI_G2_CTRLR0_TMOD_TR,
					DW_SPI_G2_FRF_STANDARD);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);

	/* Configure XIP registers for read/write operations */
	mutex_lock(&dws->xip_lock);
	ret = dw_spi_g2_xip_setup(dws, op,
				  op->data.dir == SPI_MEM_DATA_OUT);
	/*
	 * xip_setup enables the target (sets BIT(cs) in
	 * DEDICATED_CS_EN) to program per-CS registers.
	 * Clean it up so stale bits don't leak into
	 * cmd_only / reg_op operations on other CS lines.
	 * dirmap_read/write will re-enable when needed.
	 */
	dw_spi_g2_target_disable(dws, dws->cs);
	mutex_unlock(&dws->xip_lock);
	return ret;
}

/**
 * dw_spi_g2_dirmap_read_fifo - Read one FIFO-sized chunk without XIP
 * @dws: Driver state
 * @desc: Direct mapping descriptor
 * @offs: Offset within the mapped region
 * @len: Number of bytes requested
 * @buf: Destination buffer
 *
 * spi-mem callers loop on short reads, so only one chunk is transferred
 * per call to keep the controller locks and the CPU free between chunks.
 *
 * Return: Number of bytes read on success, negative error code on failure
 */
static ssize_t dw_spi_g2_dirmap_read_fifo(struct dw_spi_g2 *dws,
					  struct spi_mem_dirmap_desc *desc,
					  u64 offs, size_t len, void *buf)
{
	struct spi_mem_op op = *desc->info.op_tmpl;
	int ret;

	op.data.buf.in = buf;

	/*
	 * Standard SPI has no enhanced RO framing: send the chunk as one TR
	 * FIFO stream through reg_op().
	 */
	if (dw_spi_g2_op_is_std_spi(&op)) {
		u32 hdr = op.cmd.nbytes + op.addr.nbytes + op.dummy.nbytes;
		u32 fifo = min_t(u32, dws->fifo_len, DW_SPI_G2_REG_OP_BUF_SIZE);

		if (hdr >= fifo)
			return -EOPNOTSUPP;

		len = min_t(size_t, len, fifo - hdr);
		op.addr.val = desc->info.offset + offs;
		op.data.nbytes = len;

		ret = dw_spi_g2_reg_op(dws, &op);
		return ret ? ret : (ssize_t)len;
	}

	len = min_t(size_t, len, dws->fifo_len);
	op.addr.val = desc->info.offset + offs;
	op.data.nbytes = len;

	ret = dw_spi_g2_indirect_read(dws, &op);
	return ret ? ret : (ssize_t)len;
}

/**
 * dw_spi_g2_dirmap_read_xip - Read through the XIP window
 * @dws: Driver state
 * @desc: Direct mapping descriptor
 * @offs: Offset within the mapped region
 * @len: Number of bytes requested
 * @buf: Destination buffer
 *
 * The XIP engine turns each AHB read into a (cmd + addr + dummy + data)
 * SPI transaction. At most DW_G2_MAX_CHUNK bytes are copied per call, and
 * a read crossing the end of the window stops there; spi-mem reads the
 * rest through the FIFO path.
 *
 * Return: Number of bytes read on success, negative error code on failure
 */
static ssize_t dw_spi_g2_dirmap_read_xip(struct dw_spi_g2 *dws,
					 struct spi_mem_dirmap_desc *desc,
					 u64 offs, size_t len, void *buf)
{
	u64 start = desc->info.offset + offs;
	u8 __iomem *src;
	u32 ctrlr0;
	int ret;

	len = min_t(u64, len, min_t(u64, DW_G2_MAX_CHUNK, dws->xip_len - start));

	/*
	 * Restore full XIP register state. An indirect transfer (from a
	 * prior mode switch) may have left CTRLR0 in TMOD_RO/TO and
	 * SPI_CTRLR0 with non-XIP framing, which corrupts XIP accesses.
	 */
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);
	ctrlr0 = dw_spi_g2_build_ctrlr0(dws, DW_SPI_G2_CTRLR0_TMOD_TR,
					DW_SPI_G2_FRF_STANDARD);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	ret = dw_spi_g2_xip_setup(dws, desc->info.op_tmpl, false);
	if (ret)
		return ret;

	src = (u8 __iomem *)dws->xip_mem + start;

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_SER, BIT(dws->cs));
	dw_spi_g2_enable(dws, true);
	/*
	 * ssi_base and xip_mem are separate mappings: read back so the
	 * enable has landed before the first XIP access.
	 */
	dw_spi_g2_readl(dws->regs, DW_SPI_G2_SSIENR);

	memcpy_fromio(buf, src, len);
	/* Complete the XIP loads before the registers are touched again */
	rmb();

	/*
	 * Let a prefetch or continuous-mode cycle finish, then disable the
	 * controller before deselecting XIP.
	 */
	ret = dw_spi_g2_wait_idle(dws);
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_SER, 0);
	dw_spi_g2_target_disable(dws, dws->cs);

	return ret ? ret : (ssize_t)len;
}

/**
 * dw_spi_g2_dirmap_read - Direct mapping read from flash
 * @desc: Direct mapping descriptor
 * @offs: Offset within the mapped region
 * @len: Number of bytes to read
 * @buf: Destination buffer
 *
 * Uses the XIP window when XIP is enabled and the access starts inside
 * it, otherwise the FIFO path.
 *
 * Return: Number of bytes read on success, negative error code on failure
 */
static ssize_t dw_spi_g2_dirmap_read(struct spi_mem_dirmap_desc *desc,
				     u64 offs, size_t len, void *buf)
{
	struct spi_device *spi = desc->mem->spi;
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	ssize_t ret;

	if (dw_spi_g2_dirmap_check_bounds(desc, offs, len))
		return -EINVAL;

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;
	dws->dqs = spi_mem_has_dqs(desc->mem);

	mutex_lock(&dws->xip_lock);
	if (dw_spi_g2_dirmap_use_xip(dws, desc, offs))
		ret = dw_spi_g2_dirmap_read_xip(dws, desc, offs, len, buf);
	else
		ret = dw_spi_g2_dirmap_read_fifo(dws, desc, offs, len, buf);
	mutex_unlock(&dws->xip_lock);

	return ret;
}

/**
 * dw_spi_g2_dirmap_write - Direct memory-mapped write to flash
 * @desc: Direct mapping descriptor
 * @offs: Offset within the mapped region
 * @len: Number of bytes to write
 * @buf: Source buffer
 *
 * Performs direct memory-mapped write using XIP mode. The controller
 * automatically sends the configured command and address for each access.
 * Supports 8/16/32-bit data frame sizes for optimal performance.
 *
 * Routing rules:
 *   - SPI-NAND Program Load with XIP enabled: XIP path, pushed as a
 *     writeb() loop. The on-die page buffer auto-increments the column
 *     counter on each transaction; the per-byte writeb() pace is required
 *     because this controller's XIP-write engine only emits the first
 *     byte of each multi-beat AHB store.
 *   - Everything else (SPI-NOR page program, XIP disabled, or outside
 *     the XIP window): indirect FIFO path, one FIFO fill per call
 *     (spi-nor issues WREN and polls WIP itself). XIP writes have no
 *     auto-WREN, so SPI-NOR never uses them.
 *
 * Return: Number of bytes written on success, negative error code on failure
 */
static ssize_t dw_spi_g2_dirmap_write(struct spi_mem_dirmap_desc *desc,
				      u64 offs, size_t len, const void *buf)
{
	struct spi_device *spi = desc->mem->spi;
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	u8 __iomem *dst;
	u32 ctrlr0;
	int ret;

	if (dw_spi_g2_dirmap_check_bounds(desc, offs, len))
		return -EINVAL;

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;
	dws->dqs = spi_mem_has_dqs(desc->mem);

	guard(mutex)(&dws->xip_lock);

	if (!dws->is_nand[dws->cs] ||
	    !dw_spi_g2_dirmap_use_xip(dws, desc, offs) ||
	    len > dws->xip_len - (desc->info.offset + offs)) {
		struct spi_mem_op op = *desc->info.op_tmpl;
		u32 hdr = op.cmd.nbytes + op.addr.nbytes + op.dummy.nbytes;

		if (hdr >= dws->fifo_len)
			return -EOPNOTSUPP;

		/*
		 * CS de-asserts when the TX FIFO drains: write at most one
		 * FIFO fill and let spi-nor / spinand issue the remainder.
		 */
		len = min_t(size_t, len, dws->fifo_len - hdr);

		dev_dbg(dws->dev,
			"dirmap_write: ROUTE=INDIRECT-FIFO cmd=0x%02x offs=0x%llx len=%zu\n",
			op.cmd.opcode, (unsigned long long)offs, len);

		op.addr.val = desc->info.offset + offs;
		op.data.nbytes = len;
		op.data.buf.out = buf;

		ret = dw_spi_g2_indirect_write(dws, &op);
		return ret ? ret : (ssize_t)len;
	}

	/* XIP write path - only reached for SPI-NAND Program Load */
	dev_dbg(dws->dev,
		"dirmap_write: ROUTE=NAND-XIP cmd=0x%02x offs=0x%llx len=%zu\n",
		desc->info.op_tmpl->cmd.opcode,
		(unsigned long long)offs, len);

	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);
	ctrlr0 = dw_spi_g2_build_ctrlr0(dws, DW_SPI_G2_CTRLR0_TMOD_TR,
					DW_SPI_G2_FRF_STANDARD);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	ret = dw_spi_g2_xip_setup(dws, desc->info.op_tmpl, true);
	if (ret)
		return ret;

	dst = (u8 __iomem *)dws->xip_mem + desc->info.offset + offs;

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, BIT(dws->cs));
	dw_spi_g2_enable(dws, true);

	/*
	 * PIO write into the XIP window. The XIP engine turns every AHB
	 * write into one (cmd + addr + data) SPI transaction, but on
	 * this controller only the first byte of each AHB beat is shifted
	 * out to the flash -- a multi-byte AHB store (writel/writeq, as
	 * memcpy_toio() emits on arm64 with the MMU on) drops every byte
	 * past the first. The corruption pattern in flash is unmistakable:
	 *   buf[0..7]   = 00 01 02 03 04 05 06 07
	 *   flash[0..7] = 00 04 ff ff ff ff ff ff   <- only +0 and +4 land
	 * confirming two 32-bit AHB beats per writeq, each beat emitting
	 * only its low byte. We must therefore push the payload as a
	 * writeb() loop so every byte is its own AHB beat -> its own SPI
	 * Program-Load transaction. The on-die NAND page buffer
	 * auto-increments its column counter on each transaction, so the
	 * full page lands correctly.
	 */
	{
		const u8 *src = buf;
		size_t i;

		for (i = 0; i < len; i++)
			writeb(src[i], dst + i);
	}

	ret = dw_spi_g2_wait_idle(dws);

	/* Disable the controller before deselecting XIP write */
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, 0);
	dw_spi_g2_target_disable(dws, dws->cs);

	return ret ? ret : (ssize_t)len;
}

static bool dw_spi_g2_supports_mem_ops(struct spi_mem *mem,
				       const struct spi_mem_op *op)
{
	struct spi_device *spi = mem->spi;
	bool op_is_dtr =
		op->cmd.dtr || op->addr.dtr || op->dummy.dtr || op->data.dtr;

	/*
	 * With a GPIO chip select spi-mem sends the op as a regular message,
	 * and transfer_one() only drives a single line.
	 */
	if (spi_get_csgpiod(spi, 0))
		return dw_spi_g2_op_is_std_spi(op) &&
		       spi_mem_default_supports_op(mem, op);

	/* DDR is only defined for SPI modes 0 and 3 */
	if (op_is_dtr && !(spi->mode & SPI_CPOL) != !(spi->mode & SPI_CPHA))
		return false;

	if (op_is_dtr) {
		/*
		 * DDR framing only exists for Dual/Quad/Octal reads; writes and
		 * command-only ops always use the standard frame format.
		 *
		 * The instruction could be sent in DDR too, but a flash put in
		 * a full-DTR protocol (e.g. 8D-8D-8D) needs every op in that
		 * protocol, including writes, so only accept reads that send
		 * the instruction in SDR and address, dummy and data in DDR
		 * (1S-xD-xD). One enable bit covers address and data, and a
		 * DDR read needs at least one wait cycle.
		 */
		if (op->data.dir != SPI_MEM_DATA_IN || op->cmd.dtr ||
		    op->cmd.buswidth != 1 || op->cmd.nbytes != 1)
			return false;
		if (op->data.buswidth == 1 || !op->data.dtr)
			return false;
		if (!op->addr.nbytes || !op->addr.dtr ||
		    op->addr.buswidth != op->data.buswidth)
			return false;
		if (!op->dummy.nbytes || !op->dummy.dtr)
			return false;
	}

	/*
	 * cmd_only / indirect_write stay FRF_STANDARD. Reject multi-wire
	 * or DTR data-out and command-only so spi-mem falls back to 1-1-1.
	 * Multi-wire reads use the enhanced RO path when get_tt() works.
	 */
	if (op->data.dir == SPI_MEM_DATA_OUT ||
	    op->data.dir == SPI_MEM_NO_DATA) {
		if (!dw_spi_g2_op_is_std_spi(op))
			return false;
	} else if (!dw_spi_g2_op_is_std_spi(op)) {
		int dummy_cycles;

		if (dw_spi_g2_get_tt(op) < 0)
			return false;

		/* CTRLR0.SPI_FRF is one width for data and multi-wire cmd/addr */
		if (op->data.buswidth == 1 ||
		    (op->cmd.buswidth > 1 &&
		     op->cmd.buswidth != op->data.buswidth) ||
		    (op->addr.nbytes && op->addr.buswidth > 1 &&
		     op->addr.buswidth != op->data.buswidth))
			return false;

		/* indirect_read() pushes the address as one 32-bit FIFO entry */
		if (op->addr.nbytes > 4)
			return false;

		dummy_cycles = dw_spi_g2_dummy_cycles(op);
		if (dummy_cycles < 0 ||
		    dummy_cycles > DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLES_MAX)
			return false;
	}

	return spi_mem_default_supports_op(mem, op);
}

/*
 * Controller capabilities advertised to the spi-mem core:
 *   - .dtr: 1S-xD-xD reads, see dw_spi_g2_supports_mem_ops().
 *   - .per_op_freq: BAUDR is reprogrammed at the start of every op, so
 *     op->max_freq may differ from mem->spi->max_speed_hz.
 *   - .no_cs_assertion: without clock stretching, the native chip select
 *     de-asserts as soon as the TX FIFO drains, so CS cannot be held
 *     across FIFO-sized chunks.
 */
static const struct spi_controller_mem_caps dw_spi_g2_mem_caps = {
	.dtr = true,
	.per_op_freq = true,
	.no_cs_assertion = true,
};

static int dw_spi_g2_adjust_mem_op_size(struct spi_mem *mem,
					struct spi_mem_op *op)
{
	struct dw_spi_g2 *dws = spi_controller_get_devdata(mem->spi->controller);
	u32 limit = DW_G2_MAX_CHUNK;

	/* GPIO chip select ops go through transfer_one(), which takes any length */
	if (spi_get_csgpiod(mem->spi, 0))
		return 0;

	/*
	 * Standard-SPI ops are sent by reg_op() as one TR/TO FIFO stream:
	 * cmd + addr + dummy + data must fit the FIFO in a single fill.
	 *
	 * Enhanced reads must fit one CS assertion (RX FIFO depth). Hidden
	 * driver-side chunking would toggle CS mid-read; let spi-mem /
	 * spinand advance the address.
	 */
	if (dw_spi_g2_op_is_std_spi(op)) {
		u32 hdr = op->cmd.nbytes + op->addr.nbytes + op->dummy.nbytes;
		u32 fifo = min_t(u32, dws->fifo_len, DW_SPI_G2_REG_OP_BUF_SIZE);

		if (hdr >= fifo)
			return -EINVAL;
		limit = fifo - hdr;
	} else if (op->data.dir == SPI_MEM_DATA_IN && dws->fifo_len) {
		limit = min(limit, dws->fifo_len);
	}

	if (op->data.nbytes)
		op->data.nbytes = min_t(u32, op->data.nbytes, limit);

	return 0;
}

static int dw_spi_g2_exec_mem_op(struct spi_mem *mem,
				 const struct spi_mem_op *op)
{
	struct spi_device *spi = mem->spi;
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);

	/* Validate data length against controller limits */
	if (op->data.nbytes > DW_G2_MAX_CHUNK) {
		dev_err(dws->dev, "data length %u exceeds maximum %u\n",
			op->data.nbytes, DW_G2_MAX_CHUNK);
		return -EINVAL;
	}

	/* Get primary chip select (index 0 = first CS of this device) */
	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;
	dws->dqs = spi_mem_has_dqs(mem);

	dev_dbg(dws->dev, "exec_op: cmd=0x%02x addr=0x%llx len=%u dir=%d\n",
		op->cmd.opcode, op->addr.val, op->data.nbytes, op->data.dir);

	if (op->data.dir == SPI_MEM_NO_DATA) {
		if (!dw_spi_g2_op_is_std_spi(op))
			return -EOPNOTSUPP;
		return dw_spi_g2_cmd_only(dws, op);
	}

	if (dw_spi_g2_is_reg_op(dws, op))
		return dw_spi_g2_reg_op(dws, op);

	if (op->data.dir == SPI_MEM_DATA_IN)
		return dw_spi_g2_indirect_read(dws, op);

	if (op->data.dir == SPI_MEM_DATA_OUT)
		return dw_spi_g2_indirect_write(dws, op);

	return -EOPNOTSUPP;
}

static const struct spi_controller_mem_ops dw_spi_g2_mem_ops = {
	.supports_op = dw_spi_g2_supports_mem_ops,
	.adjust_op_size = dw_spi_g2_adjust_mem_op_size,
	.exec_op = dw_spi_g2_exec_mem_op,
	.dirmap_create = dw_spi_g2_dirmap_create,
	.dirmap_read = dw_spi_g2_dirmap_read,
	.dirmap_write = dw_spi_g2_dirmap_write,
};

/*
 * FIFO depth is a synthesis-time parameter not exposed by any
 * discoverable register and varies per instantiation. TXFTLR's field is
 * only log2(fifo_depth) bits wide, so writing increasing values and
 * reading back finds where the hardware clamps it - same probe
 * spi-dw-core.c uses for this IP. Caller must have SSIENR=0.
 */
static u32 dw_spi_g2_detect_fifo_len(struct dw_spi_g2 *dws)
{
	u32 fifo;

	for (fifo = 1; fifo < DW_SPI_G2_FIFO_LEN; fifo++) {
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, fifo);
		if (dw_spi_g2_readl(dws->regs, DW_SPI_G2_TXFTLR) != fifo)
			break;
	}
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, 0);

	return (fifo == 1) ? DW_SPI_G2_FIFO_LEN : fifo;
}

/**
 * dw_spi_g2_prepare_message - Reject messages the native CS cannot frame
 * @ctlr: SPI controller
 * @msg: Message about to be transferred
 *
 * A native chip select is asserted by the controller for one transfer and
 * released when the transfer ends, so it cannot stay asserted from one
 * transfer to the next or after the message. GPIO chip selects are driven
 * by the SPI core and have no such limit, but the core asserts them before
 * transfer_one(), so the clock polarity is set up here first.
 *
 * Return: 0 if the message can be sent, -EOPNOTSUPP otherwise
 */
static int dw_spi_g2_prepare_message(struct spi_controller *ctlr,
				     struct spi_message *msg)
{
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	struct spi_transfer *xfer;

	if (spi_get_csgpiod(msg->spi, 0)) {
		dws->cs = dw_spi_g2_hw_cs(msg->spi);
		dws->curr_spi = msg->spi;
		dw_spi_g2_enable(dws, false);
		dw_spi_g2_target_disable(dws, dws->cs);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs),
				 dw_spi_g2_build_ctrlr0(dws, DW_SPI_G2_CTRLR0_TMOD_TR,
							DW_SPI_G2_FRF_STANDARD));
		dw_spi_g2_enable(dws, true);
		return 0;
	}

	list_for_each_entry(xfer, &msg->transfers, transfer_list) {
		bool last = list_is_last(&xfer->transfer_list, &msg->transfers);

		/* cs_change inverts "keep CS asserted" on the last transfer */
		if (last == xfer->cs_change) {
			dev_err_ratelimited(&msg->spi->dev,
					    "native chip select cannot stay asserted between transfers, use cs-gpios\n");
			return -EOPNOTSUPP;
		}
	}

	return 0;
}

/**
 * dw_spi_g2_transfer_one - Execute one transfer for a regular SPI device
 * @ctlr: SPI controller
 * @spi: SPI device
 * @xfer: Transfer to execute
 *
 * IRQ-driven full-duplex (TMOD=TR) transfer in standard SPI mode, following
 * the DesignWare Gen1 pattern (TXEI/RXFI, return 1, finalize from IRQ).
 * spi-mem and indirect/XIP paths continue to use polled FIFO I/O.
 *
 * Return: 1 if the transfer is in progress, 0 if @xfer->len is zero,
 * or a negative error code on setup failure
 */
static int dw_spi_g2_transfer_one(struct spi_controller *ctlr,
				  struct spi_device *spi,
				  struct spi_transfer *xfer)
{
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	unsigned long flags;
	u32 ctrlr0;

	if (!xfer->len)
		return 0;

	/* Regular transfers always use the standard (single-line) format */
	if ((xfer->tx_buf && xfer->tx_nbits > SPI_NBITS_SINGLE) ||
	    (xfer->rx_buf && xfer->rx_nbits > SPI_NBITS_SINGLE))
		return -EOPNOTSUPP;

	dws->cs = dw_spi_g2_hw_cs(spi);
	dws->curr_spi = spi;

	dws->irq_tx = xfer->tx_buf;
	dws->irq_rx = xfer->rx_buf;
	dws->irq_len = xfer->len;
	dws->irq_tx_rem = xfer->len;
	dws->irq_rx_rem = xfer->len;

	ctrlr0 = dw_spi_g2_build_ctrlr0(dws, DW_SPI_G2_CTRLR0_TMOD_TR,
					DW_SPI_G2_FRF_STANDARD);

	dw_spi_g2_enable(dws, false);
	dw_spi_g2_clear_xip_engine(dws, dws->cs);
	dw_spi_g2_mask_intr(dws, DW_SPI_G2_IMR_XFER_ERR);
	/* Drop error status latched by an earlier aborted transfer */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, DW_SPI_G2_ICR_ALL);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), 0);
	/* BAUDR=1 is not allowed for standard SPI without INST_L/ADDR_L */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_BAUDR(dws->cs),
			 max(dw_spi_g2_baudr(dws, xfer->speed_hz),
			     DW_SPI_G2_BAUDR_STEP_STD));
	dw_spi_g2_update_rx_sample_dly(dws, dws->cs,
				       dw_spi_g2_rx_sample_dly(dws, spi));
	dw_spi_g2_target_enable(dws, dws->cs);

	/*
	 * Shifting starts once the slave enable register selects the
	 * target. Prime the FIFO and unmask the IRQs without being
	 * interrupted or preempted, otherwise the FIFO can drain early and
	 * end the transfer. The target is selected last, after its register
	 * block is enabled, so the first frame is not clocked out of an
	 * empty FIFO.
	 */
	spin_lock_irqsave(&dws->irq_lock, flags);
	dw_spi_g2_enable(dws, true);

	dws->irq_xfer = true;

	dw_spi_g2_irq_xfer_setup(dws);
	dw_spi_g2_irq_writer(dws);
	dw_spi_g2_cs_assert(dws, dws->cs);
	if (dws->irq_tx_rem)
		dw_spi_g2_umask_intr(dws, DW_SPI_G2_IMR_XFER_ERR);
	else
		dw_spi_g2_umask_intr(dws, DW_SPI_G2_IMR_XFER_ERR &
				     ~DW_SPI_G2_ISR_TXEI);
	spin_unlock_irqrestore(&dws->irq_lock, flags);

	return 1;
}

/**
 * dw_spi_g2_handle_err - Abort an in-flight transfer_one() transfer
 * @ctlr: SPI controller
 * @msg: Message that failed or timed out
 *
 * Masks the transfer interrupts and disables the controller so the IRQ
 * handler no longer touches the caller's buffers.
 */
static void dw_spi_g2_handle_err(struct spi_controller *ctlr,
				 struct spi_message *msg)
{
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	unsigned long flags;

	spin_lock_irqsave(&dws->irq_lock, flags);
	dws->irq_xfer = false;
	dw_spi_g2_mask_intr(dws, DW_SPI_G2_IMR_XFER_ERR);
	dw_spi_g2_transfer_end(dws);
	spin_unlock_irqrestore(&dws->irq_lock, flags);
}

static irqreturn_t dw_spi_g2_irq_handle(struct dw_spi_g2 *dws)
{
	u32 isr, icr = 0;

	isr = dw_spi_g2_readl(dws->regs, DW_SPI_G2_ISR);
	/*
	 * With per-source lines, rxf and txe fire together and the CPU that
	 * wins irq_lock services both, so the other one finds ISR clear.
	 */
	if (!isr)
		return dws->multi_irq ? IRQ_HANDLED : IRQ_NONE;

	if (isr & DW_SPI_G2_ISR_FIFO_ERR) {
		if (dws->irq_xfer) {
			icr = isr & DW_SPI_G2_ISR_FIFO_ERR;
			dev_err_ratelimited(dws->dev,
					    "FIFO error during transfer: ISR=0x%x\n",
					    isr);
			dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, icr);
			dw_spi_g2_irq_finalize(dws, -EIO);
			return IRQ_HANDLED;
		}

		icr = isr & DW_SPI_G2_ISR_FIFO_ERR;
		dev_warn_ratelimited(dws->dev,
				     "FIFO error interrupt: ISR=0x%x\n", isr);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, icr);
		return IRQ_HANDLED;
	}

	if (!dws->irq_xfer)
		return IRQ_NONE;

	dw_spi_g2_irq_reader(dws);
	if (!dws->irq_rx_rem) {
		dw_spi_g2_irq_finalize(dws, 0);
		return IRQ_HANDLED;
	}

	if (dws->irq_rx_rem <= dw_spi_g2_readl(dws->regs, DW_SPI_G2_RXFTLR))
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR, dws->irq_rx_rem - 1);

	if (isr & DW_SPI_G2_ISR_TXEI) {
		dw_spi_g2_irq_writer(dws);
		if (!dws->irq_tx_rem)
			dw_spi_g2_mask_intr(dws, DW_SPI_G2_ISR_TXEI);
	}

	return IRQ_HANDLED;
}

/**
 * dw_spi_g2_irq - SPI controller interrupt handler
 * @irq: IRQ number
 * @dev_id: Driver state
 *
 * Services TXEI/RXFI while transfer_one() has a message in flight. When
 * idle, only FIFO overflow/underflow sources are handled. Threshold events
 * are cleared by FIFO service; error sources are acknowledged via ICR.
 *
 * Return: IRQ_HANDLED if an event was serviced, IRQ_NONE otherwise
 */
irqreturn_t dw_spi_g2_irq(int irq, void *dev_id)
{
	struct dw_spi_g2 *dws = dev_id;
	irqreturn_t ret;

	spin_lock(&dws->irq_lock);
	ret = dw_spi_g2_irq_handle(dws);
	spin_unlock(&dws->irq_lock);

	return ret;
}
EXPORT_SYMBOL_NS_GPL(dw_spi_g2_irq, "SPI_DW_G2_CORE");

/**
 * dw_spi_g2_hw_init - Put the controller hardware in a known state
 * @dws: Driver state
 *
 * Disables the SSI, clears chip selects and dedicated CS enables, masks
 * and clears interrupts, and sets the DDR drive edge for every CS. Per-CS
 * transfer registers are programmed by each operation.
 */
static void dw_spi_g2_hw_init(struct dw_spi_g2 *dws)
{
	u8 cs;

	dw_spi_g2_enable(dws, false);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SER, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_DEDICATED_CS_EN, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_IMR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, DW_SPI_G2_ICR_ALL);

	/*
	 * Set DDR_DRIVE_EDGE for all CS. Value of 1 means data is driven
	 * on the falling edge of ssi_clk in DDR mode, which aligns the
	 * output with the sampling window on the flash side.
	 */
	for (cs = 0; cs < DW_SPI_G2_MAX_CS; cs++) {
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_DDR_DRIVE_EDGE(cs), 1);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_RX_SAMPLE_DELAY(cs), 0);
		dws->cur_rx_sample_dly[cs] = 0;
		/* Drop XIP state left by firmware; the reset is never pulsed */
		dw_spi_g2_clear_xip_engine(dws, cs);
	}
}

/**
 * dw_spi_g2_init - Initialize the SPI controller
 * @dws: Driver state
 *
 * Performs one-time controller initialization:
 *   - Disables SSI and clears chip selects
 *   - Masks all interrupts (enabled per transfer_one; mem ops poll)
 *   - Sets FIFO depth and mode bits
 *   - Registers the transfer_one and spi-mem operations
 *
 * Called once during probe. The controller is left in a disabled state;
 * individual transfers will enable it as needed.
 *
 * Return: 0 on success, negative error code on failure
 */
int dw_spi_g2_init(struct dw_spi_g2 *dws)
{
	struct spi_controller *ctlr = dws->ctlr;

	dw_spi_g2_hw_init(dws);

	dws->fifo_len = dw_spi_g2_detect_fifo_len(dws);
	spin_lock_init(&dws->irq_lock);
	mutex_init(&dws->xip_lock);

	if (!dws->max_freq)
		dws->max_freq = DW_SPI_G2_DEF_MAX_FREQ;

	ctlr->max_speed_hz = dws->max_freq;
	ctlr->min_speed_hz = DIV_ROUND_UP(dws->clk_rate, DW_SPI_G2_MAX_BAUDR);

	ctlr->mode_bits = SPI_CPOL | SPI_CPHA |
	    SPI_TX_DUAL | SPI_RX_DUAL |
	    SPI_TX_QUAD | SPI_RX_QUAD | SPI_TX_OCTAL | SPI_RX_OCTAL;

	ctlr->bits_per_word_mask = SPI_BPW_MASK(8);
	/* Transfers only start once a native slave select is enabled */
	ctlr->flags = SPI_CONTROLLER_GPIO_SS;
	ctlr->use_gpio_descriptors = true;

	ctlr->setup = dw_spi_g2_setup;
	ctlr->prepare_message = dw_spi_g2_prepare_message;
	ctlr->transfer_one = dw_spi_g2_transfer_one;
	ctlr->handle_err = dw_spi_g2_handle_err;
	ctlr->mem_ops = &dw_spi_g2_mem_ops;
	ctlr->mem_caps = &dw_spi_g2_mem_caps;

	dev_dbg(dws->dev, "fifo=%u max_freq=%u\n", dws->fifo_len, dws->max_freq);

	return 0;
}
EXPORT_SYMBOL_NS_GPL(dw_spi_g2_init, "SPI_DW_G2_CORE");

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DesignWare SPI Gen2 SSI Controller");
