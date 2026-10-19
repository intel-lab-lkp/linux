// SPDX-License-Identifier: GPL-2.0
/*
 * TI ADS1299 4/6/8-channel, 24-bit biopotential ADC
 *
 * Copyright (C) 2023 - 2024 Topic Embedded Products
 * Copyright (C) 2026 Stephan Costa Barros <stephanbrrs8@gmail.com>
 *
 * Based on ti-ads1298.c by Mike Looijmans <mike.looijmans@topic.nl>.
 *
 * Datasheet: https://www.ti.com/lit/ds/symlink/ads1299.pdf
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/units.h>

#include <linux/iio/buffer.h>
#include <linux/iio/iio.h>
#include <linux/iio/kfifo_buf.h>

#include <linux/unaligned.h>

/* Commands */
#define ADS1299_CMD_RESET			0x06
#define ADS1299_CMD_START			0x08
#define ADS1299_CMD_STOP			0x0a
#define ADS1299_CMD_SDATAC			0x11
#define ADS1299_CMD_RDATA			0x12
#define ADS1299_CMD_RREG			0x20
#define ADS1299_CMD_WREG			0x40

/* REV_ID[7:5] | 1 | DEV_ID[3:2] | NU_CH[1:0]; REV_ID may change */
#define ADS1299_REG_ID				0x00
#define ADS1299_MASK_ID_FAMILY			GENMASK(4, 2)
#define ADS1299_MASK_ID_CHANNELS		GENMASK(1, 0)
#define ADS1299_ID_FAMILY_ADS1299		0x7

/* Data rate = f_CLK / 2^(7 + DR); DR = 7 is reserved */
#define ADS1299_REG_CONFIG1			0x01
#define ADS1299_MASK_CONFIG1_DR			GENMASK(2, 0)
#define ADS1299_SHIFT_DR			7
#define ADS1299_NUM_DR				7

/* PWR_REFBUF is the datasheet's PD_REFBUF: 1 powers the buffer up */
#define ADS1299_REG_CONFIG3			0x03
#define ADS1299_MASK_CONFIG3_PWR_REFBUF		BIT(7)
#define ADS1299_MASK_CONFIG3_RESERVED		GENMASK(6, 5)
#define ADS1299_CONFIG3_RESERVED_VALUE					\
	FIELD_PREP(ADS1299_MASK_CONFIG3_RESERVED, 0x3)

#define ADS1299_REG_CHnSET(n)			(0x05 + (n))
#define ADS1299_MASK_CH_PD			BIT(7)
#define ADS1299_MASK_CH_PGA			GENMASK(6, 4)
#define ADS1299_MASK_CH_MUX			GENMASK(2, 0)
#define ADS1299_MUX_NORMAL			0

#define ADS1299_REG_LOFF_STATP			0x12
#define ADS1299_REG_LOFF_STATN			0x13
#define ADS1299_REG_GPIO			0x14

#define ADS1299_REG_CONFIG4			0x17
#define ADS1299_MASK_CONFIG4_SINGLE_SHOT	BIT(3)

#define ADS1299_MAX_CHANNELS			8
#define ADS1299_BITS_PER_SAMPLE			24
#define ADS1299_CLK_RATE_HZ			2048000
#define ADS1299_CLOCKS_TO_USECS(x)					\
	(DIV_ROUND_UP((x) * MICROHZ_PER_HZ, ADS1299_CLK_RATE_HZ))

/* Power-up and reference start-up time */
#define ADS1299_START_UP_MS			150

#define ADS1299_INTERNAL_VREF_UV		4500000

/* A command takes 4 t_CLK to decode, so register access runs at f_CLK */
#define ADS1299_SPI_BUS_SPEED_SLOW		ADS1299_CLK_RATE_HZ
#define ADS1299_SPI_CMD_BUFFER_SIZE		3

/* Command byte, 24-bit status word and n 24-bit samples */
#define ADS1299_SPI_RDATA_BUFFER_SIZE(n)	(((n) + 1) * 3 + 1)
#define ADS1299_SPI_RDATA_BUFFER_SIZE_MAX				\
	ADS1299_SPI_RDATA_BUFFER_SIZE(ADS1299_MAX_CHANNELS)

