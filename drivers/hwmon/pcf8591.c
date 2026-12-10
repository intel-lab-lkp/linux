// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2001-2004 Aurelien Jarno <aurelien@aurel32.net>
 * Ported to Linux 2.6 by Aurelien Jarno <aurelien@aurel32.net> with
 * the help of Jean Delvare <jdelvare@suse.de>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>

/* Insmod parameters */
static int input_mode;
module_param(input_mode, int, 0);
MODULE_PARM_DESC(input_mode,
		 "Analog input mode:\n"
		 " 0 = four single ended inputs\n"
		 " 1 = three differential inputs\n"
		 " 2 = single ended and differential mixed\n"
		 " 3 = two differential inputs\n");

/*
 * The PCF8591 control byte
 *      7    6    5    4    3    2    1    0
 *   |  0 |AOEF|   AIP   |  0 |AINC|  AICH   |
 */

/* Analog Output Enable Flag (analog output active if 1) */
#define PCF8591_CONTROL_AOEF		0x40

/*
 * Analog Input Programming
 * 0x00 = four single ended inputs
 * 0x10 = three differential inputs
 * 0x20 = single ended and differential mixed
 * 0x30 = two differential inputs
 */
#define PCF8591_CONTROL_AIP_MASK	0x30

/* Autoincrement Flag (switch on if 1) */
#define PCF8591_CONTROL_AINC		0x04

/*
 * Channel selection
 * 0x00 = channel 0
 * 0x01 = channel 1
 * 0x02 = channel 2
 * 0x03 = channel 3
 */
#define PCF8591_CONTROL_AICH_MASK	0x03

/* Initial values */
#define PCF8591_INIT_CONTROL	((input_mode << 4) | PCF8591_CONTROL_AOEF)
#define PCF8591_INIT_AOUT	0	/* DAC out = 0 */

/* Conversions */
static int pcf8591_reg_to_signed(u8 reg)
{
	return (reg & 0x80) ? reg - 256 : reg;
}

struct pcf8591_data {
	/* protects control and aout */
	struct mutex update_lock;

	struct i2c_client *client;

	u8 control;
	u8 aout;
};

static int pcf8591_read_channel(struct pcf8591_data *data, int channel,
				long *val)
{
	u8 value;
	int ret;

	mutex_lock(&data->update_lock);

	if ((data->control & PCF8591_CONTROL_AICH_MASK) != channel) {
		data->control = (data->control & ~PCF8591_CONTROL_AICH_MASK)
				| channel;
		ret = i2c_smbus_write_byte(data->client, data->control);
		if (ret)
			goto out;

		/*
		 * The first byte transmitted after a channel change
		 * contains the conversion code of the previous read cycle.
		 * FLUSH IT!
		 */
		ret = i2c_smbus_read_byte(data->client);
		if (ret < 0)
			goto out;
	}

	ret = i2c_smbus_read_byte(data->client);
	if (ret < 0)
		goto out;
	value = ret;

	if ((channel == 2 && input_mode == 2) ||
	    (channel != 3 && (input_mode == 1 || input_mode == 3)))
		*val = 10 * pcf8591_reg_to_signed(value);
	else
		*val = 10 * value;

	ret = 0;
out:
	mutex_unlock(&data->update_lock);
	return ret;
}

static bool pcf8591_channel_visible(int channel)
{
	switch (input_mode) {
	case 0:	/* four single ended inputs */
		return true;
	case 3:	/* two differential inputs */
		return channel < 2;
	default:	/* three differential or mixed inputs */
		return channel < 3;
	}
}

static umode_t pcf8591_is_visible(const void *drvdata,
				  enum hwmon_sensor_types type,
				  u32 attr, int channel)
{
	if (type != hwmon_in || attr != hwmon_in_input)
		return 0;

	return pcf8591_channel_visible(channel) ? 0444 : 0;
}

static int pcf8591_read(struct device *dev, enum hwmon_sensor_types type,
			u32 attr, int channel, long *val)
{
	struct pcf8591_data *data = dev_get_drvdata(dev);

	if (type != hwmon_in || attr != hwmon_in_input)
		return -EOPNOTSUPP;

	return pcf8591_read_channel(data, channel, val);
}

static const struct hwmon_ops pcf8591_hwmon_ops = {
	.is_visible = pcf8591_is_visible,
	.read = pcf8591_read,
};

