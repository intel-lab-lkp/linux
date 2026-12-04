// SPDX-License-Identifier: (GPL-2.0 OR MIT)
/*
 * SPI core driver for the Ocelot chip family.
 *
 * This driver will handle everything necessary to allow for communication over
 * SPI to the VSC7511, VSC7512, VSC7513 and VSC7514 chips and the LAN9645x
 * family. The main functions are to prepare the chip's SPI interface for a
 * specific bus speed, and a host processor's endianness. This will create and
 * distribute regmaps for any children.
 *
 * Copyright 2021-2022 Innovative Advantage Inc.
 *
 * Author: Colin Foster <colin.foster@in-advantage.com>
 */

#include <linux/cache.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/spi/spi.h>
#include <linux/types.h>
#include <linux/units.h>

#include "ocelot.h"

#define REG_DEV_CPUORG_IF_CTRL		0x0000
#define REG_DEV_CPUORG_IF_CFGSTAT	0x0004

#define CFGSTAT_IF_NUM_VCORE		(0 << 24)
#define CFGSTAT_IF_NUM_VRAP		(1 << 24)
#define CFGSTAT_IF_NUM_SI		(2 << 24)
#define CFGSTAT_IF_NUM_MIIM		(3 << 24)

#define VSC7512_DEVCPU_ORG_RES_START	0x71000000
#define VSC7512_DEVCPU_ORG_RES_SIZE	0x38

#define VSC7512_CHIP_REGS_RES_START	0x71070000
#define VSC7512_CHIP_REGS_RES_SIZE	0x14

#define LAN9645X_IF_CTRL		0x1c
#define LAN9645X_IF_CFGSTAT		0x20
#define LAN9645X_RESET_PADDING_BYTES	15
#define LAN9645X_REG_ACCESS_TIME_US	2

#define OCELOT_SPI_ADDR_SIZE		3
#define OCELOT_SPI_MAX_PADDING_BYTES	15
#define OCELOT_SPI_VAL_SIZE		4
#define OCELOT_SPI_XFER_BUF_SIZE	(OCELOT_SPI_ADDR_SIZE + \
					 OCELOT_SPI_MAX_PADDING_BYTES + \
					 OCELOT_SPI_VAL_SIZE)

static const struct resource vsc7512_dev_cpuorg_resource =
	DEFINE_RES_REG_NAMED(VSC7512_DEVCPU_ORG_RES_START,
			     VSC7512_DEVCPU_ORG_RES_SIZE,
			     "devcpu_org");

static const struct resource vsc7512_gcb_resource =
	DEFINE_RES_REG_NAMED(VSC7512_CHIP_REGS_RES_START,
			     VSC7512_CHIP_REGS_RES_SIZE,
			     "devcpu_gcb_chip_regs");

static const struct resource lan9645x_gcb_resource =
	DEFINE_RES_REG_NAMED(LAN9645X_GCB_RES_START, LAN9645X_GCB_RES_SIZE,
			     "devcpu_gcb");

struct ocelot_spi_regmap_ctx {
	struct device *dev;
	u8 tx[OCELOT_SPI_XFER_BUF_SIZE] __aligned(ARCH_DMA_MINALIGN);
	u8 rx[OCELOT_SPI_XFER_BUF_SIZE] __aligned(ARCH_DMA_MINALIGN);
};

static int vsc7512_spi_padding_bytes(u32 max_speed_hz)
{
	if (max_speed_hz <= 500000)
		return 0;

	/*
	 * Calculation taken from the manual for IF_CFGSTAT:IF_CFG. Register
	 * access time is 1us, so we need to configure and send out enough
	 * padding bytes between the read request and data transmission that
	 * lasts at least 1 microsecond.
	 */
	return 1 + (max_speed_hz / HZ_PER_MHZ + 2) / 8;
}

static int lan9645x_spi_padding_bytes(u32 max_speed_hz)
{
	/*
	 * The datasheet gives the maximum SPI clock for a number of padding
	 * bytes as (IF_CFGSTAT.IF_CFG * 8 - 1.5) / access_time.
	 */
	return DIV_ROUND_UP_ULL((u64)max_speed_hz * LAN9645X_REG_ACCESS_TIME_US + 1500000,
				8000000);
}

