// SPDX-License-Identifier: GPL-2.0-only
/*
 * QST QMI8658C 6-Axis IMU driver
 *
 * Copyright (C) 2026 NanamiKite <nanami@yosoro.hk>
 *
 * Datasheet:
 * <https://www.qstcorp.com/upload/pdf/202210/13-52-27%20QMI8658C%20Datasheet%20Rev%20A%20%281%29.pdf>
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/device/devres.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/time.h>
#include <linux/types.h>
#include <linux/units.h>

#include <asm/byteorder.h>

#include <linux/iio/iio.h>

#define QMI8658_REG_WHO_AM_I		0x00
#define QMI8658_REG_REVISION_ID		0x01
#define QMI8658_REG_CTRL1		0x02
#define QMI8658_REG_CTRL2		0x03
#define QMI8658_REG_CTRL3		0x04
#define QMI8658_REG_CTRL5		0x06
#define QMI8658_REG_CTRL7		0x08
#define QMI8658_REG_CTRL8		0x09
#define QMI8658_REG_CTRL9		0x0a
#define QMI8658_REG_STATUSINT		0x2d
#define QMI8658_REG_STATUS0		0x2e
#define QMI8658_REG_TEMP_L		0x33
#define QMI8658_REG_AX_L		0x35
#define QMI8658_REG_AY_L		0x37
#define QMI8658_REG_AZ_L		0x39
#define QMI8658_REG_GX_L		0x3b
#define QMI8658_REG_GY_L		0x3d
#define QMI8658_REG_GZ_L		0x3f
#define QMI8658_REG_GZ_H		0x40
#define QMI8658_REG_RESET		0x60

#define QMI8658_CTRL1_ADDR_AI		BIT(6)
#define QMI8658_CTRL1_SENSOR_DISABLE	BIT(0)

#define QMI8658_CTRL2_ACCEL_FS_MASK	GENMASK(6, 4)
#define QMI8658_CTRL2_ACCEL_ODR_MASK	GENMASK(3, 0)

#define QMI8658_CTRL3_GYRO_FS_MASK	GENMASK(6, 4)
#define QMI8658_CTRL3_GYRO_ODR_MASK	GENMASK(3, 0)

#define QMI8658_CTRL7_GYRO_EN		BIT(1)
#define QMI8658_CTRL7_ACCEL_EN		BIT(0)

#define QMI8658_STATUS0_GDA		BIT(1)
#define QMI8658_STATUS0_ADA		BIT(0)
#define QMI8658_STATUS0_DATA_READY	(QMI8658_STATUS0_ADA | QMI8658_STATUS0_GDA)

#define QMI8658_WHO_AM_I_VAL		0x05
#define QMI8658_RESET_CMD		0xb0

#define QMI8658_RESET_DELAY_MS		20
#define QMI8658_READY_POLL_US		(10 * USEC_PER_MSEC)
#define QMI8658_READY_TIMEOUT_US	(500 * USEC_PER_MSEC)

#define QMI8658_TEMP_SENSITIVITY	256
#define QMI8658_ODR_6DOF_MIN_REG	8

#define QMI8658_DEFAULT_ACCEL_FS_IDX	0 /* +/-2 g */
#define QMI8658_DEFAULT_GYRO_FS_IDX	4 /* +/-256 dps */
#define QMI8658_DEFAULT_ODR_IDX		3 /* 224.2 Hz */

struct qmi8658_data {
	struct regmap *regmap;
	struct mutex lock; /* Protect register RMW, readiness sync, and cached state */
	struct iio_mount_matrix orientation;
	unsigned int accel_fs_idx;
	unsigned int gyro_fs_idx;
	unsigned int odr_idx;
	bool ready;
};

/*
 * Accelerometer full-scale sensitivity: 16384, 8192, 4096, 2048 LSB/g.
 * Values in m/s^2 per LSB (9.80665 / sensitivity) in ascending order.
 */
