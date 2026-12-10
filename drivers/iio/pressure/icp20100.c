// SPDX-License-Identifier: GPL-2.0-only
/*
 * InvenSense ICP-20100 barometric pressure and temperature sensor
 *
 * Copyright (c) 2026 Petr Štetiar <petr.stetiar@prplfoundation.org>
 *
 * Datasheet: DS-000416 revision 1.5
 * https://product.tdk.com/system/files/dam/doc/product/sensor/pressure/capacitive-pressure/data_sheet/ds-000416-icp-20100.pdf
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/units.h>

#include <linux/iio/iio.h>

/* I2C register addresses and fields */
#define ICP20100_REG_BUS_IDLE		0x00

#define ICP20100_REG_TRIM1_MSB		0x05
#define ICP20100_PEFE_OFFSET_TRIM	GENMASK(5, 0)

#define ICP20100_REG_TRIM2_LSB		0x06
#define ICP20100_HF_OSC_TRIM		GENMASK(6, 0)

#define ICP20100_REG_TRIM2_MSB		0x07
#define ICP20100_PEFE_GAIN_TRIM		GENMASK(6, 4)

#define ICP20100_REG_DEVICE_ID		0x0c
#define ICP20100_DEVICE_ID_VALUE	0x63

#define ICP20100_REG_OTP_CONFIG1	0xac
#define ICP20100_OTP_WRITE_SWITCH	BIT(1)
#define ICP20100_OTP_ENABLE		BIT(0)

#define ICP20100_REG_OTP_MR_LSB		0xad
#define ICP20100_REG_OTP_MR_MSB		0xae
#define ICP20100_REG_OTP_MRA_LSB	0xaf
#define ICP20100_REG_OTP_MRA_MSB	0xb0
#define ICP20100_REG_OTP_MRB_LSB	0xb1
#define ICP20100_REG_OTP_MRB_MSB	0xb2
#define ICP20100_REG_OTP_ADDRESS	0xb5

#define ICP20100_REG_OTP_COMMAND	0xb6
#define ICP20100_OTP_COMMAND_MASK	GENMASK(6, 4)
#define ICP20100_OTP_CMD_READ		1

#define ICP20100_REG_OTP_RDATA		0xb8

#define ICP20100_REG_OTP_STATUS		0xb9
#define ICP20100_OTP_STATUS_BUSY	BIT(0)

#define ICP20100_REG_OTP_DBG2		0xbc
#define ICP20100_OTP_DBG2_RESET		BIT(7)

#define ICP20100_REG_MASTER_LOCK	0xbe
#define ICP20100_UNLOCK			0x1f
#define ICP20100_WAKE_ATTEMPTS		5

#define ICP20100_REG_OTP_STATUS2	0xbf
#define ICP20100_BOOT_UP_STATUS		BIT(0)

#define ICP20100_REG_MODE_SELECT	0xc0
#define ICP20100_MEAS_CONFIG		GENMASK(7, 5)
#define ICP20100_MEAS_MODE4		4
#define ICP20100_FORCED_MEAS_TRIGGER	BIT(4)
#define ICP20100_POWER_MODE		BIT(2)

#define ICP20100_REG_INTERRUPT_STATUS	0xc1
#define ICP20100_PRESS_DELTA_INT	BIT(6)
#define ICP20100_PRESS_ABS_INT		BIT(5)
#define ICP20100_FIFO_WMK_LOW_INT	BIT(3)
#define ICP20100_FIFO_WMK_HIGH_INT	BIT(2)
#define ICP20100_FIFO_UNDERFLOW_INT	BIT(1)
#define ICP20100_FIFO_OVERFLOW_INT	BIT(0)

#define ICP20100_REG_INTERRUPT_MASK	0xc2
#define ICP20100_INTERRUPT_MASK_ALL	GENMASK(7, 0)

#define ICP20100_REG_FIFO_FILL		0xc4
#define ICP20100_FIFO_FLUSH		BIT(7)
#define ICP20100_FIFO_LEVEL		GENMASK(4, 0)

