// SPDX-License-Identifier: GPL-2.0-only
/*
 * ams OSRAM TCS3430 ambient light and CIE 1931 XYZ sensor driver
 *
 * Copyright (C) 2026 Robert Ijtsma <robertijtsma@gmail.com>
 *
 * Datasheet:
 *   https://look.ams-osram.com/m/43d518b4cd81e3f2/original/TCS3430-DS000539.pdf
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/dev_printk.h>
#include <linux/device/devres.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>

#include <asm/byteorder.h>

#include <linux/iio/iio.h>
#include <linux/iio/iio-gts-helper.h>

#define TCS3430_REG_ENABLE		0x80
#define   TCS3430_ENABLE_PON		BIT(0)
#define   TCS3430_ENABLE_AEN		BIT(1)
#define TCS3430_REG_ATIME		0x81
#define TCS3430_REG_CFG1		0x90
#define   TCS3430_CFG1_AGAIN_MASK	GENMASK(1, 0)
#define TCS3430_REG_ID			0x92
#define   TCS3430_ID_MASK		GENMASK(7, 2)
#define   TCS3430_ID_VAL		0xdc
#define TCS3430_REG_CH0DATAL		0x94
#define TCS3430_REG_CH1DATAL		0x96
#define TCS3430_REG_CH2DATAL		0x98
#define TCS3430_REG_CH3DATAL		0x9a
#define TCS3430_REG_CH3DATAH		0x9b
#define TCS3430_REG_CFG2		0x9f
#define   TCS3430_CFG2_DEFAULT		0x04
#define   TCS3430_CFG2_HGAIN		BIT(4)
#define TCS3430_REG_CFG3		0xab
#define   TCS3430_CFG3_DEFAULT		0x0c
#define TCS3430_REG_INTENAB		0xdd

#define TCS3430_DEFAULT_GAIN_SEL	3	/* 64x */
#define TCS3430_DEFAULT_ATIME_SEL	71	/* 72 * 2.78 ms = 200.16 ms */

/*
 * Photopic Y channel typical sensitivity from datasheet optical characteristics:
 * ~0.537 counts/lux at AGAIN = 16x and ATIME = 100 ms (36 cycles), giving:
 *   lux/count = 2980 / (gain * integration_time_ms)
 *
 * At minimum gain (1x) and shortest integration time (50.04 ms, 18 cycles):
 *   max_scale = 2980 / 50.04 = 59.552358113 lux/count
 */
#define TCS3430_MAX_SCALE_INT		59
#define TCS3430_MAX_SCALE_NANO		552358113

static const struct iio_gain_sel_pair tcs3430_gain_sel[] = {
	GAIN_SCALE_GAIN(1, 0),
	GAIN_SCALE_GAIN(4, 1),
	GAIN_SCALE_GAIN(16, 2),
	GAIN_SCALE_GAIN(64, 3),
	GAIN_SCALE_GAIN(128, 4),
};

/*
 * Integration time = (ATIME + 1) * 2.78 ms.
 * Default 200.16 ms (72 cycles, ATIME = 71) is placed first so
 * iio_gts_find_gain_time_sel_for_scale() prefers it when possible.
 */
static const struct iio_itime_sel_mul tcs3430_itime_sel[] = {
	GAIN_SCALE_ITIME_US(200160, 71, 4),
	GAIN_SCALE_ITIME_US(100080, 35, 2),
	GAIN_SCALE_ITIME_US(50040, 17, 1),
	GAIN_SCALE_ITIME_US(400320, 143, 8),
};

struct tcs3430_data {
	struct regmap *regmap;
	struct iio_gts gts;
	/* Protects device configuration across multi-register updates */
	struct mutex lock;
	u8 gain_sel;
	u8 atime;
};

static const struct regmap_range tcs3430_volatile_ranges[] = {
	regmap_reg_range(TCS3430_REG_ID, TCS3430_REG_CH3DATAH),
};

static const struct regmap_access_table tcs3430_volatile_table = {
	.yes_ranges = tcs3430_volatile_ranges,
	.n_yes_ranges = ARRAY_SIZE(tcs3430_volatile_ranges),
};

static const struct regmap_config tcs3430_regmap_config = {
	.name = "tcs3430",
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = TCS3430_REG_INTENAB,
	.volatile_table = &tcs3430_volatile_table,
	.cache_type = REGCACHE_MAPLE,
};