static const int qmi8658_accel_scales[][2] = {
	{ 0, 598550 },	/* +/-2 g */
	{ 0, 1197101 },	/* +/-4 g */
	{ 0, 2394202 },	/* +/-8 g */
	{ 0, 4788403 },	/* +/-16 g */
};

/*
 * Gyroscope full-scale sensitivity: 2048 .. 32 LSB/dps.
 * Values in rad/s per LSB ((pi / 180) / sensitivity) in ascending order.
 */
static const int qmi8658_gyro_scales[][2] = {
	{ 0, 8522 },	/* +/-16 dps */
	{ 0, 17044 },	/* +/-32 dps */
	{ 0, 34088 },	/* +/-64 dps */
	{ 0, 68177 },	/* +/-128 dps */
	{ 0, 136354 },	/* +/-256 dps */
	{ 0, 272708 },	/* +/-512 dps */
	{ 0, 545415 },	/* +/-1024 dps */
};

/*
 * 6DOF Output Data Rates (Hz) in ascending order.
 * Index i maps to register field (QMI8658_ODR_6DOF_MIN_REG - i).
 */
static const int qmi8658_samp_freqs[][2] = {
	{ 28, 25000 },
	{ 56, 50000 },
	{ 112, 100000 },
	{ 224, 200000 },
	{ 448, 400000 },
	{ 896, 800000 },
	{ 1793, 600000 },
	{ 3587, 200000 },
	{ 7174, 400000 },
};

static const struct regmap_range qmi8658_rd_ranges[] = {
	regmap_reg_range(QMI8658_REG_WHO_AM_I, QMI8658_REG_CTRL3),
	regmap_reg_range(QMI8658_REG_CTRL5, QMI8658_REG_CTRL5),
	regmap_reg_range(QMI8658_REG_CTRL7, QMI8658_REG_CTRL9),
	regmap_reg_range(QMI8658_REG_STATUSINT, QMI8658_REG_GZ_H),
};

static const struct regmap_access_table qmi8658_rd_table = {
	.yes_ranges = qmi8658_rd_ranges,
	.n_yes_ranges = ARRAY_SIZE(qmi8658_rd_ranges),
};

static const struct regmap_range qmi8658_wr_ranges[] = {
	regmap_reg_range(QMI8658_REG_CTRL1, QMI8658_REG_CTRL3),
	regmap_reg_range(QMI8658_REG_CTRL5, QMI8658_REG_CTRL5),
	regmap_reg_range(QMI8658_REG_CTRL7, QMI8658_REG_CTRL9),
	regmap_reg_range(QMI8658_REG_RESET, QMI8658_REG_RESET),
};

static const struct regmap_access_table qmi8658_wr_table = {
	.yes_ranges = qmi8658_wr_ranges,
	.n_yes_ranges = ARRAY_SIZE(qmi8658_wr_ranges),
};

static const struct regmap_range qmi8658_volatile_ranges[] = {
	regmap_reg_range(QMI8658_REG_WHO_AM_I, QMI8658_REG_REVISION_ID),
	regmap_reg_range(QMI8658_REG_CTRL9, QMI8658_REG_CTRL9),
	regmap_reg_range(QMI8658_REG_STATUSINT, QMI8658_REG_GZ_H),
	regmap_reg_range(QMI8658_REG_RESET, QMI8658_REG_RESET),
};

static const struct regmap_access_table qmi8658_volatile_table = {
	.yes_ranges = qmi8658_volatile_ranges,
	.n_yes_ranges = ARRAY_SIZE(qmi8658_volatile_ranges),
};

static const struct regmap_config qmi8658_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = QMI8658_REG_RESET,
	.cache_type = REGCACHE_MAPLE,
	.rd_table = &qmi8658_rd_table,
	.wr_table = &qmi8658_wr_table,
	.volatile_table = &qmi8658_volatile_table,
};

static const struct iio_mount_matrix *
qmi8658_get_mount_matrix(const struct iio_dev *indio_dev,
			 const struct iio_chan_spec *chan)
{
	struct qmi8658_data *data = iio_priv(indio_dev);

	return &data->orientation;
}