#define ICP20100_REG_DEVICE_STATUS	0xcd
#define ICP20100_MODE_SYNC_STATUS	BIT(0)

#define ICP20100_REG_VERSION		0xd3
#define ICP20100_REV_A			0x00
#define ICP20100_REV_B			0xb2

#define ICP20100_REG_PRESS_DATA_0	0xfa
#define ICP20100_REG_TEMP_DATA_2	0xff
#define ICP20100_SAMPLE_BYTES		6

/* OTP memory addresses */
#define ICP20100_OTP_OFFSET		0xf8
#define ICP20100_OTP_GAIN		0xf9
#define ICP20100_OTP_HFOSC		0xfa

struct icp20100_state {
	struct regmap *map;
	/* Serializes complete chip sequences, including the final bus read. */
	struct mutex lock;
	bool settled;
};

static bool icp20100_precious_reg(struct device *dev, unsigned int reg)
{
	return reg >= ICP20100_REG_PRESS_DATA_0 && reg <= ICP20100_REG_TEMP_DATA_2;
}

static const struct regmap_config icp20100_regmap_config = {
	.precious_reg = icp20100_precious_reg,
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
	.cache_type = REGCACHE_NONE,
};

static int icp20100_end_sequence(struct regmap *map, int status)
{
	unsigned int dummy;
	int ret;

	/*
	 * DS-000416 section 4.1.3: finish the last transaction with a read
	 * of 0x00. On a shared bus the host also needs one such read per
	 * 255 reads to other devices, which this driver cannot observe.
	 */
	ret = regmap_read(map, ICP20100_REG_BUS_IDLE, &dummy);

	return status ?: ret;
}

static int icp20100_wait_mode_sync(struct regmap *map)
{
	unsigned int status;

	/* DS-000416 section 6.6: MODE_SELECT is inaccessible during sync. */
	return regmap_read_poll_timeout(map, ICP20100_REG_DEVICE_STATUS, status,
					status & ICP20100_MODE_SYNC_STATUS,
					500, 50 * USEC_PER_MSEC);
}

static int icp20100_set_mode(struct regmap *map, unsigned int mode)
{
	int ret;

	ret = icp20100_wait_mode_sync(map);
	if (ret)
		return ret;

	return regmap_write(map, ICP20100_REG_MODE_SELECT, mode);
}

static int icp20100_read_otp(struct regmap *map, unsigned int address,
			     unsigned int *value)
{
	unsigned int status;
	int ret;

	ret = regmap_write(map, ICP20100_REG_OTP_ADDRESS, address);
	if (ret)
		return ret;

	ret = regmap_write(map, ICP20100_REG_OTP_COMMAND,
			   FIELD_PREP(ICP20100_OTP_COMMAND_MASK,
				      ICP20100_OTP_CMD_READ));
	if (ret)
		return ret;

	ret = regmap_read_poll_timeout(map, ICP20100_REG_OTP_STATUS, status,
				       !(status & ICP20100_OTP_STATUS_BUSY),
				       10, 10 * USEC_PER_MSEC);
	if (ret)
		return ret;

	return regmap_read(map, ICP20100_REG_OTP_RDATA, value);
}

