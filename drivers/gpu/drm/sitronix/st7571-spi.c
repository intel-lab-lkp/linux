// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Driver for Sitronix ST7571 connected via SPI bus.
 *
 * Copyright (C) 2025 Marcus Folkesson <marcus.folkesson@gmail.com>
 */

#include <linux/spi/spi.h>
#include <linux/module.h>
#include <linux/regmap.h>

#include "st7571.h"

static const struct regmap_config st7571_spi_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.can_multi_write = true,
};

struct spi_device_data {
	struct spi_device *spi;
	struct gpio_desc *dc_gpio;
};

static int regmap_spi_write(void *context, const void *data, size_t count);
static int regmap_spi_read(void *context, const void *reg, size_t reg_size,
			   void *val, size_t val_size);

static const struct regmap_bus regmap_spi_dc_bus = {
	.write = regmap_spi_write,
	.read = regmap_spi_read,
};

static int regmap_spi_write(void *context, const void *data, size_t count)
{
	struct spi_device_data *spi_data = context;
	const u8 *buf = data;
	u8 mode;
	size_t num_data_bytes;
	const u8 *data_bytes;
	int write_result;
	const u8 *cmdbuf;
	const u8 *databuf;

	/*
	 * count is required to be at least two bytes. The first byte is mode,
	 * which can be either ST7571_COMMAND_MODE or ST7571_DATA_MODE. If the
	 * first byte is ST7571_COMMAND_MODE, the second byte is a command
	 * (register address). If the first byte is ST7571_DATA_MODE the second
	 * byte is a data byte.
	 */

	if (count < 2)
		return -EINVAL;

	mode = buf[0];

	if (mode == ST7571_COMMAND_MODE) {
		gpiod_set_value_cansleep(spi_data->dc_gpio, 0);

		cmdbuf = kmemdup(&buf[1], 1, GFP_KERNEL);
		if (!cmdbuf)
			return -ENOMEM;

		write_result = spi_write(spi_data->spi, cmdbuf, 1);
		kfree(cmdbuf);

		if (write_result != 0)
			return write_result;

		num_data_bytes = count - 2;

		if (num_data_bytes > 0) {
			gpiod_set_value_cansleep(spi_data->dc_gpio, 1);
			data_bytes = &buf[2];
			databuf = kmemdup(data_bytes, num_data_bytes, GFP_KERNEL);

			write_result = spi_write(spi_data->spi, databuf, num_data_bytes);
			kfree(databuf);

			if (write_result != 0)
				return write_result;
		}
	} else if (mode == ST7571_DATA_MODE) {
		num_data_bytes = count - 1;

		if (num_data_bytes > 0) {
			gpiod_set_value_cansleep(spi_data->dc_gpio, 1);
			data_bytes = &buf[1];
			databuf = kmemdup(data_bytes, num_data_bytes, GFP_KERNEL);
			write_result = spi_write(spi_data->spi, databuf, num_data_bytes);
			kfree(databuf);

			if (write_result != 0)
				return write_result;
		}

	} else {
		/* Unsupported mode */
		return -EINVAL;
	}

	return 0;
}

/* The st7571 driver does not read registers but regmap expects a .read */
static int regmap_spi_read(void *context, const void *reg, size_t reg_size,
			   void *val, size_t val_size)
{
	return -EOPNOTSUPP;
}

static int st7571_spi_probe(struct spi_device *spi)
{
	struct st7571_device *st7571;
	struct regmap *regmap;
	struct spi_device_data *spi_data;

	spi_data = devm_kzalloc(&spi->dev, sizeof(*spi_data), GFP_KERNEL);
	if (IS_ERR(spi_data))
		return dev_err_probe(&spi->dev, PTR_ERR(regmap),
				     "Failed to initialize spi data\n");

	spi_data->spi = spi;
	spi_data->dc_gpio = devm_gpiod_get(&spi->dev, "dc", GPIOD_OUT_LOW);

	if (IS_ERR(spi_data->dc_gpio))
		/* init regmap for 3 line SPI */
		regmap = devm_regmap_init_spi(spi, &st7571_spi_regmap_config);
	else
		/* init regmap for 4 line SPI */
		regmap = devm_regmap_init(&spi->dev, &regmap_spi_dc_bus,
					  spi_data, &st7571_spi_regmap_config);

	if (IS_ERR(regmap))
		return dev_err_probe(&spi->dev, PTR_ERR(regmap),
				     "Failed to initialize regmap\n");

	st7571 = st7571_probe(&spi->dev, regmap);
	if (IS_ERR(st7571))
		return dev_err_probe(&spi->dev, PTR_ERR(st7571),
				     "Failed to initialize regmap\n");

	st7571->spi_data = spi_data;
	spi_set_drvdata(spi, st7571);

	return 0;
}

static void st7571_spi_remove(struct spi_device *spi)
{
	struct st7571_device *st7571 = spi_get_drvdata(spi);

	st7571_remove(st7571);
}

static const struct of_device_id st7571_of_match[] = {
	{ .compatible = "sitronix,st7567", .data = &st7567_config },
	{ .compatible = "sitronix,st7571", .data = &st7571_config },
	{ .compatible = "sitronix,st75156", .data = &st75156_config },
	{},
};
MODULE_DEVICE_TABLE(of, st7571_of_match);

static const struct spi_device_id st7571_spi_id[] = {
	{ "st7567", 0 },
	{ "st7571", 0 },
	{ "st75156", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, st7571_spi_id);

static struct spi_driver st7571_spi_driver = {
	.driver = {
		.name = "st7571-spi",
		.of_match_table = st7571_of_match,
	},
	.probe = st7571_spi_probe,
	.remove = st7571_spi_remove,
	.id_table = st7571_spi_id,
};

module_spi_driver(st7571_spi_driver);

MODULE_AUTHOR("Marcus Folkesson <marcus.folkesson@gmail.com>");
MODULE_DESCRIPTION("DRM Driver for Sitronix ST7571 LCD controller (SPI)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DRM_ST7571");