static const struct hwmon_channel_info * const pcf8591_info[] = {
	HWMON_CHANNEL_INFO(in,
			   HWMON_I_INPUT,
			   HWMON_I_INPUT,
			   HWMON_I_INPUT,
			   HWMON_I_INPUT),
	NULL
};

static const struct hwmon_chip_info pcf8591_chip_info = {
	.ops = &pcf8591_hwmon_ops,
	.info = pcf8591_info,
};

static ssize_t out0_output_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct pcf8591_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", data->aout * 10);
}

static ssize_t out0_output_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct pcf8591_data *data = dev_get_drvdata(dev);
	unsigned long val;
	int ret;

	ret = kstrtoul(buf, 10, &val);
	if (ret)
		return ret;

	val /= 10;
	if (val > 255)
		return -EINVAL;

	mutex_lock(&data->update_lock);
	data->aout = val;
	ret = i2c_smbus_write_byte_data(data->client, data->control,
					data->aout);
	mutex_unlock(&data->update_lock);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(out0_output);

static ssize_t out0_enable_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct pcf8591_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n",
			  !!(data->control & PCF8591_CONTROL_AOEF));
}

static ssize_t out0_enable_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct pcf8591_data *data = dev_get_drvdata(dev);
	unsigned long val;
	int ret;

	ret = kstrtoul(buf, 10, &val);
	if (ret)
		return ret;

	mutex_lock(&data->update_lock);
	if (val)
		data->control |= PCF8591_CONTROL_AOEF;
	else
		data->control &= ~PCF8591_CONTROL_AOEF;
	ret = i2c_smbus_write_byte(data->client, data->control);
	mutex_unlock(&data->update_lock);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(out0_enable);

static struct attribute *pcf8591_extra_attrs[] = {
	&dev_attr_out0_enable.attr,
	&dev_attr_out0_output.attr,
	NULL
};

static const struct attribute_group pcf8591_extra_group = {
	.attrs = pcf8591_extra_attrs,
};

static const struct attribute_group *pcf8591_extra_groups[] = {
	&pcf8591_extra_group,
	NULL
};

static int pcf8591_init_client(struct pcf8591_data *data)
{
	int ret;

	data->control = PCF8591_INIT_CONTROL;
	data->aout = PCF8591_INIT_AOUT;

	ret = i2c_smbus_write_byte_data(data->client, data->control,
					data->aout);
	if (ret)
		return ret;

	/*
	 * The first byte transmitted contains the conversion code of the
	 * previous read cycle. FLUSH IT!
	 */
	i2c_smbus_read_byte(data->client);

	return 0;
}

static int pcf8591_probe(struct i2c_client *client)
{
	struct pcf8591_data *data;
	struct device *hwmon;
	int ret;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_BYTE | I2C_FUNC_SMBUS_BYTE_DATA))
		return -EOPNOTSUPP;

	data = devm_kzalloc_obj(&client->dev, struct pcf8591_data);
	if (!data)
		return -ENOMEM;

	data->client = client;
	mutex_init(&data->update_lock);

	ret = pcf8591_init_client(data);
	if (ret) {
		dev_err(&client->dev, "failed to initialize chip: %d\n", ret);
		return ret;
	}

	hwmon = devm_hwmon_device_register_with_info(&client->dev, "pcf8591",
						     data,
						     &pcf8591_chip_info,
						     pcf8591_extra_groups);
	return PTR_ERR_OR_ZERO(hwmon);
}

static const struct i2c_device_id pcf8591_id[] = {
	{ "pcf8591", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, pcf8591_id);

static const struct of_device_id pcf8591_of_match[] = {
	{ .compatible = "nxp,pcf8591" },
	{ }
};
MODULE_DEVICE_TABLE(of, pcf8591_of_match);

static struct i2c_driver pcf8591_driver = {
	.driver = {
		.name		= "pcf8591",
		.of_match_table	= pcf8591_of_match,
	},
	.probe		= pcf8591_probe,
	.id_table	= pcf8591_id,
};

static int __init pcf8591_init(void)
{
	if (input_mode < 0 || input_mode > 3) {
		pr_warn("invalid input_mode (%d)\n", input_mode);
		input_mode = 0;
	}
	return i2c_add_driver(&pcf8591_driver);
}

static void __exit pcf8591_exit(void)
{
	i2c_del_driver(&pcf8591_driver);
}

MODULE_AUTHOR("Aurelien Jarno <aurelien@aurel32.net>");
MODULE_DESCRIPTION("PCF8591 driver");
MODULE_LICENSE("GPL");

module_init(pcf8591_init);
module_exit(pcf8591_exit);
