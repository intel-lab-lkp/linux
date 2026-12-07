// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ICT-1531x 3-axis compass driver
 *
 * Copyright (C) 2024 InvenSense, Inc.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>

#include <linux/iio/buffer.h>
#include <linux/iio/iio.h>
#include <linux/iio/sw_trigger.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/trigger.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>

/* register definitions */
#define ICT1531X_REG_MANU_ID		0x00
#define ICT1531X_REG_CHIP_ID		0x01
#define ICT1531X_REG_MODE_CTRL		0x04
#define ICT1531X_REG_MODE_STATUS	0x05
#define ICT1531X_REG_STATUS		0x06
#define ICT1531X_REG_FRAME_CNT		0x07
#define ICT1531X_REG_TEMP_DATA		0x08
#define ICT1531X_REG_MAG_X_DATA		0x0A
#define ICT1531X_REG_MAG_Y_DATA		0x0C
#define ICT1531X_REG_MAG_Z_DATA		0x0E
#define ICT1531X_REG_SEQ_CTRL		0x7C
#define ICT1531X_REG_GLOBAL_LOCK	0x7F

/* register values */
#define ICT1531X_MANUFACTURER_ID	0xE7
#define ICT1531X_CHIP_ID		0x45
#define ICT1531X_MODE_CTRL_MODE(_val)	FIELD_PREP(GENMASK(1, 0), _val)
#define ICT1531X_MODE_CTRL_ODR(_val)	FIELD_PREP(GENMASK(6, 4), _val)
#define ICT1531X_STATUS_DATA_READY	BIT(0)
#define ICT1531X_FRAME_CNT_GET(_val)	FIELD_GET(GENMASK(2, 0), _val)
#define ICT1531X_SEQ_CTRL_SOFT_RESET	BIT(7)
#define ICT1531X_LOCK_UNLOCK_VAL	0xCA

/* vdd rise + bootup time = 5ms */
#define ICT1531X_POWER_UP_TIME_US	5000
#define ICT1531X_MEASUREMENT_TIME_US	3355

#define ICT1531X_TEMP_OFFSET_UDEGC	(25 * 1000000)
#define ICT1531X_TEMP_SENS_UDEGC	6250
/* 0.075 uT resoluton to micro Gauss */
#define ICT1531X_RAW_TO_MICRO_GAUSS	750

enum ict1531x_mode_ctrl_mode {
	ICT1531X_MODE_CTRL_MODE_SLEEP,
	ICT1531X_MODE_CTRL_MODE_PULSED,
	ICT1531X_MODE_CTRL_MODE_SINGLE,
	ICT1531X_MODE_CTRL_MODE_MRM,
};

enum ict1531x_mode_ctrl_odr {
	ICT1531X_MODE_CTRL_ODR_100Hz,
	ICT1531X_MODE_CTRL_ODR_50HZ,
	ICT1531X_MODE_CTRL_ODR_20HZ,
	ICT1531X_MODE_CTRL_ODR_10HZ,
	ICT1531X_MODE_CTRL_ODR_5HZ,
	ICT1531X_MODE_CTRL_ODR_320HZ,
	ICT1531X_MODE_CTRL_ODR_200HZ,
};

enum ict1531x_scan {
	ICT1531X_SCAN_TEMP,
	ICT1531X_SCAN_MAG_X,
	ICT1531X_SCAN_MAG_Y,
	ICT1531X_SCAN_MAG_Z,
	ICT1531X_SCAN_TIMESTAMP,
};

struct ict1531x_data {
	u8 frame_cnt;
	__le16 data[4];
} __packed;

struct ict1531x_state {
	struct regmap *map;
	struct mutex lock;
	struct regulator *vdd;
	struct iio_mount_matrix orientation;
	struct iio_sw_trigger *sw_trig;
	int odr;
	int frame_cnt;
	struct ict1531x_data sample __aligned(IIO_DMA_MINALIGN);
};

static int ict1531x_do_mrm(struct ict1531x_state *st)
{
	unsigned int reg_val;
	int ret;

	reg_val = ICT1531X_MODE_CTRL_MODE(ICT1531X_MODE_CTRL_MODE_MRM);
	ret = regmap_write(st->map, ICT1531X_REG_MODE_CTRL, reg_val);
	if (ret)
		return ret;

	/* wait 10 us and go back to sleep */
	fsleep(10);

	reg_val = ICT1531X_MODE_CTRL_MODE(ICT1531X_MODE_CTRL_MODE_SLEEP);
	return regmap_write(st->map, ICT1531X_REG_MODE_CTRL, reg_val);
}

