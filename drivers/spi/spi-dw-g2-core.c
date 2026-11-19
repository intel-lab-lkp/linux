// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/spi/spi.h>
#include <linux/spi/spi-mem.h>

#include "spi-dw-g2.h"

/*
 * ========================================================================
 * DebugFS support - exposes controller registers for debugging
 * ========================================================================
 */

#ifdef CONFIG_DEBUG_FS
#define DW_SPI_G2_DBG_REG(_name, _off) \
	{ .name = _name, .offset = _off }

static const struct debugfs_reg32 dw_spi_g2_dbg_regs[] = {
	DW_SPI_G2_DBG_REG("SSIENR",         DW_SPI_G2_SSIENR),
	DW_SPI_G2_DBG_REG("SLAVE_EN",       DW_SPI_G2_SER),
	DW_SPI_G2_DBG_REG("CTRLR0_CS1",     DW_SPI_G2_CTRLR0(1)),
	DW_SPI_G2_DBG_REG("CTRLR1_CS1",     DW_SPI_G2_CTRLR1(1)),
	DW_SPI_G2_DBG_REG("SPI_CTRLR0_CS1", DW_SPI_G2_SPI_CTRLR0(1)),
	DW_SPI_G2_DBG_REG("SPI_CTRLR1_CS1", DW_SPI_G2_SPI_CTRLR1(1)),
	DW_SPI_G2_DBG_REG("BAUDR1",         DW_SPI_G2_BAUDR(1)),
	DW_SPI_G2_DBG_REG("TXFTLR",         DW_SPI_G2_TXFTLR),
	DW_SPI_G2_DBG_REG("RXFTLR",         DW_SPI_G2_RXFTLR),
	DW_SPI_G2_DBG_REG("TXFLR",          DW_SPI_G2_TXFLR),
	DW_SPI_G2_DBG_REG("RXFLR",          DW_SPI_G2_RXFLR),
	DW_SPI_G2_DBG_REG("SR",             DW_SPI_G2_SR),
	DW_SPI_G2_DBG_REG("IMR",            DW_SPI_G2_IMR),
	DW_SPI_G2_DBG_REG("ISR",            DW_SPI_G2_ISR),
	DW_SPI_G2_DBG_REG("DEDICATED_CS",   DW_SPI_G2_DEDICATED_CS_EN),
};

/**
 * dw_spi_g2_debugfs_init - Create debugfs entries for register inspection
 * @dws: Driver state
 *
 * Creates a debugfs directory at /sys/kernel/debug/dw_spi_g2.<bus_num>/
 * with a "registers" file showing current controller register values.
 * Useful for debugging transfer issues or verifying configuration.
 */
static void dw_spi_g2_debugfs_init(struct dw_spi_g2 *dws)
{
	char name[32];

	snprintf(name, sizeof(name), "dw_spi_g2.%d", dws->ctlr->bus_num);

	dws->debugfs = debugfs_create_dir(name, NULL);
	if (!dws->debugfs)
		return;

	dws->regset.base = dws->regs;
	dws->regset.regs = dw_spi_g2_dbg_regs;
	dws->regset.nregs = ARRAY_SIZE(dw_spi_g2_dbg_regs);

	debugfs_create_regset32("registers", 0400, dws->debugfs, &dws->regset);
}

/**
 * dw_spi_g2_debugfs_remove - Remove debugfs entries
 * @dws: Driver state
 */
static void dw_spi_g2_debugfs_remove(struct dw_spi_g2 *dws)
{
	debugfs_remove_recursive(dws->debugfs);
	dws->debugfs = NULL;
}
#else
static inline void dw_spi_g2_debugfs_init(struct dw_spi_g2 *dws)
{
}

static inline void dw_spi_g2_debugfs_remove(struct dw_spi_g2 *dws)
{
}
#endif