static const struct iio_chan_spec_ext_info qmi8658_ext_info[] = {
	IIO_MOUNT_MATRIX(IIO_SHARED_BY_DIR, qmi8658_get_mount_matrix),
	{ }
};

#define QMI8658_CHANNEL(_type, _axis, _reg) {				\
	.type = _type,							\
	.modified = 1,							\
	.channel2 = IIO_MOD_##_axis,					\
	.address = _reg,						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),		\
	.info_mask_shared_by_type_available = BIT(IIO_CHAN_INFO_SCALE),	\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
	.info_mask_shared_by_all_available =				\
		BIT(IIO_CHAN_INFO_SAMP_FREQ),				\
	.ext_info = qmi8658_ext_info,					\
}

static const struct iio_chan_spec qmi8658_channels[] = {
	QMI8658_CHANNEL(IIO_ACCEL, X, QMI8658_REG_AX_L),
	QMI8658_CHANNEL(IIO_ACCEL, Y, QMI8658_REG_AY_L),
	QMI8658_CHANNEL(IIO_ACCEL, Z, QMI8658_REG_AZ_L),
	QMI8658_CHANNEL(IIO_ANGL_VEL, X, QMI8658_REG_GX_L),
	QMI8658_CHANNEL(IIO_ANGL_VEL, Y, QMI8658_REG_GY_L),
	QMI8658_CHANNEL(IIO_ANGL_VEL, Z, QMI8658_REG_GZ_L),
	{
		.type = IIO_TEMP,
		.address = QMI8658_REG_TEMP_L,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				      BIT(IIO_CHAN_INFO_SCALE),
	},
};

static int qmi8658_find_table_idx(const int table[][2], size_t len,
				  int val, int val2)
{
	for (size_t i = 0; i < len; i++) {
		if (table[i][0] == val && table[i][1] == val2)
			return i;
	}

	return -EINVAL;
}

static int qmi8658_read_raw_val(struct qmi8658_data *data,
				const struct iio_chan_spec *chan, int *val)
{
	__le16 raw;
	int ret;

	guard(mutex)(&data->lock);

	if (!data->ready) {
		unsigned int status;

		/*
		 * Wait once for both sensors to produce their first sample
		 * after probe; STATUS0 is read-to-clear, so hold data->lock
		 * and do not re-poll on subsequent reads.
		 */
		ret = regmap_read_poll_timeout(data->regmap, QMI8658_REG_STATUS0,
					       status,
					       (status & QMI8658_STATUS0_DATA_READY) ==
					       QMI8658_STATUS0_DATA_READY,
					       QMI8658_READY_POLL_US,
					       QMI8658_READY_TIMEOUT_US);
		if (ret)
			return ret;

		data->ready = true;
	}

	ret = regmap_bulk_read(data->regmap, chan->address, &raw, sizeof(raw));
	if (ret)
		return ret;

	*val = sign_extend32(le16_to_cpu(raw), 15);

	return IIO_VAL_INT;
}

static int qmi8658_read_raw(struct iio_dev *indio_dev,
			    const struct iio_chan_spec *chan,
			    int *val, int *val2, long mask)
{
	struct qmi8658_data *data = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		return qmi8658_read_raw_val(data, chan, val);
	case IIO_CHAN_INFO_SCALE:
		switch (chan->type) {
		case IIO_ACCEL: {
			guard(mutex)(&data->lock);

			*val = qmi8658_accel_scales[data->accel_fs_idx][0];
			*val2 = qmi8658_accel_scales[data->accel_fs_idx][1];

			return IIO_VAL_INT_PLUS_NANO;
		}
		case IIO_ANGL_VEL: {
			guard(mutex)(&data->lock);

			*val = qmi8658_gyro_scales[data->gyro_fs_idx][0];
			*val2 = qmi8658_gyro_scales[data->gyro_fs_idx][1];

			return IIO_VAL_INT_PLUS_NANO;
		}
		case IIO_TEMP:
			*val = MILLI;
			*val2 = QMI8658_TEMP_SENSITIVITY;

			return IIO_VAL_FRACTIONAL;
		default:
			return -EINVAL;
		}
	case IIO_CHAN_INFO_SAMP_FREQ: {
		guard(mutex)(&data->lock);

		*val = qmi8658_samp_freqs[data->odr_idx][0];
		*val2 = qmi8658_samp_freqs[data->odr_idx][1];

		return IIO_VAL_INT_PLUS_MICRO;
	}
	default:
		return -EINVAL;
	}
}