static int ict1531x_do_single_meas(struct ict1531x_state *st)
{
	unsigned int reg_val;
	int ret;

	reg_val = ICT1531X_MODE_CTRL_MODE(ICT1531X_MODE_CTRL_MODE_SINGLE);
	ret = regmap_write(st->map, ICT1531X_REG_MODE_CTRL, reg_val);
	if (ret)
		return ret;

	fsleep(ICT1531X_MEASUREMENT_TIME_US);

	return 0;
}

static int ict1531x_start_pulsed(struct ict1531x_state *st)
{
	unsigned int val;

	val = ICT1531X_MODE_CTRL_MODE(ICT1531X_MODE_CTRL_MODE_PULSED) |
		      ICT1531X_MODE_CTRL_ODR(st->odr);
	return regmap_write(st->map, ICT1531X_REG_MODE_CTRL, val);
}

static irqreturn_t ict1531x_read_data(int irq, void *handle)
{
	struct iio_poll_func *pf = handle;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct ict1531x_state *st = iio_priv(indio_dev);
	int frame_cnt;
	struct {
		__le16 data[4];
		aligned_s64 ts;
	} buffer = { };
	int ret;

	guard(mutex)(&st->lock);

	/* launch single measurement if pulsed mode off */
	if (st->odr < 0) {
		ret = ict1531x_do_single_meas(st);
		if (ret) {
			dev_err(regmap_get_device(st->map), "single measurement error %d\n", ret);
			goto exit;
		}
	}

	ret = regmap_bulk_read(st->map, ICT1531X_REG_FRAME_CNT, &st->sample, sizeof(st->sample));
	if (ret) {
		dev_err(regmap_get_device(st->map), "data read error %d\n", ret);
		goto exit;
	}

	frame_cnt = ICT1531X_FRAME_CNT_GET(st->sample.frame_cnt);
	/* check only if this is not the first value */
	if (st->frame_cnt >= 0) {
		if (st->frame_cnt == frame_cnt) {
			dev_dbg(regmap_get_device(st->map), "data not updated\n");
			goto exit;
		}
		st->frame_cnt = (st->frame_cnt + 1) % 8;
		if (frame_cnt != st->frame_cnt)
			dev_warn_ratelimited(regmap_get_device(st->map), "data frames lost, cnt=%d prev_cnt=%d\n",
					     frame_cnt, st->frame_cnt);
	}
	st->frame_cnt = frame_cnt;

	memcpy(&buffer.data, &st->sample.data, sizeof(buffer.data));
	iio_push_to_buffers_with_ts(indio_dev, &buffer, sizeof(buffer), pf->timestamp);

exit:
	iio_trigger_notify_done(indio_dev->trig);
	return IRQ_HANDLED;
}

static int ict1531x_read_axis(struct iio_dev *indio_dev, unsigned int reg, int *val)
{
	struct ict1531x_state *st = iio_priv(indio_dev);
	__le16 data;
	int ret;

	scoped_guard(mutex, &st->lock) {
		ret = ict1531x_do_single_meas(st);
		if (ret)
			return ret;
		ret = regmap_bulk_read(st->map, reg, &data, sizeof(data));
		if (ret)
			return ret;
	}

	*val = (s16)le16_to_cpu(data);

	return IIO_VAL_INT;
}

static int ict1531x_read_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan,
			     int *val, int *val2,
			     long mask)
{
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (!iio_device_claim_direct(indio_dev))
			return -EBUSY;
		ret = ict1531x_read_axis(indio_dev, chan->address, val);
		iio_device_release_direct(indio_dev);
		return ret;
	case IIO_CHAN_INFO_OFFSET:
		if (chan->type == IIO_TEMP) {
			*val = ICT1531X_TEMP_OFFSET_UDEGC / ICT1531X_TEMP_SENS_UDEGC;
			*val2 = 0;
			return IIO_VAL_INT;
		}
		break;
	case IIO_CHAN_INFO_SCALE:
		if (chan->type == IIO_TEMP) {
			*val = ICT1531X_TEMP_SENS_UDEGC / 1000;
			*val2 = (ICT1531X_TEMP_SENS_UDEGC % 1000) * 1000;
			return IIO_VAL_INT_PLUS_MICRO;
		} else if (chan->type == IIO_MAGN) {
			*val = 0;
			*val2 = ICT1531X_RAW_TO_MICRO_GAUSS;
			return IIO_VAL_INT_PLUS_MICRO;
		}
		break;
	}

	return -EINVAL;
}

