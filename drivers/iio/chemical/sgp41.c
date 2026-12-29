// SPDX-License-Identifier: GPL-2.0
/*
 * Sensirion SGP41 Gas Sensor
 *
 * Copyright (C) 2026 Akshat Chandra <notmissinge@gmail.com>
 *
 * I2C slave address: 0x59
 *
 * Datasheet can be found here:
 * https://www.sensirion.com/file/datasheet_sgp41
 *
 * The driver supports the following functionalities:
 *
 * 1) Read raw logarithmic resistance values from sensor
 *    --> useful to pass it to the algorithm of the sensor vendor for
 *    measuring deteriorations and improvements of air quality.
 *    The values can be read from the in_resistance_voc_raw and
 *    in_resistance_nox_raw attributes.
 *
 * 2) Compensation values for relative humidity and temperature can be
 *    configured through the output attributes out_humidityrelative_raw,
 *    out_temp_raw.
 *
 * 3) Conditioning runs before the first raw measurement, once per second
 *    for a total of 10 seconds.
 *
 * 4) The sensor heater is turned off when the device is removed or suspended.
 *
 * 5) Runtime PM suspend the device after 1s of inactivity.
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/crc8.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/once.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>

#define SGP41_CRC8_POLYNOMIAL	0x31
#define SGP41_CRC8_INIT		0xff

#define SGP41_COND_ITERATIONS	10

#define SRAW_VOC	1
#define SRAW_NOX	2

/* The datasheet defined a maximum power-up time of 0.6ms. */
#define SGP41_POWER_UP_DELAY_US	600

/*
 * Command definitions for sgp41.
 * sgp41_common_msb represent the common msb of
 * both execute_conditioning and measure_raw commands.
 */
#define SGP41_COMMON_MSB		0x26
#define SGP41_EXECUTE_CONDITIONING_LSB	0x12
#define SGP41_MEASURE_RAW_LSB		0x19
#define SGP41_TURN_HEATER_OFF_MSB	0x36
#define SGP41_TURN_HEATER_OFF_LSB	0x15

DECLARE_CRC8_TABLE(sgp41_crc8_table);

struct sgp41_data {
	struct i2c_client *client;

	/* Device has a single external voltage source vdd. */
	struct regulator *vdd;

	/* Protects sensor state and I2C transaction. */
	struct mutex lock;

	/* Prevents repeated sensor conditioning after successful completion. */
	bool conditioned;

	int rht;
	int temp;
};

/*
 * Measurement command payload containing humidity
 * and temperature compensation values with CRC bytes.
 */
struct sgp41_tg_measure {
	u8 command[2];
	__be16 rht_ticks;
	u8 rht_crc;
	__be16 temp_ticks;
	u8 temp_crc;
} __packed;

/*
 * SGP41 measurement response containing VOC and NOx
 * resistance values with CRC bytes.
 */
struct sgp41_tg_result {
	__be16 voc_res_ticks;
	u8 voc_res_crc;
	__be16 nox_res_ticks;
	u8 nox_res_crc;
} __packed;