static int ocelot_spi_initialize(struct device *dev)
{
	struct ocelot_ddata *ddata = dev_get_drvdata(dev);
	u32 val, check;
	int err;

	val = OCELOT_SPI_BYTE_ORDER;

	/*
	 * The SPI address must be big-endian, but we want the payload to match
	 * our CPU. These are two bits (0 and 1) but they're repeated such that
	 * the write from any configuration will be valid. The four
	 * configurations are:
	 *
	 * 0b00: little-endian, MSB first
	 * |            111111   | 22221111 | 33222222 |
	 * | 76543210 | 54321098 | 32109876 | 10987654 |
	 *
	 * 0b01: big-endian, MSB first
	 * | 33222222 | 22221111 | 111111   |          |
	 * | 10987654 | 32109876 | 54321098 | 76543210 |
	 *
	 * 0b10: little-endian, LSB first
	 * |              111111 | 11112222 | 22222233 |
	 * | 01234567 | 89012345 | 67890123 | 45678901 |
	 *
	 * 0b11: big-endian, LSB first
	 * | 22222233 | 11112222 |   111111 |          |
	 * | 45678901 | 67890123 | 89012345 | 01234567 |
	 */
	err = regmap_write(ddata->cpuorg_regmap, ddata->if_ctrl, val);
	if (err)
		return err;

	/*
	 * Apply the number of padding bytes between a read request and the data
	 * payload. Some registers have access times of up to 1us on the VSC7512
	 * and 2us on the LAN9645x, so if the first payload bit is shifted out
	 * too quickly, the read will fail.
	 */
	val = ddata->spi_padding_bytes;
	err = regmap_write(ddata->cpuorg_regmap, ddata->if_cfgstat, val);
	if (err)
		return err;

	/*
	 * After we write the interface configuration, read it back here. This
	 * will verify several different things. The first is that the number of
	 * padding bytes actually got written correctly. These are found in bits
	 * 0:3.
	 *
	 * The second is that bit 16 is cleared. Bit 16 is IF_CFGSTAT:IF_STAT,
	 * and will be set if the register access is too fast. This would be in
	 * the condition that the number of padding bytes is insufficient for
	 * the SPI bus frequency.
	 *
	 * The last check is for bits 31:24, which define the interface by which
	 * the registers are being accessed. Since we're accessing them via the
	 * serial interface, it must return IF_NUM_SI. LAN9645x does not have
	 * this field.
	 */
	check = val | ddata->if_cfgstat_si;

	err = regmap_read(ddata->cpuorg_regmap, ddata->if_cfgstat, &val);
	if (err)
		return err;

	if (check != val)
		return -ENODEV;

	return 0;
}

static const struct regmap_config ocelot_spi_regmap_config = {
	.reg_bits = 24,
	.reg_stride = 4,
	.reg_shift = REGMAP_DOWNSHIFT(2),
	.val_bits = 32,

	.write_flag_mask = 0x80,

	.use_single_read = true,
	.use_single_write = true,
	.can_multi_write = false,

	.reg_format_endian = REGMAP_ENDIAN_BIG,
	.val_format_endian = REGMAP_ENDIAN_NATIVE,
};

static int ocelot_spi_regmap_bus_read(void *context, const void *reg, size_t reg_size,
				      void *val, size_t val_size)
{
	struct spi_transfer xfers[3] = {0};
	struct device *dev = context;
	struct ocelot_ddata *ddata;
	struct spi_device *spi;
	unsigned int index = 0;

	ddata = dev_get_drvdata(dev);
	spi = to_spi_device(dev);

	xfers[index].tx_buf = reg;
	xfers[index].len = reg_size;
	index++;

	if (ddata->spi_padding_bytes) {
		xfers[index].len = ddata->spi_padding_bytes;
		xfers[index].tx_buf = ddata->dummy_buf;
		xfers[index].dummy_data = 1;
		index++;
	}

	xfers[index].rx_buf = val;
	xfers[index].len = val_size;
	index++;

	return spi_sync_transfer(spi, xfers, index);
}

static int ocelot_spi_regmap_bus_write(void *context, const void *data, size_t count)
{
	struct device *dev = context;
	struct spi_device *spi = to_spi_device(dev);

	return spi_write(spi, data, count);
}

static const struct regmap_bus ocelot_spi_regmap_bus = {
	.write = ocelot_spi_regmap_bus_write,
	.read = ocelot_spi_regmap_bus_read,
};