static int icp20100_load_trims(struct regmap *map)
{
	/* DS-000416 section 6.5, steps 7-9: reset OTP for redundant reads. */
	static const struct reg_sequence otp_setup[] = {
		{ ICP20100_REG_OTP_CONFIG1, ICP20100_OTP_ENABLE | ICP20100_OTP_WRITE_SWITCH, 10 },
		{ ICP20100_REG_OTP_DBG2, ICP20100_OTP_DBG2_RESET, 10 },
		{ ICP20100_REG_OTP_DBG2, 0, 10 },
		{ ICP20100_REG_OTP_MRA_LSB, 0x04 },
		{ ICP20100_REG_OTP_MRA_MSB, 0x04 },
		{ ICP20100_REG_OTP_MRB_LSB, 0x21 },
		{ ICP20100_REG_OTP_MRB_MSB, 0x20 },
		{ ICP20100_REG_OTP_MR_LSB, 0x10 },
		{ ICP20100_REG_OTP_MR_MSB, 0x80 },
	};
	unsigned int offset, gain, hfosc;
	int ret, disable_ret;

	ret = regmap_multi_reg_write(map, otp_setup, ARRAY_SIZE(otp_setup));
	if (ret)
		goto disable;

	ret = icp20100_read_otp(map, ICP20100_OTP_OFFSET, &offset);
	if (ret)
		goto disable;

	ret = icp20100_read_otp(map, ICP20100_OTP_GAIN, &gain);
	if (ret)
		goto disable;

	ret = icp20100_read_otp(map, ICP20100_OTP_HFOSC, &hfosc);

disable:
	/* Step 19: switch OTP off at least 10 us before applying trims. */
	disable_ret = regmap_write(map, ICP20100_REG_OTP_CONFIG1, 0);
	fsleep(10);
	if (ret || disable_ret)
		return ret ?: disable_ret;

	ret = regmap_write_bits(map, ICP20100_REG_TRIM1_MSB,
				ICP20100_PEFE_OFFSET_TRIM, offset);
	if (ret)
		return ret;

	/* Step 21: retain the factory BG_PTAT_TRIM in the low nibble. */
	ret = regmap_write_bits(map, ICP20100_REG_TRIM2_MSB, ICP20100_PEFE_GAIN_TRIM,
				FIELD_PREP(ICP20100_PEFE_GAIN_TRIM, gain));
	if (ret)
		return ret;

	/* DS-000416 section 13.2 reserves bit 7, so preserve its value. */
	return regmap_write_bits(map, ICP20100_REG_TRIM2_LSB,
				 ICP20100_HF_OSC_TRIM, hfosc);
}

static int icp20100_boot(struct regmap *map)
{
	int ret, lock_ret, standby_ret;

	/* DS-000416 section 6.5, steps 5-6: power the OTP domain first. */
	ret = icp20100_set_mode(map, ICP20100_POWER_MODE);
	if (ret)
		return ret;

	fsleep(4 * USEC_PER_MSEC);
	ret = regmap_write(map, ICP20100_REG_MASTER_LOCK, ICP20100_UNLOCK);
	if (!ret)
		ret = icp20100_load_trims(map);

	/* Steps 23-25: relock and enter standby before marking boot done. */
	lock_ret = regmap_write(map, ICP20100_REG_MASTER_LOCK, 0);
	standby_ret = icp20100_set_mode(map, 0);
	if (ret || lock_ret || standby_ret)
		return ret ?: lock_ret ?: standby_ret;

	return regmap_set_bits(map, ICP20100_REG_OTP_STATUS2, ICP20100_BOOT_UP_STATUS);
}

static int icp20100_init(struct regmap *map)
{
	unsigned int value;
	int attempt, ret;

	/* Section 4.1: clock the interface until it acknowledges a write. */
	for (attempt = 0; attempt < ICP20100_WAKE_ATTEMPTS; attempt++) {
		if (attempt)
			fsleep(2 * USEC_PER_MSEC);

		ret = regmap_write(map, ICP20100_REG_MASTER_LOCK, 0);
		if (!ret)
			break;
	}
	if (ret)
		return ret;

	/* Check the part before VERSION can select a trim procedure. */
	ret = regmap_read(map, ICP20100_REG_DEVICE_ID, &value);
	if (ret)
		return ret;
	if (value != ICP20100_DEVICE_ID_VALUE) {
		dev_err(regmap_get_device(map), "Unexpected DEVICE_ID 0x%02x\n", value);
		return -ENODEV;
	}

	ret = regmap_read(map, ICP20100_REG_VERSION, &value);
	if (ret)
		return ret;
	if (value != ICP20100_REV_A && value != ICP20100_REV_B) {
		dev_err(regmap_get_device(map), "Unsupported VERSION 0x%02x\n", value);
		return -ENODEV;
	}

	/* Direct reads poll the FIFO, so keep the interrupt pin inactive. */
	ret = regmap_write(map, ICP20100_REG_INTERRUPT_MASK, ICP20100_INTERRUPT_MASK_ALL);
	if (ret)
		return ret;

	ret = regmap_write(map, ICP20100_REG_INTERRUPT_STATUS,
			   ICP20100_PRESS_DELTA_INT | ICP20100_PRESS_ABS_INT |
			   ICP20100_FIFO_WMK_LOW_INT | ICP20100_FIFO_WMK_HIGH_INT |
			   ICP20100_FIFO_UNDERFLOW_INT | ICP20100_FIFO_OVERFLOW_INT);
	if (ret)
		return ret;

	/* DS-000416 section 6.5: Rev A needs OTP once per power cycle. */
	if (value == ICP20100_REV_A) {
		ret = regmap_read(map, ICP20100_REG_OTP_STATUS2, &value);
		if (ret)
			return ret;
		if (!(value & ICP20100_BOOT_UP_STATUS))
			return icp20100_boot(map);
	}

	return icp20100_set_mode(map, 0);
}