static const struct iio_chan_spec sgp41_channels[] = {
	{
		.type = IIO_RESISTANCE,
		.channel = SRAW_VOC,
		.extend_name = "voc",
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_RESISTANCE,
		.channel = SRAW_NOX,
		.extend_name = "nox",
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_TEMP,
		.output = 1,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_HUMIDITYRELATIVE,
		.output = 1,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

/*
 * Provides the sensor with needed humidity,temperature
 * compensation values using the formula described in datasheet
 */
static void temp_rht_payload(struct sgp41_data *data,
			     struct sgp41_tg_measure *tg)
	__must_hold(&data->lock)
{
	u64 ticks;
	u16 ticks16;

	ticks = div_u64((u64)data->rht * 65535, 100000);
	ticks16 = (u16)clamp(ticks, 0u, 65535u);
	tg->rht_ticks = cpu_to_be16(ticks16);
	tg->rht_crc = crc8(sgp41_crc8_table, (u8 *)&tg->rht_ticks, 2,
			   SGP41_CRC8_INIT);

	ticks = div_u64((u64)(data->temp + 45000) * 65535, 175000);
	ticks16 = (u16)clamp(ticks, 0u, 65535u);
	tg->temp_ticks = cpu_to_be16(ticks16);
	tg->temp_crc = crc8(sgp41_crc8_table, (u8 *)&tg->temp_ticks, 2,
			    SGP41_CRC8_INIT);
}

/*
 * SGP41 has an integrated hotplates that must be
 * turned off when no longer in use.
 */
static int sgp41_heater_off(struct sgp41_data *data)
	__must_hold(&data->lock)
{
	u8 heater_off_cmd[2] = { SGP41_TURN_HEATER_OFF_MSB, SGP41_TURN_HEATER_OFF_LSB };
	int ret;

	ret = i2c_master_send(data->client, heater_off_cmd,
			      sizeof(heater_off_cmd));
	if (ret != sizeof(heater_off_cmd)) {
		dev_warn(&data->client->dev,
			 "i2c_master_send ret: %d sizeof: %zu\n",
			 ret, sizeof(heater_off_cmd));
		return ret < 0 ? ret : -EIO;
	}
	data->conditioned = false;

	dev_dbg(&data->client->dev, "heater turned off\n");

	return 0;
}

static int sgp41_run_conditioning(struct sgp41_data *data)
	__must_hold(&data->lock)
{
	struct sgp41_tg_measure tg = {
		.command = { SGP41_COMMON_MSB,
			SGP41_EXECUTE_CONDITIONING_LSB },
	};
	int i;
	int ret;

	for (i = 0; i < SGP41_COND_ITERATIONS; i++) {
		temp_rht_payload(data, &tg);
		ret = i2c_master_send(data->client, (const char *)&tg,
				      sizeof(tg));
		if (ret != sizeof(tg)) {
			dev_warn(&data->client->dev,
				 "i2c_master_send ret: %d sizeof: %zu\n",
				 ret, sizeof(tg));
			return ret < 0 ? ret : -EIO;
		}
	/*
	 * Delay for every conditioning cmd execution: 50ms.
	 * For maintaining the 1sec gap we add 950ms delay.
	 */
		msleep(50);

		if (i != SGP41_COND_ITERATIONS - 1)
			msleep(950);
	}

	data->conditioned = true;

	return 0;
}

static int sgp41_measure_raw(struct sgp41_data *data,
			     u16 *voc_raw, u16 *nox_raw)
{
	struct sgp41_tg_measure tg = {
		.command = { SGP41_COMMON_MSB,
			SGP41_MEASURE_RAW_LSB },
	};
	struct sgp41_tg_result tgres;
	u8 crc;
	int ret;

	guard(mutex)(&data->lock);

	temp_rht_payload(data, &tg);

	if (!data->conditioned) {
		ret = sgp41_run_conditioning(data);
		if (ret)
			return ret;
	}

	ret = i2c_master_send(data->client, (const char *)&tg, sizeof(tg));
	if (ret != sizeof(tg)) {
		dev_warn(&data->client->dev,
			 "i2c_master_send ret: %d sizeof: %zu\n",
			 ret, sizeof(tg));
		return ret < 0 ? ret : -EIO;
	}

	msleep(50);

	ret = i2c_master_recv(data->client, (u8 *)&tgres, sizeof(tgres));
	if (ret < 0)
		return ret;

	if (ret != sizeof(tgres)) {
		dev_warn(&data->client->dev,
			 "i2c_master_recv ret: %d sizeof: %zu\n",
			 ret, sizeof(tgres));
		return -EIO;
	}

	crc = crc8(sgp41_crc8_table, (u8 *)&tgres.voc_res_ticks, 2,
		   SGP41_CRC8_INIT);
	if (crc != tgres.voc_res_crc) {
		dev_err(&data->client->dev, "CRC error during voc measurement\n");
		return -EIO;
	}

	crc = crc8(sgp41_crc8_table, (u8 *)&tgres.nox_res_ticks, 2,
		   SGP41_CRC8_INIT);
	if (crc != tgres.nox_res_crc) {
		dev_err(&data->client->dev, "CRC error while nox measurement\n");
		return -EIO;
	}

	*voc_raw = be16_to_cpu(tgres.voc_res_ticks);
	*nox_raw = be16_to_cpu(tgres.nox_res_ticks);

	return 0;
}

static int sgp41_read_pm_managed(struct sgp41_data *data,
				 u16 *voc_raw, u16 *nox_raw)
{
	int ret;

	ret = pm_runtime_resume_and_get(&data->client->dev);
	if (ret)
		return ret;

	ret = sgp41_measure_raw(data, voc_raw, nox_raw);
	if (ret) {
		pm_runtime_put_autosuspend(&data->client->dev);
		return ret;
	}

	ret = pm_runtime_put_autosuspend(&data->client->dev);
	if (ret)
		return ret;

	return 0;
}

static int sgp41_read_raw(struct iio_dev *indio_dev,
			  struct iio_chan_spec const *chan, int *val,
			  int *val2, long mask)
{
	struct sgp41_data *data = iio_priv(indio_dev);
	u16 voc_raw;
	u16 nox_raw;
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		switch (chan->type) {
		case IIO_RESISTANCE: {
			ret = sgp41_read_pm_managed(data, &voc_raw, &nox_raw);
			if (ret)
				return ret;
			switch (chan->channel) {
			case SRAW_VOC:
				*val = voc_raw;
				return IIO_VAL_INT;
			case SRAW_NOX:
				*val = nox_raw;
				return IIO_VAL_INT;
			default:
				return -EINVAL;
			}
		}
		case IIO_TEMP: {
			guard(mutex)(&data->lock);
			*val = data->temp;
			return IIO_VAL_INT;
		}
		case IIO_HUMIDITYRELATIVE: {
			guard(mutex)(&data->lock);
			*val = data->rht;
			return IIO_VAL_INT;
		}
		default:
			return -EINVAL;
		}
	default:
		return -EINVAL;
	}
}

/*
 * Allow userspace to configure the relative humidity and
 * temperature compensation values through the IIO sysfs
 * interface. These values are used during sensor measurements.
 */
static int sgp41_write_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan, int val,
			   int val2, long mask)
{
	struct sgp41_data *data = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		switch (chan->type) {
		case IIO_TEMP: {
			if (val < -45000 || val > 130000)
				return -EINVAL;

			guard(mutex)(&data->lock);
			data->temp = val;
			return 0;
		}
		case IIO_HUMIDITYRELATIVE: {
			if (val < 0 || val > 100000)
				return -EINVAL;

			guard(mutex)(&data->lock);
			data->rht = val;
			return 0;
		}
		default:
			return -EINVAL;
		}
	default:
		return -EINVAL;
	}
}