static int ocelot_spi_regmap_xfer_read(void *context, const void *reg,
				       size_t reg_size, void *val,
				       size_t val_size)
{
	struct ocelot_spi_regmap_ctx *ctx = context;
	struct ocelot_ddata *ddata = dev_get_drvdata(ctx->dev);
	struct spi_transfer xfer = {};
	size_t off;
	int err;

	if (reg_size != OCELOT_SPI_ADDR_SIZE || val_size != OCELOT_SPI_VAL_SIZE ||
	    ddata->spi_padding_bytes > OCELOT_SPI_MAX_PADDING_BYTES)
		return -EINVAL;

	off = OCELOT_SPI_ADDR_SIZE + ddata->spi_padding_bytes;

	memcpy(ctx->tx, reg, OCELOT_SPI_ADDR_SIZE);

	xfer.tx_buf = ctx->tx;
	xfer.rx_buf = ctx->rx;
	xfer.len = off + OCELOT_SPI_VAL_SIZE;

	err = spi_sync_transfer(to_spi_device(ctx->dev), &xfer, 1);
	if (err)
		return err;

	memcpy(val, &ctx->rx[off], OCELOT_SPI_VAL_SIZE);

	return 0;
}

static int ocelot_spi_regmap_xfer_write(void *context, const void *data,
					size_t count)
{
	struct ocelot_spi_regmap_ctx *ctx = context;

	return spi_write(to_spi_device(ctx->dev), data, count);
}

static const struct regmap_bus ocelot_spi_regmap_xfer_bus = {
	.write = ocelot_spi_regmap_xfer_write,
	.read = ocelot_spi_regmap_xfer_read,
};

static bool ocelot_spi_full_duplex(struct spi_device *spi)
{
	return !(spi->controller->flags & SPI_CONTROLLER_HALF_DUPLEX) &&
	       !(spi->mode & SPI_3WIRE);
}

struct regmap *ocelot_spi_init_regmap(struct device *dev, const struct resource *res)
{
	struct ocelot_ddata *ddata = dev_get_drvdata(dev);
	struct ocelot_spi_regmap_ctx *ctx;
	struct regmap_config regmap_config;

	memcpy(&regmap_config, &ocelot_spi_regmap_config, sizeof(regmap_config));

	regmap_config.name = res->name;
	regmap_config.max_register = resource_size(res) - 1;
	regmap_config.reg_base = res->start;

	/*
	 * Without single transfer reads, the address, the padding bytes and
	 * the value of a read are sent as three transfers.
	 */
	if (!ddata->single_xfer_read)
		return devm_regmap_init(dev, &ocelot_spi_regmap_bus, dev, &regmap_config);

	ctx = devm_kzalloc_obj(dev, *ctx);
	if (!ctx)
		return ERR_PTR(-ENOMEM);

	ctx->dev = dev;

	return devm_regmap_init(dev, &ocelot_spi_regmap_xfer_bus, ctx, &regmap_config);
}
EXPORT_SYMBOL_NS(ocelot_spi_init_regmap, "MFD_OCELOT_SPI");