static const struct iio_mount_matrix *
ict1531x_get_mount_matrix(const struct iio_dev *indio_dev,
			  const struct iio_chan_spec *chan)
{
	const struct ict1531x_state *st = iio_priv(indio_dev);

	return &st->orientation;
}

static const struct iio_chan_spec_ext_info ict1531x_ext_info[] = {
	IIO_MOUNT_MATRIX(IIO_SHARED_BY_ALL, ict1531x_get_mount_matrix),
	{ },
};

static const unsigned int ict1531x_mode_freqs[] = {
	[ICT1531X_MODE_CTRL_ODR_100Hz] = 100,
	[ICT1531X_MODE_CTRL_ODR_50HZ] = 50,
	[ICT1531X_MODE_CTRL_ODR_20HZ] = 20,
	[ICT1531X_MODE_CTRL_ODR_10HZ] = 10,
	[ICT1531X_MODE_CTRL_ODR_5HZ] = 5,
	[ICT1531X_MODE_CTRL_ODR_320HZ] = 320,
	[ICT1531X_MODE_CTRL_ODR_200HZ] = 200,
};

static ssize_t ict1531x_samp_freq_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct ict1531x_state *st = iio_priv(dev_to_iio_dev(dev));
	unsigned int freq;

	scoped_guard(mutex, &st->lock) {
		if (st->odr < 0)
			freq = 0;
		else
			freq = ict1531x_mode_freqs[st->odr];
	}

	return sysfs_emit(buf, "%u\n", freq);
}

static ssize_t ict1531x_samp_freq_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct ict1531x_state *st = iio_priv(indio_dev);
	unsigned int sampling_frequency;
	int odr;
	unsigned int i;
	int ret;

	if (kstrtouint(buf, 10, &sampling_frequency))
		return -EINVAL;

	/* set odr to -1 if sampling frequency is 0 for single shot in trigger */
	odr = -1;
	if (sampling_frequency == 0)
		goto exit;

	for (i = 0; i < ARRAY_SIZE(ict1531x_mode_freqs); ++i) {
		if (ict1531x_mode_freqs[i] == sampling_frequency) {
			odr = i;
			break;
		}
	}
	if (odr == -1)
		return -EINVAL;

exit:
	scoped_guard(mutex, &st->lock) {
		st->odr = odr;
		if (iio_buffer_enabled(indio_dev) && st->odr >= 0) {
			ret = ict1531x_start_pulsed(st);
			if (ret)
				return ret;
			/* init frame count for ignoring 1st value */
			st->frame_cnt = -1;
		}
	}

	return count;
}

static ssize_t magnetic_reset_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t len)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct ict1531x_state *st = iio_priv(indio_dev);
	bool mag_reset;
	int ret;

	if (kstrtobool(buf, &mag_reset) || !mag_reset)
		return -EINVAL;

	guard(mutex)(&st->lock);

	ret = ict1531x_do_mrm(st);
	if (ret)
		return ret;

	if (iio_buffer_enabled(indio_dev) && st->odr >= 0) {
		ret = ict1531x_start_pulsed(st);
		if (ret)
			return ret;
		/* init frame count for ignoring 1st value */
		st->frame_cnt = -1;
	}

	return ret ? ret : len;
}

/* do not advertise 320Hz because it is not possible with single measurement */
static IIO_CONST_ATTR_SAMP_FREQ_AVAIL("0 5 10 20 50 100 200");
static IIO_DEV_ATTR_SAMP_FREQ(0644, ict1531x_samp_freq_show, ict1531x_samp_freq_store);
static IIO_DEVICE_ATTR_WO(magnetic_reset, 0);

static struct attribute *ict1531x_attributes[] = {
	&iio_const_attr_sampling_frequency_available.dev_attr.attr,
	&iio_dev_attr_sampling_frequency.dev_attr.attr,
	&iio_dev_attr_magnetic_reset.dev_attr.attr,
	NULL,
};

static const struct attribute_group ict1531x_attribute_group = {
	.attrs = ict1531x_attributes,
};

static const struct iio_info ict1531x_info = {
	.read_raw = &ict1531x_read_raw,
	.attrs = &ict1531x_attribute_group,
};

#define ICT1531X_CHANNEL_TEMP(_index, _addr)				\
	{								\
		.type = IIO_TEMP,					\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |		\
				BIT(IIO_CHAN_INFO_OFFSET) |		\
				BIT(IIO_CHAN_INFO_SCALE),		\
		.address = _addr,					\
		.scan_index = _index,					\
		.scan_type = {						\
			.sign = 's',					\
			.realbits = 16,					\
			.storagebits = 16,				\
			.shift = 0,					\
			.endianness = IIO_LE,				\
		},							\
		.ext_info = ict1531x_ext_info,				\
	}