/* Three bytes per sample in RX buffer, starting at offset 4 */
#define ADS1299_OFFSET_IN_RX_BUFFER(index)	(3 * (index) + 4)

/* PGA field to gain; 111 is reserved */
static const int ads1299_pga_gain[] = { 1, 2, 4, 6, 8, 12, 24 };

struct ads1299_chip_info {
	const char *name;
	unsigned int num_channels;
};

/* The NU_CH field of the ID register; 3 is reserved */
enum ads1299_nu_ch {
	ADS1299_NU_CH_4,
	ADS1299_NU_CH_6,
	ADS1299_NU_CH_8,
};

static const struct ads1299_chip_info ads1299_chip_info_tbl[] = {
	[ADS1299_NU_CH_4] = { .name = "ads1299-4", .num_channels = 4 },
	[ADS1299_NU_CH_6] = { .name = "ads1299-6", .num_channels = 6 },
	[ADS1299_NU_CH_8] = { .name = "ads1299", .num_channels = 8 },
};

struct ads1299_private {
	struct spi_device *spi;
	struct regmap *regmap;
	struct completion completion;
	struct spi_transfer rdata_xfer;
	struct spi_message rdata_msg;
	spinlock_t irq_busy_lock; /* Handshake between SPI and DRDY irqs */
	/*
	 * 0 = idle, 1 = transfer in progress, 2 = a sample became due during
	 * it; any more were lost.
	 */
	unsigned int rdata_xfer_busy;
	unsigned int num_adc_channels;
	int samp_freq_avail[ADS1299_NUM_DR];
	int scale_avail[ARRAY_SIZE(ads1299_pga_gain)][2];

	struct {
		u32 chan[ADS1299_MAX_CHANNELS];
		aligned_s64 timestamp;
	} scan;

	/* For synchronous SPI exchanges (read/write registers) */
	u8 cmd_buffer[ADS1299_SPI_CMD_BUFFER_SIZE] __aligned(IIO_DMA_MINALIGN);

	u8 rx_buffer[ADS1299_SPI_RDATA_BUFFER_SIZE_MAX];
	/* Contains the RDATA command and zeroes to clock out */
	u8 tx_buffer[ADS1299_SPI_RDATA_BUFFER_SIZE_MAX];
};

#define ADS1299_CHAN(index)						\
{									\
	.type = IIO_VOLTAGE,						\
	.indexed = 1,							\
	.channel = index,						\
	.address = ADS1299_OFFSET_IN_RX_BUFFER(index),			\
	.info_mask_separate =						\
		BIT(IIO_CHAN_INFO_RAW) |				\
		BIT(IIO_CHAN_INFO_SCALE),				\
	.info_mask_shared_by_type_available =				\
		BIT(IIO_CHAN_INFO_SCALE),				\
	.info_mask_shared_by_all =					\
		BIT(IIO_CHAN_INFO_SAMP_FREQ),				\
	.info_mask_shared_by_all_available =				\
		BIT(IIO_CHAN_INFO_SAMP_FREQ),				\
	.scan_index = index,						\
	.scan_type = {							\
		.sign = 's',						\
		.realbits = ADS1299_BITS_PER_SAMPLE,			\
		.storagebits = 32,					\
		.endianness = IIO_CPU,					\
	},								\
}

static const struct iio_chan_spec ads1299_channels[ADS1299_MAX_CHANNELS] = {
	ADS1299_CHAN(0),
	ADS1299_CHAN(1),
	ADS1299_CHAN(2),
	ADS1299_CHAN(3),
	ADS1299_CHAN(4),
	ADS1299_CHAN(5),
	ADS1299_CHAN(6),
	ADS1299_CHAN(7),
};