static int ocelot_spi_probe(struct spi_device *spi)
{
	const struct resource *cpuorg_res, *gcb_res;
	int padding, reset_padding = 0, dummy_len;
	struct device *dev = &spi->dev;
	struct ocelot_ddata *ddata;
	struct regmap *r;
	int err;

	ddata = devm_kzalloc_obj(dev, *ddata);
	if (!ddata)
		return -ENOMEM;

	ddata->chip = (uintptr_t)spi_get_device_match_data(spi);

	switch (ddata->chip) {
	case OCELOT_CHIP_VSC7512:
		cpuorg_res = &vsc7512_dev_cpuorg_resource;
		gcb_res = &vsc7512_gcb_resource;
		ddata->if_ctrl = REG_DEV_CPUORG_IF_CTRL;
		ddata->if_cfgstat = REG_DEV_CPUORG_IF_CFGSTAT;
		ddata->if_cfgstat_si = CFGSTAT_IF_NUM_SI;
		padding = vsc7512_spi_padding_bytes(spi->max_speed_hz);
		break;
	case OCELOT_CHIP_LAN9645X:
		cpuorg_res = &lan9645x_gcb_resource;
		gcb_res = &lan9645x_gcb_resource;
		ddata->if_ctrl = LAN9645X_IF_CTRL;
		ddata->if_cfgstat = LAN9645X_IF_CFGSTAT;
		ddata->single_xfer_read = ocelot_spi_full_duplex(spi);
		reset_padding = LAN9645X_RESET_PADDING_BYTES;
		padding = lan9645x_spi_padding_bytes(spi->max_speed_hz);
		break;
	default:
		return dev_err_probe(dev, -ENODEV, "Unknown chip %d\n", ddata->chip);
	}

	spi_set_drvdata(spi, ddata);

	if (padding > OCELOT_SPI_MAX_PADDING_BYTES)
		return dev_err_probe(dev, -EINVAL,
				     "SPI clock of %u Hz needs more than %d padding bytes\n",
				     spi->max_speed_hz, OCELOT_SPI_MAX_PADDING_BYTES);

	/*
	 * A single transfer read sends the padding bytes from the transfer
	 * buffer of its regmap, so the dummy buffer is only needed for reads
	 * in three transfers.
	 */
	dummy_len = max(padding, reset_padding);
	if (!ddata->single_xfer_read && dummy_len) {
		ddata->dummy_buf = devm_kzalloc(dev, dummy_len, GFP_KERNEL);
		if (!ddata->dummy_buf)
			return -ENOMEM;
	}

	spi->bits_per_word = 8;

	err = spi_setup(spi);
	if (err)
		return dev_err_probe(&spi->dev, err, "Error performing SPI setup\n");

	r = ocelot_spi_init_regmap(dev, cpuorg_res);
	if (IS_ERR(r))
		return PTR_ERR(r);

	ddata->cpuorg_regmap = r;

	if (gcb_res != cpuorg_res) {
		r = ocelot_spi_init_regmap(dev, gcb_res);
		if (IS_ERR(r))
			return PTR_ERR(r);
	}

	ddata->gcb_regmap = r;

	/*
	 * The chip must be set up for SPI before it gets initialized and reset.
	 * This must be done before calling init, and after a chip reset is
	 * performed.
	 */
	ddata->spi_padding_bytes = reset_padding ?: padding;

	err = ocelot_spi_initialize(dev);
	if (err)
		return dev_err_probe(dev, err, "Error initializing SPI bus\n");

	err = ocelot_chip_reset(dev);
	if (err)
		return dev_err_probe(dev, err, "Error resetting device\n");

	/*
	 * A chip reset will clear the SPI configuration, so it needs to be done
	 * again before we can access any registers.
	 */
	ddata->spi_padding_bytes = padding;

	err = ocelot_spi_initialize(dev);
	if (err)
		return dev_err_probe(dev, err, "Error initializing SPI bus after reset\n");

	err = ocelot_core_init(dev);
	if (err)
		return dev_err_probe(dev, err, "Error initializing Ocelot core\n");

	return 0;
}

static const struct spi_device_id ocelot_spi_ids[] = {
	{ .name = "lan96455f", .driver_data = OCELOT_CHIP_LAN9645X },
	{ .name = "lan96455s", .driver_data = OCELOT_CHIP_LAN9645X },
	{ .name = "lan96457f", .driver_data = OCELOT_CHIP_LAN9645X },
	{ .name = "lan96457s", .driver_data = OCELOT_CHIP_LAN9645X },
	{ .name = "lan96459f", .driver_data = OCELOT_CHIP_LAN9645X },
	{ .name = "lan96459s", .driver_data = OCELOT_CHIP_LAN9645X },
	{ .name = "vsc7512", .driver_data = OCELOT_CHIP_VSC7512 },
	{ }
};
MODULE_DEVICE_TABLE(spi, ocelot_spi_ids);

static const struct of_device_id ocelot_spi_of_match[] = {
	{ .compatible = "microchip,lan96455s", .data = (void *)OCELOT_CHIP_LAN9645X },
	{ .compatible = "mscc,vsc7512", .data = (void *)OCELOT_CHIP_VSC7512 },
	{ }
};
MODULE_DEVICE_TABLE(of, ocelot_spi_of_match);

static struct spi_driver ocelot_spi_driver = {
	.driver = {
		.name = "ocelot-soc",
		.of_match_table = ocelot_spi_of_match,
	},
	.id_table = ocelot_spi_ids,
	.probe = ocelot_spi_probe,
};
module_spi_driver(ocelot_spi_driver);

MODULE_DESCRIPTION("SPI Controlled Ocelot Chip Driver");
MODULE_AUTHOR("Colin Foster <colin.foster@in-advantage.com>");
MODULE_LICENSE("Dual MIT/GPL");
MODULE_IMPORT_NS("MFD_OCELOT");