/*
 * ========================================================================
 * SPI controller setup and initialization
 * ========================================================================
 */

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
	u32 baud, speed, div, min_speed;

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
		dev_warn(&spi->dev, "speed %u Hz below minimum %u Hz, clamping\n",
			 speed, min_speed);
		speed = min_speed;
	}

	/*
	 * Calculate baud rate divisor (must be even, except for 1).
	 * Since speed >= min_speed, div is guaranteed <= MAX_BAUDR.
	 */
	div = DIV_ROUND_UP(dws->clk_rate, speed);
	if (div <= 1) {
		baud = 1;	/* Passthrough mode - no division */
	} else {
		if (div & 1)
			div++;	/* Round up to next even number */
		baud = div;
	}

	/* Write baud rate to per-CS register (with CS block disabled) */
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_target_disable(dws, dws->cs);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_BAUDR(dws->cs), baud);

	dev_dbg(&spi->dev,
		"setup: CS=%u mode=%u bpw=%u speed=%u baud=%u\n",
		dws->cs, spi->mode, spi->bits_per_word, speed, baud);

	return 0;
}

static void dw_spi_g2_controller_reset(struct dw_spi_g2 *dws)
{
	int drain = 0;

	dw_spi_g2_enable(dws, false);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SER, 0);
	/* Clear all interrupts by writing 1s to defined ICR bits */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, DW_SPI_G2_ICR_ALL);

	/* Drain any stale RX data left from previous transfers */
	while (dw_spi_g2_readl(dws->regs, DW_SPI_G2_RXFLR) > 0 &&
	       drain < dws->fifo_len) {
		(void)dw_spi_g2_readl(dws->regs, DW_SPI_G2_DR0);
		drain++;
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
 * dw_spi_g2_is_reg_op - Check if operation fits in TR (transmit-receive) mode
 * @dws: Driver state (provides runtime fifo_len)
 * @op: SPI memory operation
 *
 * Routes operations through TR mode when total transfer size (cmd + addr +
 * dummy + data) fits within the FIFO. This avoids RO mode with SPI_CTRLR0
 * (enhanced SPI framing) which some platforms don't fully support.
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

	return op->data.nbytes > 0 && total <= limit;
}

/**
 * dw_spi_g2_xfer_fifo - Low-level FIFO transfer using polling
 * @dws: Driver state
 * @tx_buf: TX buffer (or NULL if no TX)
 * @tx_len: Number of bytes to transmit
 * @rx_buf: RX buffer (or NULL if no RX expected)
 * @rx_len: Number of bytes to receive
 *
 * Performs a polled FIFO transfer. Writes tx_len bytes from tx_buf to DR0,
 * checking SR.TFNF (TX FIFO not full) before each write. For RX, waits for
 * RXFLR to indicate data availability, then reads rx_len bytes from DR0.
 *
 * Return: 0 on success, -ETIMEDOUT on timeout
 */
static int dw_spi_g2_xfer_fifo(struct dw_spi_g2 *dws,
			       const u8 *tx_buf, u32 tx_len,
			       u8 *rx_buf, u32 rx_len)
{
	u32 tx_sent = 0;
	u32 rx_got = 0;
	u32 sr;
	unsigned long timeout;

	/* TX phase: push bytes checking TFNF */
	timeout = jiffies + msecs_to_jiffies(1000);
	while (tx_sent < tx_len) {
		sr = dw_spi_g2_readl(dws->regs, DW_SPI_G2_SR);
		if (sr & DW_SPI_G2_SR_TFNF) {
			dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0,
					 tx_buf[tx_sent]);
			tx_sent++;
			timeout = jiffies + msecs_to_jiffies(1000);
		} else if (time_after(jiffies, timeout)) {
			dev_err(dws->dev,
				"xfer_fifo: TX timeout after %u/%u bytes (SR=0x%08x)\n",
				tx_sent, tx_len, sr);
			return -ETIMEDOUT;
		}
		cpu_relax();
	}

	if (!rx_buf || !rx_len) {
		dw_spi_g2_wait_idle(dws);
		return 0;
	}

	/* RX phase */
	timeout = jiffies + msecs_to_jiffies(1000);
	while (rx_got < rx_len) {
		sr = dw_spi_g2_readl(dws->regs, DW_SPI_G2_SR);
		if (sr & DW_SPI_G2_SR_RFNE) {
			rx_buf[rx_got++] = dw_spi_g2_readl(dws->regs,
							   DW_SPI_G2_DR0) &
			    0xff;
			timeout = jiffies + msecs_to_jiffies(1000);
		} else if (time_after(jiffies, timeout)) {
			dev_err(dws->dev,
				"xfer_fifo: RX timeout after %u/%u bytes (SR=0x%08x RXFLR=%u)\n",
				rx_got, rx_len,
				dw_spi_g2_readl(dws->regs, DW_SPI_G2_SR),
				dw_spi_g2_readl(dws->regs, DW_SPI_G2_RXFLR));
			return -ETIMEDOUT;
		}
		cpu_relax();
	}

	dw_spi_g2_wait_idle(dws);
	return 0;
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