static int ads1299_write_cmd(struct ads1299_private *priv, u8 command)
{
	struct spi_transfer xfer = {
		.tx_buf = priv->cmd_buffer,
		.rx_buf = priv->cmd_buffer,
		.len = 1,
		.speed_hz = ADS1299_SPI_BUS_SPEED_SLOW,
		.delay = {
			.value = 2,
			.unit = SPI_DELAY_UNIT_USECS,
		},
	};

	priv->cmd_buffer[0] = command;

	return spi_sync_transfer(priv->spi, &xfer, 1);
}

static int ads1299_read_one(struct ads1299_private *priv, int chan_index)
{
	int ret;

	/* Enable the channel */
	ret = regmap_update_bits(priv->regmap, ADS1299_REG_CHnSET(chan_index),
				 ADS1299_MASK_CH_PD, 0);
	if (ret)
		return ret;

	/* Enable single-shot mode, so we don't need to send a STOP */
	ret = regmap_update_bits(priv->regmap, ADS1299_REG_CONFIG4,
				 ADS1299_MASK_CONFIG4_SINGLE_SHOT,
				 ADS1299_MASK_CONFIG4_SINGLE_SHOT);
	if (ret)
		return ret;

	reinit_completion(&priv->completion);

	ret = ads1299_write_cmd(priv, ADS1299_CMD_START);
	if (ret < 0) {
		dev_err(&priv->spi->dev, "CMD_START error: %d\n", ret);
		return ret;
	}

	/* A conversion takes 4 ms at the lowest rate, plus bus latency */
	ret = wait_for_completion_timeout(&priv->completion, msecs_to_jiffies(100));
	if (!ret)
		return -ETIMEDOUT;

	return 0;
}

static int ads1299_get_samp_freq(struct ads1299_private *priv, int *val)
{
	unsigned int cfg;
	unsigned int dr;
	int ret;

	ret = regmap_read(priv->regmap, ADS1299_REG_CONFIG1, &cfg);
	if (ret)
		return ret;

	dr = FIELD_GET(ADS1299_MASK_CONFIG1_DR, cfg);
	if (dr >= ADS1299_NUM_DR)
		return -EINVAL;

	*val = priv->samp_freq_avail[dr];

	return IIO_VAL_INT;
}

static int ads1299_set_samp_freq(struct ads1299_private *priv, int val)
{
	unsigned int dr;

	/* Exact rates only: the part has nothing in between */
	for (dr = 0; dr < ADS1299_NUM_DR; dr++) {
		if (priv->samp_freq_avail[dr] == val)
			return regmap_update_bits(priv->regmap,
						  ADS1299_REG_CONFIG1,
						  ADS1299_MASK_CONFIG1_DR,
						  FIELD_PREP(ADS1299_MASK_CONFIG1_DR,
							     dr));
	}

	return -EINVAL;
}

static int ads1299_get_scale(struct ads1299_private *priv,
			     unsigned int channel, int *val, int *val2)
{
	unsigned int regval;
	unsigned int pga;
	int ret;

	ret = regmap_read(priv->regmap, ADS1299_REG_CHnSET(channel), &regval);
	if (ret)
		return ret;

	pga = FIELD_GET(ADS1299_MASK_CH_PGA, regval);
	if (pga >= ARRAY_SIZE(ads1299_pga_gain))
		return -EINVAL;

	*val = priv->scale_avail[pga][0];
	*val2 = priv->scale_avail[pga][1];

	return IIO_VAL_INT_PLUS_NANO;
}

static int ads1299_set_scale(struct ads1299_private *priv,
			     unsigned int channel, int val, int val2)
{
	unsigned int pga;

	for (pga = 0; pga < ARRAY_SIZE(ads1299_pga_gain); pga++) {
		if (priv->scale_avail[pga][0] == val &&
		    priv->scale_avail[pga][1] == val2)
			return regmap_update_bits(priv->regmap,
						  ADS1299_REG_CHnSET(channel),
						  ADS1299_MASK_CH_PGA,
						  FIELD_PREP(ADS1299_MASK_CH_PGA,
							     pga));
	}

	return -EINVAL;
}

