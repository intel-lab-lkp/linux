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
	DW_SPI_G2_DBG_REG("CS0_RX_SAMPLE_DLY", DW_SPI_G2_RX_SAMPLE_DELAY(0)),
	DW_SPI_G2_DBG_REG("CS1_RX_SAMPLE_DLY", DW_SPI_G2_RX_SAMPLE_DELAY(1)),
	DW_SPI_G2_DBG_REG("CS2_RX_SAMPLE_DLY", DW_SPI_G2_RX_SAMPLE_DELAY(2)),
	DW_SPI_G2_DBG_REG("CS3_RX_SAMPLE_DLY", DW_SPI_G2_RX_SAMPLE_DELAY(3)),
	DW_SPI_G2_DBG_REG("CS0_DDR_DRV_EDGE",  DW_SPI_G2_DDR_DRIVE_EDGE(0)),
	DW_SPI_G2_DBG_REG("CS1_DDR_DRV_EDGE",  DW_SPI_G2_DDR_DRIVE_EDGE(1)),
	DW_SPI_G2_DBG_REG("CS2_DDR_DRV_EDGE",  DW_SPI_G2_DDR_DRIVE_EDGE(2)),
};

static int xip_mode_get(void *data, u64 *val)
{
	struct dw_spi_g2 *dws = data;
	*val = dws->use_xip ? 1 : 0;
	return 0;
}

