// SPDX-License-Identifier: GPL-2.0
/* TI ADS1298 and ADS1299 chip family driver
 * Copyright (C) 2023 - 2024 Topic Embedded Products
 * Copyright (C) 2026 Stephan Costa Barros <stephanbrrs8@gmail.com>
 */

#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/log2.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/units.h>
#include <linux/wait.h>

#include <linux/iio/iio.h>
#include <linux/iio/buffer.h>
#include <linux/iio/kfifo_buf.h>

#include <linux/unaligned.h>

/* Commands */
#define ADS1298_CMD_WAKEUP	0x02
#define ADS1298_CMD_STANDBY	0x04
#define ADS1298_CMD_RESET	0x06
#define ADS1298_CMD_START	0x08
#define ADS1298_CMD_STOP	0x0a
#define ADS1298_CMD_RDATAC	0x10
#define ADS1298_CMD_SDATAC	0x11
#define ADS1298_CMD_RDATA	0x12
#define ADS1298_CMD_RREG	0x20
#define ADS1298_CMD_WREG	0x40

/* Registers */
#define ADS1298_REG_ID		0x00
#define ADS1298_MASK_ID_FAMILY			GENMASK(7, 3)
#define ADS1298_MASK_ID_CHANNELS		GENMASK(2, 0)
#define ADS1298_ID_FAMILY_ADS129X		0x90
#define ADS1298_ID_FAMILY_ADS129XR		0xd0
/* ADS1299: bit 4 reads 1 and DEV_ID[3:2] is 11; bits 7:5 are the revision */
#define ADS1299_MASK_ID_DEVICE			GENMASK(4, 2)
#define ADS1299_MASK_ID_CHANNELS		GENMASK(1, 0)
#define ADS1299_ID_DEVICE			0x7

#define ADS1298_REG_CONFIG1	0x01
#define ADS1298_MASK_CONFIG1_HR			BIT(7)
#define ADS1298_MASK_CONFIG1_DR			GENMASK(2, 0)
#define ADS1298_LOWEST_DR			0x06

#define ADS1298_REG_CONFIG2	0x02
#define ADS1298_MASK_CONFIG2_RESERVED		BIT(6)
#define ADS1298_MASK_CONFIG2_WCT_CHOP		BIT(5)
#define ADS1298_MASK_CONFIG2_INT_TEST		BIT(4)
#define ADS1298_MASK_CONFIG2_TEST_AMP		BIT(2)
#define ADS1298_MASK_CONFIG2_TEST_FREQ_DC	GENMASK(1, 0)
#define ADS1298_MASK_CONFIG2_TEST_FREQ_SLOW	0
#define ADS1298_MASK_CONFIG2_TEST_FREQ_FAST	BIT(0)

#define ADS1298_REG_CONFIG3	0x03
#define ADS1298_MASK_CONFIG3_PWR_REFBUF		BIT(7)
#define ADS1298_MASK_CONFIG3_RESERVED		BIT(6)
#define ADS1298_MASK_CONFIG3_VREF_4V		BIT(5)
#define ADS1298_VREF_4V_MV			4000
#define ADS1299_MASK_CONFIG3_RESERVED		GENMASK(6, 5)

#define ADS1298_REG_LOFF	0x04
#define ADS1298_REG_CHnSET(n)	(0x05 + (n))
#define ADS1298_MASK_CH_PD		BIT(7)
#define ADS1298_MASK_CH_PGA		GENMASK(6, 4)
#define ADS1298_MASK_CH_MUX		GENMASK(2, 0)
#define ADS1298_MUX_NORMAL		0

#define ADS1298_REG_LOFF_STATP	0x12
#define ADS1298_REG_LOFF_STATN	0x13
#define ADS1298_REG_GPIO	0x14
#define ADS1298_REG_CONFIG4	0x17
#define ADS1298_MASK_CONFIG4_SINGLE_SHOT	BIT(3)

#define ADS1298_REG_WCT1	0x18
#define ADS1298_REG_WCT2	0x19

#define ADS1298_MAX_CHANNELS	8
#define ADS1298_BITS_PER_SAMPLE	24
#define ADS1298_CLK_RATE_HZ	2048000
/* A command takes 4 clock cycles to decode, before the next one may start */
#define ADS1298_DECODE_CLOCKS	4
/* Power-on reset: wait 2^18 clock cycles before the reset */
#define ADS1298_TPOR_CLOCKS	BIT(18)
/* Start-up time of the internal reference */
#define ADS1298_REF_START_UP_MS	150
/*
 * Read/write register commands require 4 clocks to decode, for speeds above
 * 2x the clock rate, this would require extra time between the command byte and
 * the data. Much simpler is to just limit the SPI transfer speed while doing
 * register access.
 */
#define ADS1298_SPI_BUS_SPEED_SLOW	ADS1298_CLK_RATE_HZ
/* For reading and writing registers, we need a 3-byte buffer */
#define ADS1298_SPI_CMD_BUFFER_SIZE	3
/* Outputs status word and 'n' 24-bit samples, plus the command byte */
#define ADS1298_SPI_RDATA_BUFFER_SIZE(n)	(((n) + 1) * 3 + 1)
#define ADS1298_SPI_RDATA_BUFFER_SIZE_MAX \
		ADS1298_SPI_RDATA_BUFFER_SIZE(ADS1298_MAX_CHANNELS)

