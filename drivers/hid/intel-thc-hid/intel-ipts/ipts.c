// SPDX-License-Identifier: GPL-2.0
/*
 * Transport for THC ports in IPTS mode: the controller is driven over plain
 * SPI and carries its HID reports in a private framing.
 */

#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/math.h>
#include <linux/hid.h>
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

/*
 * One frame to the controller: code, length, then the payload padded to four
 * bytes. The frame is built in @idev->tx_frame, so callers serialise with
 * @idev->req_lock.
 */
static int thc_ipts_send(struct thc_ipts *idev, u32 code, const void *data,
			 size_t len)
{
	size_t padded = round_up(len, 4);
	u8 *frame = idev->tx_frame;

	if (READ_ONCE(idev->stopping))
		return -ESHUTDOWN;
	/* The port is masked: the write would wait out its timeout. */
	if (READ_ONCE(idev->recovering))
		return -EAGAIN;
	if (!READ_ONCE(idev->dma_ready))
		return -EAGAIN;
	if (THC_IPTS_TX_HDR_SIZE + padded > idev->max_tx)
		return -EMSGSIZE;

	put_unaligned_le32(code, frame);
	put_unaligned_le32((u32)len, frame + 4);
	memset(frame + THC_IPTS_TX_HDR_SIZE, 0, padded);
	if (len && data)
		memcpy(frame + THC_IPTS_TX_HDR_SIZE, data, len);

	return thc_dma_write(idev->thc, frame, THC_IPTS_TX_HDR_SIZE + padded);
}

static void thc_ipts_descriptor(struct thc_ipts *idev, const u8 *data,
				size_t len)
{
	/* One answer per request: a late reply must not overwrite it. */
	if (len <= THC_IPTS_DESC_PREAMBLE || READ_ONCE(idev->have_desc))
		return;

	len = min(len - THC_IPTS_DESC_PREAMBLE, idev->max_rx);
	memcpy(idev->desc, data + THC_IPTS_DESC_PREAMBLE, len);
	idev->desc_len = len;
	WRITE_ONCE(idev->have_desc, true);
	wake_up(&idev->wq);
}

/* The report is collected in a private buffer; the caller copies it out. */
static void thc_ipts_feature(struct thc_ipts *idev, const u8 *data,
			     size_t len)
{
	if (!len)
		return;

	/*
	 * A request that timed out is dropped by the sender, which may be
	 * asking for another report by now: check and copy in one step. The
	 * serial number tells an earlier answer from the one asked for.
	 */
	spin_lock_irq(&idev->feature_lock);
	if (!idev->feature_pending ||
	    (idev->feature_id && data[0] != idev->feature_id)) {
		spin_unlock_irq(&idev->feature_lock);
		return;
	}

	len = min(len, idev->max_rx);
	memcpy(idev->feature, data, len);
	idev->feature_len = len;
	idev->feature_pending = false;
	idev->feature_ack = idev->feature_seq;
	WRITE_ONCE(idev->feature_done, true);
	spin_unlock_irq(&idev->feature_lock);

	wake_up(&idev->wq);
}

static void thc_ipts_handle_frame(struct thc_ipts *idev, size_t len)
{
	const u8 *payload = idev->rx_frame + THC_IPTS_RX_HDR_SIZE;
	size_t capacity = idev->max_rx - THC_IPTS_RX_HDR_SIZE;
	u32 code, size;

	if (len < THC_IPTS_RX_HDR_SIZE)
		return;

	code = get_unaligned_le32(idev->rx_frame);
	/* The header may claim more than what actually arrived. */
	size = min_t(u32, get_unaligned_le32(idev->rx_frame + 4), capacity);
	size = min_t(u32, size, len - THC_IPTS_RX_HDR_SIZE);

	switch (code) {
	case THC_IPTS_RX_INPUT: {
		struct hid_device *hdev = READ_ONCE(idev->hid);

		if (hdev)
			hid_safe_input_report(hdev, HID_INPUT_REPORT,
					      (u8 *)payload, capacity, size, 1);
		break;
	}
	case THC_IPTS_RX_DESC:
		thc_ipts_descriptor(idev, payload, size);
		break;
	case THC_IPTS_RX_FEATURE:
		thc_ipts_feature(idev, payload, size);
		break;
	case THC_IPTS_RX_RESET:
		dev_warn(idev->dev, "controller asked for a reset\n");
		break;
	default:
		dev_dbg(idev->dev, "frame code %u, %u bytes\n", code, size);
		break;
	}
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
	}
	if (!idev->tx_frame)
		idev->tx_frame = devm_kzalloc(idev->dev,
					      round_up(idev->max_tx, 4),
					      GFP_KERNEL);
	if (!idev->desc)
		idev->desc = devm_kzalloc(idev->dev, idev->max_rx, GFP_KERNEL);
	if (!idev->feature)
		idev->feature = devm_kzalloc(idev->dev, idev->max_rx,
					     GFP_KERNEL);
	if (!idev->rx_frame || !idev->tx_frame || !idev->desc || !idev->feature)
		return -ENOMEM;

	/*
	 * The sizes the controller advertises are the largest frame it sends
	 * and the largest it accepts, which is what the engines need; the core
	 * rounds them up to a page and derives the PRD table sizes from them.
	 */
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