static int icp20100_convert(struct regmap *map, u8 *sample)
{
	unsigned int fill;
	int ret;

	/* Section 6.2.2: a forced Mode 4 conversion returns to standby. */
	ret = icp20100_set_mode(map, FIELD_PREP(ICP20100_MEAS_CONFIG,
						ICP20100_MEAS_MODE4) |
				     ICP20100_FORCED_MEAS_TRIGGER);
	if (ret)
		return ret;

	/* Table 2 gives 25 Hz for the factory Mode 4 configuration. */
	ret = regmap_read_poll_timeout(map, ICP20100_REG_FIFO_FILL, fill,
				       fill & ICP20100_FIFO_LEVEL,
				       USEC_PER_MSEC, 100 * USEC_PER_MSEC);
	if (ret)
		return ret;

	/* Sections 6.7 and 7.1: read both 20-bit words in one burst. */
	return regmap_bulk_read(map, ICP20100_REG_PRESS_DATA_0, sample,
				ICP20100_SAMPLE_BYTES);
}

static int icp20100_measure(struct icp20100_state *st, u8 *sample)
{
	struct regmap *map = st->map;
	int ret;

	if (!st->settled) {
		/*
		 * Stop any prior measurement before flushing stale data on
		 * rebind or after an interrupted transfer (section 6.3).
		 */
		ret = icp20100_set_mode(map, FIELD_PREP(ICP20100_MEAS_CONFIG,
							ICP20100_MEAS_MODE4));
		if (ret)
			return ret;

		/* DS-000416 section 6.3 step 7: wait 10 us before flushing. */
		fsleep(10);
		ret = icp20100_wait_mode_sync(map);
		if (ret)
			return ret;

		ret = regmap_write(map, ICP20100_REG_FIFO_FILL, ICP20100_FIFO_FLUSH);
		if (ret)
			return ret;

		/*
		 * DS-000416 section 6.3: with FIR off, discard the first pair
		 * after changing MEAS_CONFIG. Keep Mode 4 between triggers.
		 */
		ret = icp20100_convert(map, sample);
		if (ret)
			return ret;
	}

	ret = icp20100_convert(map, sample);
	st->settled = !ret;

	return ret;
}

static int icp20100_decode(const u8 *word)
{
	return sign_extend32(get_unaligned_le24(word) & GENMASK(19, 0), 19);
}

static int icp20100_read_sample(struct icp20100_state *st,
				enum iio_chan_type type, int *val)
{
	u8 sample[ICP20100_SAMPLE_BYTES];
	int ret;

	guard(mutex)(&st->lock);
	ret = icp20100_measure(st, sample);
	ret = icp20100_end_sequence(st->map, ret);
	if (ret)
		return ret;

	*val = icp20100_decode(type == IIO_PRESSURE ? sample : sample + 3);

	return IIO_VAL_INT;
}

