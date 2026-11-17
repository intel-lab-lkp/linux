// SPDX-License-Identifier: GPL-2.0
/*
 * Transport for THC ports in IPTS mode: plain SPI with a private framing.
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

/* One page per PRD entry; a larger frame cannot be received. */
#define THC_IPTS_RX_MAX			(PRD_ENTRIES_NUM * SZ_4K)

/* Time the controller needs after reset before it answers on the bus. */
#define THC_IPTS_BOOT_MS		100

/*
 * The core stops at the first error cause and reports the rest as a mask, so
 * reading until it finds nothing can take a pass per cause plus one that
 * confirms the status is drained.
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

/* Reading first keeps the core from warning when the state already matches. */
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

/* The core takes the slowest gear that is not above the request. */
static void thc_ipts_spi_from_cfg(struct thc_ipts *idev, u32 *hz, u32 *mode)
{
	u32 cfg = le32_to_cpu(idev->cfg.spi_cfg);
	u32 div = THC_IPTS_SPI_CLKDIV(cfg);

	if (!div) {
		dev_warn_once(idev->dev, "controller asks for divisor 0\n");
		*hz = THC_IPTS_SPI_MIN_HZ;
	} else {
		u32 step = THC_IPTS_SPI_BASE_HZ / div;

		if (cfg & THC_IPTS_SPI_CLKDIV8)
			step /= THC_IPTS_SPI_CLKDIV8_DIV;

		/* Gears compare rounded to 100 Hz: round the same way, or
		 * divisor 3 falls below the 41 MHz gear.
		 */
		*hz = DIV_ROUND_CLOSEST(step, 100) * 100;
	}

	/*
	 * THC_IPTS_SPI_MIN_HZ is the slowest gear the core has, so a lower
	 * request would be refused: run at the floor and keep the port.
	 */
	if (*hz < THC_IPTS_SPI_MIN_HZ) {
		dev_warn_once(idev->dev,
			      "controller asks for %u Hz, running at %u Hz\n",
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

/* Frames are built in @idev->tx_frame, so callers hold @req_lock. */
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
	/* No engine to write into: waiting for a reset would not help. */
	if (!READ_ONCE(idev->dma_ready))
		return -ENODEV;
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
	/* The bytes and the length have to land before the flag is seen. */
	smp_store_release(&idev->have_desc, true);
	wake_up(&idev->wq);
}

static void thc_ipts_feature(struct thc_ipts *idev, const u8 *data,
			     size_t len)
{
	if (!len)
		return;

	/* Only a frame that arrives while a request is waiting is taken. */
	mutex_lock(&idev->feature_lock);
	if (!idev->feature_pending ||
	    (idev->feature_id && data[0] != idev->feature_id)) {
		mutex_unlock(&idev->feature_lock);
		return;
	}

	len = min(len, idev->max_rx);
	memcpy(idev->feature, data, len);
	idev->feature_len = len;
	idev->feature_pending = false;
	WRITE_ONCE(idev->feature_done, true);
	mutex_unlock(&idev->feature_lock);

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

static int thc_ipts_resize(struct thc_ipts *idev, u8 **buf, size_t *have,
			   size_t want)
{
	u8 *p;

	if (*have >= want)
		return 0;

	p = devm_krealloc(idev->dev, *buf, want, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	*buf = p;
	*have = want;

	return 0;
}

static int thc_ipts_dma_start(struct thc_ipts *idev)
{
	int ret;

	/*
	 * The receive ring has one page per PRD entry and the core refuses a
	 * frame that needs more: bound it here, or the port fails with a bare
	 * allocation error from sgl_alloc().
	 */
	if (idev->max_rx > THC_IPTS_RX_MAX) {
		dev_err(idev->dev, "receive buffer of %zu bytes is too large\n",
			idev->max_rx);
		return -ENODEV;
	}

	/*
	 * A resume can report larger limits than the probe did, and the
	 * engines would then write past the end. Follow them on every start;
	 * the receive buffer is rounded up because the core rounds to a page.
	 */
	ret = thc_ipts_resize(idev, &idev->rx_frame, &idev->buf_rx,
			      round_up(idev->max_rx, SZ_4K));
	if (!ret)
		ret = thc_ipts_resize(idev, &idev->tx_frame, &idev->buf_tx,
				      round_up(idev->max_tx, 4));
	if (!ret)
		ret = thc_ipts_resize(idev, &idev->desc, &idev->buf_desc,
				      idev->max_rx);
	if (!ret)
		ret = thc_ipts_resize(idev, &idev->feature, &idev->buf_feat,
				      idev->max_rx);
	if (ret)
		return ret;

	/* Only RXDMA2 (in) and TXDMA (out) are used; the other two stay 0. */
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

	/* Level triggered and shared: mask first, or it stays asserted. */
	thc_interrupt_enable(idev->thc, false);

	/* Nothing of ours is pending: the cause belongs to a sharer. */
	if (!READ_ONCE(idev->dma_ready))
		return IRQ_NONE;

	/*
	 * A reset or a teardown in flight still gets the thread: the status it
	 * drains is where a pending transmit completion is delivered, and a
	 * write waiting for that one holds the bus lock the reset needs.
	 */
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

		if (!len)
			break;

		thc_ipts_handle_frame(idev, len);
		if (finished)
			break;
	}

	return 0;
}

/* Publish the reset before masking: a sender that misses the flag starts a
 * write whose completion the mask then takes away.
 */
static void thc_ipts_request_recover(struct thc_ipts *idev)
{
	if (READ_ONCE(idev->recovering))
		return;

	WRITE_ONCE(idev->recovering, true);
	thc_interrupt_enable(idev->thc, false);
	schedule_work(&idev->recover_work);
}

/*
 * From a work item: the reset waits for the bus lock a pending write holds
 * until the threaded handler delivers its completion.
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

	/* The reset drops whatever the engines had queued. */
	WRITE_ONCE(idev->recover_seq, READ_ONCE(idev->recover_seq) + 1);
	WRITE_ONCE(idev->recovering, false);

	/* A request waiting out the reset is looking at that flag. */
	wake_up(&idev->wq);

	if (!READ_ONCE(idev->stopping))
		thc_interrupt_enable(idev->thc, true);
}

irqreturn_t thc_ipts_thread(int irq, void *data)
{
	struct thc_ipts *idev = data;
	irqreturn_t ret = IRQ_NONE;
	bool need_recover = false;
	int pass;

	/* A sharer can queue a second run of this thread with no hardirq of
	 * ours in between: mask again, the write is idempotent. The port then
	 * stays masked, so a cause that arrives meanwhile leaves only its
	 * status bit.
	 */
	thc_interrupt_enable(idev->thc, false);

	for (pass = 0; pass < THC_IPTS_IRQ_PASSES; pass++) {
		int mask = thc_interrupt_handler(idev->thc);

		if (mask == BIT(THC_UNKNOWN_INT))
			break;

		ret = IRQ_HANDLED;
		if (mask & (BIT(THC_FATAL_ERR_INT) | BIT(THC_TXN_ERR_INT))) {
			dev_err(idev->dev,
				"transfer error, resetting the engine\n");
			/* The teardown has its own reset to wait for. */
			if (!READ_ONCE(idev->stopping))
				need_recover = true;
			/* The core stops at the first cause: a Tx completion
			 * behind the error would time out under the bus lock.
			 */
			continue;
		}

		/* A reset is in flight or the port is going away: the ring is
		 * not ours to read, only its status was.
		 */
		if (need_recover || READ_ONCE(idev->recovering) ||
		    READ_ONCE(idev->stopping))
			continue;

		if (mask & BIT(THC_RXDMA2_INT) && thc_ipts_read_frames(idev))
			need_recover = true;
	}

	/* The work item resets the engine and unmasks again; a frame read
	 * meanwhile would corrupt the ring.
	 */
	if (need_recover) {
		thc_ipts_request_recover(idev);
		return IRQ_HANDLED;
	}

	if (!READ_ONCE(idev->stopping) && !READ_ONCE(idev->recovering))
		thc_interrupt_enable(idev->thc, true);

	return ret;
}

static int thc_ipts_hid_parse(struct hid_device *hdev)
{
	struct thc_ipts *idev = hdev->driver_data;
	unsigned long timeout = msecs_to_jiffies(THC_IPTS_REQ_TIMEOUT_MS);
	u64 zero = 0;
	unsigned int resets = 0;
	int ret;
	int try = 0;

	guard(mutex)(&idev->req_lock);

	/* A descriptor from a previous start is not this one's. */
	WRITE_ONCE(idev->have_desc, false);

	while (try < THC_IPTS_REQ_TRIES) {
		/* An answer that landed after a wait expired is taken here. */
		if (smp_load_acquire(&idev->have_desc))
			break;

		/* The controller ignores the eight byte argument. */
		ret = thc_ipts_send(idev, THC_IPTS_TX_GET_DESC, &zero,
				    sizeof(zero));
		if (ret == -EAGAIN) {
			/* A reset in flight is what the send tripped on: wait
			 * it out, that is not a request of ours.
			 */
			if (++resets > THC_IPTS_REQ_TRIES ||
			    !wait_event_timeout(idev->wq,
						!READ_ONCE(idev->recovering),
						timeout))
				break;
			continue;
		}
		if (ret)
			return ret;

		try++;
		wait_event_timeout(idev->wq, READ_ONCE(idev->have_desc),
				   timeout);
	}

	/* Pairs with the release in thc_ipts_descriptor(). */
	if (smp_load_acquire(&idev->have_desc) && idev->desc_len > 0)
		return hid_parse_report(hdev, idev->desc, idev->desc_len);

	dev_err(idev->dev,
		"controller did not return a report descriptor in %d tries\n",
		try);

	return -ETIMEDOUT;
}

/* A feature report comes back as a frame of its own: the request waits. */
static int thc_ipts_get_feature(struct thc_ipts *idev, unsigned char reportnum,
				u8 *buf, size_t len)
{
	unsigned long timeout = msecs_to_jiffies(THC_IPTS_REQ_TIMEOUT_MS);
	unsigned int seq;
	int ret;

	guard(mutex)(&idev->req_lock);

	/* The frame carries only the report ID, so a late answer cannot be
	 * told from the next one's: after a timeout the channel stays shut.
	 */
	if (READ_ONCE(idev->feature_off))
		return -EIO;

	mutex_lock(&idev->feature_lock);
	WRITE_ONCE(idev->feature_done, false);
	idev->feature_id = reportnum;
	idev->feature_pending = true;
	mutex_unlock(&idev->feature_lock);

	seq = READ_ONCE(idev->recover_seq);

	/* A frame that never reached the wire says nothing about the
	 * controller, so it is reported and the channel stays open.
	 */
	ret = thc_ipts_send(idev, THC_IPTS_TX_GET_FEATURE, &reportnum, 1);
	if (ret) {
		mutex_lock(&idev->feature_lock);
		idev->feature_pending = false;
		mutex_unlock(&idev->feature_lock);

		return ret;
	}

	wait_event_timeout(idev->wq, READ_ONCE(idev->feature_done), timeout);

	mutex_lock(&idev->feature_lock);
	/* An answer that landed while the wait was expiring counts too. */
	if (!idev->feature_done) {
		/* A reset discards what the engines had queued, so an answer
		 * that was on its way is gone and cannot be waited for.
		 */
		if (READ_ONCE(idev->recover_seq) != seq ||
		    READ_ONCE(idev->recovering))
			ret = -EIO;
		else
			ret = -ETIMEDOUT;
	}
	idev->feature_pending = false;
	mutex_unlock(&idev->feature_lock);

	if (ret) {
		if (ret == -ETIMEDOUT)
			dev_err(idev->dev, "no feature report %u\n", reportnum);

		/* The frame may be on the wire and its answer cannot be told
		 * from the next request's one: shut the channel until the port
		 * restarts.
		 */
		WRITE_ONCE(idev->feature_off, true);

		return ret;
	}

	/* The payload is the report as user space writes it: ID first. */
	mutex_lock(&idev->feature_lock);
	len = min(len, idev->feature_len);
	if (len)
		memcpy(buf, idev->feature, len);
	mutex_unlock(&idev->feature_lock);

	return len ?: -EPROTO;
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

/* The HID core calls these unconditionally; nothing to do in this mode. */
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
	WRITE_ONCE(idev->feature_off, false);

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

	/*
	 * Firmware may leave the receive engines armed with the PRD base of
	 * whatever it had mapped. Stop them before the controller starts
	 * pushing frames again, or those frames land in stale pages.
	 */
	thc_dma_unconfigure(idev->thc);

	ret = thc_ipts_spi_set(idev, THC_IPTS_BOOT_SPI_HZ, THC_SINGLE_IO);
	if (ret)
		return ret;

	/* The first configuration read is unreliable without edge detect. */
	thc_int_trigger_type_select(idev->thc, true);

	/*
	 * Release the controller from reset; it answers only after this.
	 * Forced: the bit may read as set and the write is still the command.
	 */
	ret = regmap_write_bits(idev->thc->thc_regmap, THC_M_PRT_CONTROL_OFFSET,
				THC_M_PRT_CONTROL_DEVRST,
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
	/* TX_BUF_SIZE() never goes below 64, so only the rx half can fail. */
	if (idev->max_rx <= THC_IPTS_RX_HDR_SIZE) {
		dev_err(idev->dev, "receive buffer of %zu bytes is too small\n",
			idev->max_rx);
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

	/* Sets the type field to invalid; RXDMA2 start writes the real one. */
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
	/* Refuse new requests first, then wait for one that is already inside
	 * thc_dma_write(): it needs the interrupt the mask below takes away.
	 * The lock is not held across synchronize_irq(), because the threaded
	 * handler can issue a request of its own from a HID callback.
	 */
	WRITE_ONCE(idev->stopping, true);
	mutex_lock(&idev->req_lock);
	mutex_unlock(&idev->req_lock);

	thc_interrupt_enable(idev->thc, false);
	synchronize_irq(idev->irq);
	cancel_work_sync(&idev->recover_work);

	/* A handler that read ->stopping early may have unmasked. */
	thc_interrupt_enable(idev->thc, false);

	/* Stop the controller before its buffers go away. */
	if (idev->running)
		thc_ipts_touch_set(idev, false);

	idev->running = false;
	/* Forced: the bit may read as clear and still need the command. */
	regmap_write_bits(idev->thc->thc_regmap, THC_M_PRT_CONTROL_OFFSET,
			  THC_M_PRT_CONTROL_DEVRST, 0);

	/* The buffers are not devm-managed, so releasing them is the only way
	 * back: do it even when the engine did not acknowledge the stop, and
	 * let thc_dma_unconfigure() clear the start bits on its way out.
	 */
	if (thc_ipts_quiesce(idev, true))
		dev_warn(idev->dev, "engine did not stop, releasing anyway\n");
	thc_ipts_dma_stop(idev);

	thc_ipts_hid_remove(idev);
}