static int ads1299_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct ads1299_private *priv = iio_priv(indio_dev);
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (!iio_device_claim_direct(indio_dev))
			return -EBUSY;

		ret = ads1299_read_one(priv, chan->scan_index);
		if (!ret)
			*val = sign_extend32(get_unaligned_be24(priv->rx_buffer +
								chan->address),
					     ADS1299_BITS_PER_SAMPLE - 1);

		iio_device_release_direct(indio_dev);

		return ret ? ret : IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		return ads1299_get_scale(priv, chan->channel, val, val2);
	case IIO_CHAN_INFO_SAMP_FREQ:
		return ads1299_get_samp_freq(priv, val);
	default:
		return -EINVAL;
	}
}

static int ads1299_read_avail(struct iio_dev *indio_dev,
			      struct iio_chan_spec const *chan,
			      const int **vals, int *type, int *length,
			      long mask)
{
	struct ads1299_private *priv = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_SAMP_FREQ:
		*vals = priv->samp_freq_avail;
		*length = ARRAY_SIZE(priv->samp_freq_avail);
		*type = IIO_VAL_INT;
		return IIO_AVAIL_LIST;
	case IIO_CHAN_INFO_SCALE:
		*vals = (const int *)priv->scale_avail;
		*length = ARRAY_SIZE(priv->scale_avail) * 2;
		*type = IIO_VAL_INT_PLUS_NANO;
		return IIO_AVAIL_LIST;
	default:
		return -EINVAL;
	}
}

static int ads1299_write_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan, int val,
			     int val2, long mask)
{
	struct ads1299_private *priv = iio_priv(indio_dev);
	int ret;

	if (!iio_device_claim_direct(indio_dev))
		return -EBUSY;

	switch (mask) {
	case IIO_CHAN_INFO_SAMP_FREQ:
		ret = ads1299_set_samp_freq(priv, val);
		break;
	case IIO_CHAN_INFO_SCALE:
		ret = ads1299_set_scale(priv, chan->channel, val, val2);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	iio_device_release_direct(indio_dev);

	return ret;
}

static int ads1299_write_raw_get_fmt(struct iio_dev *indio_dev,
				     struct iio_chan_spec const *chan,
				     long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_SAMP_FREQ:
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		return IIO_VAL_INT_PLUS_NANO;
	default:
		return -EINVAL;
	}
}

static int ads1299_reg_write(void *context, unsigned int reg, unsigned int val)
{
	struct ads1299_private *priv = context;
	struct spi_transfer reg_write_xfer = {
		.tx_buf = priv->cmd_buffer,
		.rx_buf = priv->cmd_buffer,
		.len = 3,
		.speed_hz = ADS1299_SPI_BUS_SPEED_SLOW,
		.delay = {
			.value = 2,
			.unit = SPI_DELAY_UNIT_USECS,
		},
	};

	priv->cmd_buffer[0] = ADS1299_CMD_WREG | reg;
	priv->cmd_buffer[1] = 0; /* Number of registers to be written - 1 */
	priv->cmd_buffer[2] = val;

	return spi_sync_transfer(priv->spi, &reg_write_xfer, 1);
}

static int ads1299_reg_read(void *context, unsigned int reg, unsigned int *val)
{
	struct ads1299_private *priv = context;
	struct spi_transfer reg_read_xfer = {
		.tx_buf = priv->cmd_buffer,
		.rx_buf = priv->cmd_buffer,
		.len = 3,
		.speed_hz = ADS1299_SPI_BUS_SPEED_SLOW,
		.delay = {
			.value = 2,
			.unit = SPI_DELAY_UNIT_USECS,
		},
	};
	int ret;

	priv->cmd_buffer[0] = ADS1299_CMD_RREG | reg;
	priv->cmd_buffer[1] = 0; /* Number of registers to be read - 1 */
	priv->cmd_buffer[2] = 0;

	ret = spi_sync_transfer(priv->spi, &reg_read_xfer, 1);
	if (ret)
		return ret;

	*val = priv->cmd_buffer[2];

	return 0;
}

static int ads1299_reg_access(struct iio_dev *indio_dev, unsigned int reg,
			      unsigned int writeval, unsigned int *readval)
{
	struct ads1299_private *priv = iio_priv(indio_dev);

	if (readval)
		return regmap_read(priv->regmap, reg, readval);

	return regmap_write(priv->regmap, reg, writeval);
}

