// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/spi/spi.h>
#include <linux/spi/spi-mem.h>
#include <linux/bitfield.h>

#include "spi-dw-g2.h"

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
int dw_spi_g2_setup(struct spi_device *spi)
{
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	u32 baud, speed, min_speed;

	/* Get primary chip select (index 0 = first CS of this device) */
	dws->cs = spi_get_chipselect(spi, 0);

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

	baud = dw_spi_g2_baudr(dws, speed);

	/* Write baud rate to per-CS register (with CS block disabled) */
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_BAUDR(dws->cs), baud);

	/* Configure RX sample delay for chip select */
	if (dws->cs < DW_SPI_G2_MAX_CS) {
		u32 rx_dly_ns;

		if (device_property_read_u32(&spi->dev, "rx-sample-delay-ns",
					     &rx_dly_ns))
			rx_dly_ns = dws->def_rx_sample_dly_ns;

		dws->rx_sample_dly[dws->cs] =
			DIV_ROUND_CLOSEST(rx_dly_ns,
					  NSEC_PER_SEC / dws->max_freq);

		if (dws->rx_sample_dly[dws->cs] !=
		    dws->cur_rx_sample_dly[dws->cs]) {
			dw_spi_g2_writel(dws->regs,
					 DW_SPI_G2_RX_SAMPLE_DELAY(dws->cs),
					 dws->rx_sample_dly[dws->cs]);
			dws->cur_rx_sample_dly[dws->cs] =
				dws->rx_sample_dly[dws->cs];
		}
	}

	dev_dbg(&spi->dev,
		"setup: CS=%u mode=%u bpw=%u speed=%u baud=%u rx_dly=%u\n",
		dws->cs, spi->mode, spi->bits_per_word, speed, baud,
		dws->cs < DW_SPI_G2_MAX_CS ? dws->rx_sample_dly[dws->cs] : 0);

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
void dw_spi_g2_set_sampling_mode(struct dw_spi_g2 *dws, u8 cs,
				 enum dw_spi_g2_sampling_mode mode)
{
	u32 ctrlr0, spictrlr0;

	ctrlr0 = dw_spi_g2_readl(dws->regs, DW_SPI_G2_CTRLR0(cs));
	spictrlr0 = dw_spi_g2_readl(dws->regs, DW_SPI_G2_SPI_CTRLR0(cs));
	dw_spi_g2_apply_sampling_fields(&ctrlr0, &spictrlr0, mode);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(cs), spictrlr0);
}

static void dw_spi_g2_clear_xip_engine(struct dw_spi_g2 *dws)
{
	u32 cs = dws->cs;

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_SER, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, 0);
	if (cs < DW_SPI_G2_MAX_CS) {
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_CTRL(cs), 0);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WRITE_CTRL(cs), 0);
	}
}

/**
 * dw_spi_g2_build_ctrlr0 - Build CTRLR0 register value
 * @dws: Driver state
 * @tmod: Transfer mode (TR=0, TO=1, RO=2, EEPROM=3)
 * @frf: Frame format (Standard=0, Dual=1, Quad=2, Octal=3)
 *
 * Constructs the CTRLR0 register value with transfer mode, frame format,
 * data frame size, and SPI mode (CPOL/CPHA) settings.
 *
 * Return: Constructed CTRLR0 register value
 */
static u32 dw_spi_g2_build_ctrlr0(struct dw_spi_g2 *dws, u8 tmod, u8 frf)
{
	u32 ctrlr0 = 0;
	u8 dfs;

	if (!dws->curr_spi) {
		dev_err(dws->dev, "curr_spi not set\n");
		return 0;
	}

	dfs = dws->curr_spi->bits_per_word ? dws->curr_spi->bits_per_word : 8;

	/*
	 * Validate data frame size (DFS).
	 * Hardware supports 8, 16, and 32-bit transfers (DFS_ENCODE values 7, 15, 31).
	 * Current spi-mem implementation uses 8-bit only (per Linux framework).
	 * For 16/32-bit support via legacy transfer_one path, additional
	 * FIFO handling logic would be required.
	 */
	if (dfs != (DW_SPI_G2_DFS_8BIT + 1) &&
	    dfs != (DW_SPI_G2_DFS_16BIT + 1) &&
	    dfs != (DW_SPI_G2_DFS_32BIT + 1)) {
		dev_err(dws->dev, "Unsupported DFS: %u (must be 8, 16, or 32)\n",
			dfs);
		return 0;
	}

	/* Validate FRF compatibility with DFS */
	if (frf != DW_SPI_G2_FRF_STANDARD && dfs != (DW_SPI_G2_DFS_8BIT + 1)) {
		dev_err(dws->dev,
			"Multi-line SPI modes require 8-bit transfers (dfs=%u frf=%u)\n",
			dfs, frf);
		return 0;
	}

	ctrlr0 |=
	    FIELD_PREP(DW_SPI_G2_CTRLR0_DFS_MASK, DW_SPI_G2_DFS_ENCODE(dfs));
	ctrlr0 |= FIELD_PREP(DW_SPI_G2_CTRLR0_TMOD_MASK, tmod);
	ctrlr0 |= FIELD_PREP(DW_SPI_G2_CTRLR0_FRF_MASK, frf);

	return ctrlr0;
}