/* What differs between the chip families the driver supports */
struct ads1298_chip_info {
	/* Checks the ID register, and sets the channel count and the name */
	int (*parse_id)(struct iio_dev *indio_dev, unsigned int id);
	const struct regmap_config *regmap_config;
	/* PGA gain for each value of the GAIN field of CHnSET */
	const u8 *gains;
	unsigned int num_gains;
	/*
	 * The data rate is f_CLK >> (dr_shift + DR). With an HR bit in
	 * CONFIG1, dr_shift is that of the high-resolution mode, and the
	 * low-power mode shifts one more.
	 */
	unsigned int dr_shift;
	bool has_hr;
	/* Oversampling ratio at DR = 0 */
	unsigned int osr_base;
	/* Internal reference, in millivolts */
	unsigned int vref_mv;
	/* CONFIG3 has the VREF_4V bit, which selects a 4 V internal reference */
	bool has_vref_4v;
	/* Reserved bits of CONFIG3 that must be written as 1 */
	unsigned int config3_reserved;
};

struct ads1298_private {
	const struct ads1298_chip_info *chip_info;
	struct spi_device *spi;
	struct regulator *reg_avdd;
	struct regulator *reg_vref;
	struct clk *clk;
	unsigned long clk_rate;
	struct regmap *regmap;
	struct completion completion;
	struct iio_trigger *trig;
	struct spi_transfer rdata_xfer;
	struct spi_message rdata_msg;
	spinlock_t irq_busy_lock; /* Handshake between SPI and DRDY irqs */
	/*
	 * rdata_xfer_busy increments when a DRDY occurs and decrements when SPI
	 * completion is reported. Hence its meaning is:
	 * 0 = Waiting for DRDY interrupt
	 * 1 = SPI transfer in progress
	 * 2 = DRDY during SPI transfer, start another transfer on completion
	 * >2 = Multiple DRDY during transfer, lost rdata_xfer_busy - 2 samples
	 */
	unsigned int rdata_xfer_busy;
	/* Samples go to the buffer; under irq_busy_lock */
	bool buffered;
	/* Woken when rdata_xfer_busy drops to 0 */
	wait_queue_head_t idle_wq;
	/* Status of the last single-shot read */
	int rdata_status;

	/* Temporary storage for demuxing data after SPI transfer */
	u32 bounce_buffer[ADS1298_MAX_CHANNELS];

	/*
	 * Each buffer below is used by one path at a time and has its own
	 * cacheline, so that no two transfers in flight share one.
	 */
	/* Register access, under the regmap lock */
	u8 reg_buffer[ADS1298_SPI_CMD_BUFFER_SIZE] __aligned(IIO_DMA_MINALIGN);
	/* Commands, under the IIO device lock or in probe */
	u8 cmd_buffer[1] __aligned(IIO_DMA_MINALIGN);
	/* Buffer used for incoming SPI data */
	u8 rx_buffer[ADS1298_SPI_RDATA_BUFFER_SIZE_MAX] __aligned(IIO_DMA_MINALIGN);
	/* Contains the RDATA command and zeroes to clock out */
	u8 tx_buffer[ADS1298_SPI_RDATA_BUFFER_SIZE_MAX];
};

/* Three bytes per sample in RX buffer, starting at offset 4 */
#define ADS1298_OFFSET_IN_RX_BUFFER(index)	(3 * (index) + 4)

#define ADS1298_CHAN(index)				\
{							\
	.type = IIO_VOLTAGE,				\
	.indexed = 1,					\
	.channel = index,				\
	.address = ADS1298_OFFSET_IN_RX_BUFFER(index),	\
	.info_mask_separate =				\
		BIT(IIO_CHAN_INFO_RAW) |		\
		BIT(IIO_CHAN_INFO_SCALE),		\
	.info_mask_shared_by_all =			\
		BIT(IIO_CHAN_INFO_SAMP_FREQ) |		\
		BIT(IIO_CHAN_INFO_OVERSAMPLING_RATIO),	\
	.scan_index = index,				\
	.scan_type = {					\
		.sign = 's',				\
		.realbits = ADS1298_BITS_PER_SAMPLE,	\
		.storagebits = 32,			\
		.endianness = IIO_CPU,			\
	},						\
}

static const struct iio_chan_spec ads1298_channels[] = {
	ADS1298_CHAN(0),
	ADS1298_CHAN(1),
	ADS1298_CHAN(2),
	ADS1298_CHAN(3),
	ADS1298_CHAN(4),
	ADS1298_CHAN(5),
	ADS1298_CHAN(6),
	ADS1298_CHAN(7),
};

static unsigned int ads1298_clocks_to_usecs(struct ads1298_private *priv,
					    unsigned int clocks)
{
	return DIV_ROUND_UP(clocks * USEC_PER_SEC, priv->clk_rate);
}

