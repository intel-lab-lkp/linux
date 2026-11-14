// SPDX-License-Identifier: GPL-2.0
/*
 * Transport for THC ports in IPTS mode: the controller is driven over plain
 * SPI and carries its HID reports in a private framing.
 */

#include <linux/delay.h>
#include <linux/math.h>
#include <linux/regmap.h>
#include <linux/string.h>

#include "intel-thc-hw.h"
#include "ipts.h"

/* Bulk transfers have no address phase, so the SPI opcode is zero. */
#define THC_IPTS_SPI_OPCODE		0

/* Slowest clock the core can program, used until the controller is read. */
#define THC_IPTS_BOOT_SPI_HZ		THC_IPTS_SPI_MIN_HZ

/* Time the controller needs after reset before it answers on the bus. */
#define THC_IPTS_BOOT_MS		100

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

/**
 * thc_ipts_port_start - bring one port up
 * @idev: port to start
 */
int thc_ipts_port_start(struct thc_ipts *idev)
{
	u32 ctrl, hz, mode;
	int ret;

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

	if (idev->running)
		thc_ipts_touch_set(idev, false);

	idev->running = false;
	regmap_clear_bits(idev->thc->thc_regmap,
			  THC_M_PRT_CONTROL_OFFSET,
			  THC_M_PRT_CONTROL_DEVRST);
	thc_ipts_quiesce(idev, true);
}