static int tcs3430_apply_gain(struct tcs3430_data *data, u8 gain_sel)
{
	struct regmap *map = data->regmap;
	u8 cfg1, cfg2;
	int ret;

	if (gain_sel == 4) {
		cfg1 = FIELD_PREP(TCS3430_CFG1_AGAIN_MASK, 3);
		cfg2 = TCS3430_CFG2_DEFAULT | TCS3430_CFG2_HGAIN;
	} else {
		cfg1 = FIELD_PREP(TCS3430_CFG1_AGAIN_MASK, gain_sel);
		cfg2 = TCS3430_CFG2_DEFAULT;
	}

	ret = regmap_write(map, TCS3430_REG_CFG1, cfg1);
	if (ret)
		return ret;

	ret = regmap_write(map, TCS3430_REG_CFG2, cfg2);
	if (ret)
		return ret;

	data->gain_sel = gain_sel;

	return 0;
}

static int tcs3430_apply_itime(struct tcs3430_data *data, u8 atime)
{
	int ret;

	ret = regmap_write(data->regmap, TCS3430_REG_ATIME, atime);
	if (ret)
		return ret;

	data->atime = atime;

	return 0;
}

static int tcs3430_init_hw(struct tcs3430_data *data)
{
	struct regmap *map = data->regmap;
	int ret;

	ret = regmap_write(map, TCS3430_REG_ENABLE, 0x00);
	if (ret)
		return ret;

	ret = tcs3430_apply_itime(data, data->atime);
	if (ret)
		return ret;

	ret = tcs3430_apply_gain(data, data->gain_sel);
	if (ret)
		return ret;

	ret = regmap_write(map, TCS3430_REG_CFG3, TCS3430_CFG3_DEFAULT);
	if (ret)
		return ret;

	ret = regmap_write(map, TCS3430_REG_INTENAB, 0x00);
	if (ret)
		return ret;

	return regmap_write(map, TCS3430_REG_ENABLE,
			    TCS3430_ENABLE_PON | TCS3430_ENABLE_AEN);
}

static void tcs3430_power_off(void *priv)
{
	struct tcs3430_data *data = priv;

	regmap_write(data->regmap, TCS3430_REG_ENABLE, 0x00);
}

static int tcs3430_read_raw(struct iio_dev *indio_dev,
			    const struct iio_chan_spec *chan,
			    int *val, int *val2, long mask)
{
	struct tcs3430_data *data = iio_priv(indio_dev);
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW: {
		struct regmap *map = data->regmap;
		__le16 raw;

		guard(mutex)(&data->lock);

		ret = regmap_bulk_read(map, chan->address, &raw, sizeof(raw));
		if (ret)
			return ret;

		*val = le16_to_cpu(raw);

		return IIO_VAL_INT;
	}

	case IIO_CHAN_INFO_SCALE: {
		int gain, itime;

		guard(mutex)(&data->lock);

		gain = iio_gts_find_gain_by_sel(&data->gts, data->gain_sel);
		if (gain < 0)
			return gain;

		itime = iio_gts_find_int_time_by_sel(&data->gts, data->atime);
		if (itime < 0)
			return itime;

		ret = iio_gts_get_scale(&data->gts, gain, itime, val, val2);
		if (ret)
			return ret;

		return IIO_VAL_INT_PLUS_NANO;
	}

	case IIO_CHAN_INFO_INT_TIME: {
		int itime;

		guard(mutex)(&data->lock);

		itime = iio_gts_find_int_time_by_sel(&data->gts, data->atime);
		if (itime < 0)
			return itime;

		*val = 0;
		*val2 = itime;

		return IIO_VAL_INT_PLUS_MICRO;
	}

	default:
		return -EINVAL;
	}
}

static int tcs3430_set_scale(struct tcs3430_data *data, int val, int val2)
{
	int gain_sel, time_sel, ret;

	ret = iio_gts_find_gain_sel_for_scale_using_time(&data->gts, data->atime,
							 val, val2, &gain_sel);
	if (ret) {
		ret = iio_gts_find_gain_time_sel_for_scale(&data->gts, val, val2,
							   &gain_sel, &time_sel);
		if (ret)
			return ret;

		ret = tcs3430_apply_itime(data, time_sel);
		if (ret)
			return ret;
	}

	return tcs3430_apply_gain(data, gain_sel);
}

