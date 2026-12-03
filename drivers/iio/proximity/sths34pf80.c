// SPDX-License-Identifier: GPL-2.0-only
/*
 * STMicroelectronics STHS34PF80 presence and motion sensor driver
 *
 * Copyright (c) 2026 Donggeun Yoo <donggeunyoo.kernel@gmail.com>
 *
 * Datasheet: https://www.st.com/resource/en/datasheet/sths34pf80.pdf
 * Application note: https://www.st.com/resource/en/application_note/an5867-sths34pf80-lowpower-highsensitivity-infrared-ir-sensor-for-presence-and-motion-detection-stmicroelectronics.pdf
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/time.h>
#include <linux/types.h>
#include <linux/units.h>

#include <asm/byteorder.h>

#include <linux/iio/iio.h>

#define STHS34PF80_REG_WHO_AM_I		0x0f
#define STHS34PF80_WHO_AM_I_VAL		0xd3

#define STHS34PF80_REG_SENS_DATA	0x1d

#define STHS34PF80_REG_CTRL1		0x20
#define STHS34PF80_CTRL1_BDU		BIT(4)
#define STHS34PF80_CTRL1_ODR		GENMASK(3, 0)
#define STHS34PF80_CTRL1_ODR_POWER_DOWN	0

#define STHS34PF80_REG_CTRL2		0x21
#define STHS34PF80_CTRL2_BOOT		BIT(7)
#define STHS34PF80_CTRL2_ONE_SHOT	BIT(0)

#define STHS34PF80_REG_STATUS		0x23
#define STHS34PF80_REG_TOBJECT_L	0x26
#define STHS34PF80_REG_TAMBIENT_L	0x28
#define STHS34PF80_REG_TAMB_SHOCK_H	0x3f

/* The boot procedure takes 2.5ms (AN5867 section 5) */
#define STHS34PF80_BOOT_TIME_US		2500

/* One-shot conversion takes 5.5ms to 252ms (AN5867 Table 6) */
#define STHS34PF80_ONE_SHOT_POLL_US	(2 * USEC_PER_MSEC)
#define STHS34PF80_ONE_SHOT_TIMEOUT_US	(300 * USEC_PER_MSEC)

/* SENS_DATA to sensitivity in LSB/degC (AN5867 4.5.1) */
#define STHS34PF80_SENS_STEP		16
#define STHS34PF80_SENS_BASE		2048

#define STHS34PF80_TAMBIENT_LSB_PER_DEG	100

/* 0 degC and the sensitivity calibration point, 24 degC (AN5867 4.5.1) */
#define STHS34PF80_ZERO_CELSIUS_CK	(-ABSOLUTE_ZERO_MILLICELSIUS * \
					 STHS34PF80_TAMBIENT_LSB_PER_DEG / \
					 MILLIDEGREE_PER_DEGREE)
#define STHS34PF80_SENS_CAL_TEMP_CK	(STHS34PF80_ZERO_CELSIUS_CK + \
					 24 * STHS34PF80_TAMBIENT_LSB_PER_DEG)

struct sths34pf80_data {
	struct regmap *regmap;
	/* Serializes access to the device */
	struct mutex lock;
	unsigned int sensitivity;
};

static bool sths34pf80_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case STHS34PF80_REG_CTRL2:
	case STHS34PF80_REG_STATUS ... STHS34PF80_REG_TAMB_SHOCK_H:
		return true;
	default:
		return false;
	}
}

static bool sths34pf80_writeable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case STHS34PF80_REG_CTRL1:
	case STHS34PF80_REG_CTRL2:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config sths34pf80_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = STHS34PF80_REG_TAMB_SHOCK_H,
	.writeable_reg = sths34pf80_writeable_reg,
	.volatile_reg = sths34pf80_volatile_reg,
	.cache_type = REGCACHE_MAPLE,
};