static int xip_mode_set(void *data, u64 val)
{
	struct dw_spi_g2 *dws = data;

	if (val != 0 && val != 1)
		return -EINVAL;

	if (val && !dws->xip_mem) {
		dev_err(dws->dev, "Cannot enable XIP: no memory-mapped region\n");
		return -EINVAL;
	}

	dws->use_xip = !!val;
	dev_info(dws->dev, "Transfer mode set to %s\n",
		 dws->use_xip ? "XIP (direct)" : "indirect (FIFO)");

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(xip_mode_fops, xip_mode_get, xip_mode_set, "%llu\n");


static int xip_continuous_mode_get(void *data, u64 *val)
{
	struct dw_spi_g2 *dws = data;
	*val = dws->xip_continuous_mode ? 1 : 0;
	return 0;
}

static int xip_continuous_mode_set(void *data, u64 val)
{
	struct dw_spi_g2 *dws = data;

	if (val != 0 && val != 1)
		return -EINVAL;

	if (val && !dws->xip_mem) {
		dev_err(dws->dev,
			"Cannot enable XIP continuous mode: no XIP region\n");
		return -EINVAL;
	}

	dws->xip_continuous_mode = !!val;
	dev_info(dws->dev, "XIP continuous transfer mode: %s\n",
		 dws->xip_continuous_mode ? "enabled" : "disabled");

	if (dws->xip_continuous_mode)
		dev_info(dws->dev,
			 "Requires flash command supporting continuous read (e.g., 0xEB Quad I/O)\n");

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(xip_continuous_mode_fops, xip_continuous_mode_get,
			 xip_continuous_mode_set, "%llu\n");

static int xip_prefetch_mode_get(void *data, u64 *val)
{
	struct dw_spi_g2 *dws = data;
	*val = dws->xip_prefetch_mode ? 1 : 0;
	return 0;
}

static int xip_prefetch_mode_set(void *data, u64 val)
{
	struct dw_spi_g2 *dws = data;

	if (val != 0 && val != 1)
		return -EINVAL;

	if (val && !dws->xip_mem) {
		dev_err(dws->dev,
			"Cannot enable XIP prefetch mode: no XIP region\n");
		return -EINVAL;
	}

	dws->xip_prefetch_mode = !!val;
	dev_info(dws->dev, "XIP prefetch mode: %s\n",
		 dws->xip_prefetch_mode ? "enabled" : "disabled");

	if (dws->xip_prefetch_mode)
		dev_info(dws->dev,
			 "Requires flash command supporting continuous read (e.g., 0xEB Quad I/O)\n");

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(xip_prefetch_mode_fops, xip_prefetch_mode_get,
			 xip_prefetch_mode_set, "%llu\n");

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
	debugfs_create_file("xip_mode", 0644, dws->debugfs, dws, &xip_mode_fops);
	debugfs_create_file("xip_continuous_mode", 0644, dws->debugfs, dws,
			    &xip_continuous_mode_fops);
	debugfs_create_file("xip_prefetch_mode", 0644, dws->debugfs, dws,
			    &xip_prefetch_mode_fops);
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

	/* Configure RX sample delay for chip select */
	if (dws->cs < DW_SPI_G2_MAX_CS) {
		u32 rx_dly_ns;

		if (device_property_read_u32(&spi->dev, "rx-sample-delay-ns",
					     &rx_dly_ns))
			rx_dly_ns = dws->def_rx_sample_dly_ns;

		dws->rx_sample_dly[dws->cs] =
			DIV_ROUND_CLOSEST(rx_dly_ns,
					  NSEC_PER_SEC / dws->max_freq);
	}

	dev_dbg(&spi->dev,
		"setup: CS=%u mode=%u bpw=%u speed=%u baud=%u rx_dly=%u\n",
		dws->cs, spi->mode, spi->bits_per_word, speed, baud,
		dws->cs < DW_SPI_G2_MAX_CS ? dws->rx_sample_dly[dws->cs] : 0);

	return 0;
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

	switch (mode) {
	case DW_SPI_G2_SAMPLING_RX_DELAY:
		/* Disable CLK_LOOP_EN and SPI_RXDS_EN for basic RX_SAMPLE_DELAY */
		ctrlr0 &= ~DW_SPI_G2_CTRLR0_CLK_LOOP_EN;
		spictrlr0 &= ~DW_SPI_G2_SPI_CTRLR0_INST_RXDS_EN_MASK;
		break;


	case DW_SPI_G2_SAMPLING_DATA_STROBE:
		/* Enable SPI_RXDS_EN, disable CLK_LOOP_EN for DQS/strobe mode */
		ctrlr0 &= ~DW_SPI_G2_CTRLR0_CLK_LOOP_EN;
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_INST_RXDS_EN_MASK;
		break;
	}

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(cs), ctrlr0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(cs), spictrlr0);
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
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, DW_SPI_G2_ICR_ALL);

	/* Drain any stale RX data left from previous transfers */
	while (dw_spi_g2_readl(dws->regs, DW_SPI_G2_RXFLR) > 0 &&
	       drain < dws->fifo_len) {
		(void)dw_spi_g2_readl(dws->regs, DW_SPI_G2_DR0);
		drain++;
	}

	/* Update RX sample delay for current CS if value differs. */
	if (dws->cs < DW_SPI_G2_MAX_CS &&
	    dws->rx_sample_dly[dws->cs] != dws->cur_rx_sample_dly) {
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_RX_SAMPLE_DELAY(dws->cs),
				 dws->rx_sample_dly[dws->cs]);
		dws->cur_rx_sample_dly = dws->rx_sample_dly[dws->cs];
	}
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
	dw_spi_g2_wait_idle(dws);
	ret = 0;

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
 * dw_spi_g2_op_freq - Choose the SPI clock frequency for a given op
 * @dws: Driver state
 * @op: SPI memory operation
 *
 * Prefer op->max_freq. If it is unset, use a conservative fraction of
 * the controller clock rather than dws->max_freq, which can overclock
 * a slow flash.
 *
 * Return: Frequency in Hz to program into BAUDR.
 */