static int qmi8658_set_scale(struct qmi8658_data *data, enum iio_chan_type type,
			     int val, int val2)
{
	unsigned int odr_field;
	int idx, ret;

	switch (type) {
	case IIO_ACCEL: {
		idx = qmi8658_find_table_idx(qmi8658_accel_scales,
					     ARRAY_SIZE(qmi8658_accel_scales),
					     val, val2);
		if (idx < 0)
			return idx;

		guard(mutex)(&data->lock);

		odr_field = QMI8658_ODR_6DOF_MIN_REG - data->odr_idx;
		ret = regmap_write(data->regmap, QMI8658_REG_CTRL2,
				   FIELD_PREP(QMI8658_CTRL2_ACCEL_FS_MASK, idx) |
				   FIELD_PREP(QMI8658_CTRL2_ACCEL_ODR_MASK, odr_field));
		if (ret)
			return ret;

		data->accel_fs_idx = idx;

		return 0;
	}
	case IIO_ANGL_VEL: {
		idx = qmi8658_find_table_idx(qmi8658_gyro_scales,
					     ARRAY_SIZE(qmi8658_gyro_scales),
					     val, val2);
		if (idx < 0)
			return idx;

		guard(mutex)(&data->lock);

		odr_field = QMI8658_ODR_6DOF_MIN_REG - data->odr_idx;
		ret = regmap_write(data->regmap, QMI8658_REG_CTRL3,
				   FIELD_PREP(QMI8658_CTRL3_GYRO_FS_MASK, idx) |
				   FIELD_PREP(QMI8658_CTRL3_GYRO_ODR_MASK, odr_field));
		if (ret)
			return ret;

		data->gyro_fs_idx = idx;

		return 0;
	}
	default:
		return -EINVAL;
	}
}

static int qmi8658_set_samp_freq(struct qmi8658_data *data, int val, int val2)
{
	unsigned int odr_field;
	u8 ctrl[2];
	int idx, ret;

	idx = qmi8658_find_table_idx(qmi8658_samp_freqs,
				     ARRAY_SIZE(qmi8658_samp_freqs),
				     val, val2);
	if (idx < 0)
		return idx;

	odr_field = QMI8658_ODR_6DOF_MIN_REG - idx;

	guard(mutex)(&data->lock);

	ctrl[0] = FIELD_PREP(QMI8658_CTRL2_ACCEL_FS_MASK, data->accel_fs_idx) |
		  FIELD_PREP(QMI8658_CTRL2_ACCEL_ODR_MASK, odr_field);
	ctrl[1] = FIELD_PREP(QMI8658_CTRL3_GYRO_FS_MASK, data->gyro_fs_idx) |
		  FIELD_PREP(QMI8658_CTRL3_GYRO_ODR_MASK, odr_field);

	ret = regmap_bulk_write(data->regmap, QMI8658_REG_CTRL2,
				ctrl, ARRAY_SIZE(ctrl));
	if (ret)
		return ret;

	data->odr_idx = idx;

	return 0;
}

static int qmi8658_write_raw(struct iio_dev *indio_dev,
			     const struct iio_chan_spec *chan,
			     int val, int val2, long mask)
{
	struct qmi8658_data *data = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		return qmi8658_set_scale(data, chan->type, val, val2);
	case IIO_CHAN_INFO_SAMP_FREQ:
		return qmi8658_set_samp_freq(data, val, val2);
	default:
		return -EINVAL;
	}
}