/**
 * Command-only operations (WREN, WRDI, Chip Erase, Sector Erase, etc.)
 * TMOD=1 (TX-Only) — Send opcode + optional address, no data phase
 */

/**
 * dw_spi_g2_cmd_only_setup - Configure controller for command-only operation
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Configures TMOD=TO (transmit-only), standard SPI mode..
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
	u8 buf[8];
	u32 len;
	int ret;

	dw_spi_g2_cmd_only_setup(dws, op);

	len = dw_spi_g2_fill_tx_buf(buf, op, false);

	dw_spi_g2_transfer_begin(dws);
	ret = dw_spi_g2_xfer_fifo(dws, buf, len, NULL, 0);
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
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR, 0);
}

static int dw_spi_g2_reg_op(struct dw_spi_g2 *dws, const struct spi_mem_op *op)
{
	u8 tx_buf[DW_SPI_G2_REG_OP_BUF_SIZE];
	u32 tx_len = 0;
	u32 echo_bytes;
	int ret = 0;
	u32 i;

	if (op->cmd.nbytes + op->addr.nbytes + op->dummy.nbytes +
	    op->data.nbytes > sizeof(tx_buf)) {
		dev_err(dws->dev, "reg_op transfer too large: cmd=%u addr=%u dummy=%u data=%u\n",
			op->cmd.nbytes, op->addr.nbytes, op->dummy.nbytes,
			op->data.nbytes);
		return -EINVAL;
	}

	dev_dbg(dws->dev, "reg_op: cmd=0x%02x dir=%d data_len=%u\n",
		op->cmd.opcode, op->data.dir, op->data.nbytes);

	dw_spi_g2_reg_op_setup(dws, op);

	/* Build complete TX buffer: [cmd] [addr] [dummy] [data/zeros] */
	tx_buf[tx_len++] = op->cmd.opcode;

	for (i = op->addr.nbytes; i > 0; i--)
		tx_buf[tx_len++] = (op->addr.val >> ((i - 1) * 8)) & 0xFF;

	if (op->data.dir == SPI_MEM_DATA_OUT) {
		if (!op->data.buf.out) {
			dev_err(dws->dev, "TX buffer is NULL\n");
			return -EINVAL;
		}
		memcpy(&tx_buf[tx_len], op->data.buf.out, op->data.nbytes);
		tx_len += op->data.nbytes;
	} else {
		if (!op->data.buf.in) {
			dev_err(dws->dev, "RX buffer is NULL\n");
			return -EINVAL;
		}
		if (op->dummy.nbytes) {
			memset(&tx_buf[tx_len], 0x00, op->dummy.nbytes);
			tx_len += op->dummy.nbytes;
		}
		memset(&tx_buf[tx_len], 0x00, op->data.nbytes);
		tx_len += op->data.nbytes;
	}

	echo_bytes = 1 + op->addr.nbytes + op->dummy.nbytes;

	dev_dbg(dws->dev, "reg_op: tx_len=%u echo=%u\n", tx_len, echo_bytes);

	dw_spi_g2_target_enable(dws, dws->cs);
	dw_spi_g2_enable(dws, true);

	/*
	 * Write TX data to FIFO with TFNF polling.
	 * Although tx_len is limited by dw_spi_g2_is_reg_op() to fifo_len,
	 * we still poll TFNF for safety and to handle any hardware quirks.
	 */
	for (i = 0; i < tx_len; i++) {
		u32 timeout = DW_SPI_G2_TIMEOUT_US;

		/* Wait for TX FIFO to have space */
		while (!(dw_spi_g2_readl(dws->regs, DW_SPI_G2_SR) & DW_SPI_G2_SR_TFNF)) {
			if (--timeout == 0) {
				dev_err(dws->dev, "reg_op: TX FIFO full timeout\n");
				dw_spi_g2_transfer_end(dws);
				dw_spi_g2_controller_reset(dws);
				return -ETIMEDOUT;
			}
			udelay(1);
		}

		dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0, tx_buf[i]);
	}

	/* Ensure all FIFO writes complete before CS assertion */
	wmb();

	dw_spi_g2_cs_assert(dws, dws->cs);

	/*
	 * CS settling delay for NAND flash:
	 *
	 * NAND flash requires a settling period after CS assertion before
	 * data transactions can begin reliably. This is a hardware timing requirement.
	 *
	 * This is specific to NAND flash behavior where CS-to-valid-data timing
	 * is more stringent than NOR flash. The delay applies to small
	 * register operations (reg_op path) which are commonly used for:
	 * - READID (0x9F)
	 * - GET_FEATURE (0x0F)
	 * - SET_FEATURE (0x1F)
	 * - READ_STATUS (0x0F with feature address)
	 *
	 * Note: Only applies to NAND (detected via DT "spi-nand" compatible)
	 * to avoid performance impact on NOR flash.
	 */
	if (dws->is_nand) {
		/* Force a register read to ensure CS assertion propagates */
		(void)dw_spi_g2_readl(dws->regs, DW_SPI_G2_SR);
		usleep_range(10, 20);
	}

	dw_spi_g2_wait_idle(dws);

	/* For TR mode reads, harvest RX FIFO after the burst completes */
	if (op->data.dir == SPI_MEM_DATA_IN) {
		u32 rxflr = dw_spi_g2_readl(dws->regs, DW_SPI_G2_RXFLR);
		u32 rx_got = min_t(u32, rxflr, tx_len);

		/* Ensure RXFLR read completes before reading RX FIFO */
		rmb();

		for (i = 0; i < rx_got; i++) {
			u8 val = dw_spi_g2_readl(dws->regs,
						 DW_SPI_G2_DR0) & 0xFF;
			if (i >= echo_bytes &&
			    (i - echo_bytes) < op->data.nbytes)
				((u8 *)op->data.buf.in)[i - echo_bytes] = val;
		}

		if (rx_got < echo_bytes + op->data.nbytes) {
			dev_err(dws->dev,
				"reg_op RX short: got %u, need %u\n",
				rx_got, echo_bytes + op->data.nbytes);
			ret = -EIO;
		}
	}

	dw_spi_g2_transfer_end(dws);
	dw_spi_g2_controller_reset(dws);

	return ret;
}

