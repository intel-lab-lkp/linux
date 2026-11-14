// SPDX-License-Identifier: GPL-2.0
/*
 * Transport for THC ports in IPTS mode: the controller is driven over plain
 * SPI and carries its HID reports in a private framing.
 */

#include <linux/delay.h>
#include <linux/math.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "intel-thc-hw.h"
#include "ipts.h"

/* Bulk transfers have no address phase, so the SPI opcode is zero. */
#define THC_IPTS_SPI_OPCODE		0

/* Slowest clock the core can program, used until the controller is read. */
#define THC_IPTS_BOOT_SPI_HZ		THC_IPTS_SPI_MIN_HZ

/* Time the controller needs after reset before it answers on the bus. */
#define THC_IPTS_BOOT_MS		100

/*
 * thc_interrupt_handler() handles one cause per call, so a burst
 * needs one call per cause plus the one that reports none. The
 * bound only stops a controller that never falls quiet.
 */
#define THC_IPTS_IRQ_PASSES		(THC_UNKNOWN_INT + 1)

static int thc_ipts_read_cfg(struct thc_ipts *idev)
{
	int ret, try;

	for (try = 0; try < THC_IPTS_CFG_TRIES; try++) {
		u32 got = 0;

		memset(&idev->cfg, 0, sizeof(idev->cfg));
		ret = thc_tic_pio_read(idev->thc, 0, THC_IPTS_CFG_SIZE, &got,
				       (u32 *)&idev->cfg);
		if (!ret && got == THC_IPTS_CFG_SIZE &&
		    le32_to_cpu(idev->cfg.device_id) == THC_IPTS_TIC_ID)
			return 0;

		if (try + 1 < THC_IPTS_CFG_TRIES)
			msleep(THC_IPTS_CFG_RETRY_MS);
	}

	dev_err(idev->dev,
		"controller did not answer, last id 0x%08x, error %d\n",
		le32_to_cpu(idev->cfg.device_id), ret ?: -EIO);

	return ret ?: -EIO;
}

/*
 * The core warns when the port is already in the requested state, so sample
 * the bit first; it is a plain register bit and safe to read here.
 */
static int thc_ipts_quiesce(struct thc_ipts *idev, bool quiesce)
{
	u32 ctrl;
	int ret;

	ret = regmap_read(idev->thc->thc_regmap, THC_M_PRT_CONTROL_OFFSET,
			  &ctrl);
	if (ret)
		return ret;

	if (!!(ctrl & THC_M_PRT_CONTROL_THC_DEVINT_QUIESCE_EN) == quiesce)
		return 0;

	return thc_interrupt_quiesce(idev->thc, quiesce);
}

static int thc_ipts_spi_set(struct thc_ipts *idev, u32 hz, u32 mode)
{
	int ret;

	/* No multi-packet transfers in this mode, so both sizes stay zero. */
	ret = thc_spi_read_config(idev->thc, hz, mode, THC_IPTS_SPI_OPCODE, 0);
	if (ret)
		return ret;

	return thc_spi_write_config(idev->thc, hz, mode, THC_IPTS_SPI_OPCODE,
				     0, 0);
}

/*
 * The core picks the fastest gear that does not exceed the request, so the
 * clock is rounded down; a request below the slowest gear is raised to it,
 * because running faster than asked is the one direction that breaks it.
 */
static void thc_ipts_spi_from_cfg(struct thc_ipts *idev, u32 *hz, u32 *mode)
{
	u32 cfg = le32_to_cpu(idev->cfg.spi_cfg);
	u32 div = THC_IPTS_SPI_CLKDIV(cfg);

	if (!div) {
		/* Nothing valid asks for this; use the slowest gear. */
		dev_warn_once(idev->dev, "controller asks for divisor 0\n");
		*hz = THC_IPTS_SPI_MIN_HZ;
	} else {
		/*
		 * The core compares against gears rounded to 100 Hz, so round
		 * the same way: divisor 3 would otherwise land 34 Hz below the
		 * 41 MHz gear and select the 35 MHz one.
		 */
		*hz = DIV_ROUND_CLOSEST(THC_IPTS_SPI_BASE_HZ / div, 100) * 100;
		if (cfg & THC_IPTS_SPI_CLKDIV8)
			*hz /= THC_IPTS_SPI_CLKDIV8_DIV;
	}

	if (*hz < THC_IPTS_SPI_MIN_HZ) {
		dev_warn_once(idev->dev,
			      "controller asks for %u Hz, slowest is %u Hz\n",
			      *hz, THC_IPTS_SPI_MIN_HZ);
		*hz = THC_IPTS_SPI_MIN_HZ;
	}

	if (cfg & THC_IPTS_SPI_QUAD)
		*mode = THC_QUAD_IO;
	else if (cfg & THC_IPTS_SPI_DUAL)
		*mode = THC_DUAL_IO;
	else
		*mode = THC_SINGLE_IO;
}