#define ICT1531X_CHANNEL_MAG(_mod, _index, _addr)			\
	{								\
		.type = IIO_MAGN,					\
		.modified = 1,						\
		.channel2 = _mod,					\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |		\
				BIT(IIO_CHAN_INFO_SCALE),		\
		.address = _addr,					\
		.scan_index = _index,					\
		.scan_type = {						\
			.sign = 's',					\
			.realbits = 16,					\
			.storagebits = 16,				\
			.shift = 0,					\
			.endianness = IIO_LE,				\
		},							\
		.ext_info = ict1531x_ext_info,				\
	}

static const struct iio_chan_spec ict1531x_channels[] = {
	ICT1531X_CHANNEL_TEMP(ICT1531X_SCAN_TEMP, ICT1531X_REG_TEMP_DATA),
	ICT1531X_CHANNEL_MAG(IIO_MOD_X, ICT1531X_SCAN_MAG_X, ICT1531X_REG_MAG_X_DATA),
	ICT1531X_CHANNEL_MAG(IIO_MOD_Y, ICT1531X_SCAN_MAG_Y, ICT1531X_REG_MAG_Y_DATA),
	ICT1531X_CHANNEL_MAG(IIO_MOD_Z, ICT1531X_SCAN_MAG_Z, ICT1531X_REG_MAG_Z_DATA),
	IIO_CHAN_SOFT_TIMESTAMP(ICT1531X_SCAN_TIMESTAMP),
};

#define ICT1531X_SCAN_MASK_TEMP			(BIT(ICT1531X_SCAN_TEMP))
#define ICT1531X_SCAN_MASK_3AXIS_MAG		\
	(BIT(ICT1531X_SCAN_MAG_X) | BIT(ICT1531X_SCAN_MAG_Y) | BIT(ICT1531X_SCAN_MAG_Z))

/* all data only: temp + 3-axes mag */
static const unsigned long ict1531x_scan_masks[] = {
	ICT1531X_SCAN_MASK_TEMP | ICT1531X_SCAN_MASK_3AXIS_MAG,
	0,
};

static int ict1531x_enable_buffer(struct iio_dev *indio_dev)
{
	struct ict1531x_state *st = iio_priv(indio_dev);
	int ret;

	guard(mutex)(&st->lock);

	/* start pulsed mode if odr is configured */
	ret = 0;
	if (st->odr >= 0)
		ret = ict1531x_start_pulsed(st);

	/* init frame count for ignoring 1st value */
	st->frame_cnt = -1;

	return ret;
}

static int ict1531x_disable_buffer(struct iio_dev *indio_dev)
{
	struct ict1531x_state *st = iio_priv(indio_dev);
	unsigned int val;
	int ret;

	guard(mutex)(&st->lock);

	ret = 0;
	/* stop pulsed mode if odr is configured */
	if (st->odr >= 0) {
		val = ICT1531X_MODE_CTRL_MODE(ICT1531X_MODE_CTRL_MODE_SLEEP) |
		      ICT1531X_MODE_CTRL_ODR(st->odr);
		ret = regmap_write(st->map, ICT1531X_REG_MODE_CTRL, val);
	}

	return ret;
}

static const struct iio_buffer_setup_ops ict1531x_buffer_ops = {
	.preenable = ict1531x_enable_buffer,
	.postdisable = ict1531x_disable_buffer,
};

static int ict1531x_init_chip(struct ict1531x_state *st)
{
	u8 ids[2];
	int ret;

	/* unlock and reset chip */
	ret = regmap_write(st->map, ICT1531X_REG_GLOBAL_LOCK, ICT1531X_LOCK_UNLOCK_VAL);
	if (ret)
		return ret;
	ret = regmap_write(st->map, ICT1531X_REG_SEQ_CTRL, ICT1531X_SEQ_CTRL_SOFT_RESET);
	if (ret)
		return ret;
	fsleep(ICT1531X_POWER_UP_TIME_US);
	ret = regmap_write(st->map, ICT1531X_REG_GLOBAL_LOCK, 0);
	if (ret)
		return ret;

	/* read and check ids */
	ret = regmap_bulk_read(st->map, ICT1531X_REG_MANU_ID, ids, ARRAY_SIZE(ids));
	if (ret < 0) {
		dev_err(regmap_get_device(st->map), "error reading chip ids\n");
		return ret;
	}

	dev_dbg(regmap_get_device(st->map), "manu_id=%02x, chip_id=%02x\n", ids[0], ids[1]);

	if (ids[0] != ICT1531X_MANUFACTURER_ID || ids[1] != ICT1531X_CHIP_ID) {
		dev_err(regmap_get_device(st->map), "device not found, bad ids\n");
		return -ENODEV;
	}

	/* launch MRM to finalize init */
	return ict1531x_do_mrm(st);
}