static int ads1298_write_cmd(struct ads1298_private *priv, u8 command)
{
	struct spi_transfer xfer = {
		.tx_buf = priv->cmd_buffer,
		.rx_buf = priv->cmd_buffer,
		.len = 1,
		.speed_hz = ADS1298_SPI_BUS_SPEED_SLOW,
		.delay = {
			.value = ads1298_clocks_to_usecs(priv, ADS1298_DECODE_CLOCKS),
			.unit = SPI_DELAY_UNIT_USECS,
		},
	};

	priv->cmd_buffer[0] = command;

	return spi_sync_transfer(priv->spi, &xfer, 1);
}

/* Whether no RDATA transfer is queued or in flight */
static bool ads1298_rdata_idle(struct ads1298_private *priv)
{
	guard(spinlock_irqsave)(&priv->irq_busy_lock);
	return !priv->rdata_xfer_busy;
}

static int ads1298_wait_rdata_idle(struct ads1298_private *priv)
{
	if (!wait_event_timeout(priv->idle_wq, ads1298_rdata_idle(priv),
				msecs_to_jiffies(100)))
		return -ETIMEDOUT;

	return 0;
}

/* Called with irq_busy_lock held */
static void ads1298_rdata_start(struct ads1298_private *priv)
{
	int ret;

	ret = spi_async(priv->spi, &priv->rdata_msg);
	if (!ret)
		return;

	/* No completion will run for this transfer */
	priv->rdata_xfer_busy = 0;
	if (!priv->buffered) {
		priv->rdata_status = ret;
		complete(&priv->completion);
	}
	wake_up(&priv->idle_wq);
}

static int ads1298_read_one(struct ads1298_private *priv, int chan_index)
{
	int ret;

	/* A transfer left over from an earlier timeout must finish first */
	ret = ads1298_wait_rdata_idle(priv);
	if (ret)
		return ret;

	/* Enable the channel */
	ret = regmap_update_bits(priv->regmap, ADS1298_REG_CHnSET(chan_index),
				 ADS1298_MASK_CH_PD, 0);
	if (ret)
		return ret;

	/* Enable single-shot mode, so we don't need to send a STOP */
	ret = regmap_update_bits(priv->regmap, ADS1298_REG_CONFIG4,
				 ADS1298_MASK_CONFIG4_SINGLE_SHOT,
				 ADS1298_MASK_CONFIG4_SINGLE_SHOT);
	if (ret)
		return ret;

	reinit_completion(&priv->completion);

	ret = ads1298_write_cmd(priv, ADS1298_CMD_START);
	if (ret < 0) {
		dev_err(&priv->spi->dev, "CMD_START error: %d\n", ret);
		return ret;
	}

	/*
	 * One conversion takes at most 4ms at the lowest sample rate (250Hz).
	 * Use 50ms to allow for kernel scheduling latency.
	 */
	if (!wait_for_completion_timeout(&priv->completion, msecs_to_jiffies(50)))
		return -ETIMEDOUT;

	return priv->rdata_status;
}

static int ads1298_get_samp_freq(struct ads1298_private *priv, int *val)
{
	const struct ads1298_chip_info *info = priv->chip_info;
	unsigned long rate;
	unsigned int cfg;
	int ret;

	ret = regmap_read(priv->regmap, ADS1298_REG_CONFIG1, &cfg);
	if (ret)
		return ret;

	if (priv->clk)
		rate = clk_get_rate(priv->clk);
	else
		rate = ADS1298_CLK_RATE_HZ;
	if (!rate)
		return -EINVAL;

	/* Data rate shift depends on HR/LP mode */
	if (info->has_hr && !(cfg & ADS1298_MASK_CONFIG1_HR))
		rate >>= info->dr_shift + 1;
	else
		rate >>= info->dr_shift;

	*val = rate >> (cfg & ADS1298_MASK_CONFIG1_DR);

	return IIO_VAL_INT;
}

static int ads1298_set_samp_freq(struct ads1298_private *priv, int val)
{
	const struct ads1298_chip_info *info = priv->chip_info;
	unsigned long rate;
	unsigned int factor;
	unsigned int cfg;

	if (priv->clk)
		rate = clk_get_rate(priv->clk);
	else
		rate = ADS1298_CLK_RATE_HZ;
	if (!rate)
		return -EINVAL;
	if (val <= 0)
		return -EINVAL;

	factor = (rate >> info->dr_shift) / val;

	if (!info->has_hr) {
		/* The slowest rate at or above val, or the lowest of all */
		cfg = factor ? min(ilog2(factor), ADS1298_LOWEST_DR) : 0;

		return regmap_update_bits(priv->regmap, ADS1298_REG_CONFIG1,
					  ADS1298_MASK_CONFIG1_DR, cfg);
	}

	if (factor >= BIT(ADS1298_LOWEST_DR + 1))
		cfg = ADS1298_LOWEST_DR; /* Lowest rate, in LP mode */
	else if (factor)
		cfg = ADS1298_MASK_CONFIG1_HR | ilog2(factor); /* Use HR mode */
	else
		cfg = ADS1298_MASK_CONFIG1_HR; /* Fastest possible */

	return regmap_update_bits(priv->regmap, ADS1298_REG_CONFIG1,
				  ADS1298_MASK_CONFIG1_HR | ADS1298_MASK_CONFIG1_DR,
				  cfg);
}