/**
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

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs),
			 op->data.nbytes - 1);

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
	if (op->data.dtr)
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_INST_RXDS_EN_MASK;

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), spictrlr0);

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
	struct spi_mem_op chunk_op;
	u8 dummy_buf = 0;
	u32 total, done = 0;
	u32 tx_entries;
	int ret;

	if (!op->data.nbytes) {
		dev_err(dws->dev, "Zero-length read not allowed\n");
		return -EINVAL;
	}

	if (!op->data.buf.in) {
		dev_err(dws->dev, "RX buffer is NULL\n");
		return -EINVAL;
	}

	total = op->data.nbytes;
	dev_dbg(dws->dev, "indirect_read: cmd=0x%02x addr=0x%llx len=%u\n",
		op->cmd.opcode, op->addr.val, total);

	/*
	 * Split into chunks no larger than dws->fifo_len so the RX FIFO
	 * never overflows. Each iteration reprograms CTRLR1/NDF and
	 * re-issues cmd+addr with the column advanced. A single
	 * >fifo_len request leaves the controller idle (SR.BUSY=0,
	 * RXFLR=0) after the first FIFO worth of data, causing an
	 * RX timeout.
	 */
	chunk_op = *op;

	while (done < total) {
		u32 chunk = min_t(u32, total - done, dws->fifo_len);

		chunk_op.addr.val = op->addr.val + done;
		chunk_op.data.nbytes = chunk;
		chunk_op.data.buf.in = (u8 *)op->data.buf.in + done;

		ret = dw_spi_g2_indirect_read_setup(dws, &chunk_op);
		if (ret)
			return ret;

		dw_spi_g2_target_enable(dws, dws->cs);
		dw_spi_g2_enable(dws, true);

		tx_entries = 0;

		/* Write instruction to DR0 */
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0,
				 chunk_op.cmd.opcode);
		tx_entries++;

		/*
		 * Write address as a single packed value.
		 * In enhanced SPI framing (RO mode with SPI_CTRLR0), the
		 * hardware extracts ADDR_L bits from this write.
		 */
		if (chunk_op.addr.nbytes) {
			dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0,
					 (u32)chunk_op.addr.val);
			tx_entries++;
		}

		/* Assert CS - controller begins: sends TX FIFO, then receives */
		dw_spi_g2_cs_assert(dws, dws->cs);

		/* Receive data via polling */
		ret = dw_spi_g2_xfer_fifo(dws, &dummy_buf, 0,
					  chunk_op.data.buf.in, chunk);
		dw_spi_g2_transfer_end(dws);
		dw_spi_g2_controller_reset(dws);
		if (ret)
			return ret;

		done += chunk;
	}

	return 0;
}