static void dw_spi_g2_controller_reset(struct dw_spi_g2 *dws)
{
	int drain = 0;

	dw_spi_g2_enable(dws, false);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SER, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_IMR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, DW_SPI_G2_ICR_ALL);
	dws->irq_xfer = false;
	dw_spi_g2_clear_xip_engine(dws);

	/* Drain any stale RX data left from previous transfers */
	while (dw_spi_g2_readl(dws->regs, DW_SPI_G2_RXFLR) > 0 &&
	       drain < dws->fifo_len) {
		(void)dw_spi_g2_readl(dws->regs, DW_SPI_G2_DR0);
		drain++;
	}

	/* Update RX sample delay for current CS if value differs. */
	if (dws->cs < DW_SPI_G2_MAX_CS &&
	    dws->rx_sample_dly[dws->cs] != dws->cur_rx_sample_dly[dws->cs]) {
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_RX_SAMPLE_DELAY(dws->cs),
				 dws->rx_sample_dly[dws->cs]);
		dws->cur_rx_sample_dly[dws->cs] = dws->rx_sample_dly[dws->cs];
	}
}

static int dw_spi_g2_dirmap_check_bounds(struct spi_mem_dirmap_desc *desc,
					 struct dw_spi_g2 *dws, u64 offs,
					 size_t len)
{
	u64 base = desc->info.offset;

	if (base >= dws->xip_len)
		return -EINVAL;
	if (desc->info.length > dws->xip_len - base)
		return -EINVAL;
	if (offs >= desc->info.length || len > desc->info.length - offs)
		return -EINVAL;
	if (dws->use_xip && base + offs > dws->xip_len - len)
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
 *   TT2 (0x2): instruction enhanced, address enhanced  (x-x-x)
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
	if (cmd_m && addr_m)
		return DW_SPI_G2_TRANS_TYPE_TT2;	/* x-x-x */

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
	if (op->data.nbytes && op->data.buswidth > 1)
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

static bool dw_spi_g2_spi_is_nand(struct spi_device *spi)
{
	return spi && spi->dev.of_node &&
	       of_device_is_compatible(spi->dev.of_node, "spi-nand");
}

/**
 * dw_spi_g2_xfer_timeout_us - Timeout for clocking a number of bytes
 * @dws: Driver state
 * @len: Number of bytes on the bus
 *
 * Twice the single-line bus time at the BAUDR programmed for the active
 * chip select, plus a fixed slack for FIFO and scheduling latency.
 *
 * Return: Timeout in microseconds
 */
static u64 dw_spi_g2_xfer_timeout_us(struct dw_spi_g2 *dws, u32 len)
{
	u32 baud = dw_spi_g2_readl(dws->regs, DW_SPI_G2_BAUDR(dws->cs)) & 0xFFFF;
	u32 hz = dws->clk_rate / max(baud, 1U);
	u64 us;

	if (!hz)
		return DW_SPI_G2_TIMEOUT_US;

	us = DIV_ROUND_UP_ULL((u64)len * BITS_PER_BYTE * USEC_PER_SEC, hz);

	return 2 * us + DW_SPI_G2_XFER_SLACK_US;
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

	deadline = ktime_add_us(ktime_get(),
				dw_spi_g2_xfer_timeout_us(dws,
							  max(tx_len, rx_len)));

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

	dws->irq_xfer = false;
	dw_spi_g2_mask_intr(dws, DW_SPI_G2_IMR_XFER_ERR);
	dw_spi_g2_enable(dws, false);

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
 * the FIFO holds) with SER cleared, then sets SER to start the transfer.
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
	dw_spi_g2_target_disable(dws, dws->cs);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), 0);
	dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op));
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
	dw_spi_g2_target_disable(dws, dws->cs);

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
	dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op));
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

	dw_spi_g2_cs_assert(dws, dws->cs);

	/*
	 * SPI-NAND: short settle after CS before ID/feature reads.
	 * Check the current device (not a sticky controller flag).
	 */
	if (dw_spi_g2_spi_is_nand(dws->curr_spi)) {
		(void)dw_spi_g2_readl(dws->regs, DW_SPI_G2_SR);
		usleep_range(10, 20);
	}

	if (op->data.dir == SPI_MEM_DATA_IN) {
		/* TMOD=TR returns one byte per byte sent */
		ret = dw_spi_g2_xfer_fifo(dws, NULL, 0, buf, len);
		if (!ret)
			memcpy(op->data.buf.in, &buf[echo_bytes],
			       op->data.nbytes);
	} else {
		u32 sr;

		/*
		 * Prefill + CS: wait until the TX FIFO has drained and the
		 * shifter is idle. Polling only !BUSY can return early
		 * before SER propagates into the ssi_clk domain.
		 */
		ret = readl_poll_timeout(dws->regs + DW_SPI_G2_SR, sr,
					 (sr & DW_SPI_G2_SR_TFE) &&
					 !(sr & DW_SPI_G2_SR_BUSY),
					 1, DW_SPI_G2_TIMEOUT_US);
	}

	dw_spi_g2_transfer_end(dws);
	dw_spi_g2_controller_reset(dws);

	return ret;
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
u32 dw_spi_g2_op_freq(struct dw_spi_g2 *dws,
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
 *
 * SCKDV must be even (or 1 for passthrough). Must be called with SSI
 * disabled. If @freq is 0, fall back to a conservative fraction of the
 * controller clock. No-op if no valid frequency is available or the
 * active CS is out of range.
 */
void dw_spi_g2_program_baudr(struct dw_spi_g2 *dws, u32 freq)
{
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

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_BAUDR(dws->cs),
			 dw_spi_g2_baudr(dws, freq));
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
	u32 dummy_cycles = 0;
	int tt;

	if (op->dummy.nbytes) {
		if (!op->dummy.buswidth || op->dummy.buswidth > 8) {
			dev_err(dws->dev, "Invalid dummy buswidth %u\n",
				op->dummy.buswidth);
			return -EINVAL;
		}
		dummy_cycles = (op->dummy.nbytes * 8) / op->dummy.buswidth;
		/*
		 * In DTR mode two bits are clocked per cycle, so the dummy
		 * phase needs half as many controller cycles as in SDR mode.
		 */
		if (op->data.dtr && dummy_cycles)
			dummy_cycles /= 2;
		if (dummy_cycles > DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLES_MAX) {
			dev_err(dws->dev, "Dummy cycles %u exceed maximum %u\n",
				dummy_cycles, DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLES_MAX);
			return -EINVAL;
		}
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
	dw_spi_g2_target_disable(dws, dws->cs);

	spictrlr0 |= FIELD_PREP(DW_SPI_G2_SPI_CTRLR0_TRANS_TYPE_MASK, tt);
	spictrlr0 |= FIELD_PREP(DW_SPI_G2_SPI_CTRLR0_INST_L_MASK,
				dw_spi_g2_inst_len(op->cmd.nbytes));
	spictrlr0 |= FIELD_PREP(DW_SPI_G2_SPI_CTRLR0_ADDR_L_MASK,
				dw_spi_g2_addr_len(op->addr.nbytes));
	spictrlr0 |= FIELD_PREP(DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLE_MASK,
				dummy_cycles);

	if (op->cmd.dtr)
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_INST_DDR_EN_MASK;
	if (op->addr.dtr || op->data.dtr)
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_DDR_EN_MASK;

	/*
	 * DTR mode with data strobe: set RXDS_EN and enforce mutual
	 * exclusivity with the RX-delay sampling mode.
	 */
	if (op->data.dtr)
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_INST_RXDS_EN_MASK;

	if (op->data.dtr)
		dw_spi_g2_apply_sampling_fields(&ctrlr0, &spictrlr0,
						DW_SPI_G2_SAMPLING_DATA_STROBE);
	else
		dw_spi_g2_apply_sampling_fields(&ctrlr0, &spictrlr0,
						DW_SPI_G2_SAMPLING_RX_DELAY);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs),
			 op->data.nbytes - 1);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), spictrlr0);

	/* Per-op BAUDR: tuned ops use op->max_freq, others cap to safe rate */
	dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op));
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
	dw_spi_g2_target_disable(dws, dws->cs);

	if (op->cmd.dtr)
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_INST_DDR_EN_MASK;
	if (op->addr.dtr || op->data.dtr)
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_DDR_EN_MASK;

	/*
	 * For writes, sampling mode is less critical but enforce
	 * mutual exclusivity for consistency with read path.
	 */
	if (op->data.dtr)
		dw_spi_g2_apply_sampling_fields(&ctrlr0, &spictrlr0,
						DW_SPI_G2_SAMPLING_DATA_STROBE);
	else
		dw_spi_g2_apply_sampling_fields(&ctrlr0, &spictrlr0,
						DW_SPI_G2_SAMPLING_RX_DELAY);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), spictrlr0);

	/* Per-op BAUDR: tuned ops use op->max_freq, others cap to safe rate */
	dw_spi_g2_program_baudr(dws, dw_spi_g2_op_freq(dws, op));
	dw_spi_g2_update_ddr_drive_edge(dws, op);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR, 0);
}