static int ads1298_get_scale(struct ads1298_private *priv,
			     int channel, int *val, int *val2)
{
	const struct ads1298_chip_info *info = priv->chip_info;
	unsigned int pga_idx;
	int ret;
	unsigned int regval;
	u8 gain;

	if (priv->reg_vref) {
		ret = regulator_get_voltage(priv->reg_vref);
		if (ret < 0)
			return ret;

		*val = ret / MILLI; /* Convert to millivolts */
	} else if (info->has_vref_4v) {
		ret = regmap_read(priv->regmap, ADS1298_REG_CONFIG3, &regval);
		if (ret)
			return ret;

		/* Reference in millivolts */
		*val = regval & ADS1298_MASK_CONFIG3_VREF_4V ?
		       ADS1298_VREF_4V_MV : info->vref_mv;
	} else {
		*val = info->vref_mv;
	}

	ret = regmap_read(priv->regmap, ADS1298_REG_CHnSET(channel), &regval);
	if (ret)
		return ret;

	pga_idx = FIELD_GET(ADS1298_MASK_CH_PGA, regval);
	if (pga_idx >= info->num_gains)
		return -EINVAL;

	gain = info->gains[pga_idx];
	/* Full scale is VREF / gain, signed, hence the -1 */
	*val2 = gain << (ADS1298_BITS_PER_SAMPLE - 1);

	return IIO_VAL_FRACTIONAL;
}

static int ads1298_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct ads1298_private *priv = iio_priv(indio_dev);
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (!iio_device_claim_direct(indio_dev))
			return -EBUSY;

		ret = ads1298_read_one(priv, chan->scan_index);
		/* Once direct mode is released, a buffer may overwrite rx_buffer */
		if (!ret)
			*val = sign_extend32(get_unaligned_be24(priv->rx_buffer +
								chan->address),
					     ADS1298_BITS_PER_SAMPLE - 1);

		iio_device_release_direct(indio_dev);

		if (ret)
			return ret;

		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		return ads1298_get_scale(priv, chan->channel, val, val2);
	case IIO_CHAN_INFO_SAMP_FREQ:
		return ads1298_get_samp_freq(priv, val);
	case IIO_CHAN_INFO_OVERSAMPLING_RATIO:
		ret = regmap_read(priv->regmap, ADS1298_REG_CONFIG1, val);
		if (ret)
			return ret;

		*val = priv->chip_info->osr_base << (*val & ADS1298_MASK_CONFIG1_DR);
		return IIO_VAL_INT;
	default:
		return -EINVAL;
	}
}

static int ads1298_write_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan, int val,
			     int val2, long mask)
{
	struct ads1298_private *priv = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_SAMP_FREQ:
		return ads1298_set_samp_freq(priv, val);
	default:
		return -EINVAL;
	}
}

static int ads1298_reg_write(void *context, unsigned int reg, unsigned int val)
{
	struct ads1298_private *priv = context;
	struct spi_transfer reg_write_xfer = {
		.tx_buf = priv->reg_buffer,
		.rx_buf = priv->reg_buffer,
		.len = 3,
		.speed_hz = ADS1298_SPI_BUS_SPEED_SLOW,
		.delay = {
			.value = ads1298_clocks_to_usecs(priv, ADS1298_DECODE_CLOCKS),
			.unit = SPI_DELAY_UNIT_USECS,
		},
	};

	priv->reg_buffer[0] = ADS1298_CMD_WREG | reg;
	priv->reg_buffer[1] = 0; /* Number of registers to be written - 1 */
	priv->reg_buffer[2] = val;

	return spi_sync_transfer(priv->spi, &reg_write_xfer, 1);
}

static int ads1298_reg_read(void *context, unsigned int reg, unsigned int *val)
{
	struct ads1298_private *priv = context;
	struct spi_transfer reg_read_xfer = {
		.tx_buf = priv->reg_buffer,
		.rx_buf = priv->reg_buffer,
		.len = 3,
		.speed_hz = ADS1298_SPI_BUS_SPEED_SLOW,
		.delay = {
			.value = ads1298_clocks_to_usecs(priv, ADS1298_DECODE_CLOCKS),
			.unit = SPI_DELAY_UNIT_USECS,
		},
	};
	int ret;

	priv->reg_buffer[0] = ADS1298_CMD_RREG | reg;
	priv->reg_buffer[1] = 0; /* Number of registers to be read - 1 */
	priv->reg_buffer[2] = 0;

	ret = spi_sync_transfer(priv->spi, &reg_read_xfer, 1);
	if (ret)
		return ret;

	*val = priv->reg_buffer[2];

	return 0;
}

static int ads1298_reg_access(struct iio_dev *indio_dev, unsigned int reg,
			      unsigned int writeval, unsigned int *readval)
{
	struct ads1298_private *priv = iio_priv(indio_dev);

	if (readval)
		return regmap_read(priv->regmap, reg, readval);

	return regmap_write(priv->regmap, reg, writeval);
}