/**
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

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), spictrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR, 0);
}

/**
 * dw_spi_g2_indirect_write - Execute indirect write operation
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Writes data to flash using TMOD=TO (transmit-only).
 * NOTE: CS is asserted before SSI enable for NAND compatibility in VDK.
 * This non-standard sequence is required because:
 * 1. Controller reset in setup clears FIFO (can't prefill while disabled)
 * 2. Enabling SSI before CS causes 0x00 transmission from empty FIFO
 * 3. NAND Program Load requires data immediately when CS asserts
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
 * ========================================================================
 * SPI-MEM interface
 * ========================================================================
 */

static bool dw_spi_g2_supports_mem_ops(struct spi_mem *mem,
				       const struct spi_mem_op *op)
{
	struct spi_device *spi = mem->spi;
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	bool op_is_dtr =
		op->cmd.dtr || op->addr.dtr || op->dummy.dtr || op->data.dtr;

	/*
	 * Detect NAND flash by checking device tree compatible string.
	 * This is used for VDK timing workarounds.
	 */
	if (spi->dev.of_node) {
		if (of_device_is_compatible(spi->dev.of_node, "spi-nand"))
			dws->is_nand = true;
	}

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
	}

	return spi_mem_default_supports_op(mem, op);
}

static const struct spi_controller_mem_caps dw_spi_g2_mem_caps = {
	.dtr = true,
};

int dw_spi_g2_adjust_mem_op_size(struct spi_mem *mem, struct spi_mem_op *op)
{
	if (op->data.dir == SPI_MEM_DATA_IN)
		op->data.nbytes = min_t(u32, op->data.nbytes, DW_G2_MAX_CHUNK);
	else if (op->data.dir == SPI_MEM_DATA_OUT)
		op->data.nbytes = min_t(u32, op->data.nbytes, DW_G2_MAX_CHUNK);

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

	if (op->data.dir == SPI_MEM_NO_DATA)
		return dw_spi_g2_cmd_only(dws, op);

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
};