static const struct iio_chan_spec sths34pf80_channels[] = {
	{
		.type = IIO_TEMP,
		.modified = 1,
		.channel2 = IIO_MOD_TEMP_AMBIENT,
		.address = STHS34PF80_REG_TAMBIENT_L,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				      BIT(IIO_CHAN_INFO_SCALE),
	},
	{
		.type = IIO_TEMP,
		.modified = 1,
		.channel2 = IIO_MOD_TEMP_OBJECT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	},
};

static int sths34pf80_one_shot(struct sths34pf80_data *data)
{
	struct regmap *map = data->regmap;
	unsigned int ctrl2;
	int ret;

	ret = regmap_set_bits(map, STHS34PF80_REG_CTRL2,
			      STHS34PF80_CTRL2_ONE_SHOT);
	if (ret)
		return ret;

	return regmap_read_poll_timeout(map, STHS34PF80_REG_CTRL2, ctrl2,
					!(ctrl2 & STHS34PF80_CTRL2_ONE_SHOT),
					STHS34PF80_ONE_SHOT_POLL_US,
					STHS34PF80_ONE_SHOT_TIMEOUT_US);
}

static int sths34pf80_read_s16(struct sths34pf80_data *data, unsigned int reg,
			       int *val)
{
	struct regmap *map = data->regmap;
	__le16 raw;
	int ret;

	ret = regmap_bulk_read(map, reg, &raw, sizeof(raw));
	if (ret)
		return ret;

	*val = (s16)le16_to_cpu(raw);

	return 0;
}

static int sths34pf80_read_channel(struct sths34pf80_data *data,
				   unsigned int reg, int *val)
{
	int ret;

	guard(mutex)(&data->lock);

	ret = sths34pf80_one_shot(data);
	if (ret)
		return ret;

	return sths34pf80_read_s16(data, reg, val);
}

/*
 * TOBJECT = sigma * (T_obj^4 - T_amb^4) and SENS = 4 * sigma * T_cal^3
 * (AN5867 4.5.1), solved for T_obj in centikelvin.
 */
static int sths34pf80_calc_object_temp(struct sths34pf80_data *data,
				       int tobject, int tambient, int *val)
{
	s64 tamb = tambient + STHS34PF80_ZERO_CELSIUS_CK;
	u64 cal = STHS34PF80_SENS_CAL_TEMP_CK;
	u64 tamb4, tobj4, scale;
	s64 delta;
	int tobj;

	tamb4 = tamb * tamb;
	tamb4 *= tamb4;

	scale = div_u64(4 * cal * cal * cal * STHS34PF80_TAMBIENT_LSB_PER_DEG,
			data->sensitivity);

	if (check_mul_overflow(tobject, scale, &delta) ||
	    check_add_overflow(tamb4, delta, &tobj4))
		return -ERANGE;

	tobj = int_sqrt64(int_sqrt64(tobj4));
	*val = (tobj - STHS34PF80_ZERO_CELSIUS_CK) *
	       (MILLIDEGREE_PER_DEGREE / STHS34PF80_TAMBIENT_LSB_PER_DEG);

	return 0;
}

static int sths34pf80_read_object(struct sths34pf80_data *data, int *val)
{
	struct regmap *map = data->regmap;
	int tobject, tambient;
	/* TOBJECT and TAMBIENT are adjacent */
	__le16 raw[2];
	int ret;

	guard(mutex)(&data->lock);

	ret = sths34pf80_one_shot(data);
	if (ret)
		return ret;

	ret = regmap_bulk_read(map, STHS34PF80_REG_TOBJECT_L, raw, sizeof(raw));
	if (ret)
		return ret;

	tobject = (s16)le16_to_cpu(raw[0]);
	tambient = (s16)le16_to_cpu(raw[1]);

	return sths34pf80_calc_object_temp(data, tobject, tambient, val);
}