static int ads1298_update_scan_mode(struct iio_dev *indio_dev,
				    const unsigned long *scan_mask)
{
	struct ads1298_private *priv = iio_priv(indio_dev);
	unsigned int val;
	int ret;
	int i;

	/* Nothing may be in flight when the buffer starts */
	ret = ads1298_wait_rdata_idle(priv);
	if (ret)
		return ret;

	/* Configure power-down bits to match scan mask */
	for (i = 0; i < indio_dev->num_channels; i++) {
		val = test_bit(i, scan_mask) ? 0 : ADS1298_MASK_CH_PD;
		ret = regmap_update_bits(priv->regmap, ADS1298_REG_CHnSET(i),
					 ADS1298_MASK_CH_PD, val);
		if (ret)
			return ret;
	}

	return 0;
}

static const struct iio_info ads1298_info = {
	.read_raw = &ads1298_read_raw,
	.write_raw = &ads1298_write_raw,
	.update_scan_mode = &ads1298_update_scan_mode,
	.debugfs_reg_access = &ads1298_reg_access,
};

static void ads1298_rdata_release_busy_or_restart(struct ads1298_private *priv)
{
	guard(spinlock_irqsave)(&priv->irq_busy_lock);

	if (priv->buffered && priv->rdata_xfer_busy > 1) {
		/*
		 * DRDY interrupt occurred before SPI completion. Start a new
		 * SPI transaction now to retrieve the data that wasn't latched
		 * into the ADS1298 chip's transfer buffer yet.
		 *
		 * If more than one DRDY took place, there was an overrun. Since
		 * the sample is already lost, reset the counter to 1 so that
		 * we will wait for a DRDY interrupt after this SPI transaction.
		 */
		priv->rdata_xfer_busy = 1;
		ads1298_rdata_start(priv);
	} else {
		/* No pending data, wait for DRDY */
		priv->rdata_xfer_busy = 0;
		wake_up(&priv->idle_wq);
	}
}

/* Called from SPI completion interrupt handler */
static void ads1298_rdata_complete(void *context)
{
	struct iio_dev *indio_dev = context;
	struct ads1298_private *priv = iio_priv(indio_dev);
	int status = priv->rdata_msg.status;
	int scan_index;
	u32 *bounce = priv->bounce_buffer;
	bool buffered;

	/* Only changes while no transfer is in flight */
	scoped_guard(spinlock_irqsave, &priv->irq_busy_lock)
		buffered = priv->buffered;

	if (!buffered) {
		/*
		 * for a single transfer mode we're kept in direct_mode until
		 * completion, avoiding a race with buffered IO.
		 */
		priv->rdata_status = status;
		ads1298_rdata_release_busy_or_restart(priv);
		complete(&priv->completion);
		return;
	}

	/* A failed transfer leaves no sample to push */
	if (status) {
		ads1298_rdata_release_busy_or_restart(priv);
		return;
	}

	/* Demux the channel data into our bounce buffer */
	iio_for_each_active_channel(indio_dev, scan_index) {
		const struct iio_chan_spec *scan_chan =
					&indio_dev->channels[scan_index];
		const u8 *data = priv->rx_buffer + scan_chan->address;

		*bounce++ = get_unaligned_be24(data);
	}

	/*
	 * Push before marking the transfer done: predisable waits for that,
	 * and the scan must not be torn down while it is used here.
	 */
	iio_push_to_buffers(indio_dev, priv->bounce_buffer);

	ads1298_rdata_release_busy_or_restart(priv);
}

static irqreturn_t ads1298_interrupt(int irq, void *dev_id)
{
	struct iio_dev *indio_dev = dev_id;
	struct ads1298_private *priv = iio_priv(indio_dev);
	unsigned int wasbusy;

	guard(spinlock_irqsave)(&priv->irq_busy_lock);

	wasbusy = priv->rdata_xfer_busy++;
	/* When no SPI transfer in transit, start one now */
	if (!wasbusy)
		ads1298_rdata_start(priv);

	return IRQ_HANDLED;
};

static int ads1298_buffer_postenable(struct iio_dev *indio_dev)
{
	struct ads1298_private *priv = iio_priv(indio_dev);
	int ret;

	/* Disable single-shot mode */
	ret = regmap_update_bits(priv->regmap, ADS1298_REG_CONFIG4,
				 ADS1298_MASK_CONFIG4_SINGLE_SHOT, 0);
	if (ret)
		return ret;

	scoped_guard(spinlock_irqsave, &priv->irq_busy_lock)
		priv->buffered = true;

	ret = ads1298_write_cmd(priv, ADS1298_CMD_START);
	if (ret) {
		scoped_guard(spinlock_irqsave, &priv->irq_busy_lock)
			priv->buffered = false;
	}

	return ret;
}