/**
 * dw_spi_g2_indirect_write - Execute indirect write operation
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Writes data to flash using TMOD=TO (transmit-only).
 * CS is asserted before SSI enable so Program Load sees data as soon as
 * the shifter starts. Enabling SSI with an empty FIFO first can clock out
 * a spurious 0x00 before the payload is queued.
 *
 * Return: 0 on success, negative error code on failure
 */
static int dw_spi_g2_indirect_write(struct dw_spi_g2 *dws,
				    const struct spi_mem_op *op)
{
	u32 tx_total = op->cmd.nbytes + op->addr.nbytes + op->data.nbytes;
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
	dw_spi_g2_cs_assert(dws, dws->cs);
	dw_spi_g2_enable(dws, true);

	ret = dw_spi_g2_xfer_fifo(dws, tx_buf, tx_total, NULL, 0);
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
	u32 xip_ctrl = 0;
	u32 dummy_cycles = 0;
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

	if (op->dummy.nbytes) {
		if (!op->dummy.buswidth || op->dummy.buswidth > 8)
			return -EINVAL;
		dummy_cycles = (op->dummy.nbytes * 8) / op->dummy.buswidth;
		/*
		 * In DTR mode two bits are clocked per cycle, so the dummy
		 * phase needs half as many controller cycles as in SDR mode.
		 */
		if (op->data.dtr && dummy_cycles)
			dummy_cycles /= 2;
		if (dummy_cycles > DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLES_MAX)
			return -EINVAL;
	}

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

		if (op->data.dtr) {
			xip_ctrl |= DW_SPI_G2_XIP_CTRL_DDR_EN;
			xip_ctrl |= DW_SPI_G2_XIP_CTRL_RXDS_EN;
			dw_spi_g2_set_sampling_mode(dws, dws->cs,
						    DW_SPI_G2_SAMPLING_DATA_STROBE);
		} else {
			dw_spi_g2_set_sampling_mode(dws, dws->cs,
						    DW_SPI_G2_SAMPLING_RX_DELAY);
		}
		if (op->cmd.dtr)
			xip_ctrl |= DW_SPI_G2_XIP_CTRL_INST_DDR_EN;
		if (op->cmd.opcode != 0)
			xip_ctrl |= DW_SPI_G2_XIP_CTRL_INST_EN;

		/* Per-op BAUDR: matched ops at op->max_freq, else safe rate */
		dw_spi_g2_program_baudr(dws,
					dw_spi_g2_op_freq(dws, op));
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
		 * compatibility and are enabled via device tree when supported.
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

		if (op->data.dtr) {
			xip_ctrl |= DW_SPI_G2_XIP_WR_CTRL_DDR_EN;
			dw_spi_g2_set_sampling_mode(dws, dws->cs,
						    DW_SPI_G2_SAMPLING_DATA_STROBE);
		} else {
			dw_spi_g2_set_sampling_mode(dws, dws->cs,
						    DW_SPI_G2_SAMPLING_RX_DELAY);
		}
		if (op->cmd.dtr)
			xip_ctrl |= DW_SPI_G2_XIP_WR_CTRL_INST_DDR_EN;

		/* Per-op BAUDR: matched ops at op->max_freq, else safe rate */
		dw_spi_g2_program_baudr(dws,
					dw_spi_g2_op_freq(dws, op));
		dw_spi_g2_update_ddr_drive_edge(dws, op);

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
int dw_spi_g2_dirmap_create(struct spi_mem_dirmap_desc *desc)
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

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;

	if (dws->cs >= DW_SPI_G2_MAX_CS)
		return -EINVAL;

	if (!dw_spi_g2_supports_mem_ops(desc->mem, op))
		return -EOPNOTSUPP;

	if (desc->info.offset >= dws->xip_len ||
	    desc->info.length > dws->xip_len - desc->info.offset)
		return -EINVAL;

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
	return ret;
}