static int icp20100_read_raw(struct iio_dev *indio_dev,
			     const struct iio_chan_spec *chan,
			     int *val, int *val2, long mask)
{
	/* DS-000416 section 6.7, expressed in kPa and millidegrees C. */
	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		return icp20100_read_sample(iio_priv(indio_dev), chan->type, val);
	case IIO_CHAN_INFO_SCALE:
		if (chan->type == IIO_PRESSURE) {
			*val = 40;
			*val2 = 17;
		} else {
			*val = 65000;
			*val2 = 18;
		}
		return IIO_VAL_FRACTIONAL_LOG2;
	case IIO_CHAN_INFO_OFFSET:
		if (chan->type == IIO_PRESSURE) {
			/* 70 kPa / (40 / 2^17) = 229376 */
			*val = 229376;
			return IIO_VAL_INT;
		}
		/* 25000 mdegC / (65000 / 2^18) = 1310720 / 13 */
		*val = 1310720;
		*val2 = 13;
		return IIO_VAL_FRACTIONAL;
	default:
		return -EINVAL;
	}
}

static const struct iio_info icp20100_info = {
	.read_raw = icp20100_read_raw,
};

static const struct iio_chan_spec icp20100_channels[] = {
	{
		.type = IIO_PRESSURE,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				      BIT(IIO_CHAN_INFO_SCALE) |
				      BIT(IIO_CHAN_INFO_OFFSET),
	},
	{
		.type = IIO_TEMP,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				      BIT(IIO_CHAN_INFO_SCALE) |
				      BIT(IIO_CHAN_INFO_OFFSET),
	},
};

static int icp20100_probe(struct device *dev, struct regmap *map)
{
	static const char * const supplies[] = { "vdd", "vddio" };
	struct icp20100_state *st;
	struct iio_dev *indio_dev;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*st));
	if (!indio_dev)
		return -ENOMEM;

	st = iio_priv(indio_dev);
	st->map = map;

	ret = devm_mutex_init(dev, &st->lock);
	if (ret)
		return ret;

	ret = devm_regulator_bulk_get_enable(dev, ARRAY_SIZE(supplies), supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable supplies\n");

	/* DS-000416 Table 8 gives 2 ms typical power-up time with no maximum. */
	fsleep(5 * USEC_PER_MSEC);

	ret = icp20100_init(map);
	ret = icp20100_end_sequence(map, ret);
	if (ret)
		return dev_err_probe(dev, ret, "Sensor initialization failed\n");

	indio_dev->name = "icp20100";
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->info = &icp20100_info;
	indio_dev->channels = icp20100_channels;
	indio_dev->num_channels = ARRAY_SIZE(icp20100_channels);

	return devm_iio_device_register(dev, indio_dev);
}

static int icp20100_i2c_probe(struct i2c_client *client)
{
	struct regmap *map;
	size_t max_read;

	/* Byte-only SMBus adapters cannot read a coherent sample pair. */
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C) &&
	    !i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_I2C_BLOCK))
		return -EOPNOTSUPP;

	map = devm_regmap_init_i2c(client, &icp20100_regmap_config);
	if (IS_ERR(map))
		return PTR_ERR(map);

	max_read = regmap_get_raw_read_max(map);
	if (max_read && max_read < ICP20100_SAMPLE_BYTES)
		return -EOPNOTSUPP;

	return icp20100_probe(&client->dev, map);
}

static const struct of_device_id icp20100_of_match[] = {
	{ .compatible = "invensense,icp20100" },
	{ }
};
MODULE_DEVICE_TABLE(of, icp20100_of_match);

static const struct i2c_device_id icp20100_id[] = {
	{ .name = "icp20100" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, icp20100_id);

static struct i2c_driver icp20100_driver = {
	.driver = {
		.name = "icp20100",
		.of_match_table = icp20100_of_match,
	},
	.probe = icp20100_i2c_probe,
	.id_table = icp20100_id,
};
module_i2c_driver(icp20100_driver);

MODULE_AUTHOR("Petr Štetiar <petr.stetiar@prplfoundation.org>");
MODULE_DESCRIPTION("InvenSense ICP-20100 pressure and temperature sensor");
MODULE_LICENSE("GPL");