static const struct iio_info sgp41_info = {
	.read_raw = sgp41_read_raw,
	.write_raw = sgp41_write_raw,
};

static int sgp41_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct iio_dev *indio_dev = i2c_get_clientdata(client);
	struct sgp41_data *data = iio_priv(indio_dev);

	int ret;

	guard(mutex)(&data->lock);

	ret = sgp41_heater_off(data);
	if (ret)
		return ret;

	if (data->vdd) {
		ret = regulator_disable(data->vdd);
		if (ret)
			return ret;
	}
	return 0;
}

static void sgp41_cleanup(void *arg)
{
	struct sgp41_data *data = arg;

	sgp41_suspend(&data->client->dev);
}

static int sgp41_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct sgp41_data *data;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	i2c_set_clientdata(client, indio_dev);

	data = iio_priv(indio_dev);
	data->client = client;

	DO_ONCE(crc8_populate_msb, sgp41_crc8_table, SGP41_CRC8_POLYNOMIAL);

	ret = devm_mutex_init(dev, &data->lock);
	if (ret)
		return ret;

	/* Default values for rht and temp. */
	data->rht = 50000;
	data->temp = 25000;

	/*
	 * VDD is the only managed supply and may optionally be
	 * controlled through a regulator.
	 */
	data->vdd = devm_regulator_get_optional(dev, "vdd");
	if (IS_ERR(data->vdd)) {
		ret = PTR_ERR(data->vdd);
		if (ret == -ENODEV) {
			data->vdd = NULL;
		} else {
			return dev_err_probe(dev, ret,
					     "failed to get VDD regulator\n");
		}
	}

	/* As per datasheet the vdd,vddh must be between 1.7 V to 3.6 V */
	if (data->vdd) {
		ret = regulator_set_voltage(data->vdd, 1700000, 3600000);
		if (ret) {
			dev_err(dev, "failed to set VDD voltage\n");
			return ret;
		}

		ret = regulator_enable(data->vdd);
		if (ret)
			return dev_err_probe(dev, ret,
					"failed to enable VDD\n");
	}
	fsleep(SGP41_POWER_UP_DELAY_US);

	pm_runtime_get_noresume(dev);
	ret = devm_pm_runtime_set_active_enabled(dev);
	if (ret)
		return dev_err_probe(dev, ret,
			     "failed to activate/enable runtime PM\n");

	ret = devm_add_action_or_reset(dev, sgp41_cleanup, data);
	if (ret)
		return ret;

	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_put(dev);

	indio_dev->info = &sgp41_info;
	indio_dev->name = "sgp41";

	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = sgp41_channels;
	indio_dev->num_channels = ARRAY_SIZE(sgp41_channels);

	ret = devm_iio_device_register(dev, indio_dev);
	if (ret) {
		dev_err(dev, "failed to register iio device\n");
		return ret;
	}
	return 0;
}