/**
 * dw_spi_g2_dirmap_read - Direct memory-mapped read from flash
 * @desc: Direct mapping descriptor
 * @offs: Offset within the mapped region
 * @len: Number of bytes to read
 * @buf: Destination buffer
 *
 * Performs direct memory-mapped read using XIP mode. The controller
 * automatically sends the configured command and address for each access.
 * Supports 8/16/32-bit data frame sizes for optimal performance.
 *
 * Return: Number of bytes read on success, negative error code on failure
 */
ssize_t dw_spi_g2_dirmap_read(struct spi_mem_dirmap_desc *desc,
			      u64 offs, size_t len, void *buf)
{
	struct spi_device *spi = desc->mem->spi;
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	u8 __iomem *src;
	u32 ctrlr0;
	int ret;

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;

	if (dw_spi_g2_dirmap_check_bounds(desc, dws, offs, len))
		return -EINVAL;

	if (!dws->use_xip) {
		struct spi_mem_op op = *desc->info.op_tmpl;
		size_t chunk, done = 0;
		unsigned int dummy_shift = 0;
		int ret;

		/*
		 * Fold dummy bytes into the address field when RO mode is used
		 * without the XIP engine. Plain RO with WAIT_CYCLES > 0 can
		 * leave the RX FIFO empty; XIP uses WAIT_CYCLES normally.
		 */
		if (op.dummy.nbytes) {
			if (op.addr.nbytes + op.dummy.nbytes > 4)
				return -EOPNOTSUPP;
			dummy_shift = op.dummy.nbytes * 8;
			op.addr.nbytes += op.dummy.nbytes;
			op.dummy.nbytes = 0;
		}

		while (done < len) {
			chunk = min_t(size_t, len - done, dws->fifo_len);

			op.addr.val = (u64)(desc->info.offset + offs + done)
				<< dummy_shift;
			op.data.nbytes = chunk;
			op.data.buf.in = (u8 *)buf + done;

			ret = dw_spi_g2_indirect_read(dws, &op);
			if (ret)
				return ret;

			done += chunk;
		}

		return (ssize_t)len;
	}

	if (!dws->xip_mem)
		return -EOPNOTSUPP;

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

	src = (u8 __iomem *)dws->xip_mem + desc->info.offset + offs;

	/* Enable XIP mode for read */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_SER, BIT(dws->cs));
	dw_spi_g2_enable(dws, true);

	/*
	 * PIO read from XIP window. The XIP engine turns each AHB read
	 * into a (cmd + addr + dummy + data) SPI transaction.
	 */
	memcpy_fromio(buf, src, len);

	/* Disable XIP mode and clean up DEDICATED_CS_EN */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_SER, 0);
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);

	return (ssize_t)len;
}