u32 dw_spi_g2_op_freq(struct dw_spi_g2 *dws,
		      const struct spi_mem_op *op)
{
	u32 f = op->max_freq;

	if (!f)
		f = dws->max_freq / 8;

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
	u32 div, baud;

	if (dws->cs >= DW_SPI_G2_MAX_CS)
		return;

	if (!freq)
		freq = dws->max_freq / 8;
	if (!freq)
		return;

	div = DIV_ROUND_UP(dws->clk_rate, freq);
	if (div <= 1) {
		baud = 1;	/* Passthrough mode */
	} else {
		if (div & 1)
			div++;	/* SCKDV must be even */
		baud = div;
	}

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_BAUDR(dws->cs), baud);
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

	baud = dw_spi_g2_readl(dws->regs, DW_SPI_G2_BAUDR(dws->cs)) & 0xFF;
	if (!baud)
		baud = 1;

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_DDR_DRIVE_EDGE(dws->cs),
			 (baud <= 2) ? 1 : 0);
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

	/*
	 * DTR mode with data strobe: set RXDS_EN and enforce mutual
	 * exclusivity with the RX-delay sampling mode.
	 */
	if (op->data.dtr) {
		spictrlr0 |= DW_SPI_G2_SPI_CTRLR0_INST_RXDS_EN_MASK;
		dw_spi_g2_set_sampling_mode(dws, dws->cs,
					    DW_SPI_G2_SAMPLING_DATA_STROBE);
	} else {
		dw_spi_g2_set_sampling_mode(dws, dws->cs,
					    DW_SPI_G2_SAMPLING_RX_DELAY);
	}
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

	/*
	 * For writes, sampling mode is less critical but enforce
	 * mutual exclusivity for consistency with read path.
	 */
	if (op->data.dtr) {
		dw_spi_g2_set_sampling_mode(dws, dws->cs,
					    DW_SPI_G2_SAMPLING_DATA_STROBE);
	} else {
		dw_spi_g2_set_sampling_mode(dws, dws->cs,
					    DW_SPI_G2_SAMPLING_RX_DELAY);
	}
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
 * XIP (Direct Mapping) Support
 * ========================================================================
 */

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
		 * compatibility and can be enabled via module parameters or
		 * device tree properties.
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

	dev_dbg(dws->dev, "dirmap_create: cmd=0x%02x addr_width=%u dir=%s dummy=%u\n",
		op->cmd.opcode, op->addr.nbytes,
		op->data.dir == SPI_MEM_DATA_IN ? "READ" : "WRITE",
		op->dummy.nbytes);

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;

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
	void __iomem *src;
	u32 ctrlr0;

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;

	if (!dws->use_xip) {
		struct spi_mem_op op = *desc->info.op_tmpl;
		size_t chunk, done = 0;
		unsigned int dummy_shift = 0;
		int ret;

		/* Clear XIP registers so they don't interfere with RO mode */
		dw_spi_g2_enable(dws, false);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_SER, 0);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, 0);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_CTRL(dws->cs), 0);

		/*
		 * Fold dummy bytes into the address field.
		 *
		 * To handle WAIT_CYCLES in RO mode --
		 * the RX FIFO stays empty when WAIT_CYCLES > 0.  Work around
		 * this by absorbing the dummy phase into the address: shift the
		 * real address left by (dummy_nbytes * 8) bits and zero-pad.
		 * This makes WAIT_CYCLES=0 while the flash still receives the
		 * correct number of clock cycles before data.
		 *
		 * With TT1 (1-1-x), both address and folded-dummy bits travel
		 * on the standard single lane, so the flash sees:
		 *   [real addr MSB..LSB] [zero-pad dummy clocks] [data on x lanes]
		 */
		if (op.dummy.nbytes) {
			dummy_shift = op.dummy.nbytes * 8;
			op.addr.nbytes += op.dummy.nbytes;
			op.dummy.nbytes = 0;
		}

		while (done < len) {
			chunk = min_t(size_t, len - done, dws->fifo_len);

			op.addr.val = (u64)(offs + done) << dummy_shift;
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

	if (offs + len > dws->xip_len)
		return -EINVAL;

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
	dw_spi_g2_xip_setup(dws, desc->info.op_tmpl, false);

	src = dws->xip_mem + offs;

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
 * @offs: byte offset inside the flash
 * @len:  byte count to program
 * @buf:  data to program
 *
 * Single-byte XIP write protocol: for every byte we issue WREN
 * out-of-band, arm the XIP write engine, do exactly one writeb() into
 * the XIP window (the engine emits one cmd+addr+1-data Page Program),
 * then poll SR1 until WIP clears.
 *
 * Functionally correct but ~3 SPI transactions per byte, so dramatically
 * slower than the indirect-FIFO path (one cmd+addr+up-to-256 Page Program
 * per call). It is selected automatically whenever XIP is enabled on the
 * controller (dws->use_xip && dws->xip_mem != NULL), so any NOR write
 * issued through dirmap_write() exercises the XIP-write engine end-to-end.
 */
static ssize_t dw_spi_g2_dirmap_write_nor_xip(struct dw_spi_g2 *dws,
					      struct spi_mem_dirmap_desc *desc,
					      u64 offs, size_t len,
					      const void *buf)
{
	const struct spi_mem_op wren_op = SPI_MEM_OP(SPI_MEM_OP_CMD(DW_SPI_G2_NOR_OP_WREN, 1),
						     SPI_MEM_OP_NO_ADDR,
						     SPI_MEM_OP_NO_DUMMY,
						     SPI_MEM_OP_NO_DATA);
	const u8 *src = buf;
	void __iomem *dst;
	ssize_t result;
	u32 ctrlr0;
	u8 sr1;
	size_t i;
	int ret;

	if (!dws->xip_mem)
		return -EOPNOTSUPP;

	if (len > dws->xip_len || offs > dws->xip_len - len)
		return -EINVAL;

	dst = dws->xip_mem + offs;

	dev_dbg(dws->dev,
		"dirmap_write_nor_xip: BEGIN offs=0x%llx len=%zu (byte-by-byte WREN/WIP)\n",
		(unsigned long long)offs, len);

	for (i = 0; i < len; i++) {
		const struct spi_mem_op rdsr_op =
			SPI_MEM_OP(SPI_MEM_OP_CMD(DW_SPI_G2_NOR_OP_RDSR1, 1),
				   SPI_MEM_OP_NO_ADDR,
				   SPI_MEM_OP_NO_DUMMY,
				   SPI_MEM_OP_DATA_IN(1, &sr1, 1));
		unsigned long deadline;

		dev_dbg(dws->dev,
			"dirmap_write_nor_xip: byte %zu/%zu @ +0x%zx\n",
			i + 1, len, (size_t)offs + i);

		/* WREN: latch the write-enable bit so the next Page Program is accepted. */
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
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR0(dws->cs),
				 ctrlr0);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_SPI_CTRLR0(dws->cs), 0);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_CTRLR1(dws->cs), 0);
		dw_spi_g2_xip_setup(dws, desc->info.op_tmpl, true);

		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER,
				 BIT(dws->cs));
		dw_spi_g2_enable(dws, true);

		writeb(src[i], dst + i);

		dw_spi_g2_wait_idle(dws);

		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, 0);
		dw_spi_g2_enable(dws, false);
		dw_spi_g2_target_disable(dws, dws->cs);

		/* WIP poll: spin on SR1.WIP until the program completes. */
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

	dev_dbg(dws->dev,
		"dirmap_write_nor_xip: END   offs=0x%llx len=%zu OK\n",
		(unsigned long long)offs, len);

	return (ssize_t)len;