static int thc_ipts_touch_set(struct thc_ipts *idev, bool enable)
{
	u32 touch = le32_to_cpu(idev->cfg.touch_cfg);

	touch &= ~(THC_IPTS_TOUCH_POWER_MASK | THC_IPTS_TOUCH_ENABLE |
		   THC_IPTS_TOUCH_HID_REPORT);
	touch |= THC_IPTS_TOUCH_POWER(enable ? THC_IPTS_TOUCH_POWER_ON : 0);
	if (enable)
		touch |= THC_IPTS_TOUCH_ENABLE | THC_IPTS_TOUCH_HID_REPORT;

	return thc_tic_pio_write(idev->thc, THC_IPTS_CFG_TOUCH, sizeof(touch),
				 &touch);
}

static void thc_ipts_handle_frame(struct thc_ipts *idev, size_t len)
{
	size_t capacity = idev->max_rx - THC_IPTS_RX_HDR_SIZE;
	u32 code, size;

	if (len < THC_IPTS_RX_HDR_SIZE)
		return;

	code = get_unaligned_le32(idev->rx_frame);
	/* The header may claim more than what actually arrived. */
	size = min_t(u32, get_unaligned_le32(idev->rx_frame + 4),
		     capacity);
	size = min_t(u32, size, len - THC_IPTS_RX_HDR_SIZE);

	dev_dbg(idev->dev, "frame code %u, %u bytes\n", code, size);
}

static void thc_ipts_dma_stop(struct thc_ipts *idev)
{
	if (!idev->dma_ready)
		return;

	WRITE_ONCE(idev->dma_ready, false);
	thc_dma_unconfigure(idev->thc);
	thc_dma_release(idev->thc);
}

static int thc_ipts_dma_start(struct thc_ipts *idev)
{
	int ret;

	/*
	 * Allocated once, so each buffer is retried on its own: a failed
	 * first start must not leave a NULL frame buffer for a resume.
	 */
	if (!idev->rx_frame) {
		/*
		 * The core rounds the packet size up to a page when it sets
		 * up the engines, so the buffer has to be that large.
		 */
		idev->rx_frame = devm_kzalloc(idev->dev,
					      round_up(idev->max_rx, SZ_4K),
					      GFP_KERNEL);
		if (!idev->rx_frame)
			return -ENOMEM;
	}

	ret = thc_dma_set_max_packet_sizes(idev->thc, 0, idev->max_rx,
					   idev->max_tx, 0);
	if (ret)
		return ret;

	ret = thc_dma_allocate(idev->thc);
	if (ret)
		return ret;

	ret = thc_dma_configure(idev->thc);
	if (ret) {
		thc_dma_release(idev->thc);
		return ret;
	}

	WRITE_ONCE(idev->dma_ready, true);

	return 0;
}

irqreturn_t thc_ipts_hardirq(int irq, void *data)
{
	struct thc_ipts *idev = data;

	/*
	 * The pin is shared and level triggered: mask first, or it stays
	 * asserted on the way out. The cause itself can only be read in the
	 * thread.
	 */
	thc_interrupt_enable(idev->thc, false);

	/* A reset in flight: the port is masked, so this is not ours. */
	if (READ_ONCE(idev->recovering))
		return IRQ_NONE;

	/*
	 * Nothing of ours is pending in these two states and the port is
	 * masked: the interrupt belongs to another function on the line.
	 */
	if (READ_ONCE(idev->stopping) || !READ_ONCE(idev->dma_ready))
		return IRQ_NONE;

	return IRQ_WAKE_THREAD;
}