/**
 * dw_spi_g2_dirmap_write_nor_xip - byte-by-byte NOR XIP write hack
 * @dws:  driver state
 * @desc: dirmap descriptor (XIP write template lives in info.op_tmpl)
 * @offs: byte offset inside the mapped region (relative to info.offset)
 * @len:  byte count to program
 * @buf:  data to program
 *
 * Single-byte XIP write protocol: for every byte we issue WREN
 * out-of-band, arm the XIP write engine, do exactly one writeb() into
 * the XIP window (the engine emits one cmd+addr+1-data Page Program),
 * then poll SR1 until WIP clears.
 */
static ssize_t dw_spi_g2_dirmap_write_nor_xip(struct dw_spi_g2 *dws,
					      struct spi_mem_dirmap_desc *desc,
					      u64 offs, size_t len,
					      const void *buf)
{
	const struct spi_mem_op wren_op =
		SPI_MEM_OP(SPI_MEM_OP_CMD(DW_SPI_G2_NOR_OP_WREN, 1),
			   SPI_MEM_OP_NO_ADDR,
			   SPI_MEM_OP_NO_DUMMY,
			   SPI_MEM_OP_NO_DATA);
	const u8 *src = buf;
	u8 __iomem *dst;
	ssize_t result;
	u32 ctrlr0;
	u8 sr1;
	size_t i;
	int ret;
	u64 flash_offs = desc->info.offset + offs;

	if (!dws->xip_mem)
		return -EOPNOTSUPP;

	dst = (u8 __iomem *)dws->xip_mem + flash_offs;

	dev_dbg(dws->dev,
		"dirmap_write_nor_xip: BEGIN offs=0x%llx len=%zu (byte-by-byte WREN/WIP)\n",
		(unsigned long long)flash_offs, len);

	for (i = 0; i < len; i++) {
		const struct spi_mem_op rdsr_op =
			SPI_MEM_OP(SPI_MEM_OP_CMD(DW_SPI_G2_NOR_OP_RDSR1, 1),
				   SPI_MEM_OP_NO_ADDR,
				   SPI_MEM_OP_NO_DUMMY,
				   SPI_MEM_OP_DATA_IN(1, &sr1, 1));
		unsigned long deadline;

		ret = dw_spi_g2_cmd_only(dws, &wren_op);
		if (ret) {
			dev_err(dws->dev,
				"XIP NOR write: WREN failed at byte %zu: %d\n",
				i, ret);
			result = ret;
			goto out_unwind;
		}

		dw_spi_g2_enable(dws, false);
		dw_spi_g2_target_disable(dws, dws->cs);

		ctrlr0 = dw_spi_g2_build_ctrlr0(dws,
						DW_SPI_G2_CTRLR0_TMOD_TR,
						DW_SPI_G2_FRF_STANDARD);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), 0);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
		ret = dw_spi_g2_xip_setup(dws, desc->info.op_tmpl, true);
		if (ret) {
			result = ret;
			goto out_unwind;
		}

		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, BIT(dws->cs));
		dw_spi_g2_enable(dws, true);

		writeb(src[i], dst + i);

		ret = dw_spi_g2_wait_idle(dws);
		if (ret) {
			result = ret;
			goto out_unwind;
		}

		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, 0);
		dw_spi_g2_enable(dws, false);
		dw_spi_g2_target_disable(dws, dws->cs);

		sr1 = 0;
		deadline = jiffies +
			   msecs_to_jiffies(DW_SPI_G2_NOR_WIP_TIMEOUT_MS);
		do {
			ret = dw_spi_g2_reg_op(dws, &rdsr_op);
			if (ret) {
				dev_err(dws->dev,
					"XIP NOR write: WIP poll failed at byte %zu: %d\n",
					i, ret);
				result = ret;
				goto out_unwind;
			}
			if (!(sr1 & DW_SPI_G2_NOR_SR1_WIP))
				break;
			if (time_after(jiffies, deadline)) {
				dev_err(dws->dev,
					"XIP NOR write: WIP timeout at byte %zu\n",
					i);
				result = -ETIMEDOUT;
				goto out_unwind;
			}
			udelay(1);
		} while (1);
	}

	return (ssize_t)len;