static int ads1298_buffer_predisable(struct iio_dev *indio_dev)
{
	struct ads1298_private *priv = iio_priv(indio_dev);
	int ret, ret2;
	int rate;

	ret = ads1298_write_cmd(priv, ADS1298_CMD_STOP);

	/*
	 * The conversion in progress completes and raises DRDY once more.
	 * Wait for it and for its transfer before the core tears down the
	 * scan.
	 */
	if (ads1298_get_samp_freq(priv, &rate) >= 0 && rate > 0)
		fsleep(2 * DIV_ROUND_UP(USEC_PER_SEC, rate));
	ret2 = ads1298_wait_rdata_idle(priv);

	scoped_guard(spinlock_irqsave, &priv->irq_busy_lock)
		priv->buffered = false;

	return ret ?: ret2;
}

static const struct iio_buffer_setup_ops ads1298_setup_ops = {
	.postenable = &ads1298_buffer_postenable,
	.predisable = &ads1298_buffer_predisable,
};

static void ads1298_reg_disable(void *reg)
{
	regulator_disable(reg);
}

static void ads1298_quiesce(void *data)
{
	struct ads1298_private *priv = data;

	/* No new transfer may start, and the last one must end, before teardown */
	disable_irq(priv->spi->irq);
	ads1298_wait_rdata_idle(priv);
}

/* CONFIG3 holds the read-only RLD_STAT; GPIO reads the pins */
static const struct regmap_range ads1298_regmap_volatile_range[] = {
	regmap_reg_range(ADS1298_REG_CONFIG3, ADS1298_REG_CONFIG3),
	regmap_reg_range(ADS1298_REG_LOFF_STATP, ADS1298_REG_LOFF_STATN),
	regmap_reg_range(ADS1298_REG_GPIO, ADS1298_REG_GPIO),
};

static const struct regmap_access_table ads1298_regmap_volatile = {
	.yes_ranges = ads1298_regmap_volatile_range,
	.n_yes_ranges = ARRAY_SIZE(ads1298_regmap_volatile_range),
};

static const struct regmap_range ads1298_regmap_read_only_range[] = {
	regmap_reg_range(ADS1298_REG_ID, ADS1298_REG_ID),
	regmap_reg_range(ADS1298_REG_LOFF_STATP, ADS1298_REG_LOFF_STATN),
};

static const struct regmap_access_table ads1298_regmap_writeable = {
	.no_ranges = ads1298_regmap_read_only_range,
	.n_no_ranges = ARRAY_SIZE(ads1298_regmap_read_only_range),
};

static const struct regmap_config ads1298_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.reg_read = ads1298_reg_read,
	.reg_write = ads1298_reg_write,
	.max_register = ADS1298_REG_WCT2,
	.wr_table = &ads1298_regmap_writeable,
	.volatile_table = &ads1298_regmap_volatile,
	.cache_type = REGCACHE_MAPLE,
};

static int ads1298_parse_id(struct iio_dev *indio_dev, unsigned int id)
{
	struct ads1298_private *priv = iio_priv(indio_dev);
	struct device *dev = &priv->spi->dev;
	const char *suffix;
	unsigned int nu_ch;

	/* Fill in name and channel count based on what the chip told us */
	nu_ch = FIELD_GET(ADS1298_MASK_ID_CHANNELS, id);
	/* 0, 1 and 2 are 4, 6 and 8 channels; the other codes are reserved */
	if (nu_ch > 2)
		return dev_err_probe(dev, -ENODEV, "Unknown ID: 0x%x\n", id);
	indio_dev->num_channels = 4 + 2 * nu_ch;
	switch (id & ADS1298_MASK_ID_FAMILY) {
	case ADS1298_ID_FAMILY_ADS129X:
		suffix = "";
		break;
	case ADS1298_ID_FAMILY_ADS129XR:
		suffix = "r";
		break;
	default:
		return dev_err_probe(dev, -ENODEV, "Unknown ID: 0x%x\n", id);
	}
	indio_dev->name = devm_kasprintf(dev, GFP_KERNEL, "ads129%u%s",
					 indio_dev->num_channels, suffix);
	if (!indio_dev->name)
		return -ENOMEM;

	return 0;
}

/* The ADS1299 has no WCT registers */
static const struct regmap_config ads1299_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.reg_read = ads1298_reg_read,
	.reg_write = ads1298_reg_write,
	.max_register = ADS1298_REG_CONFIG4,
	.wr_table = &ads1298_regmap_writeable,
	.volatile_table = &ads1298_regmap_volatile,
	.cache_type = REGCACHE_MAPLE,
};

static int ads1299_parse_id(struct iio_dev *indio_dev, unsigned int id)
{
	struct ads1298_private *priv = iio_priv(indio_dev);
	struct device *dev = &priv->spi->dev;
	unsigned int nu_ch;

	nu_ch = FIELD_GET(ADS1299_MASK_ID_CHANNELS, id);
	/* 0, 1 and 2 are 4, 6 and 8 channels; 3 is reserved */
	if (FIELD_GET(ADS1299_MASK_ID_DEVICE, id) != ADS1299_ID_DEVICE ||
	    nu_ch > 2)
		return dev_err_probe(dev, -ENODEV, "Unknown ID: 0x%x\n", id);
	indio_dev->num_channels = 4 + 2 * nu_ch;

	/* TI sells the 8-channel part as plain ADS1299 */
	if (indio_dev->num_channels == ADS1298_MAX_CHANNELS)
		indio_dev->name = "ads1299";
	else
		indio_dev->name = devm_kasprintf(dev, GFP_KERNEL, "ads1299-%u",
						 indio_dev->num_channels);
	if (!indio_dev->name)
		return -ENOMEM;

	return 0;
}

