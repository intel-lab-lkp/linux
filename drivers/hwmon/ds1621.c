// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ds1621.c - Part of lm_sensors, Linux kernel modules for hardware
 *	      monitoring
 * Christian W. Zuckschwerdt  <zany@triq.net>  2000-11-23
 * based on lm75.c by Frodo Looijaard <frodol@dds.nl>
 * Ported to Linux 2.6 by Aurelien Jarno <aurelien@aurel32.net> with
 * the help of Jean Delvare <jdelvare@suse.de>
 *
 * The DS1621 device is a digital temperature/thermometer with 9-bit
 * resolution, a thermal alarm output (Tout), and user-defined minimum
 * and maximum temperature thresholds (TH and TL).
 *
 * The DS1625, DS1631, DS1721, and DS1731 are pin compatible with the DS1621
 * and similar in operation, with slight variations as noted in the device
 * datasheets (please refer to www.maximintegrated.com for specific
 * device information).
 *
 * Since the DS1621 was the first chipset supported by this driver,
 * most comments will refer to this chipset, but are actually general
 * and concern all supported chipsets, unless mentioned otherwise.
 */

#include <linux/module.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/slab.h>

/* Supported devices */
enum chips { ds1621 = 1, ds1625, ds1631, ds1721, ds1731 };

static const char * const ds1621_names[] = {
	[ds1621] = "ds1621",
	[ds1625] = "ds1625",
	[ds1631] = "ds1631",
	[ds1721] = "ds1721",
	[ds1731] = "ds1731",
};

/* Insmod parameters */
static int polarity = -1;
module_param(polarity, int, 0);
MODULE_PARM_DESC(polarity, "Output's polarity: 0 = active high, 1 = active low");

/*
 * The Configuration/Status register
 *
 * - DS1621:
 *   7    6    5    4    3    2    1    0
 * |Done|THF |TLF |NVB | X  | X  |POL |1SHOT|
 *
 * - DS1625:
 *   7    6    5    4    3    2    1    0
 * |Done|THF |TLF |NVB | 1  | 0  |POL |1SHOT|
 *
 * - DS1631, DS1731:
 *   7    6    5    4    3    2    1    0
 * |Done|THF |TLF |NVB | R1 | R0 |POL |1SHOT|
 *
 * - DS1721:
 *   7    6    5    4    3    2    1    0
 * |Done| X  | X  | U  | R1 | R0 |POL |1SHOT|
 *
 * Where:
 * - 'X' is Reserved
 * - 'U' is Undefined
 */
#define DS1621_REG_CONFIG_NVB		0x10
#define DS1621_REG_CONFIG_RESOL		0x0C
#define DS1621_REG_CONFIG_POLARITY	0x02
#define DS1621_REG_CONFIG_1SHOT		0x01
#define DS1621_REG_CONFIG_DONE		0x80

#define DS1621_REG_CONFIG_RESOL_SHIFT	2

/* ds1721 conversion rates: {C/LSB, time(ms), resolution bit setting} */
static const unsigned short ds1721_convrates[] = {
	94,	/*  9-bits (0.5,  93.75, RES[0..1] = 0 */
	188,	/* 10-bits (0.25, 187.5, RES[0..1] = 1 */
	375,	/* 11-bits (0.125,  375, RES[0..1] = 2 */
	750,	/* 12-bits (0.0625, 750, RES[0..1] = 3 */
};

#define DS1621_TEMP_MAX	125000
#define DS1621_TEMP_MIN	(-55000)

/* The DS1621 temperature registers */
#define DS1621_REG_TEMP		0xAA	/* input, word, RO */
#define DS1621_REG_TL		0xA2	/* min, word, RW */
#define DS1621_REG_TH		0xA1	/* max, word, RW */
#define DS1621_REG_CONF		0xAC	/* byte, RW */
#define DS1621_COM_START	0xEE	/* no data */
#define DS1721_COM_START	0x51	/* no data */

/* The DS1621 configuration register */
#define DS1621_ALARM_TEMP_HIGH		0x40
#define DS1621_ALARM_TEMP_LOW		0x20

struct ds1621_data {
	struct i2c_client *client;
	struct regmap *regmap;
	enum chips kind;		/* device type */
};

static inline int DS1621_TEMP_FROM_REG(u16 reg)
{
	return DIV_ROUND_CLOSEST(((s16)reg / 16) * 625, 10);
}

/*
 * TEMP: 0.001C/bit (-55C to +125C)
 * REG:
 *  - 1621, 1625: 0.5C/bit, 7 zero-bits
 *  - 1631, 1721, 1731: 0.0625C/bit, 4 zero-bits
 */