out_unwind:
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, 0);
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);
	return result;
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
 *   - NAND Program Load (addr_nbytes == 2): XIP burst path, pushed as a
 *     writeb() loop. The on-die page buffer auto-increments the column
 *     counter on each transaction; the per-byte writeb() pace is required
 *     because this controller's XIP-write engine only emits the first
 *     byte of each multi-beat AHB store.
 *   - NOR Page Program (addr_nbytes >= 3) with XIP enabled: byte-by-byte
 *     XIP-write helper (dw_spi_g2_dirmap_write_nor_xip). The
 *     XIP_WRITE_CTRL register has no auto-WREN bit, so a bursted XIP
 *     write to NOR would drop everything past the first transaction.
 *   - NOR Page Program (addr_nbytes >= 3) with XIP disabled: indirect
 *     FIFO path (spi-nor issues WREN once per dirmap call).
 *
 * Return: Number of bytes written on success, negative error code on failure
 */
ssize_t dw_spi_g2_dirmap_write(struct spi_mem_dirmap_desc *desc,
			       u64 offs, size_t len, const void *buf)
{
	struct spi_device *spi = desc->mem->spi;
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	u8 __iomem *dst;
	u32 ctrlr0;
	bool use_indirect = false;
	int ret;

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;

	if (dw_spi_g2_dirmap_check_bounds(desc, dws, offs, len))
		return -EINVAL;

	if (!dws->use_xip || desc->info.op_tmpl->addr.nbytes >= 3)
		use_indirect = true;

	if (use_indirect && dws->use_xip && dws->xip_mem &&
	    desc->info.op_tmpl->addr.nbytes >= 3) {
		dev_dbg(dws->dev,
			"dirmap_write: ROUTE=NOR-XIP cmd=0x%02x offs=0x%llx len=%zu\n",
			desc->info.op_tmpl->cmd.opcode,
			(unsigned long long)offs, len);
		return dw_spi_g2_dirmap_write_nor_xip(dws, desc, offs, len, buf);
	}

	if (use_indirect) {
		struct spi_mem_op op = *desc->info.op_tmpl;

		dev_dbg(dws->dev,
			"dirmap_write: ROUTE=INDIRECT-FIFO cmd=0x%02x offs=0x%llx len=%zu\n",
			op.cmd.opcode, (unsigned long long)offs, len);

		op.addr.val = desc->info.offset + offs;
		op.data.nbytes = len;
		op.data.buf.out = buf;

		ret = dw_spi_g2_indirect_write(dws, &op);
		return ret ? ret : (ssize_t)len;
	}

	/* XIP write path - only reached for NAND Program Load */
	if (!dws->xip_mem)
		return -EOPNOTSUPP;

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

	dw_spi_g2_wait_idle(dws);

	/* Disable XIP WR mode and clean up DEDICATED_CS_EN */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, 0);
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);

	return (ssize_t)len;
}