/*
 * If the regulator is available, transition the sensor to
 * idle mode before disabling its power supply.
 * Otherwise the sensor just goes into idle mode.
 */
static int sgp41_runtime_suspend(struct device *dev)
{
	int ret;

	ret = sgp41_suspend(dev);
	if (ret)
		return ret;

	return 0;
}

static int sgp41_runtime_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct iio_dev *indio_dev = i2c_get_clientdata(client);
	struct sgp41_data *data = iio_priv(indio_dev);
	int ret;

	if (data->vdd) {
		ret = regulator_enable(data->vdd);
		if (ret) {
			dev_err(dev, "failed to enable VDD regulator\n");
			return ret;
		}
	}
	fsleep(SGP41_POWER_UP_DELAY_US);
	return 0;
}

static DEFINE_RUNTIME_DEV_PM_OPS(sgp41_dev_pm_ops, sgp41_runtime_suspend,
				 sgp41_runtime_resume, NULL);

static const struct i2c_device_id sgp41_id[] = {
	{ .name = "sgp41" },
	{ }
};

MODULE_DEVICE_TABLE(i2c, sgp41_id);

static const struct of_device_id sgp41_dt_ids[] = {
	{ .compatible = "sensirion,sgp41" },
	{ }
};

MODULE_DEVICE_TABLE(of, sgp41_dt_ids);

static struct i2c_driver sgp41_driver = {
	.driver = {
		.name = "sgp41",
		.of_match_table = sgp41_dt_ids,
		.pm = pm_ptr(&sgp41_dev_pm_ops),
	},
	.probe = sgp41_probe,
	.id_table = sgp41_id,
};

module_i2c_driver(sgp41_driver);

MODULE_AUTHOR("Akshat Chandra <notmissinge@gmail.com>");
MODULE_DESCRIPTION("Sensirion SGP41 gas sensor");
MODULE_LICENSE("GPL");