static int sths34pf80_read_raw(struct iio_dev *indio_dev,
			       struct iio_chan_spec const *chan,
			       int *val, int *val2, long mask)
{
	struct sths34pf80_data *data = iio_priv(indio_dev);
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW: {
		IIO_DEV_ACQUIRE_DIRECT_MODE(indio_dev, claim);
		if (IIO_DEV_ACQUIRE_FAILED(claim))
			return -EBUSY;

		ret = sths34pf80_read_channel(data, chan->address, val);
		if (ret)
			return ret;

		return IIO_VAL_INT;
	}
	case IIO_CHAN_INFO_PROCESSED: {
		IIO_DEV_ACQUIRE_DIRECT_MODE(indio_dev, claim);
		if (IIO_DEV_ACQUIRE_FAILED(claim))
			return -EBUSY;

		ret = sths34pf80_read_object(data, val);
		if (ret)
			return ret;

		return IIO_VAL_INT;
	}
	case IIO_CHAN_INFO_SCALE:
		*val = MILLIDEGREE_PER_DEGREE / STHS34PF80_TAMBIENT_LSB_PER_DEG;
		return IIO_VAL_INT;
	default:
		return -EINVAL;
	}
}

static const struct iio_info sths34pf80_info = {
	.read_raw = sths34pf80_read_raw,
};

static int sths34pf80_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sths34pf80_data *data;
	struct iio_dev *indio_dev;
	unsigned int sens_data;
	struct regmap *regmap;
	unsigned int whoami;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);

	ret = devm_mutex_init(dev, &data->lock);
	if (ret)
		return ret;

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable vdd\n");

	fsleep(STHS34PF80_BOOT_TIME_US);

	regmap = devm_regmap_init_i2c(client, &sths34pf80_regmap_config);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap),
				     "Failed to init regmap\n");

	data->regmap = regmap;

	ret = regmap_read(regmap, STHS34PF80_REG_WHO_AM_I, &whoami);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read WHO_AM_I\n");

	if (whoami != STHS34PF80_WHO_AM_I_VAL)
		dev_info(dev, "Unknown WHO_AM_I: 0x%02x\n", whoami);

	ret = regmap_write(regmap, STHS34PF80_REG_CTRL2, STHS34PF80_CTRL2_BOOT);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to reboot\n");

	fsleep(STHS34PF80_BOOT_TIME_US);

	ret = regmap_update_bits(regmap, STHS34PF80_REG_CTRL1,
				 STHS34PF80_CTRL1_BDU | STHS34PF80_CTRL1_ODR,
				 STHS34PF80_CTRL1_BDU |
				 FIELD_PREP(STHS34PF80_CTRL1_ODR,
					    STHS34PF80_CTRL1_ODR_POWER_DOWN));
	if (ret)
		return dev_err_probe(dev, ret, "Failed to set CTRL1\n");

	ret = regmap_read(regmap, STHS34PF80_REG_SENS_DATA, &sens_data);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read SENS_DATA\n");

	data->sensitivity = (s8)sens_data * STHS34PF80_SENS_STEP +
			    STHS34PF80_SENS_BASE;
	if (!data->sensitivity)
		return dev_err_probe(dev, -EINVAL, "Invalid sensitivity\n");

	dev_dbg(dev, "Sensitivity: %u LSB/degC\n", data->sensitivity);

	indio_dev->name = "sths34pf80";
	indio_dev->info = &sths34pf80_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = sths34pf80_channels;
	indio_dev->num_channels = ARRAY_SIZE(sths34pf80_channels);

	return devm_iio_device_register(dev, indio_dev);
}

static const struct of_device_id sths34pf80_of_match[] = {
	{ .compatible = "st,sths34pf80" },
	{ }
};
MODULE_DEVICE_TABLE(of, sths34pf80_of_match);

static const struct i2c_device_id sths34pf80_id[] = {
	{ .name = "sths34pf80" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sths34pf80_id);

static struct i2c_driver sths34pf80_driver = {
	.driver = {
		.name = "sths34pf80",
		.of_match_table = sths34pf80_of_match,
	},
	.probe = sths34pf80_probe,
	.id_table = sths34pf80_id,
};
module_i2c_driver(sths34pf80_driver);

MODULE_AUTHOR("Donggeun Yoo <donggeunyoo.kernel@gmail.com>");
MODULE_DESCRIPTION("STMicroelectronics STHS34PF80 presence and motion sensor driver");
MODULE_LICENSE("GPL");