static int thc_ipts_hid_parse(struct hid_device *hdev)
{
	struct thc_ipts *idev = hdev->driver_data;
	unsigned long timeout = msecs_to_jiffies(THC_IPTS_REQ_TIMEOUT_MS);
	u64 zero = 0;
	int ret;
	int try;

	guard(mutex)(&idev->req_lock);

	for (try = 0; try < THC_IPTS_REQ_TRIES; try++) {
		WRITE_ONCE(idev->have_desc, false);

		/* The controller ignores the eight byte argument. */
		ret = thc_ipts_send(idev, THC_IPTS_TX_GET_DESC, &zero,
				    sizeof(zero));
		if (ret)
			return ret;

		if (wait_event_timeout(idev->wq, READ_ONCE(idev->have_desc),
				       timeout) &&
		    idev->desc_len > 0)
			return hid_parse_report(hdev, idev->desc,
						idev->desc_len);
	}

	dev_err(idev->dev,
		"controller did not return a report descriptor in %d tries\n",
		try);

	return -ETIMEDOUT;
}

/*
 * A feature report is not pushed by the controller: it is asked for and comes
 * back as a frame of its own, so the request waits for the handler.
 */
static int thc_ipts_get_feature(struct thc_ipts *idev, unsigned char reportnum,
				u8 *buf, size_t len)
{
	int ret = -ETIMEDOUT;
	unsigned long timeout = msecs_to_jiffies(THC_IPTS_REQ_TIMEOUT_MS);
	unsigned int seq;
	int try;

	guard(mutex)(&idev->req_lock);

	/*
	 * The same report may be asked for twice in a row and the answer to
	 * the first request can still be in flight: the ID alone cannot tell
	 * the two apart, so every request carries a serial number.
	 */
	spin_lock_irq(&idev->feature_lock);
	WRITE_ONCE(idev->feature_done, false);
	idev->feature_id = reportnum;
	idev->feature_pending = true;
	seq = ++idev->feature_seq;
	spin_unlock_irq(&idev->feature_lock);

	for (try = 0; try < THC_IPTS_REQ_TRIES; try++) {
		ret = thc_ipts_send(idev, THC_IPTS_TX_GET_FEATURE, &reportnum,
				    1);
		if (ret)
			break;

		if (wait_event_timeout(idev->wq,
				       READ_ONCE(idev->feature_done) &&
				       READ_ONCE(idev->feature_ack) == seq,
				       timeout)) {
			ret = 0;
			break;
		}

		ret = -ETIMEDOUT;
	}

	/* Give up on the answer: a reply still in flight is dropped. */
	spin_lock_irq(&idev->feature_lock);
	idev->feature_pending = false;
	spin_unlock_irq(&idev->feature_lock);

	if (ret) {
		dev_err(idev->dev, "no feature report %u after %d tries\n",
			reportnum, try);
		return ret;
	}

	/* The payload is the report as user space writes it: ID first. */
	spin_lock_irq(&idev->feature_lock);
	len = min(len, idev->feature_len);
	if (len)
		memcpy(buf, idev->feature, len);
	spin_unlock_irq(&idev->feature_lock);

	if (!len)
		return -EPROTO;

	return len;
}