static void ads1299_rdata_unmark_busy(struct ads1299_private *priv)
{
	guard(spinlock_irqsave)(&priv->irq_busy_lock);
	priv->rdata_xfer_busy = 0;
}

static int ads1299_update_scan_mode(struct iio_dev *indio_dev,
				    const unsigned long *scan_mask)
{
	struct ads1299_private *priv = iio_priv(indio_dev);
	unsigned int val;
	unsigned int i;
	int ret;

	/* Make the interrupt routines start with a clean slate */
	ads1299_rdata_unmark_busy(priv);

	/* Power down the channels that are not captured */
	for (i = 0; i < priv->num_adc_channels; i++) {
		val = test_bit(i, scan_mask) ? 0 : ADS1299_MASK_CH_PD;
		ret = regmap_update_bits(priv->regmap, ADS1299_REG_CHnSET(i),
					 ADS1299_MASK_CH_PD, val);
		if (ret)
			return ret;
	}

	return 0;
}

static const struct iio_info ads1299_info = {
	.read_raw = &ads1299_read_raw,
	.read_avail = &ads1299_read_avail,
	.write_raw = &ads1299_write_raw,
	.write_raw_get_fmt = &ads1299_write_raw_get_fmt,
	.update_scan_mode = &ads1299_update_scan_mode,
	.debugfs_reg_access = &ads1299_reg_access,
};

static void ads1299_rdata_release_busy_or_restart(struct ads1299_private *priv)
{
	guard(spinlock_irqsave)(&priv->irq_busy_lock);

	if (priv->rdata_xfer_busy > 1) {
		/* A sample became due during the transfer: fetch it now */
		spi_async(priv->spi, &priv->rdata_msg);
		priv->rdata_xfer_busy = 1;
	} else {
		priv->rdata_xfer_busy = 0;
	}
}

/* Called from SPI completion interrupt handler */
static void ads1299_rdata_complete(void *context)
{
	struct iio_dev *indio_dev = context;
	struct ads1299_private *priv = iio_priv(indio_dev);
	u32 *bounce = priv->scan.chan;
	int scan_index;

	if (!iio_buffer_enabled(indio_dev)) {
		/*
		 * For a single transfer we are kept in direct mode until
		 * completion, avoiding a race with buffered IO.
		 */
		ads1299_rdata_unmark_busy(priv);
		complete(&priv->completion);
		return;
	}

	iio_for_each_active_channel(indio_dev, scan_index) {
		const struct iio_chan_spec *scan_chan =
					&indio_dev->channels[scan_index];

		if (scan_chan->type == IIO_TIMESTAMP)
			continue;

		*bounce++ = get_unaligned_be24(priv->rx_buffer +
					       scan_chan->address);
	}

	/* rx_buffer can be overwritten from this point on */
	ads1299_rdata_release_busy_or_restart(priv);

	iio_push_to_buffers_with_ts(indio_dev, &priv->scan, sizeof(priv->scan),
				    iio_get_time_ns(indio_dev));
}

static irqreturn_t ads1299_interrupt(int irq, void *dev_id)
{
	struct iio_dev *indio_dev = dev_id;
	struct ads1299_private *priv = iio_priv(indio_dev);
	unsigned int wasbusy;

	guard(spinlock_irqsave)(&priv->irq_busy_lock);

	wasbusy = priv->rdata_xfer_busy++;
	/* When no SPI transfer is in transit, start one now */
	if (!wasbusy)
		spi_async(priv->spi, &priv->rdata_msg);

	return IRQ_HANDLED;
}

static int ads1299_buffer_postenable(struct iio_dev *indio_dev)
{
	struct ads1299_private *priv = iio_priv(indio_dev);
	int ret;

	/* Disable single-shot mode */
	ret = regmap_update_bits(priv->regmap, ADS1299_REG_CONFIG4,
				 ADS1299_MASK_CONFIG4_SINGLE_SHOT, 0);
	if (ret)
		return ret;

	return ads1299_write_cmd(priv, ADS1299_CMD_START);
}

