// SPDX-License-Identifier: GPL-2.0

#include <asm/byteorder.h>
#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>

#include <linux/iio/iio.h>

#include "bmi423.h"

#define BMI423_CHIP_ID_REG			0x00
#define   BMI423_CHIP_ID_MASK			GENMASK(7, 0)
#define     BMI423_CHIP_ID_VAL			0xAB

#define BMI423_ERR_REG				0x07
#define   BMI423_ERR_FATAL_MASK			BIT(0)
#define   BMI423_ERR_ACC_CONF_MASK		BIT(5)
#define   BMI423_ERR_GYRO_CONF_MASK		BIT(6)

#define BMI423_STATUS_REG			0x08
#define   BMI423_STATUS_CMD_RDY_MASK		BIT(1)
#define   BMI423_STATUS_POR_MASK		BIT(7)

#define BMI423_FILTER_CONF_REG			0x25
#define   BMI423_ACC_FILTER_TYPE_MASK		GENMASK(1, 0)
#define   BMI423_GYRO_FILTER_TYPE_MASK		GENMASK(9, 8)
#define     BMI423_FILTER_3RD_IIR		0x3

/* Accelerometer/Gyro data register */
#define BMI423_ACC_DATA_X_LSB_REG		0x09
#define BMI423_GYRO_DATA_X_LSB_REG		0x0F

/*
 * Hardware sign-extends 24-bit samples to 32 bits, so the invalid
 * sample (0x800000) reads as 0xff800000 (datasheet sections 5.6.1, 5.6.2).
 */
#define     BMI423_INVALID_SAMPLE		0xFF800000

/* Accelerometer/Gyro config register */
#define BMI423_ACC_CONF_REG			0x26
#define BMI423_GYRO_CONF_REG			0x27
#define   BMI423_ACC_GYRO_CONF_MODE_MASK	GENMASK(15, 13)
#define     BMI423_PWR_MODE_HP			0x7
#define   BMI423_ACC_GYRO_CONF_RANGE_MASK	GENMASK(6, 4)
#define     BMI423_ACC_RANGE_8G			0x2
#define     BMI423_GYRO_RANGE_4000		0x5
#define   BMI423_ACC_GYRO_CONF_ODR_MASK		GENMASK(3, 0)
#define     BMI423_ODR_200HZ			0x9

/*
 * Scale factors for 24-bit samples (datasheet Tables 4 and 7).
 * Accel (+/-8 g)      9.80665 / 1048576 * 1e9   = 9352 nm/s²/LSB
 * Gyro (+/-4000 dps)  (pi / 180) / 2097.152 * 1e9 = 8322 nrad/s/LSB
 */
#define BMI423_ACC_SCALE_NANO			9352
#define BMI423_GYRO_SCALE_NANO			8322

#define BMI423_CMD_REG				0x7E
#define     BMI423_RST_VAL			0xDEAF

/*
 * Typical time until the serial interface is ready after power-on
 * or soft reset (datasheet Table 2 and section 5.11.5).
 */
#define BMI423_RESET_DELAY_US 1200

struct bmi423_data {
	struct regmap *regmap;
};

const struct regmap_config bmi423_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.val_format_endian = REGMAP_ENDIAN_LITTLE,
	.max_register = BMI423_CMD_REG,
};
EXPORT_SYMBOL_NS_GPL(bmi423_regmap_config, "IIO_BMI423");

#define BMI423_ACCEL_CHANNEL(_axis) {					\
	.type = IIO_ACCEL,						\
	.modified = 1,							\
	.channel2 = IIO_MOD_##_axis,					\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),		\
}

#define BMI423_GYRO_CHANNEL(_axis) {					\
	.type = IIO_ANGL_VEL,						\
	.modified = 1,							\
	.channel2 = IIO_MOD_##_axis,					\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),		\
}