static inline u16 DS1621_TEMP_TO_REG(long temp, u8 zbits)
{
	temp = clamp_val(temp, DS1621_TEMP_MIN, DS1621_TEMP_MAX);
	temp = DIV_ROUND_CLOSEST(temp * (1 << (8 - zbits)), 1000) << zbits;
	return temp;
}

static int ds1621_reg_read(void *context, unsigned int reg, unsigned int *val)
{
	struct i2c_client *client = context;
	int ret;

	if (reg == DS1621_REG_CONF)
		ret = i2c_smbus_read_byte_data(client, reg);
	else
		ret = i2c_smbus_read_word_swapped(client, reg);
	if (ret < 0)
		return ret;

	*val = ret;
	return 0;
}

static int ds1621_reg_write(void *context, unsigned int reg, unsigned int val)
{
	struct i2c_client *client = context;

	if (reg == DS1621_REG_CONF)
		return i2c_smbus_write_byte_data(client, reg, val);

	return i2c_smbus_write_word_swapped(client, reg, val);
}

static const struct regmap_bus ds1621_regmap_bus = {
	.reg_read = ds1621_reg_read,
	.reg_write = ds1621_reg_write,
};

static bool ds1621_reg_readable(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case DS1621_REG_TEMP:
	case DS1621_REG_TL:
	case DS1621_REG_TH:
	case DS1621_REG_CONF:
		return true;
	default:
		return false;
	}
}

static bool ds1621_reg_writeable(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case DS1621_REG_TL:
	case DS1621_REG_TH:
	case DS1621_REG_CONF:
		return true;
	default:
		return false;
	}
}

static bool ds1621_reg_volatile(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case DS1621_REG_TEMP:
	case DS1621_REG_CONF:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config ds1621_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = DS1621_REG_CONF,
	.readable_reg = ds1621_reg_readable,
	.writeable_reg = ds1621_reg_writeable,
	.volatile_reg = ds1621_reg_volatile,
	.cache_type = REGCACHE_MAPLE,
	.use_single_read = true,
	.use_single_write = true,
};

static int ds1621_wait_nvb(struct ds1621_data *data)
{
	unsigned int conf;

	if (data->kind == ds1721)
		return 0;

	return regmap_read_poll_timeout(data->regmap, DS1621_REG_CONF, conf,
					!(conf & DS1621_REG_CONFIG_NVB),
					1000, 20000);
}

static int ds1621_init_client(struct ds1621_data *data)
{
	unsigned int conf, new_conf;
	u8 sreg;
	int err;

	err = ds1621_wait_nvb(data);
	if (err)
		return err;

	err = regmap_read(data->regmap, DS1621_REG_CONF, &conf);
	if (err)
		return err;

	new_conf = conf & ~DS1621_REG_CONFIG_1SHOT;

	/* setup output polarity */
	if (polarity == 0)
		new_conf &= ~DS1621_REG_CONFIG_POLARITY;
	else if (polarity == 1)
		new_conf |= DS1621_REG_CONFIG_POLARITY;

	if (conf != new_conf) {
		err = regmap_write(data->regmap, DS1621_REG_CONF, new_conf);
		if (err)
			return err;
		err = ds1621_wait_nvb(data);
		if (err)
			return err;
	}

	switch (data->kind) {
	case ds1631:
	case ds1721:
	case ds1731:
		sreg = DS1721_COM_START;
		break;
	default:
		sreg = DS1621_COM_START;
		break;
	}

	/* start conversion */
	return i2c_smbus_write_byte(data->client, sreg);
}

static int ds1621_clear_alarms(struct ds1621_data *data, unsigned int conf,
			       unsigned int mask)
{
	unsigned int in, min, max, new_conf;
	int err;

	if (!(conf & mask))
		return 0;

	err = regmap_read(data->regmap, DS1621_REG_TEMP, &in);
	if (err)
		return err;
	err = regmap_read(data->regmap, DS1621_REG_TL, &min);
	if (err)
		return err;
	err = regmap_read(data->regmap, DS1621_REG_TH, &max);
	if (err)
		return err;

	new_conf = conf;
	if ((mask & DS1621_ALARM_TEMP_LOW) && (s16)in > (s16)min)
		new_conf &= ~DS1621_ALARM_TEMP_LOW;
	if ((mask & DS1621_ALARM_TEMP_HIGH) && (s16)in < (s16)max)
		new_conf &= ~DS1621_ALARM_TEMP_HIGH;
	if (new_conf == conf)
		return 0;

	err = ds1621_wait_nvb(data);
	if (err)
		return err;

	err = regmap_clear_bits(data->regmap, DS1621_REG_CONF,
				conf ^ new_conf);
	if (err)
		return err;

	err = ds1621_wait_nvb(data);
	if (err)
		dev_dbg(&data->client->dev,
			"NVB wait failed after clearing alarms: %d\n", err);

	return 0;
}