static int tcs3430_set_itime(struct tcs3430_data *data, int val, int val2)
{
	struct device *dev = regmap_get_device(data->regmap);
	int prev_gain, prev_time, new_gain, gain_sel, time_sel, ret;
	bool gain_in_range;

	if (val || !iio_gts_valid_time(&data->gts, val2))
		return -EINVAL;

	prev_time = iio_gts_find_int_time_by_sel(&data->gts, data->atime);
	if (prev_time < 0)
		return prev_time;
	if (prev_time == val2)
		return 0;

	prev_gain = iio_gts_find_gain_by_sel(&data->gts, data->gain_sel);
	if (prev_gain < 0)
		return prev_gain;

	ret = iio_gts_find_new_gain_by_gain_time_min(&data->gts, prev_gain,
						     prev_time, val2,
						     &new_gain, &gain_in_range);
	if (ret)
		return ret;
	if (!gain_in_range)
		dev_dbg(dev, "optimal gain out of range for integration time %d\n", val2);

	time_sel = iio_gts_find_sel_by_int_time(&data->gts, val2);
	if (time_sel < 0)
		return time_sel;

	gain_sel = iio_gts_find_sel_by_gain(&data->gts, new_gain);
	if (gain_sel < 0)
		return gain_sel;

	ret = tcs3430_apply_itime(data, time_sel);
	if (ret)
		return ret;

	return tcs3430_apply_gain(data, gain_sel);
}

static int tcs3430_write_raw(struct iio_dev *indio_dev,
			     const struct iio_chan_spec *chan,
			     int val, int val2, long mask)
{
	struct tcs3430_data *data = iio_priv(indio_dev);

	guard(mutex)(&data->lock);

	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		return tcs3430_set_scale(data, val, val2);
	case IIO_CHAN_INFO_INT_TIME:
		return tcs3430_set_itime(data, val, val2);
	default:
		return -EINVAL;
	}
}

static int tcs3430_write_raw_get_fmt(struct iio_dev *indio_dev,
				     const struct iio_chan_spec *chan,
				     long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		return IIO_VAL_INT_PLUS_NANO;
	case IIO_CHAN_INFO_INT_TIME:
		return IIO_VAL_INT_PLUS_MICRO;
	default:
		return -EINVAL;
	}
}

static int tcs3430_read_avail(struct iio_dev *indio_dev,
			      const struct iio_chan_spec *chan,
			      const int **vals, int *type, int *length,
			      long mask)
{
	struct tcs3430_data *data = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		return iio_gts_all_avail_scales(&data->gts, vals, type, length);
	case IIO_CHAN_INFO_INT_TIME:
		return iio_gts_avail_times(&data->gts, vals, type, length);
	default:
		return -EINVAL;
	}
}

#define TCS3430_INTENSITY_CHANNEL(_mod, _addr) {			\
	.type = IIO_INTENSITY,						\
	.modified = 1,							\
	.channel2 = (_mod),						\
	.address = (_addr),						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SCALE) |		\
				   BIT(IIO_CHAN_INFO_INT_TIME),		\
	.info_mask_shared_by_all_available =				\
		BIT(IIO_CHAN_INFO_SCALE) |				\
		BIT(IIO_CHAN_INFO_INT_TIME),				\
}

static const struct iio_chan_spec tcs3430_channels[] = {
	{
		.type = IIO_LIGHT,
		.address = TCS3430_REG_CH1DATAL,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SCALE) |
					   BIT(IIO_CHAN_INFO_INT_TIME),
		.info_mask_shared_by_all_available =
			BIT(IIO_CHAN_INFO_SCALE) |
			BIT(IIO_CHAN_INFO_INT_TIME),
	},
	TCS3430_INTENSITY_CHANNEL(IIO_MOD_Z, TCS3430_REG_CH0DATAL),
	TCS3430_INTENSITY_CHANNEL(IIO_MOD_Y, TCS3430_REG_CH1DATAL),
	TCS3430_INTENSITY_CHANNEL(IIO_MOD_LIGHT_IR, TCS3430_REG_CH2DATAL),
	TCS3430_INTENSITY_CHANNEL(IIO_MOD_X, TCS3430_REG_CH3DATAL),
};