static const struct iio_chan_spec bmi423_channels[] = {
	BMI423_ACCEL_CHANNEL(X),
	BMI423_ACCEL_CHANNEL(Y),
	BMI423_ACCEL_CHANNEL(Z),
	BMI423_GYRO_CHANNEL(X),
	BMI423_GYRO_CHANNEL(Y),
	BMI423_GYRO_CHANNEL(Z),
};

static int bmi423_get_data(struct bmi423_data *data, int chan_type, int axis,
			   int *val)
{
	__le32 raw;
	u8 reg;
	u32 sample;
	int ret;

	switch (chan_type) {
	case IIO_ACCEL:
		reg = BMI423_ACC_DATA_X_LSB_REG + (axis - IIO_MOD_X) * 2;
		break;
	case IIO_ANGL_VEL:
		reg = BMI423_GYRO_DATA_X_LSB_REG + (axis - IIO_MOD_X) * 2;
		break;
	default:
		return -EINVAL;
	}

	ret = regmap_raw_read(data->regmap, reg, &raw, sizeof(raw));
	if (ret)
		return ret;

	sample = le32_to_cpu(raw);
	if (sample == BMI423_INVALID_SAMPLE)
		return -EAGAIN;

	*val = (s32)sample;

	return 0;
}

static int bmi423_read_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan, int *val,
			   int *val2, long mask)
{
	struct bmi423_data *data = iio_priv(indio_dev);
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		ret = bmi423_get_data(data, chan->type, chan->channel2, val);
		if (ret)
			return ret;
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		*val = 0;
		*val2 = chan->type == IIO_ACCEL ? BMI423_ACC_SCALE_NANO :
						BMI423_GYRO_SCALE_NANO;
		return IIO_VAL_INT_PLUS_NANO;
	default:
		return -EINVAL;
	}
}

static const struct iio_info bmi423_info = {
	.read_raw = bmi423_read_raw,
};

static void bmi423_disable(void *data_ptr)
{
	struct bmi423_data *data = data_ptr;
	int ret;

	ret = regmap_write(data->regmap, BMI423_CMD_REG, BMI423_RST_VAL);
	if (ret)
		dev_warn(regmap_get_device(data->regmap),
			 "Failed to reset device (%pe)\n", ERR_PTR(ret));
}

static int bmi423_init(struct bmi423_data *data)
{
	int ret;
	unsigned int val, chip_id;
	struct device *dev = regmap_get_device(data->regmap);

	ret = regmap_read(data->regmap, BMI423_CHIP_ID_REG, &val);
	if (ret)
		return ret;

	chip_id = FIELD_GET(BMI423_CHIP_ID_MASK, val);
	if (chip_id != BMI423_CHIP_ID_VAL)
		dev_info(dev, "Unknown chip id: 0x%04x\n", chip_id);

	/*
	 * Perform soft reset to make sure the device is in a known state after
	 * start up.
	 */
	ret = regmap_write(data->regmap, BMI423_CMD_REG, BMI423_RST_VAL);
	if (ret)
		return ret;

	fsleep(BMI423_RESET_DELAY_US);

	ret = regmap_read(data->regmap, BMI423_ERR_REG, &val);
	if (ret)
		return ret;
	if (FIELD_GET(BMI423_ERR_FATAL_MASK, val)) {
		dev_err(dev, "Device failed to boot\n");
		return -ENODEV;
	}

	ret = regmap_read(data->regmap, BMI423_STATUS_REG, &val);
	if (ret)
		return ret;
	if (!FIELD_GET(BMI423_STATUS_POR_MASK, val) ||
	    !FIELD_GET(BMI423_STATUS_CMD_RDY_MASK, val))
		return -ENODEV;

	return 0;
}