static int ads1299_buffer_predisable(struct iio_dev *indio_dev)
{
	struct ads1299_private *priv = iio_priv(indio_dev);

	return ads1299_write_cmd(priv, ADS1299_CMD_STOP);
}

static const struct iio_buffer_setup_ops ads1299_setup_ops = {
	.postenable = &ads1299_buffer_postenable,
	.predisable = &ads1299_buffer_predisable,
};

/* CONFIG3 holds the read-only BIAS_STAT; GPIO reads the pins */
static const struct regmap_range ads1299_regmap_volatile_range[] = {
	regmap_reg_range(ADS1299_REG_CONFIG3, ADS1299_REG_CONFIG3),
	regmap_reg_range(ADS1299_REG_LOFF_STATP, ADS1299_REG_LOFF_STATN),
	regmap_reg_range(ADS1299_REG_GPIO, ADS1299_REG_GPIO),
};

static const struct regmap_access_table ads1299_regmap_volatile = {
	.yes_ranges = ads1299_regmap_volatile_range,
	.n_yes_ranges = ARRAY_SIZE(ads1299_regmap_volatile_range),
};

static const struct regmap_range ads1299_regmap_read_only_range[] = {
	regmap_reg_range(ADS1299_REG_ID, ADS1299_REG_ID),
	regmap_reg_range(ADS1299_REG_LOFF_STATP, ADS1299_REG_LOFF_STATN),
};

static const struct regmap_access_table ads1299_regmap_writeable = {
	.no_ranges = ads1299_regmap_read_only_range,
	.n_no_ranges = ARRAY_SIZE(ads1299_regmap_read_only_range),
};

static const struct regmap_config ads1299_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.reg_read = ads1299_reg_read,
	.reg_write = ads1299_reg_write,
	.max_register = ADS1299_REG_CONFIG4,
	.wr_table = &ads1299_regmap_writeable,
	.volatile_table = &ads1299_regmap_volatile,
	.cache_type = REGCACHE_MAPLE,
};

static int ads1299_init(struct iio_dev *indio_dev, bool internal_vref)
{
	struct ads1299_private *priv = iio_priv(indio_dev);
	const struct ads1299_chip_info *expected, *info;
	struct device *dev = &priv->spi->dev;
	unsigned int nu_ch;
	unsigned int val;
	unsigned int i;
	int ret;

	/* The device starts in RDATAC mode, in which it ignores RREG/WREG */
	ret = ads1299_write_cmd(priv, ADS1299_CMD_SDATAC);
	if (ret)
		return ret;

	ret = regmap_read(priv->regmap, ADS1299_REG_ID, &val);
	if (ret)
		return ret;

	if (FIELD_GET(ADS1299_MASK_ID_FAMILY, val) != ADS1299_ID_FAMILY_ADS1299)
		return dev_err_probe(dev, -ENODEV, "Unknown ID: 0x%x\n", val);

	nu_ch = FIELD_GET(ADS1299_MASK_ID_CHANNELS, val);
	if (nu_ch >= ARRAY_SIZE(ads1299_chip_info_tbl))
		return dev_err_probe(dev, -ENODEV, "Unknown ID: 0x%x\n", val);

	/*
	 * The channel count sets the length of each data read, so the part
	 * found is used even when another one is described.
	 */
	info = &ads1299_chip_info_tbl[nu_ch];
	expected = spi_get_device_match_data(priv->spi);
	if (expected && expected != info)
		dev_warn(dev, "Found %s (ID 0x%x) instead of %s\n", info->name,
			 val, expected->name);

	priv->num_adc_channels = info->num_channels;
	indio_dev->name = info->name;

	/* Without the reference buffer every channel reads zero */
	val = ADS1299_CONFIG3_RESERVED_VALUE;
	if (internal_vref)
		val |= ADS1299_MASK_CONFIG3_PWR_REFBUF;
	ret = regmap_write(priv->regmap, ADS1299_REG_CONFIG3, val);
	if (ret)
		return ret;

	/* Out of reset the inputs are shorted: connect them */
	for (i = 0; i < priv->num_adc_channels; i++) {
		ret = regmap_update_bits(priv->regmap, ADS1299_REG_CHnSET(i),
					 ADS1299_MASK_CH_MUX,
					 FIELD_PREP(ADS1299_MASK_CH_MUX,
						    ADS1299_MUX_NORMAL));
		if (ret)
			return ret;
	}

	return 0;
}

