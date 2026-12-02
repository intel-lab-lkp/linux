// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Novatek NVT touchscreen controller - SPI bus glue
 *
 * The controller is reachable over SPI on boards that wire the interrupt and
 * reset lines to the SoC instead of using an I2C bus; the register space and
 * the touch packet format are the same, only the read framing differs: the
 * register address byte is followed by one dummy byte, then the data is
 * clocked out.
 */

#include <linux/module.h>
#include <linux/spi/spi.h>

#include "novatek-nvt-ts.h"

static int nvt_ts_spi_read(struct nvt_ts_data *data, u8 reg, u8 *buf,
			   size_t count)
{
	struct spi_device *spi = to_spi_device(data->dev);
	u8 cmd[2] = { reg & 0x7f, 0 };

	/*
	 * One message so that the chip select stays asserted between the
	 * address/dummy bytes and the payload; spi_write_then_read() bounces
	 * the buffers when the controller cannot DMA from them.
	 */
	return spi_write_then_read(spi, cmd, sizeof(cmd), buf, count);
}

static int nvt_ts_spi_write(struct nvt_ts_data *data, const u8 *buf,
			    size_t count)
{
	struct spi_device *spi = to_spi_device(data->dev);

	return spi_write(spi, buf, count);
}

static const struct nvt_ts_bus_ops nvt_ts_spi_bus_ops = {
	.read = nvt_ts_spi_read,
	.write = nvt_ts_spi_write,
};

static int nvt_ts_spi_probe(struct spi_device *spi)
{
	const struct nvt_ts_chip_data *chip = spi_get_device_match_data(spi);

	if (!chip)
		return -EINVAL;

	return nvt_ts_probe(&spi->dev, &nvt_ts_spi_bus_ops, chip, spi->irq,
			    BUS_SPI, dev_name(&spi->dev));
}

static const struct of_device_id nvt_ts_spi_of_match[] = {
	{ .compatible = "novatek,nt11205-ts", .data = &nvt_nt11205_ts_data },
	{ .compatible = "novatek,nt36536-ts", .data = &nvt_nt36536_ts_data },
	{ .compatible = "novatek,nt36672a-ts", .data = &nvt_nt36672a_ts_data },
	{ }
};
MODULE_DEVICE_TABLE(of, nvt_ts_spi_of_match);

static const struct spi_device_id nvt_ts_spi_id[] = {
	{ .name = "nt11205-ts", .driver_data = (unsigned long)&nvt_nt11205_ts_data },
	{ .name = "nt36536-ts", .driver_data = (unsigned long)&nvt_nt36536_ts_data },
	{ .name = "nt36672a-ts", .driver_data = (unsigned long)&nvt_nt36672a_ts_data },
	{ }
};
MODULE_DEVICE_TABLE(spi, nvt_ts_spi_id);

static DEFINE_SIMPLE_DEV_PM_OPS(nvt_ts_spi_pm_ops, nvt_ts_suspend, nvt_ts_resume);

static struct spi_driver nvt_ts_spi_driver = {
	.driver = {
		.name		= "novatek-nvt-ts-spi",
		.pm		= pm_sleep_ptr(&nvt_ts_spi_pm_ops),
		.of_match_table	= nvt_ts_spi_of_match,
	},
	.probe		= nvt_ts_spi_probe,
	.id_table	= nvt_ts_spi_id,
};

module_spi_driver(nvt_ts_spi_driver);

MODULE_DESCRIPTION("Novatek NVT touchscreen SPI driver");
MODULE_AUTHOR("Hans de Goede <hdegoede@redhat.com>");
MODULE_LICENSE("GPL");