static int thc_ipts_read_frames(struct thc_ipts *idev)
{
	for (;;) {
		int finished = 0;
		size_t len = 0;

		if (thc_rxdma_read(idev->thc, THC_RXDMA2, idev->rx_frame,
				   &len, &finished)) {
			dev_warn_once(idev->dev,
				      "cannot read a frame from the engine\n");
			return -EIO;
		}

		/* Nothing was read: the ring was empty and len is still 0. */
		if (!len)
			break;

		thc_ipts_handle_frame(idev, len);
		if (finished)
			break;
	}

	return 0;
}

/*
 * Run from a work item: thc_rxdma_reset() takes the bus lock, which
 * thc_dma_write() holds while it waits for a completion this thread has to
 * deliver, so resetting inline would stall until the write times out.
 */
void thc_ipts_recover(struct work_struct *work)
{
	struct thc_ipts *idev = container_of(work, struct thc_ipts,
					     recover_work);

	/* A handler may have unmasked after the error; keep it masked. */
	thc_interrupt_enable(idev->thc, false);

	if (thc_rxdma_reset(idev->thc)) {
		/* Nothing left: keep the port masked until it restarts. */
		dev_err(idev->dev, "cannot reset the receive engine\n");
		return;
	}

	WRITE_ONCE(idev->recovering, false);
	if (!READ_ONCE(idev->stopping))
		thc_interrupt_enable(idev->thc, true);
}

irqreturn_t thc_ipts_thread(int irq, void *data)
{
	struct thc_ipts *idev = data;
	irqreturn_t ret = IRQ_NONE;	/* no cause of ours yet */
	bool need_recover = false;
	int pass;

	/* A reset is in flight; the engine state is not ours to read. */
	if (READ_ONCE(idev->recovering))
		return IRQ_NONE;

	/*
	 * The port stays masked until the end of this handler, so a cause that
	 * arrives in between leaves only its status bit: keep reading until
	 * the core reports none.
	 */
	for (pass = 0; pass < THC_IPTS_IRQ_PASSES; pass++) {
		int mask = thc_interrupt_handler(idev->thc);

		/* The core reports this one when no cause is pending. */
		if (mask == BIT(THC_UNKNOWN_INT))
			break;

		ret = IRQ_HANDLED;
		if (mask & (BIT(THC_FATAL_ERR_INT) | BIT(THC_TXN_ERR_INT))) {
			dev_err(idev->dev,
				"transfer error, resetting the engine\n");
			need_recover = true;
			/*
			 * Keep reading: the core stops at the first cause, so
			 * a Tx completion queued behind the error would wait
			 * out its timeout under the bus lock.
			 */
			continue;
		}

		if (need_recover)
			continue;

		/*
		 * A non-DMA cause needs no action: the core acknowledges it,
		 * and this port moves report data through the DMA engines.
		 */
		if (mask & BIT(THC_RXDMA2_INT) && thc_ipts_read_frames(idev))
			need_recover = true;
	}

	/*
	 * The work item resets the engine and unmasks the port again; a frame
	 * read while it rewrites the ring would corrupt the descriptors, so
	 * ->recovering keeps the handler off the line until it is done.
	 */
	if (need_recover) {
		WRITE_ONCE(idev->recovering, true);
		schedule_work(&idev->recover_work);
		return IRQ_HANDLED;
	}

	if (!READ_ONCE(idev->stopping))
		thc_interrupt_enable(idev->thc, true);

	/* An interrupt with no cause of ours is not ours to claim. */
	return ret;
}

/**
 * thc_ipts_port_start - bring one port up
 * @idev: port to start
 */
