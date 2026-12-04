/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/* Copyright 2021, 2022 Innovative Advantage Inc. */

#ifndef _MFD_OCELOT_H
#define _MFD_OCELOT_H

#include <linux/kconfig.h>
#include <linux/types.h>

struct device;
struct regmap;
struct resource;

#define LAN9645X_GCB_RES_START		0x00004000
#define LAN9645X_GCB_RES_SIZE		0x00000244

enum ocelot_chip {
	OCELOT_CHIP_VSC7512 = 1,
	OCELOT_CHIP_LAN9645X,
};

/**
 * struct ocelot_ddata - Private data for an external Ocelot chip
 * @chip:		Chip family member.
 * @gcb_regmap:		General Configuration Block regmap. Used for
 *			operations like chip reset.
 * @cpuorg_regmap:	CPU Device Origin Block regmap. Used for operations
 *			like SPI bus configuration.
 * @if_ctrl:		Offset of IF_CTRL in the cpuorg_regmap.
 * @if_cfgstat:		Offset of IF_CFGSTAT in the cpuorg_regmap.
 * @if_cfgstat_si:	IF_CFGSTAT interface number that is expected to read
 *			back when the registers are accessed through the serial
 *			interface.
 * @spi_padding_bytes:	Number of padding bytes that must be thrown out before
 *			read data gets returned. This is calculated during
 *			initialization based on bus speed, or set to the
 *			reset default of the chip around a chip reset.
 * @single_xfer_read:	Read a register in one full duplex SPI transfer instead
 *			of separate transfers for the address, the padding
 *			bytes and the value.
 * @dummy_buf:		Zero-filled buffer of at least spi_padding_bytes size.
 *			The dummy bytes that will be sent out between the
 *			address and data of a SPI read operation. Not
 *			allocated when reads are done in a single transfer.
 */
struct ocelot_ddata {
	enum ocelot_chip chip;
	struct regmap *gcb_regmap;
	struct regmap *cpuorg_regmap;
	unsigned int if_ctrl;
	unsigned int if_cfgstat;
	u32 if_cfgstat_si;
	int spi_padding_bytes;
	bool single_xfer_read;
	void *dummy_buf;
};

int ocelot_chip_reset(struct device *dev);
int ocelot_core_init(struct device *dev);

/* SPI-specific routines that won't be necessary for other interfaces */
struct regmap *ocelot_spi_init_regmap(struct device *dev,
				      const struct resource *res);

#define OCELOT_SPI_BYTE_ORDER_LE 0x00000000
#define OCELOT_SPI_BYTE_ORDER_BE 0x81818181

#ifdef __LITTLE_ENDIAN
#define OCELOT_SPI_BYTE_ORDER OCELOT_SPI_BYTE_ORDER_LE
#else
#define OCELOT_SPI_BYTE_ORDER OCELOT_SPI_BYTE_ORDER_BE
#endif

#endif