static int ads1299_setup_channels(struct iio_dev *indio_dev)
{
	struct ads1299_private *priv = iio_priv(indio_dev);
	unsigned int n = priv->num_adc_channels;
	struct iio_chan_spec *channels;

	channels = devm_kcalloc(&priv->spi->dev, n + 1, sizeof(*channels),
				GFP_KERNEL);
	if (!channels)
		return -ENOMEM;

	memcpy(channels, ads1299_channels, n * sizeof(*channels));
	channels[n] = (struct iio_chan_spec)IIO_CHAN_SOFT_TIMESTAMP(n);

	indio_dev->channels = channels;
	indio_dev->num_channels = n + 1;

	return 0;
}

static int ads1299_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct gpio_desc *powerdown_gpio;
	struct ads1299_private *priv;
	struct gpio_desc *reset_gpio;
	struct iio_dev *indio_dev;
	unsigned long clk_rate;
	bool internal_vref;
	struct clk *clk;
	unsigned int i;
	u32 chain = 1;
	int vref_uv;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*priv));
	if (!indio_dev)
		return -ENOMEM;

	priv = iio_priv(indio_dev);

	/* Reset to be asserted before enabling clock and power */
	reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(reset_gpio))
		return dev_err_probe(dev, PTR_ERR(reset_gpio),
				     "Cannot get reset GPIO\n");

	powerdown_gpio = devm_gpiod_get_optional(dev, "powerdown",
						 GPIOD_OUT_LOW);
	if (IS_ERR(powerdown_gpio))
		return dev_err_probe(dev, PTR_ERR(powerdown_gpio),
				     "Cannot get powerdown GPIO\n");

	/* VREF can be supplied externally, otherwise use the internal 4.5 V */
	vref_uv = devm_regulator_get_enable_read_voltage(dev, "vref");
	if (vref_uv < 0 && vref_uv != -ENODEV)
		return dev_err_probe(dev, vref_uv, "Failed to get vref voltage\n");

	internal_vref = vref_uv == -ENODEV;
	if (internal_vref)
		vref_uv = ADS1299_INTERNAL_VREF_UV;

	clk = devm_clk_get_optional_enabled(dev, "clk");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "Failed to get clk\n");

	clk_rate = clk ? clk_get_rate(clk) : ADS1299_CLK_RATE_HZ;
	if (!clk_rate)
		return dev_err_probe(dev, -EINVAL, "Unknown clock rate\n");

	device_property_read_u32(dev, "#daisy-chained-devices", &chain);
	if (chain > 1)
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "Daisy chain of %u devices not supported\n",
				     chain);

	if (spi->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "DRDY interrupt required\n");

	ret = devm_regulator_get_enable(dev, "avdd");
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable avdd regulator\n");

	ret = devm_regulator_get_enable(dev, "dvdd");
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable dvdd regulator\n");

	priv->spi = spi;
	init_completion(&priv->completion);
	spin_lock_init(&priv->irq_busy_lock);
	priv->regmap = devm_regmap_init(dev, NULL, priv, &ads1299_regmap_config);
	if (IS_ERR(priv->regmap))
		return PTR_ERR(priv->regmap);

	for (i = 0; i < ADS1299_NUM_DR; i++)
		priv->samp_freq_avail[i] = clk_rate >> (ADS1299_SHIFT_DR + i);

	/* One code is VREF / (gain * 2^23), in mV with nano precision */
	for (i = 0; i < ARRAY_SIZE(ads1299_pga_gain); i++) {
		priv->scale_avail[i][0] = 0;
		priv->scale_avail[i][1] =
			div_u64((u64)vref_uv * MICRO,
				ads1299_pga_gain[i] <<
				(ADS1299_BITS_PER_SAMPLE - 1));
	}

	indio_dev->modes = INDIO_DIRECT_MODE | INDIO_BUFFER_SOFTWARE;
	indio_dev->info = &ads1299_info;

	/* Out of power-down: wait for the oscillator and the reference */
	if (powerdown_gpio)
		msleep(ADS1299_START_UP_MS);

	if (reset_gpio) {
		/* Minimum reset pulse width is 2 clock cycles */
		fsleep(ADS1299_CLOCKS_TO_USECS(2));
		gpiod_set_value_cansleep(reset_gpio, 0);
	} else {
		ret = ads1299_write_cmd(priv, ADS1299_CMD_RESET);
		if (ret)
			return dev_err_probe(dev, ret, "RESET failed\n");
	}
	/* Wait 18 clock cycles for the reset to complete */
	fsleep(ADS1299_CLOCKS_TO_USECS(18));

	ret = ads1299_init(indio_dev, internal_vref);
	if (ret)
		return dev_err_probe(dev, ret, "Init failed\n");

	ret = ads1299_setup_channels(indio_dev);
	if (ret)
		return ret;

	priv->tx_buffer[0] = ADS1299_CMD_RDATA;
	priv->rdata_xfer.tx_buf = priv->tx_buffer;
	priv->rdata_xfer.rx_buf = priv->rx_buffer;
	priv->rdata_xfer.len =
		ADS1299_SPI_RDATA_BUFFER_SIZE(priv->num_adc_channels);
	/* Must keep CS low for 4 clocks */
	priv->rdata_xfer.delay.value = 2;
	priv->rdata_xfer.delay.unit = SPI_DELAY_UNIT_USECS;
	spi_message_init_with_transfers(&priv->rdata_msg, &priv->rdata_xfer, 1);
	priv->rdata_msg.complete = &ads1299_rdata_complete;
	priv->rdata_msg.context = indio_dev;

	ret = devm_request_irq(dev, spi->irq, &ads1299_interrupt, 0,
			       indio_dev->name, indio_dev);
	if (ret)
		return ret;

	ret = devm_iio_kfifo_buffer_setup(dev, indio_dev, &ads1299_setup_ops);
	if (ret)
		return ret;

	return devm_iio_device_register(dev, indio_dev);
}