static const u8 ads1298_gains[] = { 6, 1, 2, 3, 4, 8, 12 };

static const struct ads1298_chip_info ads1298_chip_info = {
	.parse_id = ads1298_parse_id,
	.regmap_config = &ads1298_regmap_config,
	.gains = ads1298_gains,
	.num_gains = ARRAY_SIZE(ads1298_gains),
	.dr_shift = 6,
	.has_hr = true,
	.osr_base = 16,
	.vref_mv = 2400,
	.has_vref_4v = true,
	.config3_reserved = ADS1298_MASK_CONFIG3_RESERVED,
};

static const u8 ads1299_gains[] = { 1, 2, 4, 6, 8, 12, 24 };

static const struct ads1298_chip_info ads1299_chip_info = {
	.parse_id = ads1299_parse_id,
	.regmap_config = &ads1299_regmap_config,
	.gains = ads1299_gains,
	.num_gains = ARRAY_SIZE(ads1299_gains),
	.dr_shift = 7,
	.osr_base = 64,
	.vref_mv = 4500,
	.config3_reserved = ADS1299_MASK_CONFIG3_RESERVED,
};

static int ads1298_init(struct iio_dev *indio_dev)
{
	struct ads1298_private *priv = iio_priv(indio_dev);
	unsigned int val;
	unsigned int i;
	int ret;

	/* Device initializes into RDATAC mode, which we don't want */
	ret = ads1298_write_cmd(priv, ADS1298_CMD_SDATAC);
	if (ret)
		return ret;

	ret = regmap_read(priv->regmap, ADS1298_REG_ID, &val);
	if (ret)
		return ret;

	ret = priv->chip_info->parse_id(indio_dev, val);
	if (ret)
		return ret;

	val = priv->chip_info->config3_reserved; /* Must write 1 always */
	if (!priv->reg_vref) {
		/* Enable internal reference */
		val |= ADS1298_MASK_CONFIG3_PWR_REFBUF;
		/* Use 4V VREF when power supply is at least 4.4V */
		if (priv->chip_info->has_vref_4v &&
		    regulator_get_voltage(priv->reg_avdd) >= 4400000)
			val |= ADS1298_MASK_CONFIG3_VREF_4V;
	}
	ret = regmap_write(priv->regmap, ADS1298_REG_CONFIG3, val);
	if (ret)
		return ret;

	if (!priv->reg_vref)
		msleep(ADS1298_REF_START_UP_MS);

	/* The ADS1299 comes out of reset with its inputs shorted */
	for (i = 0; i < indio_dev->num_channels; i++) {
		ret = regmap_update_bits(priv->regmap, ADS1298_REG_CHnSET(i),
					 ADS1298_MASK_CH_MUX,
					 FIELD_PREP(ADS1298_MASK_CH_MUX,
						    ADS1298_MUX_NORMAL));
		if (ret)
			return ret;
	}

	return 0;
}