out_unwind:
	/*
	 * On any error mid-loop the XIP-write engine may be left armed
	 * (XIP_WR_SER set, SSI enabled). Tear it down so the next op sees
	 * a clean controller state regardless of where the failure landed.
	 */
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
 *     byte of each multi-beat AHB store, so any wider PIO/DMA write
 *     would corrupt the payload past the first byte of each beat.
 *   - NOR Page Program (addr_nbytes >= 3) with XIP enabled: byte-by-byte
 *     XIP-write helper (dw_spi_g2_dirmap_write_nor_xip). The
 *     XIP_WRITE_CTRL register has no auto-WREN bit, so a bursted XIP
 *     write to NOR would drop everything past the first transaction
 *     (write-enable cleared). Doing one WREN + 1-byte XIP store + WIP poll per byte
 *     is slow but functional.
 *   - NOR Page Program (addr_nbytes >= 3) with XIP disabled: indirect
 *     FIFO path. Builds one cmd+addr+up-to-256-data SPI transaction in
 *     software; correct and dramatically faster than the XIP-write
 *     helper, used as a fallback when no XIP region is mapped.
 *
 * Return: Number of bytes written on success, negative error code on failure
 */
ssize_t dw_spi_g2_dirmap_write(struct spi_mem_dirmap_desc *desc,
			       u64 offs, size_t len, const void *buf)
{
	struct spi_device *spi = desc->mem->spi;
	struct dw_spi_g2 *dws = spi_controller_get_devdata(spi->controller);
	void __iomem *dst;
	u32 ctrlr0;
	bool use_indirect = false;

	dws->cs = spi_get_chipselect(spi, 0);
	dws->curr_spi = spi;

	/*
	 * NOR Page Program (addr_nbytes >= 3) cannot ride the XIP-write
	 * engine in burst mode -- the engine emits one cmd+addr+data SPI
	 * transaction per AHB write but the SPI-NOR framework only issues
	 * WREN once before dirmap_write(), so every transaction past the
	 * first arrives with write-enable cleared and is silently dropped.
	 * NAND Program Load (addr_nbytes == 2) is XIP-friendly because the
	 * on-die page buffer has no per-byte write-enable gating, so it goes
	 * to the NAND-XIP-BURST path below.
	 */
	if (!dws->use_xip || desc->info.op_tmpl->addr.nbytes >= 3)
		use_indirect = true;

	/*
	 * NOR with XIP enabled: route through the byte-by-byte XIP-write
	 * helper so the XIP-write engine is exercised end-to-end.
	 */
	if (use_indirect && dws->use_xip && dws->xip_mem &&
	    desc->info.op_tmpl->addr.nbytes >= 3) {
		dev_info(dws->dev,
			 "dirmap_write: ROUTE=NOR-XIP cmd=0x%02x offs=0x%llx len=%zu\n",
			 desc->info.op_tmpl->cmd.opcode,
			 (unsigned long long)offs, len);
		return dw_spi_g2_dirmap_write_nor_xip(dws, desc, offs, len,
						      buf);
	}

	if (use_indirect) {
		struct spi_mem_op op = *desc->info.op_tmpl;
		int ret;

		dev_info(dws->dev,
			 "dirmap_write: ROUTE=NOR-INDIRECT-FIFO cmd=0x%02x offs=0x%llx len=%zu\n",
			 op.cmd.opcode, (unsigned long long)offs, len);

		/*
		 * dirmap_create configured XIP_WRITE_CTRL with opcode,
		 * address length, etc.  These non-zero values can cause
		 * the controller to misinterpret a plain FIFO (TO-mode)
		 * write.  Zero the XIP write registers so the indirect
		 * path behaves identically to exec_mem_op.
		 */
		dw_spi_g2_enable(dws, false);
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_XIP_WR_SER, 0);
		dw_spi_g2_writel(dws->regs,
				 DW_SPI_G2_XIP_WRITE_CTRL(dws->cs), 0);

		op.addr.val = offs;
		op.data.nbytes = len;
		op.data.buf.out = buf;

		ret = dw_spi_g2_indirect_write(dws, &op);
		return ret ? ret : (ssize_t)len;
	}

	/* XIP write path — only reached for NAND Program Load */
	if (!dws->xip_mem)
		return -EOPNOTSUPP;

	if (offs + len > dws->xip_len)
		return -EINVAL;

	dev_info(dws->dev,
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
	dw_spi_g2_xip_setup(dws, desc->info.op_tmpl, true);

	dst = dws->xip_mem + offs;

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
	.dirmap_create = dw_spi_g2_dirmap_create,
	.dirmap_read = dw_spi_g2_dirmap_read,
	.dirmap_write = dw_spi_g2_dirmap_write,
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

/**
 * dw_spi_g2_hw_init - Re-initialize controller hardware after power-up
 * @dws: Driver state
 *
 * Brings the controller back to a known clean state after clocks are
 * restored (e.g. resume from suspend). Resets SSI enable, chip selects,
 * dedicated CS, interrupt mask, and clears any pending interrupts.
 *
 * Does NOT reconfigure per-CS transfer registers; those are set up
 * on-demand by the first spi-mem operation after resume.
 *
 * Return: 0 on success
 */
int dw_spi_g2_hw_init(struct dw_spi_g2 *dws)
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
	for (cs = 0; cs < DW_SPI_G2_MAX_CS; cs++)
		dw_spi_g2_writel(dws->regs, DW_SPI_G2_DDR_DRIVE_EDGE(cs), 1);


	return 0;
}
EXPORT_SYMBOL_NS_GPL(dw_spi_g2_hw_init, "SPI_DW_G2_CORE");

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