/*
 * FIFO depth is a synthesis-time parameter not exposed by any
 * discoverable register and varies per instantiation (e.g. 256 on
 * TDA54, 32 on the AM72 VDK). TXFTLR's field is only log2(fifo_depth)
 * bits wide, so writing increasing values and reading back finds where
 * the hardware clamps it - same probe spi-dw-core.c uses for this IP.
 * Caller must have the controller disabled (SSIENR=0).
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
 * dw_spi_g2_init - Initialize the SPI controller
 * @dws: Driver state
 *
 * Performs one-time controller initialization:
 *   - Disables SSI and clears chip selects
 *   - Masks all interrupts (driver uses polling only)
 *   - Sets FIFO depth and mode bits
 *   - Registers spi-mem operations
 *   - Creates debugfs entries
 *
 * Called once during probe. The controller is left in a disabled state;
 * individual transfers will enable it as needed.
 *
 * Return: 0 on success, negative error code on failure
 */
int dw_spi_g2_init(struct dw_spi_g2 *dws)
{
	struct spi_controller *ctlr = dws->ctlr;

	dev_info(dws->dev, "DW SSI G2 core init\n");

	/* Disable controller and reset to clean state */
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SER, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_DEDICATED_CS_EN, 0);

	/* Mask all interrupts — this driver uses polling only */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_IMR, 0);
	/* Clear all interrupts by writing 1s to defined ICR bits */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, DW_SPI_G2_ICR_ALL);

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
	ctlr->mem_ops = &dw_spi_g2_mem_ops;
	ctlr->mem_caps = &dw_spi_g2_mem_caps;

	dw_spi_g2_debugfs_init(dws);
	init_completion(&dws->mem_done);

	dev_info(dws->dev, "Core Init done: fifo=%u max_freq=%u\n",
		 dws->fifo_len, dws->max_freq);

	return 0;
}
EXPORT_SYMBOL_NS_GPL(dw_spi_g2_init, "SPI_DW_G2_CORE");

/**
 * dw_spi_g2_deinit - Clean up controller resources
 * @dws: Driver state
 *
 * Called during driver removal to clean up debugfs and other resources.
 */
void dw_spi_g2_deinit(struct dw_spi_g2 *dws)
{
	dw_spi_g2_debugfs_remove(dws);
}
EXPORT_SYMBOL_NS_GPL(dw_spi_g2_deinit, "SPI_DW_G2_CORE");

/*
 * ========================================================================
 * Legacy SPI transfer_one interface (not actively used with spi-mem)
 * ========================================================================
 */

/**
 * dw_spi_g2_update_config - Update controller configuration for a transfer
 * @dws: Driver state
 * @spi: SPI device
 * @cfg: Transfer configuration
 *
 * Programs CTRLR0, CTRLR1, and BAUDR for a transfer. Used by the legacy
 * transfer_one path (not used when operating via spi-mem).
 */
void dw_spi_g2_update_config(struct dw_spi_g2 *dws, struct spi_device *spi,
			     struct dw_spi_g2_cfg *cfg)
{
	u32 ctrlr0 = 0;
	u32 div;

	ctrlr0 |= FIELD_PREP(DW_SPI_G2_CTRLR0_DFS_MASK, cfg->dfs - 1);
	ctrlr0 |= FIELD_PREP(DW_SPI_G2_CTRLR0_TMOD_MASK, cfg->tmode);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs), ctrlr0);

	if (cfg->tmode == DW_SPI_G2_CTRLR0_TMOD_RO)
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), cfg->ndf - 1);

	div = DIV_ROUND_UP(dws->max_freq, cfg->freq);
	if (div & 1)
		div++;
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_BAUDR(dws->cs), div);
}

/**
 * dw_spi_g2_transfer_one - Execute a single SPI transfer (legacy interface)
 * @ctlr: SPI controller
 * @spi: SPI device
 * @xfer: Transfer to execute
 *
 * Implements the legacy transfer_one callback for the SPI framework.
 * This path is NOT used when the controller operates via spi-mem
 * (which is the primary mode for flash operations). Provided for
 * compatibility with non-memory SPI devices.
 *
 * Uses polling-based full-duplex (TMOD=TR) transfers.
 *
 * Return: 0 on success, negative error code on failure
 */
