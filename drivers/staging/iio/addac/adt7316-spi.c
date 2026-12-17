// SPDX-License-Identifier: GPL-2.0+
/*
 * API bus driver for ADT7316/7/8 ADT7516/7/9 digital temperature
 * sensor, ADC and DAC
 *
 * Copyright 2010 Analog Devices Inc.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/iio/iio.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/regmap.h>
#include <linux/spi/spi.h>

#include "adt7316.h"

#define ADT7316_SPI_MAX_FREQ_HZ		5000000
#define ADT7316_SPI_CMD_READ		0x91
#define ADT7316_SPI_CMD_WRITE		0x90

struct adt7316_spi_state {
	struct spi_device *spi;
	/*
	 * DMA (thus cache coherency maintenance) requires the
	 * transfer buffers to live in their own cache lines.
	 */
	u8 tx_buf[3] __aligned(IIO_DMA_MINALIGN);
	u8 rx_buf;
};

/*
 * adt7316 register access by SPI
 */

static int adt7316_spi_regmap_read(void *context, unsigned int reg,
				   unsigned int *val)
{
	struct adt7316_spi_state *st = context;
	struct spi_transfer xfers[2] = {
		{
			.tx_buf = st->tx_buf,
			.len = 1,
		},
		{
			.rx_buf = &st->rx_buf,
			.len = 1,
		},
	};
	int ret;

	st->tx_buf[0] = ADT7316_SPI_CMD_WRITE;
	st->tx_buf[1] = reg;

	ret = spi_write(st->spi, st->tx_buf, 2);
	if (ret < 0) {
		dev_err(&st->spi->dev, "SPI fail to select reg\n");
		return ret;
	}

	st->tx_buf[0] = ADT7316_SPI_CMD_READ;

	ret = spi_sync_transfer(st->spi, xfers, ARRAY_SIZE(xfers));
	if (ret < 0) {
		dev_err(&st->spi->dev, "SPI read data error\n");
		return ret;
	}

	*val = st->rx_buf;

	return 0;
}

static int adt7316_spi_regmap_write(void *context, unsigned int reg,
				    unsigned int val)
{
	struct adt7316_spi_state *st = context;
	int ret;

	st->tx_buf[0] = ADT7316_SPI_CMD_WRITE;
	st->tx_buf[1] = reg;
	st->tx_buf[2] = val;

	ret = spi_write(st->spi, st->tx_buf, 3);
	if (ret < 0) {
		dev_err(&st->spi->dev, "SPI write error\n");
		return ret;
	}

	return 0;
}

static const struct regmap_bus adt7316_spi_regmap_bus = {
	.reg_read = adt7316_spi_regmap_read,
	.reg_write = adt7316_spi_regmap_write,
};

static const struct regmap_config adt7316_spi_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
};

/*
 * device probe and remove
 */

static int adt7316_spi_probe(struct spi_device *spi_dev)
{
	struct adt7316_spi_state *st;
	struct regmap *regmap;

	/* don't exceed max specified SPI CLK frequency */
	if (spi_dev->max_speed_hz > ADT7316_SPI_MAX_FREQ_HZ) {
		dev_err(&spi_dev->dev, "SPI CLK %d Hz?\n",
			spi_dev->max_speed_hz);
		return -EINVAL;
	}

	st = devm_kzalloc(&spi_dev->dev, sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;

	st->spi = spi_dev;

	regmap = devm_regmap_init(&spi_dev->dev, &adt7316_spi_regmap_bus,
				  st, &adt7316_spi_regmap_config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	/*
	 * The device powers up in I2C mode. Switching to SPI mode
	 * requires sending a sequence of SPI writes as described in
	 * the datasheet "ADT7316/ADT7317/ADT7318", Rev. B,
	 * in the "Serial Interface Selection" section.
	 *
	 * During this sequence, the device may still be in I2C mode,
	 * so SPI transactions may not be recognized and can fail.
	 * Such errors are therefore ignored.
	 *
	 * TL;DR: Do not change this!
	 */
	regmap_write(regmap, 0, 0);
	regmap_write(regmap, 0, 0);
	regmap_write(regmap, 0, 0);

	return adt7316_probe(&spi_dev->dev, regmap, spi_dev->irq,
			     spi_dev->modalias);
}

static const struct spi_device_id adt7316_spi_id[] = {
	{ .name = "adt7316" },
	{ .name = "adt7317" },
	{ .name = "adt7318" },
	{ .name = "adt7516" },
	{ .name = "adt7517" },
	{ .name = "adt7519" },
	{ }
};
MODULE_DEVICE_TABLE(spi, adt7316_spi_id);

static const struct of_device_id adt7316_of_spi_match[] = {
	{ .compatible = "adi,adt7316" },
	{ .compatible = "adi,adt7317" },
	{ .compatible = "adi,adt7318" },
	{ .compatible = "adi,adt7516" },
	{ .compatible = "adi,adt7517" },
	{ .compatible = "adi,adt7519" },
	{ }
};

MODULE_DEVICE_TABLE(of, adt7316_of_spi_match);

static struct spi_driver adt7316_driver = {
	.driver = {
		.name = "adt7316",
		.of_match_table = adt7316_of_spi_match,
		.pm = pm_sleep_ptr(&adt7316_pm_ops),
	},
	.probe = adt7316_spi_probe,
	.id_table = adt7316_spi_id,
};
module_spi_driver(adt7316_driver);

MODULE_AUTHOR("Sonic Zhang <sonic.zhang@analog.com>");
MODULE_DESCRIPTION("SPI bus driver for Analog Devices ADT7316/7/8 and ADT7516/7/9 digital temperature sensor, ADC and DAC");
MODULE_LICENSE("GPL v2");