static bool dw_spi_g2_supports_mem_ops(struct spi_mem *mem,
				       const struct spi_mem_op *op)
{
	bool op_is_dtr =
		op->cmd.dtr || op->addr.dtr || op->dummy.dtr || op->data.dtr;

	if (op_is_dtr) {
		/*
		 * DTR requires enhanced SPI modes (Dual/Quad/Octal).
		 * Reject standard-width DTR since it has no practical use
		 * and the hardware doesn't support it meaningfully.
		 */
		if (op->data.nbytes && op->data.buswidth == 1)
			return false;

		/*
		 * In DTR mode all phases must agree on DTR — reject
		 * mixed STR/DTR within a single operation.
		 */
		if (op->addr.nbytes && op->addr.dtr != op->cmd.dtr)
			return false;
		if (op->data.nbytes && op->data.dtr != op->cmd.dtr)
			return false;
		if (op->dummy.nbytes && op->dummy.dtr != op->cmd.dtr)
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
	} else if (!dw_spi_g2_op_is_std_spi(op) &&
		   dw_spi_g2_get_tt(op) < 0) {
		return false;
	}

	return spi_mem_default_supports_op(mem, op);
}

/*
 * Controller capabilities advertised to the spi-mem core:
 *   - .dtr = true: controller can run DTR (octal-DTR / DDR) phases.
 *   - .per_op_freq = true: dw_spi_g2_program_baudr() reprograms BAUDR
 *     at the start of every op, so the spi-mem core may set
 *     op->max_freq below mem->spi->max_speed_hz on a per-op basis
 *     (e.g. SPI-NAND cache reads capping at ~50-104 MHz, or an
 *     SFDP-derived per-op cap). Without this flag, spi-mem rejects
 *     any op where op->max_freq differs from mem->spi->max_speed_hz
 *     (see spi-mem.c::spi_mem_check_op()).
 */
static const struct spi_controller_mem_caps dw_spi_g2_mem_caps = {
	.dtr = true,
	.per_op_freq = true,
};

int dw_spi_g2_adjust_mem_op_size(struct spi_mem *mem, struct spi_mem_op *op)
{
	struct dw_spi_g2 *dws = spi_controller_get_devdata(mem->spi->controller);
	u32 limit = DW_G2_MAX_CHUNK;

	/*
	 * Reads must fit one CS assertion (RX FIFO depth). Hidden
	 * driver-side chunking would toggle CS and break SPI-NAND
	 * continuous reads; let spi-mem / spinand advance the address.
	 */
	if (op->data.dir == SPI_MEM_DATA_IN && dws->fifo_len)
		limit = min(limit, dws->fifo_len);

	if (op->data.nbytes)
		op->data.nbytes = min_t(u32, op->data.nbytes, limit);

	return 0;
}

static int dw_spi_g2_exec_mem_op(struct spi_mem *mem,
				 const struct spi_mem_op *op)
{
	struct spi_device *spi = mem->spi;
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);

	/* Validate operation structure */
	if (!op || !op->cmd.nbytes) {
		dev_err(dws->dev, "Invalid operation: missing command\n");
		return -EINVAL;
	}

	/* Validate command length */
	if (op->cmd.nbytes > 2) {
		dev_err(dws->dev, "command length %u exceeds maximum 2 bytes\n",
			op->cmd.nbytes);
		return -EINVAL;
	}

	/* Validate address length */
	if (op->addr.nbytes &&
	    op->addr.nbytes * 8U > DW_SPI_G2_ADDR_L_MAX_BITS) {
		dev_err(dws->dev, "address length %u bytes (%u bits) exceeds max %u bits\n",
			op->addr.nbytes, op->addr.nbytes * 8U, DW_SPI_G2_ADDR_L_MAX_BITS);
		return -EINVAL;
	}

	/* Validate dummy cycles */
	if (op->dummy.nbytes) {
		u32 dummy_cycles;

		if (!op->dummy.buswidth || op->dummy.buswidth > 8) {
			dev_err(dws->dev, "invalid dummy buswidth %u\n",
				op->dummy.buswidth);
			return -EINVAL;
		}
		dummy_cycles = (op->dummy.nbytes * 8) / op->dummy.buswidth;
		/*
		 * In DTR mode two bits are clocked per cycle, so halve the
		 * cycle count derived from dummy.nbytes before checking the
		 * hardware limit.
		 */
		if (op->data.dtr && dummy_cycles)
			dummy_cycles /= 2;
		if (dummy_cycles > DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLES_MAX) {
			dev_err(dws->dev, "dummy cycles %u exceed maximum %u\n",
				dummy_cycles, DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLES_MAX);
			return -EINVAL;
		}
	}

	/* Validate data length against controller limits */
	if (op->data.nbytes > DW_G2_MAX_CHUNK) {
		dev_err(dws->dev, "data length %u exceeds maximum %u\n",
			op->data.nbytes, DW_G2_MAX_CHUNK);
		return -EINVAL;
	}

	/* Get primary chip select (index 0 = first CS of this device) */
	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;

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
 * dw_spi_g2_set_cs - Drive the native chip select for a message
 * @spi: SPI device
 * @enable: Requested chip select line level
 */