static int ds1621_read_alarms(struct ds1621_data *data,
			      enum hwmon_sensor_types type, u32 attr, long *val)
{
	unsigned int conf, mask;
	int err;

	err = regmap_read(data->regmap, DS1621_REG_CONF, &conf);
	if (err)
		return err;

	switch (type) {
	case hwmon_chip:
		if (attr != hwmon_chip_alarms)
			return -EOPNOTSUPP;
		*val = conf & (DS1621_ALARM_TEMP_HIGH | DS1621_ALARM_TEMP_LOW);
		mask = DS1621_ALARM_TEMP_HIGH | DS1621_ALARM_TEMP_LOW;
		break;
	case hwmon_temp:
		switch (attr) {
		case hwmon_temp_min_alarm:
			*val = !!(conf & DS1621_ALARM_TEMP_LOW);
			mask = DS1621_ALARM_TEMP_LOW;
			break;
		case hwmon_temp_max_alarm:
			*val = !!(conf & DS1621_ALARM_TEMP_HIGH);
			mask = DS1621_ALARM_TEMP_HIGH;
			break;
		default:
			return -EOPNOTSUPP;
		}
		break;
	default:
		return -EOPNOTSUPP;
	}

	return ds1621_clear_alarms(data, conf, mask);
}

static int ds1621_read(struct device *dev, enum hwmon_sensor_types type,
		       u32 attr, int channel, long *val)
{
	struct ds1621_data *data = dev_get_drvdata(dev);
	unsigned int reg, conf;
	int err;

	switch (type) {
	case hwmon_temp:
		switch (attr) {
		case hwmon_temp_input:
			reg = DS1621_REG_TEMP;
			break;
		case hwmon_temp_min:
			reg = DS1621_REG_TL;
			break;
		case hwmon_temp_max:
			reg = DS1621_REG_TH;
			break;
		case hwmon_temp_min_alarm:
		case hwmon_temp_max_alarm:
			return ds1621_read_alarms(data, type, attr, val);
		default:
			return -EOPNOTSUPP;
		}

		err = regmap_read(data->regmap, reg, &conf);
		if (err)
			return err;
		*val = DS1621_TEMP_FROM_REG(conf);
		return 0;
	case hwmon_chip:
		switch (attr) {
		case hwmon_chip_alarms:
			return ds1621_read_alarms(data, type, attr, val);
		case hwmon_chip_update_interval:
			if (data->kind == ds1621 || data->kind == ds1625)
				return -EOPNOTSUPP;
			err = regmap_read(data->regmap, DS1621_REG_CONF, &conf);
			if (err)
				return err;
			*val = ds1721_convrates[(conf & DS1621_REG_CONFIG_RESOL) >>
						DS1621_REG_CONFIG_RESOL_SHIFT];
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	default:
		return -EOPNOTSUPP;
	}
}

static int ds1621_write_temp(struct ds1621_data *data, u32 attr, long val)
{
	unsigned int addr, conf, reg;
	u8 zbits;
	int err;

	addr = attr == hwmon_temp_min ? DS1621_REG_TL : DS1621_REG_TH;

	err = ds1621_wait_nvb(data);
	if (err)
		return err;

	if (data->kind == ds1621 || data->kind == ds1625) {
		zbits = 7;
	} else {
		err = regmap_read(data->regmap, DS1621_REG_CONF, &conf);
		if (err)
			return err;
		zbits = 7 - ((conf & DS1621_REG_CONFIG_RESOL) >>
			     DS1621_REG_CONFIG_RESOL_SHIFT);
	}

	reg = DS1621_TEMP_TO_REG(val, zbits);
	err = regmap_write(data->regmap, addr, reg);
	if (err)
		goto drop_cache;

	err = ds1621_wait_nvb(data);
	if (err)
		goto drop_cache;

	return 0;

drop_cache:
	regcache_drop_region(data->regmap, addr, addr);
	return err;
}

static int ds1621_write_update_interval(struct ds1621_data *data, long val)
{
	unsigned long convrate;
	int resol = 0, err;

	if (data->kind == ds1621 || data->kind == ds1625)
		return -EOPNOTSUPP;
	if (val < 0)
		return -EINVAL;

	convrate = val;

	/* Convert rate into resolution bits */
	while (resol < (ARRAY_SIZE(ds1721_convrates) - 1) &&
	       convrate > ds1721_convrates[resol])
		resol++;

	err = ds1621_wait_nvb(data);
	if (err)
		return err;

	err = regmap_update_bits(data->regmap, DS1621_REG_CONF,
				 DS1621_REG_CONFIG_RESOL,
				 resol << DS1621_REG_CONFIG_RESOL_SHIFT);
	if (err)
		return err;

	return ds1621_wait_nvb(data);
}

static int ds1621_write(struct device *dev, enum hwmon_sensor_types type,
			u32 attr, int channel, long val)
{
	struct ds1621_data *data = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_temp:
		switch (attr) {
		case hwmon_temp_min:
		case hwmon_temp_max:
			return ds1621_write_temp(data, attr, val);
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_chip:
		switch (attr) {
		case hwmon_chip_update_interval:
			return ds1621_write_update_interval(data, val);
		default:
			return -EOPNOTSUPP;
		}
	default:
		return -EOPNOTSUPP;
	}
}

static umode_t ds1621_is_visible(const void *drvdata,
				 enum hwmon_sensor_types type,
				 u32 attr, int channel)
{
	const struct ds1621_data *data = drvdata;

	switch (type) {
	case hwmon_chip:
		switch (attr) {
		case hwmon_chip_alarms:
			return 0444;
		case hwmon_chip_update_interval:
			if (data->kind == ds1621 || data->kind == ds1625)
				return 0;
			return 0644;
		default:
			return 0;
		}
	case hwmon_temp:
		switch (attr) {
		case hwmon_temp_input:
		case hwmon_temp_min_alarm:
		case hwmon_temp_max_alarm:
			return 0444;
		case hwmon_temp_min:
		case hwmon_temp_max:
			return 0644;
		default:
			return 0;
		}
	default:
		return 0;
	}
}

static const struct hwmon_ops ds1621_hwmon_ops = {
	.is_visible = ds1621_is_visible,
	.read = ds1621_read,
	.write = ds1621_write,
};

static const struct hwmon_channel_info * const ds1621_channel_info[] = {
	HWMON_CHANNEL_INFO(chip,
			   HWMON_C_ALARMS | HWMON_C_UPDATE_INTERVAL),
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_MIN | HWMON_T_MAX |
			   HWMON_T_MIN_ALARM | HWMON_T_MAX_ALARM),
	NULL
};