static int ads1298_probe(struct spi_device *spi)
{
	struct ads1298_private *priv;
	struct iio_dev *indio_dev;
	struct device *dev = &spi->dev;
	struct gpio_desc *powerdown_gpio;
	struct gpio_desc *reset_gpio;
	unsigned long clk_rate;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*priv));
	if (!indio_dev)
		return -ENOMEM;

	priv = iio_priv(indio_dev);

	priv->chip_info = spi_get_device_match_data(spi);
	if (!priv->chip_info)
		return -ENODEV;

	/* Reset and power-down to be asserted before enabling clock and power */
	reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(reset_gpio))
		return dev_err_probe(dev, PTR_ERR(reset_gpio),
				     "Cannot get reset GPIO\n");

	powerdown_gpio = devm_gpiod_get_optional(dev, "powerdown",
						 GPIOD_OUT_HIGH);
	if (IS_ERR(powerdown_gpio))
		return dev_err_probe(dev, PTR_ERR(powerdown_gpio),
				     "Cannot get powerdown GPIO\n");

	priv->reg_avdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(priv->reg_avdd))
		return dev_err_probe(dev, PTR_ERR(priv->reg_avdd),
				     "Failed to get avdd regulator\n");

	ret = regulator_enable(priv->reg_avdd);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable avdd regulator\n");

	ret = devm_add_action_or_reset(dev, ads1298_reg_disable, priv->reg_avdd);
	if (ret)
		return ret;

	ret = devm_regulator_get_enable_optional(dev, "dvdd");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "Failed to enable dvdd regulator\n");

	/* VREF can be supplied externally, otherwise use internal reference */
	priv->reg_vref = devm_regulator_get_optional(dev, "vref");
	if (IS_ERR(priv->reg_vref)) {
		if (PTR_ERR(priv->reg_vref) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(priv->reg_vref),
					     "Failed to get vref regulator\n");

		priv->reg_vref = NULL;
	} else {
		ret = regulator_enable(priv->reg_vref);
		if (ret)
			return ret;

		ret = devm_add_action_or_reset(dev, ads1298_reg_disable, priv->reg_vref);
		if (ret)
			return ret;
	}

	/* The clock follows the supplies */
	priv->clk = devm_clk_get_optional_enabled(dev, NULL);
	if (IS_ERR(priv->clk))
		return dev_err_probe(dev, PTR_ERR(priv->clk), "Failed to get clk\n");

	clk_rate = priv->clk ? clk_get_rate(priv->clk) : 0;
	if (!clk_rate)
		clk_rate = ADS1298_CLK_RATE_HZ;
	priv->clk_rate = clk_rate;

	priv->spi = spi;
	init_completion(&priv->completion);
	init_waitqueue_head(&priv->idle_wq);
	spin_lock_init(&priv->irq_busy_lock);
	priv->regmap = devm_regmap_init(dev, NULL, priv,
					priv->chip_info->regmap_config);
	if (IS_ERR(priv->regmap))
		return PTR_ERR(priv->regmap);

	indio_dev->modes = INDIO_DIRECT_MODE | INDIO_BUFFER_SOFTWARE;
	indio_dev->channels = ads1298_channels;
	indio_dev->info = &ads1298_info;

	/* Out of power-down, now that the supplies and the clock are up */
	gpiod_set_value_cansleep(powerdown_gpio, 0);

	/* Power-on reset time, counted from when the clock is valid */
	msleep(DIV_ROUND_UP(ADS1298_TPOR_CLOCKS * MILLI, clk_rate));

	if (reset_gpio) {
		/*
		 * Deassert reset now that clock and power are active.
		 * Minimum reset pulsewidth is 2 clock cycles.
		 */
		fsleep(ads1298_clocks_to_usecs(priv, 2));
		gpiod_set_value_cansleep(reset_gpio, 0);
	} else {
		ret = ads1298_write_cmd(priv, ADS1298_CMD_RESET);
		if (ret)
			return dev_err_probe(dev, ret, "RESET failed\n");
	}
	/* Wait 18 clock cycles for reset command to complete */
	fsleep(ads1298_clocks_to_usecs(priv, 18));

	ret = ads1298_init(indio_dev);
	if (ret)
		return dev_err_probe(dev, ret, "Init failed\n");

	priv->tx_buffer[0] = ADS1298_CMD_RDATA;
	priv->rdata_xfer.tx_buf = priv->tx_buffer;
	priv->rdata_xfer.rx_buf = priv->rx_buffer;
	priv->rdata_xfer.len = ADS1298_SPI_RDATA_BUFFER_SIZE(indio_dev->num_channels);
	/* Must keep CS low for 4 clocks */
	priv->rdata_xfer.delay.value = ads1298_clocks_to_usecs(priv,
							       ADS1298_DECODE_CLOCKS);
	priv->rdata_xfer.delay.unit = SPI_DELAY_UNIT_USECS;
	spi_message_init_with_transfers(&priv->rdata_msg, &priv->rdata_xfer, 1);
	priv->rdata_msg.complete = &ads1298_rdata_complete;
	priv->rdata_msg.context = indio_dev;

	ret = devm_request_irq(dev, spi->irq, &ads1298_interrupt,
			       IRQF_TRIGGER_FALLING, indio_dev->name,
			       indio_dev);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, ads1298_quiesce, priv);
	if (ret)
		return ret;

	ret = devm_iio_kfifo_buffer_setup(dev, indio_dev, &ads1298_setup_ops);
	if (ret)
		return ret;

	return devm_iio_device_register(dev, indio_dev);
}

static const struct spi_device_id ads1298_id[] = {
	{ .name = "ads1298", .driver_data = (kernel_ulong_t)&ads1298_chip_info },
	{ .name = "ads1299", .driver_data = (kernel_ulong_t)&ads1299_chip_info },
	{ }
};
MODULE_DEVICE_TABLE(spi, ads1298_id);

static const struct of_device_id ads1298_of_table[] = {
	{ .compatible = "ti,ads1298", .data = &ads1298_chip_info },
	{ .compatible = "ti,ads1299", .data = &ads1299_chip_info },
	{ }
};
MODULE_DEVICE_TABLE(of, ads1298_of_table);

static struct spi_driver ads1298_driver = {
	.driver = {
		.name	= "ads1298",
		.of_match_table = ads1298_of_table,
	},
	.probe		= ads1298_probe,
	.id_table	= ads1298_id,
};
module_spi_driver(ads1298_driver);

MODULE_AUTHOR("Mike Looijmans <mike.looijmans@topic.nl>");
MODULE_AUTHOR("Stephan Costa Barros <stephanbrrs8@gmail.com>");
MODULE_DESCRIPTION("TI ADS1298 and ADS1299 ADC");
MODULE_LICENSE("GPL");
