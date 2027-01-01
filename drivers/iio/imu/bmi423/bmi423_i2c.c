// SPDX-License-Identifier: GPL-2.0

#include <linux/array_size.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/types.h>

#include "bmi423.h"

#define BMI423_NUM_DUMMY_BYTES 2
#define BMI423_SCAN_LEN 15
#define BMI423_I2C_MAX_RX_BUFFER_SIZE \
	(BMI423_NUM_DUMMY_BYTES + BMI423_SCAN_LEN * sizeof(s16))

struct bmi423_i2c_priv {
	struct i2c_client *i2c;
	u8 i2c_rx_buffer[BMI423_I2C_MAX_RX_BUFFER_SIZE];
};

static int bmi423_regmap_i2c_read(void *context, const void *reg_buf,
				  size_t reg_size, void *val_buf,
				  size_t val_size)
{
	struct bmi423_i2c_priv *priv = context;
	int ret;

	if (val_size + BMI423_NUM_DUMMY_BYTES > BMI423_I2C_MAX_RX_BUFFER_SIZE)
		return -EINVAL;

	struct i2c_msg msgs[] = {
		{
			.addr = priv->i2c->addr,
			.flags = priv->i2c->flags,
			.len = reg_size,
			.buf = (u8 *)reg_buf,
		},
		{
			.addr = priv->i2c->addr,
			.len = val_size + BMI423_NUM_DUMMY_BYTES,
			.buf = priv->i2c_rx_buffer,
			.flags = priv->i2c->flags | I2C_M_RD,
		},
	};

	ret = i2c_transfer(priv->i2c->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;

	memcpy(val_buf, priv->i2c_rx_buffer + BMI423_NUM_DUMMY_BYTES, val_size);

	return 0;
}

static int bmi423_regmap_i2c_write(void *context, const void *data,
				   size_t count)
{
	struct bmi423_i2c_priv *priv = context;
	u8 reg;
	int ret;

	reg = *(u8 *)data;
	ret = i2c_smbus_write_i2c_block_data(priv->i2c, reg,
					     count - sizeof(u8),
					     data + sizeof(u8));
	/*
	 * The BMI423 requires at least 2 us of idle time between a write
	 * and the next register access (datasheet section 6.3.1).
	 */
	fsleep(2);

	return ret;
}

static const struct regmap_bus bmi423_regmap_bus = {
	.read = bmi423_regmap_i2c_read,
	.write = bmi423_regmap_i2c_write,
};

static int bmi423_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct bmi423_i2c_priv *priv;
	struct regmap *regmap;

	if (!i2c_check_functionality(i2c->adapter,
				     I2C_FUNC_I2C |
				     I2C_FUNC_SMBUS_WRITE_I2C_BLOCK))
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "Required I2C functionality not supported\n");

	priv = devm_kzalloc_obj(dev, *priv);
	if (!priv)
		return -ENOMEM;

	priv->i2c = i2c;
	regmap = devm_regmap_init(dev, &bmi423_regmap_bus, priv,
				  &bmi423_regmap_config);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap),
				     "Failed to initialize I2C Regmap\n");

	return bmi423_core_probe(dev, regmap);
}

static const struct i2c_device_id bmi423_i2c_ids[] = {
	{ .name = "bmi423" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, bmi423_i2c_ids);

static const struct of_device_id bmi423_of_i2c_match[] = {
	{ .compatible = "bosch,bmi423" },
	{ }
};
MODULE_DEVICE_TABLE(of, bmi423_of_i2c_match);

static struct i2c_driver bmi423_i2c_driver = {
	.driver = {
		.name = "bmi423",
		.of_match_table = bmi423_of_i2c_match,
	},
	.probe = bmi423_i2c_probe,
	.id_table = bmi423_i2c_ids,
};
module_i2c_driver(bmi423_i2c_driver);

MODULE_DESCRIPTION("Bosch BMI423 I2C driver");
MODULE_AUTHOR("Zhang Zichun <zichun.zhang.dev@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_BMI423");