static int thc_ipts_hid_raw_request(struct hid_device *hdev,
				    unsigned char reportnum, __u8 *buf,
				    size_t len, unsigned char rtype,
				    int reqtype)
{
	struct thc_ipts *idev = hdev->driver_data;
	u32 code;
	int ret;

	if (!buf || !len)
		return -EINVAL;

	if (reqtype == HID_REQ_GET_REPORT && rtype == HID_FEATURE_REPORT)
		return thc_ipts_get_feature(idev, reportnum, buf, len);

	if (reqtype != HID_REQ_SET_REPORT ||
	    (rtype != HID_OUTPUT_REPORT && rtype != HID_FEATURE_REPORT))
		return -EOPNOTSUPP;

	code = rtype == HID_OUTPUT_REPORT ? THC_IPTS_TX_OUTPUT :
					    THC_IPTS_TX_SET_FEATURE;

	guard(mutex)(&idev->req_lock);

	ret = thc_ipts_send(idev, code, buf, len);
	if (ret)
		return ret;

	/* raw_request returns the byte count, which hidraw forwards. */
	return (int)len;
}

/*
 * The HID core calls all four of these unconditionally, and this transport
 * has nothing to do when a user opens or closes the report stream.
 */
static int thc_ipts_hid_start(struct hid_device *hdev)
{
	return 0;
}

static void thc_ipts_hid_stop(struct hid_device *hdev)
{
}

static int thc_ipts_hid_open(struct hid_device *hdev)
{
	return 0;
}

static void thc_ipts_hid_close(struct hid_device *hdev)
{
}

static const struct hid_ll_driver thc_ipts_ll_driver = {
	.start		= thc_ipts_hid_start,
	.stop		= thc_ipts_hid_stop,
	.open		= thc_ipts_hid_open,
	.close		= thc_ipts_hid_close,
	.parse		= thc_ipts_hid_parse,
	.raw_request	= thc_ipts_hid_raw_request,
};

static void thc_ipts_hid_remove(struct thc_ipts *idev)
{
	if (!READ_ONCE(idev->hid))
		return;

	hid_destroy_device(idev->hid);
	WRITE_ONCE(idev->hid, NULL);
}

static int thc_ipts_hid_add(struct thc_ipts *idev)
{
	struct hid_device *hdev;
	int ret;

	hdev = hid_allocate_device();
	if (IS_ERR(hdev))
		return PTR_ERR(hdev);

	hdev->ll_driver = &thc_ipts_ll_driver;
	hdev->bus = BUS_PCI;
	hdev->vendor = idev->vendor;
	hdev->product = idev->product;
	hdev->version = le32_to_cpu(idev->cfg.revision) & 0xffff;
	hdev->dev.parent = idev->dev;
	hdev->driver_data = idev;
	snprintf(hdev->name, sizeof(hdev->name), "intel-ipts %04X:%04X",
		 idev->vendor, idev->product);
	strscpy(hdev->phys, dev_name(idev->dev), sizeof(hdev->phys));

	ret = hid_add_device(hdev);
	if (ret) {
		hid_destroy_device(hdev);
		return ret;
	}

	WRITE_ONCE(idev->hid, hdev);

	return 0;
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

	return thc_ipts_hid_add(idev);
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
	 * Requests first: one inside thc_dma_write needs the interrupt that
	 * completes it, so it finishes before the line is masked. A new one
	 * sees ->stopping under the same lock and backs out.
	 */
	scoped_guard(mutex, &idev->req_lock) {
		WRITE_ONCE(idev->stopping, true);
		thc_interrupt_enable(idev->thc, false);
		synchronize_irq(idev->irq);
		cancel_work_sync(&idev->recover_work);

		/* A handler that read ->stopping early may have unmasked. */
		thc_interrupt_enable(idev->thc, false);

		/* Stop the controller before its buffers go away. */
		if (idev->running)
			thc_ipts_touch_set(idev, false);

		idev->running = false;
		regmap_clear_bits(idev->thc->thc_regmap,
				  THC_M_PRT_CONTROL_OFFSET,
				  THC_M_PRT_CONTROL_DEVRST);
		thc_ipts_quiesce(idev, true);

		thc_ipts_dma_stop(idev);
	}

	thc_ipts_hid_remove(idev);
}