static int qmi8658_write_raw_get_fmt(struct iio_dev *indio_dev,
				     const struct iio_chan_spec *chan,
				     long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		return IIO_VAL_INT_PLUS_NANO;
	case IIO_CHAN_INFO_SAMP_FREQ:
		return IIO_VAL_INT_PLUS_MICRO;
	default:
		return -EINVAL;
	}
}

static int qmi8658_read_avail(struct iio_dev *indio_dev,
			      const struct iio_chan_spec *chan,
			      const int **vals, int *type, int *length,
			      long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		switch (chan->type) {
		case IIO_ACCEL:
			*vals = (const int *)qmi8658_accel_scales;
			*type = IIO_VAL_INT_PLUS_NANO;
			*length = ARRAY_SIZE(qmi8658_accel_scales) * 2;
			return IIO_AVAIL_LIST;
		case IIO_ANGL_VEL:
			*vals = (const int *)qmi8658_gyro_scales;
			*type = IIO_VAL_INT_PLUS_NANO;
			*length = ARRAY_SIZE(qmi8658_gyro_scales) * 2;
			return IIO_AVAIL_LIST;
		default:
			return -EINVAL;
		}
	case IIO_CHAN_INFO_SAMP_FREQ:
		*vals = (const int *)qmi8658_samp_freqs;
		*type = IIO_VAL_INT_PLUS_MICRO;
		*length = ARRAY_SIZE(qmi8658_samp_freqs) * 2;
		return IIO_AVAIL_LIST;
	default:
		return -EINVAL;
	}
}

static const struct iio_info qmi8658_info = {
	.read_raw = qmi8658_read_raw,
	.write_raw = qmi8658_write_raw,
	.write_raw_get_fmt = qmi8658_write_raw_get_fmt,
	.read_avail = qmi8658_read_avail,
};

static void qmi8658_power_down(void *ctx)
{
	struct qmi8658_data *data = ctx;
	struct regmap *map = data->regmap;

	regmap_write(map, QMI8658_REG_CTRL7, 0);
	regmap_write(map, QMI8658_REG_CTRL1, QMI8658_CTRL1_SENSOR_DISABLE);
}