static void dw_spi_g2_set_cs(struct spi_device *spi, bool enable)
{
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	bool cs_high = !!(spi->mode & SPI_CS_HIGH);

	if (cs_high == enable)
		dw_spi_g2_cs_assert(dws, spi_get_chipselect(spi, 0));
	else
		dw_spi_g2_cs_deassert(dws, spi_get_chipselect(spi, 0));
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
	u32 ctrlr0;

	if (!xfer->len)
		return 0;

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;

	dws->irq_tx = xfer->tx_buf;
	dws->irq_rx = xfer->rx_buf;
	dws->irq_len = xfer->len;
	dws->irq_tx_rem = xfer->len;
	dws->irq_rx_rem = xfer->len;

	ctrlr0 = dw_spi_g2_build_ctrlr0(dws, DW_SPI_G2_CTRLR0_TMOD_TR,
					DW_SPI_G2_FRF_STANDARD);
	if (spi->mode & SPI_CPOL)
		ctrlr0 |= DW_SPI_G2_CTRLR0_SCPOL;
	if (spi->mode & SPI_CPHA)
		ctrlr0 |= DW_SPI_G2_CTRLR0_SCPHA;

	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);
	dw_spi_g2_mask_intr(dws, DW_SPI_G2_IMR_XFER_ERR);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_BAUDR(dws->cs),
			 dw_spi_g2_baudr(dws, xfer->speed_hz));

	dw_spi_g2_target_enable(dws, dws->cs);
	dw_spi_g2_enable(dws, true);

	/* Ensure irq_xfer is visible before unmasking TXEI/RXFI. */
	smp_wmb();
	dws->irq_xfer = true;

	dw_spi_g2_irq_xfer_setup(dws);
	dw_spi_g2_irq_writer(dws);
	dw_spi_g2_umask_intr(dws, DW_SPI_G2_IMR_XFER_ERR);

	return 1;
}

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
		dws->cur_rx_sample_dly[cs] = U8_MAX;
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

	/* Hardware capabilities */
	dws->fifo_len = dw_spi_g2_detect_fifo_len(dws);
	dws->caps = 0;

	if (!dws->max_freq)
		dws->max_freq = DW_SPI_G2_DEF_MAX_FREQ;

	/* supported SPI modes to the framework */
	ctlr->mode_bits = SPI_CPOL | SPI_CPHA |
	    SPI_TX_DUAL | SPI_RX_DUAL |
	    SPI_TX_QUAD | SPI_RX_QUAD | SPI_TX_OCTAL | SPI_RX_OCTAL;

	ctlr->bits_per_word_mask = SPI_BPW_MASK(8);
	ctlr->flags = 0;

	ctlr->setup = dw_spi_g2_setup;
	ctlr->set_cs = dw_spi_g2_set_cs;
	ctlr->transfer_one = dw_spi_g2_transfer_one;
	ctlr->mem_ops = &dw_spi_g2_mem_ops;
	ctlr->mem_caps = &dw_spi_g2_mem_caps;

	dev_dbg(dws->dev, "fifo=%u max_freq=%u\n", dws->fifo_len, dws->max_freq);

	return 0;
}
EXPORT_SYMBOL_NS_GPL(dw_spi_g2_init, "SPI_DW_G2_CORE");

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
	u32 isr, icr = 0;

	isr = dw_spi_g2_readl(dws->regs, DW_SPI_G2_ISR);
	if (!isr)
		return IRQ_NONE;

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
EXPORT_SYMBOL_NS_GPL(dw_spi_g2_irq, "SPI_DW_G2_CORE");

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DesignWare SPI Gen2 SSI Controller");