static int bmi423_configure_imu(struct bmi423_data *data)
{
	int ret;
	unsigned int val, error;
	struct device *dev = regmap_get_device(data->regmap);

	/*
	 * Per datasheet section 5.6.3, FILTER_CONF changes only take effect
	 * after a subsequent write to ACC_CONF or GYR_CONF.
	 */
	val = FIELD_PREP(BMI423_GYRO_FILTER_TYPE_MASK, BMI423_FILTER_3RD_IIR) |
	      FIELD_PREP(BMI423_ACC_FILTER_TYPE_MASK, BMI423_FILTER_3RD_IIR);
	ret = regmap_update_bits(data->regmap, BMI423_FILTER_CONF_REG,
				 BMI423_GYRO_FILTER_TYPE_MASK |
				 BMI423_ACC_FILTER_TYPE_MASK,
				 val);
	if (ret)
		return ret;

	val = FIELD_PREP(BMI423_ACC_GYRO_CONF_MODE_MASK, BMI423_PWR_MODE_HP) |
	      FIELD_PREP(BMI423_ACC_GYRO_CONF_RANGE_MASK, BMI423_ACC_RANGE_8G) |
	      FIELD_PREP(BMI423_ACC_GYRO_CONF_ODR_MASK, BMI423_ODR_200HZ);
	ret = regmap_write(data->regmap, BMI423_ACC_CONF_REG, val);
	if (ret)
		return ret;

	val = FIELD_PREP(BMI423_ACC_GYRO_CONF_MODE_MASK, BMI423_PWR_MODE_HP) |
	      FIELD_PREP(BMI423_ACC_GYRO_CONF_RANGE_MASK, BMI423_GYRO_RANGE_4000) |
	      FIELD_PREP(BMI423_ACC_GYRO_CONF_ODR_MASK, BMI423_ODR_200HZ);
	ret = regmap_write(data->regmap, BMI423_GYRO_CONF_REG, val);
	if (ret)
		return ret;

	ret = regmap_read(data->regmap, BMI423_ERR_REG, &error);
	if (ret)
		return ret;
	if (error & BMI423_ERR_ACC_CONF_MASK)
		dev_err(dev, "Invalid accelerometer configuration\n");
	if (error & BMI423_ERR_GYRO_CONF_MASK)
		dev_err(dev, "Invalid gyroscope configuration\n");
	if (FIELD_GET(BMI423_ERR_ACC_CONF_MASK, error) ||
	    FIELD_GET(BMI423_ERR_GYRO_CONF_MASK, error))
		return -EIO;

	return 0;
}

int bmi423_core_probe(struct device *dev, struct regmap *regmap)
{
	static const char * const regulator_names[] = { "vdd", "vddio" };
	struct iio_dev *indio_dev;
	struct bmi423_data *data;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	ret = devm_regulator_bulk_get_enable(dev, ARRAY_SIZE(regulator_names),
					     regulator_names);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable regulators\n");

	fsleep(BMI423_RESET_DELAY_US);

	data = iio_priv(indio_dev);
	data->regmap = regmap;

	ret = bmi423_init(data);
	if (ret)
		return dev_err_probe(dev, ret, "Init failed\n");

	ret = devm_add_action_or_reset(dev, bmi423_disable, data);
	if (ret)
		return ret;

	ret = bmi423_configure_imu(data);
	if (ret)
		return dev_err_probe(dev, ret, "Init configure imu failed\n");

	indio_dev->name = "bmi423";
	indio_dev->info = &bmi423_info;
	indio_dev->channels = bmi423_channels;
	indio_dev->num_channels = ARRAY_SIZE(bmi423_channels);
	indio_dev->modes = INDIO_DIRECT_MODE;

	return devm_iio_device_register(dev, indio_dev);
}
EXPORT_SYMBOL_NS_GPL(bmi423_core_probe, "IIO_BMI423");

MODULE_DESCRIPTION("Bosch BMI423 IMU driver");
MODULE_AUTHOR("Zhang Zichun <zichun.zhang.dev@gmail.com>");
MODULE_LICENSE("GPL");