int thc_ipts_port_start(struct thc_ipts *idev)
{
	u32 ctrl, hz, mode;
	int ret;

	WRITE_ONCE(idev->stopping, false);
	WRITE_ONCE(idev->recovering, false);

	ret = thc_ipts_quiesce(idev, true);
	if (ret)
		return ret;

	ret = thc_port_select(idev->thc, THC_PORT_TYPE_SPI);
	if (ret)
		return ret;

	ret = regmap_read(idev->thc->thc_regmap, THC_M_PRT_CONTROL_OFFSET,
			  &ctrl);
	if (ret)
		return ret;
	if (!(ctrl & THC_M_PRT_CONTROL_PORT_SUPPORTED))
		return -ENODEV;

	/* Without this the engines write into the configuration block. */
	thc_spi_input_output_address_config(idev->thc, 0, THC_IPTS_BULK_ADDR,
					    THC_IPTS_BULK_ADDR);

	ret = thc_ipts_spi_set(idev, THC_IPTS_BOOT_SPI_HZ, THC_SINGLE_IO);
	if (ret)
		return ret;

	/* The first configuration read is unreliable without edge detect. */
	thc_int_trigger_type_select(idev->thc, true);

	/* Release the controller from reset; it answers only after this. */
	ret = regmap_set_bits(idev->thc->thc_regmap,
			      THC_M_PRT_CONTROL_OFFSET,
			      THC_M_PRT_CONTROL_DEVRST);
	if (ret)
		return ret;

	msleep(THC_IPTS_BOOT_MS);

	ret = thc_ipts_read_cfg(idev);
	if (ret)
		return ret;

	idev->vendor = le16_to_cpu(idev->cfg.vendor);
	idev->product = le16_to_cpu(idev->cfg.product);
	idev->max_rx = THC_IPTS_RX_BUF_SIZE(le32_to_cpu(idev->cfg.buf_sizes));
	idev->max_tx = THC_IPTS_TX_BUF_SIZE(le32_to_cpu(idev->cfg.buf_sizes));
	if (idev->max_rx <= THC_IPTS_RX_HDR_SIZE ||
	    idev->max_tx <= THC_IPTS_TX_HDR_SIZE) {
		dev_err(idev->dev, "buffer sizes %zu/%zu are too small\n",
			idev->max_rx, idev->max_tx);
		return -ENODEV;
	}
	thc_ipts_spi_from_cfg(idev, &hz, &mode);
	ret = thc_ipts_spi_set(idev, hz, mode);
	if (ret) {
		dev_warn(idev->dev,
			 "cannot follow the SPI timing, going slow\n");
		ret = thc_ipts_spi_set(idev, THC_IPTS_BOOT_SPI_HZ,
				       THC_SINGLE_IO);
		if (ret)
			return ret;
	} else {
		dev_dbg(idev->dev, "SPI clock asked for %u Hz, rounded down\n",
			hz);
	}

	ret = thc_ipts_quiesce(idev, false);
	if (ret)
		return ret;

	ret = thc_ipts_touch_set(idev, true);
	if (ret)
		return ret;
	idev->running = true;

	/*
	 * thc_interrupt_config() programs the interrupt type field to the
	 * invalid value; starting RXDMA2 then sets it to the type the engine
	 * expects, so the configuration has to happen first.
	 */
	thc_interrupt_config(idev->thc);

	ret = thc_ipts_dma_start(idev);
	if (ret)
		return ret;

	thc_interrupt_enable(idev->thc, true);

	return 0;
}

/**
 * thc_ipts_port_stop - tear one port down
 * @idev: port to stop
 */
void thc_ipts_port_stop(struct thc_ipts *idev)
{
	if (!idev->thc)
		return;

	/*
	 * Mask the line, then wait for a handler that may be holding a
	 * frame for the HID device which is about to go away.
	 */
	WRITE_ONCE(idev->stopping, true);
	thc_interrupt_enable(idev->thc, false);
	synchronize_irq(idev->irq);
	cancel_work_sync(&idev->recover_work);

	/* A handler that read ->stopping early may have unmasked. */
	thc_interrupt_enable(idev->thc, false);

	/* Stop the controller before the buffers it writes into go away. */
	if (idev->running)
		thc_ipts_touch_set(idev, false);

	idev->running = false;
	regmap_clear_bits(idev->thc->thc_regmap,
			  THC_M_PRT_CONTROL_OFFSET,
			  THC_M_PRT_CONTROL_DEVRST);
	thc_ipts_quiesce(idev, true);

	thc_ipts_dma_stop(idev);
}