int dw_spi_g2_transfer_one(struct spi_controller *ctlr, struct spi_device *spi,
			   struct spi_transfer *xfer)
{
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	struct dw_spi_g2_cfg cfg = {
		.tmode = DW_SPI_G2_CTRLR0_TMOD_TR,
		.dfs = xfer->bits_per_word,
		.freq = xfer->speed_hz,
	};
	u32 sr;

	dws->tx = xfer->tx_buf;
	dws->rx = xfer->rx_buf;
	dws->tx_len = xfer->len;
	dws->rx_len = xfer->len;
	dws->n_bytes = 1;

	/* Ensure writes to device reach memory before enable */
	wmb();

	dw_spi_g2_enable(dws, false);
	dw_spi_g2_update_config(dws, spi, &cfg);

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_TXFTLR, dws->fifo_len / 2);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_RXFTLR, (dws->fifo_len / 2) - 1);

	dw_spi_g2_enable(dws, true);

	local_irq_disable();
	/* Polling-based full-duplex transfer */
	while (dws->tx_len || dws->rx_len) {
		sr = dw_spi_g2_readl(dws->regs, DW_SPI_G2_SR);

		/* Transmit if FIFO not full and bytes remaining */
		if (dws->tx_len && (sr & DW_SPI_G2_SR_TFNF)) {
			u8 val = 0;

			if (dws->tx) {
				val = *(u8 *)dws->tx;
				dws->tx += 1;
			}
			dw_spi_g2_writel(dws->regs, DW_SPI_G2_DR0, val);
			dws->tx_len--;
		}

		/* Receive if FIFO not empty and bytes expected */
		if (dws->rx_len && (sr & DW_SPI_G2_SR_RFNE)) {
			u8 val = dw_spi_g2_readl(dws->regs, DW_SPI_G2_DR0);

			if (dws->rx) {
				*(u8 *)dws->rx = val;
				dws->rx += 1;
			}
			dws->rx_len--;
		}
		cpu_relax();
	}
	local_irq_enable();

	/* Wait for transfer completion */
	if (dw_spi_g2_wait_idle(dws)) {
		dev_err(dws->dev, "transfer_one: timeout waiting for idle\n");
		dw_spi_g2_enable(dws, false);
		return -ETIMEDOUT;
	}

	dw_spi_g2_enable(dws, false);

	spi_finalize_current_transfer(ctlr);
	return 0;
}

/**
 * dw_spi_g2_irq - Minimal interrupt handler for error detection
 * @irq: IRQ number
 * @dev_id: Driver state
 *
 * This driver operates in polling mode with all interrupts masked (IMR=0).
 * This handler should normally not be invoked. It exists only to catch
 * unexpected error interrupts that may occur despite masking.
 *
 * Return: IRQ_HANDLED if interrupt was ours, IRQ_NONE otherwise
 */
irqreturn_t dw_spi_g2_irq(int irq, void *dev_id)
{
	struct dw_spi_g2 *dws = dev_id;
	u32 isr;

	isr = dw_spi_g2_readl(dws->regs, DW_SPI_G2_ISR);
	if (!isr)
		return IRQ_NONE;

	/* Check for error conditions */
	if (isr & (DW_SPI_G2_ISR_RXOI | DW_SPI_G2_ISR_RXUI |
		   DW_SPI_G2_ISR_TXOI | DW_SPI_G2_ISR_TXUI)) {
		dev_warn(dws->dev, "Error interrupt: ISR=0x%x\n", isr);
		dws->error = -EIO;
	}

	/* Clear all interrupts by writing 1s to defined ICR bits */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, DW_SPI_G2_ICR_ALL);

	return IRQ_HANDLED;
}
EXPORT_SYMBOL_NS_GPL(dw_spi_g2_irq, "SPI_DW_G2_CORE");

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DesignWare SPI Gen2 SSI Controller");