static int qmi8658_chip_init(struct qmi8658_data *data)
{
	struct regmap *map = data->regmap;
	struct device *dev = regmap_get_device(map);
	unsigned int odr_reg;
	unsigned int val;
	int ret;

	odr_reg = QMI8658_ODR_6DOF_MIN_REG - QMI8658_DEFAULT_ODR_IDX;

	ret = regmap_read(map, QMI8658_REG_WHO_AM_I, &val);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read WHO_AM_I register\n");

	if (val != QMI8658_WHO_AM_I_VAL)
		dev_info(dev, "Unexpected WHO_AM_I value: 0x%02x\n", val);

	ret = regmap_read(map, QMI8658_REG_REVISION_ID, &val);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read REVISION_ID register\n");

	dev_dbg(dev, "QMI8658 revision ID: 0x%02x\n", val);

	/*
	 * Ensure the internal 2 MHz oscillator is enabled before soft reset;
	 * otherwise a reset written while SensorDisable=1 stays pending until
	 * CTRL1 clears SensorDisable and then wipes CTRL1 back to 0x20.
	 */
	ret = regmap_clear_bits(map, QMI8658_REG_CTRL1, QMI8658_CTRL1_SENSOR_DISABLE);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable oscillator\n");

	ret = regmap_write(map, QMI8658_REG_RESET, QMI8658_RESET_CMD);
	if (ret)
		return dev_err_probe(dev, ret, "Soft reset failed\n");

	/* Soft reset: ~200 us startup (Section 3.3.1) + max 15 ms init (Table 7, Section 7.4) */
	fsleep(QMI8658_RESET_DELAY_MS * USEC_PER_MSEC);

	ret = regcache_drop_region(map, QMI8658_REG_CTRL1, QMI8658_REG_CTRL8);
	if (ret)
		return ret;

	/* Enable auto-increment and clear default big-endian bit */
	ret = regmap_write(map, QMI8658_REG_CTRL1, QMI8658_CTRL1_ADDR_AI);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to configure CTRL1\n");

	data->accel_fs_idx = QMI8658_DEFAULT_ACCEL_FS_IDX;
	data->gyro_fs_idx = QMI8658_DEFAULT_GYRO_FS_IDX;
	data->odr_idx = QMI8658_DEFAULT_ODR_IDX;

	ret = regmap_write(map, QMI8658_REG_CTRL2,
			   FIELD_PREP(QMI8658_CTRL2_ACCEL_FS_MASK,
				      data->accel_fs_idx) |
			   FIELD_PREP(QMI8658_CTRL2_ACCEL_ODR_MASK, odr_reg));
	if (ret)
		return dev_err_probe(dev, ret, "Failed to configure CTRL2\n");

	ret = regmap_write(map, QMI8658_REG_CTRL3,
			   FIELD_PREP(QMI8658_CTRL3_GYRO_FS_MASK,
				      data->gyro_fs_idx) |
			   FIELD_PREP(QMI8658_CTRL3_GYRO_ODR_MASK, odr_reg));
	if (ret)
		return dev_err_probe(dev, ret, "Failed to configure CTRL3\n");

	/* Enable both accelerometer and gyroscope for consistent 6DOF ODRs */
	ret = regmap_write(map, QMI8658_REG_CTRL7,
			   QMI8658_CTRL7_ACCEL_EN | QMI8658_CTRL7_GYRO_EN);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable sensors\n");

	return 0;
}

static int qmi8658_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct qmi8658_data *data;
	struct iio_dev *indio_dev;
	struct regmap *map;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	map = devm_regmap_init_i2c(client, &qmi8658_regmap_config);
	if (IS_ERR(map))
		return dev_err_probe(dev, PTR_ERR(map), "Failed to initialize regmap\n");

	data = iio_priv(indio_dev);
	data->regmap = map;

	ret = devm_mutex_init(dev, &data->lock);
	if (ret)
		return ret;

	ret = iio_read_mount_matrix(dev, &data->orientation);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read mount matrix\n");

	/* Power VDDIO no later than VDD (Section 3.3.3) */
	ret = devm_regulator_get_enable(dev, "vddio");
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable vddio regulator\n");

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable vdd regulator\n");

	/* POR: ~200 us startup (Section 3.3.1) + max 15 ms init (Table 7, Section 7.4) */
	fsleep(QMI8658_RESET_DELAY_MS * USEC_PER_MSEC);

	ret = qmi8658_chip_init(data);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, qmi8658_power_down, data);
	if (ret)
		return ret;

	indio_dev->name = "qmi8658c";
	indio_dev->info = &qmi8658_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = qmi8658_channels;
	indio_dev->num_channels = ARRAY_SIZE(qmi8658_channels);

	return devm_iio_device_register(dev, indio_dev);
}

static const struct of_device_id qmi8658_of_match[] = {
	{ .compatible = "qstcorp,qmi8658c" },
	{ }
};
MODULE_DEVICE_TABLE(of, qmi8658_of_match);

static const struct i2c_device_id qmi8658_id[] = {
	{ .name = "qmi8658c" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, qmi8658_id);

static struct i2c_driver qmi8658_driver = {
	.driver = {
		.name = "qmi8658",
		.of_match_table = qmi8658_of_match,
	},
	.probe = qmi8658_probe,
	.id_table = qmi8658_id,
};
module_i2c_driver(qmi8658_driver);

MODULE_AUTHOR("NanamiKite <nanami@yosoro.hk>");
MODULE_DESCRIPTION("QST QMI8658C 6-Axis IMU driver");
MODULE_LICENSE("GPL");