static const struct spi_device_id ads1299_id[] = {
	{
		.name = "ads1299",
		.driver_data = (kernel_ulong_t)&ads1299_chip_info_tbl[ADS1299_NU_CH_8],
	},
	{
		.name = "ads1299-4",
		.driver_data = (kernel_ulong_t)&ads1299_chip_info_tbl[ADS1299_NU_CH_4],
	},
	{
		.name = "ads1299-6",
		.driver_data = (kernel_ulong_t)&ads1299_chip_info_tbl[ADS1299_NU_CH_6],
	},
	{ }
};
MODULE_DEVICE_TABLE(spi, ads1299_id);

static const struct of_device_id ads1299_of_table[] = {
	{
		.compatible = "ti,ads1299",
		.data = &ads1299_chip_info_tbl[ADS1299_NU_CH_8],
	},
	{
		.compatible = "ti,ads1299-4",
		.data = &ads1299_chip_info_tbl[ADS1299_NU_CH_4],
	},
	{
		.compatible = "ti,ads1299-6",
		.data = &ads1299_chip_info_tbl[ADS1299_NU_CH_6],
	},
	{ }
};
MODULE_DEVICE_TABLE(of, ads1299_of_table);

static struct spi_driver ads1299_driver = {
	.driver = {
		.name = "ads1299",
		.of_match_table = ads1299_of_table,
	},
	.probe = ads1299_probe,
	.id_table = ads1299_id,
};
module_spi_driver(ads1299_driver);

MODULE_AUTHOR("Stephan Costa Barros <stephanbrrs8@gmail.com>");
MODULE_DESCRIPTION("TI ADS1299 biopotential ADC driver");
MODULE_LICENSE("GPL");