static const struct hwmon_chip_info ds1621_chip_info = {
	.ops = &ds1621_hwmon_ops,
	.info = ds1621_channel_info,
};

static int ds1621_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct ds1621_data *data;
	const void *match;
	int err;

	data = devm_kzalloc_obj(dev, struct ds1621_data);
	if (!data)
		return -ENOMEM;

	data->client = client;
	match = i2c_get_match_data(client);
	if (!match)
		return -ENODEV;
	data->kind = (uintptr_t)match;

	data->regmap = devm_regmap_init(dev, &ds1621_regmap_bus, client,
					&ds1621_regmap_config);
	if (IS_ERR(data->regmap))
		return PTR_ERR(data->regmap);

	err = ds1621_init_client(data);
	if (err)
		return dev_err_probe(dev, err, "failed to initialize chip\n");

	return PTR_ERR_OR_ZERO(devm_hwmon_device_register_with_info(dev,
								   ds1621_names[data->kind],
								   data,
								   &ds1621_chip_info,
								   NULL));
}

static const struct i2c_device_id ds1621_id[] = {
	{ .name = "ds1621", .driver_data = ds1621 },
	{ .name = "ds1625", .driver_data = ds1625 },
	{ .name = "ds1631", .driver_data = ds1631 },
	{ .name = "ds1721", .driver_data = ds1721 },
	{ .name = "ds1731", .driver_data = ds1731 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ds1621_id);

static const struct of_device_id ds1621_of_match[] = {
	{ .compatible = "dallas,ds1621", .data = (void *)ds1621 },
	{ .compatible = "dallas,ds1625", .data = (void *)ds1625 },
	{ .compatible = "dallas,ds1631", .data = (void *)ds1631 },
	{ .compatible = "dallas,ds1721", .data = (void *)ds1721 },
	{ .compatible = "dallas,ds1731", .data = (void *)ds1731 },
	{ }
};
MODULE_DEVICE_TABLE(of, ds1621_of_match);

/* This is the driver that will be inserted */
static struct i2c_driver ds1621_driver = {
	.driver = {
		.name		= "ds1621",
		.of_match_table	= ds1621_of_match,
	},
	.probe		= ds1621_probe,
	.id_table	= ds1621_id,
};

module_i2c_driver(ds1621_driver);

MODULE_AUTHOR("Christian W. Zuckschwerdt <zany@triq.net>");
MODULE_DESCRIPTION("DS1621 driver");
MODULE_LICENSE("GPL");