static const struct regmap_config ict1531x_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
};

static int ict1531x_probe(struct i2c_client *client)
{
	struct regmap *regmap;
	struct device *dev;
	struct iio_dev *indio_dev;
	struct ict1531x_state *st;
	int ret;

	regmap = devm_regmap_init_i2c(client, &ict1531x_regmap_config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);
	dev = regmap_get_device(regmap);

	indio_dev = devm_iio_device_alloc(dev, sizeof(*st));
	if (!indio_dev)
		return -ENOMEM;

	st = iio_priv(indio_dev);
	st->map = regmap;
	mutex_init(&st->lock);
	/* init odr to single mode */
	st->odr = -1;

	ret = iio_read_mount_matrix(dev, &st->orientation);
	if (ret) {
		dev_err(dev, "failed to retrieve mounting matrix\n");
		return ret;
	}

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "failed to get vdd regulator\n");

	dev_set_drvdata(dev, indio_dev);
	indio_dev->name = client->name;
	indio_dev->channels = ict1531x_channels;
	indio_dev->num_channels = ARRAY_SIZE(ict1531x_channels);
	indio_dev->available_scan_masks = ict1531x_scan_masks;
	indio_dev->info = &ict1531x_info;

	fsleep(ICT1531X_POWER_UP_TIME_US);

	ret = ict1531x_init_chip(st);
	if (ret)
		return ret;

	ret = devm_iio_triggered_buffer_setup(dev, indio_dev, iio_pollfunc_store_time,
					      ict1531x_read_data, &ict1531x_buffer_ops);
	if (ret) {
		dev_err(dev, "iio triggered buffer error\n");
		return ret;
	}

	st->sw_trig = iio_sw_trigger_create("hrtimer", "ict1531x-timer");
	if (IS_ERR(st->sw_trig))
		dev_info(dev, "cannot create hrtimer sw trigger\n");
	else
		indio_dev->trig = iio_trigger_get(st->sw_trig->trigger);

	ret = devm_iio_device_register(dev, indio_dev);
	if (ret) {
		dev_err(dev, "iio register failed\n");
		goto error;
	}

	return 0;

error:
	if (!IS_ERR(st->sw_trig))
		iio_sw_trigger_destroy(st->sw_trig);
	return ret;
}

static void ict1531x_remove(struct i2c_client *client)
{
	struct iio_dev *indio_dev = i2c_get_clientdata(client);
	struct ict1531x_state *st = iio_priv(indio_dev);

	if (!IS_ERR(st->sw_trig))
		iio_sw_trigger_destroy(st->sw_trig);
}

static int ict1531x_suspend(struct device *dev)
{
	struct iio_dev *indio_dev = i2c_get_clientdata(to_i2c_client(dev));
	int ret = 0;

	if (iio_buffer_enabled(indio_dev))
		ret = ict1531x_disable_buffer(indio_dev);

	return ret;
}

static int ict1531x_resume(struct device *dev)
{
	struct iio_dev *indio_dev = i2c_get_clientdata(to_i2c_client(dev));
	int ret = 0;

	if (iio_buffer_enabled(indio_dev))
		ret = ict1531x_enable_buffer(indio_dev);

	return ret;
}

DEFINE_SIMPLE_DEV_PM_OPS(ict1531x_pm, ict1531x_suspend, ict1531x_resume);

static const struct i2c_device_id ict1531x_ids[] = {
	{ "ict15312" },
	{ "ict15318" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ict1531x_ids);

static const struct of_device_id ict1531x_of_matches[] = {
	{ .compatible = "invensense,ict15312" },
	{ .compatible = "invensense,ict15318" },
	{ }
};
MODULE_DEVICE_TABLE(of, ict1531x_of_matches);

static struct i2c_driver ict1531x_driver = {
	.driver = {
		.name = "ict1531x",
		.of_match_table = of_match_ptr(ict1531x_of_matches),
		.pm = pm_ptr(&ict1531x_pm),
	},
	.id_table = ict1531x_ids,
	.probe = ict1531x_probe,
	.remove = ict1531x_remove,
};
module_i2c_driver(ict1531x_driver);

MODULE_AUTHOR("InvenSense, Inc.");
MODULE_DESCRIPTION("TDK-InvenSense ICT-1531X TMR sensor magnetometer driver");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: iio-trig-hrtimer");
