// SPDX-License-Identifier: GPL-2.0

#include <linux/spi/spi.h>

#ifdef CONFIG_SPI

__rust_helper
void rust_helper_spi_unregister_driver(struct spi_driver *sdrv)
{
	spi_unregister_driver(sdrv);
}

__rust_helper
int rust_helper_spi_write(struct spi_device *spi, const void *buf, size_t len)
{
	return spi_write(spi, buf, len);
}

__rust_helper
int rust_helper_spi_read(struct spi_device *spi, void *buf, size_t len)
{
	return spi_read(spi, buf, len);
}

#endif