static const struct iio_info tcs3430_info = {
	.read_raw = tcs3430_read_raw,
	.write_raw = tcs3430_write_raw,
	.write_raw_get_fmt = tcs3430_write_raw_get_fmt,
	.read_avail = tcs3430_read_avail,
};

static int tcs3430_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct tcs3430_data *data;
	struct iio_dev *indio_dev;
	unsigned int dev_id;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable vdd supply\n");

	data = iio_priv(indio_dev);
	data->regmap = devm_regmap_init_i2c(client, &tcs3430_regmap_config);
	if (IS_ERR(data->regmap))
		return dev_err_probe(dev, PTR_ERR(data->regmap),
				     "failed to initialize regmap\n");

	ret = devm_iio_init_iio_gts(dev, TCS3430_MAX_SCALE_INT,
				    TCS3430_MAX_SCALE_NANO,
				    tcs3430_gain_sel,
				    ARRAY_SIZE(tcs3430_gain_sel),
				    tcs3430_itime_sel,
				    ARRAY_SIZE(tcs3430_itime_sel),
				    &data->gts);
	if (ret)
		return ret;

	data->gain_sel = TCS3430_DEFAULT_GAIN_SEL;
	data->atime = TCS3430_DEFAULT_ATIME_SEL;
	i2c_set_clientdata(client, data);

	ret = devm_mutex_init(dev, &data->lock);
	if (ret)
		return ret;

	ret = regmap_read(data->regmap, TCS3430_REG_ID, &dev_id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read device ID\n");
	if ((dev_id & TCS3430_ID_MASK) != TCS3430_ID_VAL)
		dev_info(dev, "unexpected part ID 0x%02x\n", dev_id);

	ret = tcs3430_init_hw(data);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize device\n");

	ret = devm_add_action_or_reset(dev, tcs3430_power_off, data);
	if (ret)
		return ret;

	indio_dev->name = "tcs3430";
	indio_dev->info = &tcs3430_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = tcs3430_channels;
	indio_dev->num_channels = ARRAY_SIZE(tcs3430_channels);

	return devm_iio_device_register(dev, indio_dev);
}

static int tcs3430_suspend(struct device *dev)
{
	struct tcs3430_data *data = i2c_get_clientdata(to_i2c_client(dev));
	struct regmap *map = data->regmap;
	int ret;

	guard(mutex)(&data->lock);

	ret = regmap_write(map, TCS3430_REG_ENABLE, 0x00);
	if (ret)
		return ret;

	regcache_cache_only(map, true);

	return 0;
}

static int tcs3430_resume(struct device *dev)
{
	struct tcs3430_data *data = i2c_get_clientdata(to_i2c_client(dev));
	struct regmap *map = data->regmap;
	int ret;

	guard(mutex)(&data->lock);

	regcache_cache_only(map, false);
	regcache_mark_dirty(map);

	ret = regcache_sync(map);
	if (ret) {
		regcache_cache_only(map, true);
		return ret;
	}

	return regmap_write(map, TCS3430_REG_ENABLE,
			    TCS3430_ENABLE_PON | TCS3430_ENABLE_AEN);
}

static DEFINE_SIMPLE_DEV_PM_OPS(tcs3430_pm_ops, tcs3430_suspend, tcs3430_resume);

static const struct of_device_id tcs3430_of_match[] = {
	{ .compatible = "ams,tcs3430" },
	{ }
};
MODULE_DEVICE_TABLE(of, tcs3430_of_match);

static const struct i2c_device_id tcs3430_id[] = {
	{ .name = "tcs3430" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tcs3430_id);

static struct i2c_driver tcs3430_driver = {
	.driver = {
		.name = "tcs3430",
		.of_match_table = tcs3430_of_match,
		.pm = pm_sleep_ptr(&tcs3430_pm_ops),
	},
	.probe = tcs3430_probe,
	.id_table = tcs3430_id,
};
module_i2c_driver(tcs3430_driver);

MODULE_AUTHOR("Robert Ijtsma <robertijtsma@gmail.com>");
MODULE_DESCRIPTION("ams OSRAM TCS3430 ambient light and CIE 1931 XYZ sensor driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_GTS_HELPER");
