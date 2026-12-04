// SPDX-License-Identifier: (GPL-2.0 OR MIT)
/*
 * Core driver for the Ocelot chip family.
 *
 * The VSC7511, 7512, 7513, and 7514 can be controlled internally via an
 * on-chip MIPS processor, or externally via SPI, I2C, PCIe. This core driver is
 * intended to be the bus-agnostic glue between, for example, the SPI bus and
 * the child devices.
 *
 * Copyright 2021-2022 Innovative Advantage Inc.
 *
 * Author: Colin Foster <colin.foster@in-advantage.com>
 */

#include <linux/bits.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/mfd/core.h>
#include <linux/mfd/ocelot.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/types.h>

#include <soc/mscc/ocelot.h>

#include "ocelot.h"

#define VSC7512_GCB_SOFT_RST		0x0008

#define VSC7512_SOFT_CHIP_RST		BIT(0)

#define VSC7512_MIIM0_RES_START		0x7107009c
#define VSC7512_MIIM1_RES_START		0x710700c0
#define VSC7512_MIIM_RES_SIZE		0x00000024

#define VSC7512_PHY_RES_START		0x710700f0
#define VSC7512_PHY_RES_SIZE		0x00000004

#define VSC7512_GPIO_RES_START		0x71070034
#define VSC7512_GPIO_RES_SIZE		0x0000006c

#define VSC7512_SIO_CTRL_RES_START	0x710700f8
#define VSC7512_SIO_CTRL_RES_SIZE	0x00000100

#define VSC7512_HSIO_RES_START		0x710d0000
#define VSC7512_HSIO_RES_SIZE		0x00000128

#define VSC7512_ANA_RES_START		0x71880000
#define VSC7512_ANA_RES_SIZE		0x00010000

#define VSC7512_QS_RES_START		0x71080000
#define VSC7512_QS_RES_SIZE		0x00000100

#define VSC7512_QSYS_RES_START		0x71800000
#define VSC7512_QSYS_RES_SIZE		0x00200000

#define VSC7512_REW_RES_START		0x71030000
#define VSC7512_REW_RES_SIZE		0x00010000

#define VSC7512_SYS_RES_START		0x71010000
#define VSC7512_SYS_RES_SIZE		0x00010000

#define VSC7512_S0_RES_START		0x71040000
#define VSC7512_S1_RES_START		0x71050000
#define VSC7512_S2_RES_START		0x71060000
#define VCAP_RES_SIZE			0x00000400

#define VSC7512_PORT_0_RES_START	0x711e0000
#define VSC7512_PORT_1_RES_START	0x711f0000
#define VSC7512_PORT_2_RES_START	0x71200000
#define VSC7512_PORT_3_RES_START	0x71210000
#define VSC7512_PORT_4_RES_START	0x71220000
#define VSC7512_PORT_5_RES_START	0x71230000
#define VSC7512_PORT_6_RES_START	0x71240000
#define VSC7512_PORT_7_RES_START	0x71250000
#define VSC7512_PORT_8_RES_START	0x71260000
#define VSC7512_PORT_9_RES_START	0x71270000
#define VSC7512_PORT_10_RES_START	0x71280000
#define VSC7512_PORT_RES_SIZE		0x00010000

#define LAN9645X_GCB_SOFT_RST		0x0010
/* Despite its name, this resets the entire LAN9645x chip */
#define LAN9645X_SOFT_SWC_RST		BIT(1)

#define LAN9645X_GPIO_RES_START		0x00004028
#define LAN9645X_GPIO_RES_SIZE		0x00000068

#define LAN9645X_MIIM0_RES_START	0x00004098
#define LAN9645X_MIIM1_RES_START	0x000040bc
#define LAN9645X_MIIM_RES_SIZE		0x00000024

#define LAN9645X_PHY_RES_START		0x00010048
#define LAN9645X_PHY_RES_SIZE		0x00000004

#define LAN9645X_QS_RES_START		0x00008000
#define LAN9645X_QS_RES_SIZE		0x0000004c

#define LAN9645X_PTP_RES_START		0x0000c000
#define LAN9645X_PTP_RES_SIZE		0x000001f0

#define LAN9645X_CHIP_TOP_RES_START	0x00010000
#define LAN9645X_CHIP_TOP_RES_SIZE	0x00000134

#define LAN9645X_TAS_RES_START		0x00014000
#define LAN9645X_TAS_RES_SIZE		0x000002c8

#define LAN9645X_REW_RES_START		0x00018000
#define LAN9645X_REW_RES_SIZE		0x00001910

#define LAN9645X_MEP_RES_START		0x00020000
#define LAN9645X_MEP_RES_SIZE		0x00001480

#define LAN9645X_SYS_RES_START		0x0002c000
#define LAN9645X_SYS_RES_SIZE		0x000012d4

#define LAN9645X_HSIO_RES_START		0x00030000
#define LAN9645X_HSIO_RES_SIZE		0x000000e4

#define LAN9645X_QSYS_RES_START		0x00100000
#define LAN9645X_QSYS_RES_SIZE		0x0000a000

#define LAN9645X_AFI_RES_START		0x00120000
#define LAN9645X_AFI_RES_SIZE		0x00001998

#define LAN9645X_ANA_RES_START		0x00140000
#define LAN9645X_ANA_RES_SIZE		0x00007468

#define LAN9645X_VCAP0_RES_START	0x0001c000
#define LAN9645X_VCAP1_RES_START	0x00024000
#define LAN9645X_VCAP2_RES_START	0x00028000
#define LAN9645X_VCAP_RES_SIZE		0x00000468

#define LAN9645X_DEV_0_RES_START	0x00038000
#define LAN9645X_DEV_1_RES_START	0x0003c000
#define LAN9645X_DEV_2_RES_START	0x00040000
#define LAN9645X_DEV_3_RES_START	0x00044000
#define LAN9645X_DEV_4_RES_START	0x00048000
#define LAN9645X_DEV_5_RES_START	0x0004c000
#define LAN9645X_DEV_6_RES_START	0x00050000
#define LAN9645X_DEV_7_RES_START	0x00054000
#define LAN9645X_DEV_8_RES_START	0x00058000
#define LAN9645X_DEV_RES_SIZE		0x000000b8

#define VSC7512_GCB_RST_SLEEP_US	100
#define VSC7512_GCB_RST_TIMEOUT_US	100000

int ocelot_chip_reset(struct device *dev)
{
	struct ocelot_ddata *ddata = dev_get_drvdata(dev);
	unsigned int reg, val;
	u32 mask;
	int ret;

	switch (ddata->chip) {
	case OCELOT_CHIP_VSC7512:
		reg = VSC7512_GCB_SOFT_RST;
		mask = VSC7512_SOFT_CHIP_RST;
		break;
	case OCELOT_CHIP_LAN9645X:
		reg = LAN9645X_GCB_SOFT_RST;
		mask = LAN9645X_SOFT_SWC_RST;
		break;
	default:
		return -EINVAL;
	}

	/*
	 * Reset the entire chip here to put it into a completely known state.
	 * Other drivers may want to reset their own subsystems. The register
	 * self-clears, so one write is all that is needed and wait for it to
	 * clear.
	 */
	ret = regmap_write(ddata->gcb_regmap, reg, mask);
	if (ret)
		return ret;

	return regmap_read_poll_timeout(ddata->gcb_regmap, reg, val, !val,
					VSC7512_GCB_RST_SLEEP_US,
					VSC7512_GCB_RST_TIMEOUT_US);
}
EXPORT_SYMBOL_NS(ocelot_chip_reset, "MFD_OCELOT");

static const struct resource vsc7512_miim0_resources[] = {
	DEFINE_RES_REG_NAMED(VSC7512_MIIM0_RES_START, VSC7512_MIIM_RES_SIZE, "gcb_miim0"),
	DEFINE_RES_REG_NAMED(VSC7512_PHY_RES_START, VSC7512_PHY_RES_SIZE, "gcb_phy"),
};

static const struct resource vsc7512_miim1_resources[] = {
	DEFINE_RES_REG_NAMED(VSC7512_MIIM1_RES_START, VSC7512_MIIM_RES_SIZE, "gcb_miim1"),
};

static const struct resource vsc7512_pinctrl_resources[] = {
	DEFINE_RES_REG_NAMED(VSC7512_GPIO_RES_START, VSC7512_GPIO_RES_SIZE, "gcb_gpio"),
};

static const struct resource vsc7512_sgpio_resources[] = {
	DEFINE_RES_REG_NAMED(VSC7512_SIO_CTRL_RES_START, VSC7512_SIO_CTRL_RES_SIZE, "gcb_sio"),
};

static const struct resource vsc7512_serdes_resources[] = {
	DEFINE_RES_REG_NAMED(VSC7512_HSIO_RES_START, VSC7512_HSIO_RES_SIZE, "hsio"),
};

static const struct resource vsc7512_switch_resources[] = {
	DEFINE_RES_REG_NAMED(VSC7512_ANA_RES_START, VSC7512_ANA_RES_SIZE, "ana"),
	DEFINE_RES_REG_NAMED(VSC7512_HSIO_RES_START, VSC7512_HSIO_RES_SIZE, "hsio"),
	DEFINE_RES_REG_NAMED(VSC7512_QS_RES_START, VSC7512_QS_RES_SIZE, "qs"),
	DEFINE_RES_REG_NAMED(VSC7512_QSYS_RES_START, VSC7512_QSYS_RES_SIZE, "qsys"),
	DEFINE_RES_REG_NAMED(VSC7512_REW_RES_START, VSC7512_REW_RES_SIZE, "rew"),
	DEFINE_RES_REG_NAMED(VSC7512_SYS_RES_START, VSC7512_SYS_RES_SIZE, "sys"),
	DEFINE_RES_REG_NAMED(VSC7512_S0_RES_START, VCAP_RES_SIZE, "s0"),
	DEFINE_RES_REG_NAMED(VSC7512_S1_RES_START, VCAP_RES_SIZE, "s1"),
	DEFINE_RES_REG_NAMED(VSC7512_S2_RES_START, VCAP_RES_SIZE, "s2"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_0_RES_START, VSC7512_PORT_RES_SIZE, "port0"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_1_RES_START, VSC7512_PORT_RES_SIZE, "port1"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_2_RES_START, VSC7512_PORT_RES_SIZE, "port2"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_3_RES_START, VSC7512_PORT_RES_SIZE, "port3"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_4_RES_START, VSC7512_PORT_RES_SIZE, "port4"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_5_RES_START, VSC7512_PORT_RES_SIZE, "port5"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_6_RES_START, VSC7512_PORT_RES_SIZE, "port6"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_7_RES_START, VSC7512_PORT_RES_SIZE, "port7"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_8_RES_START, VSC7512_PORT_RES_SIZE, "port8"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_9_RES_START, VSC7512_PORT_RES_SIZE, "port9"),
	DEFINE_RES_REG_NAMED(VSC7512_PORT_10_RES_START, VSC7512_PORT_RES_SIZE, "port10")
};

static const struct mfd_cell vsc7512_devs[] = {
	MFD_CELL_OF("ocelot-pinctrl", vsc7512_pinctrl_resources, NULL, 0, 0,
		    "mscc,ocelot-pinctrl"),
	MFD_CELL_OF("ocelot-sgpio", vsc7512_sgpio_resources, NULL, 0, 0,
		    "mscc,ocelot-sgpio"),
	MFD_CELL_OF_REG("ocelot-miim0", vsc7512_miim0_resources, NULL, 0, 0,
			"mscc,ocelot-miim", VSC7512_MIIM0_RES_START),
	MFD_CELL_OF_REG("ocelot-miim1", vsc7512_miim1_resources, NULL, 0, 0,
			"mscc,ocelot-miim", VSC7512_MIIM1_RES_START),
	MFD_CELL_OF("ocelot-serdes", vsc7512_serdes_resources, NULL, 0, 0,
		    "mscc,vsc7514-serdes"),
	MFD_CELL_OF("ocelot-ext-switch", vsc7512_switch_resources, NULL, 0, 0,
		    "mscc,vsc7512-switch"),
};

static const struct resource lan9645x_pinctrl_resources[] = {
	DEFINE_RES_REG_NAMED(LAN9645X_GPIO_RES_START, LAN9645X_GPIO_RES_SIZE, "gcb_gpio"),
};

static const struct resource lan9645x_miim0_resources[] = {
	DEFINE_RES_REG_NAMED(LAN9645X_MIIM0_RES_START, LAN9645X_MIIM_RES_SIZE, "gcb_miim0"),
};

static const struct resource lan9645x_miim1_resources[] = {
	DEFINE_RES_REG_NAMED(LAN9645X_MIIM1_RES_START, LAN9645X_MIIM_RES_SIZE, "gcb_miim1"),
	DEFINE_RES_REG_NAMED(LAN9645X_PHY_RES_START, LAN9645X_PHY_RES_SIZE, "gcb_phy"),
};

static const struct resource lan9645x_switch_resources[] = {
	DEFINE_RES_REG_NAMED(LAN9645X_GCB_RES_START, LAN9645X_GCB_RES_SIZE, "gcb"),
	DEFINE_RES_REG_NAMED(LAN9645X_QS_RES_START, LAN9645X_QS_RES_SIZE, "qs"),
	DEFINE_RES_REG_NAMED(LAN9645X_PTP_RES_START, LAN9645X_PTP_RES_SIZE, "ptp"),
	DEFINE_RES_REG_NAMED(LAN9645X_CHIP_TOP_RES_START, LAN9645X_CHIP_TOP_RES_SIZE, "chip_top"),
	DEFINE_RES_REG_NAMED(LAN9645X_TAS_RES_START, LAN9645X_TAS_RES_SIZE, "tas"),
	DEFINE_RES_REG_NAMED(LAN9645X_REW_RES_START, LAN9645X_REW_RES_SIZE, "rew"),
	DEFINE_RES_REG_NAMED(LAN9645X_VCAP0_RES_START, LAN9645X_VCAP_RES_SIZE, "vcap0"),
	DEFINE_RES_REG_NAMED(LAN9645X_MEP_RES_START, LAN9645X_MEP_RES_SIZE, "mep"),
	DEFINE_RES_REG_NAMED(LAN9645X_VCAP1_RES_START, LAN9645X_VCAP_RES_SIZE, "vcap1"),
	DEFINE_RES_REG_NAMED(LAN9645X_VCAP2_RES_START, LAN9645X_VCAP_RES_SIZE, "vcap2"),
	DEFINE_RES_REG_NAMED(LAN9645X_SYS_RES_START, LAN9645X_SYS_RES_SIZE, "sys"),
	DEFINE_RES_REG_NAMED(LAN9645X_HSIO_RES_START, LAN9645X_HSIO_RES_SIZE, "hsio"),
	DEFINE_RES_REG_NAMED(LAN9645X_DEV_0_RES_START, LAN9645X_DEV_RES_SIZE, "dev0"),
	DEFINE_RES_REG_NAMED(LAN9645X_DEV_1_RES_START, LAN9645X_DEV_RES_SIZE, "dev1"),
	DEFINE_RES_REG_NAMED(LAN9645X_DEV_2_RES_START, LAN9645X_DEV_RES_SIZE, "dev2"),
	DEFINE_RES_REG_NAMED(LAN9645X_DEV_3_RES_START, LAN9645X_DEV_RES_SIZE, "dev3"),
	DEFINE_RES_REG_NAMED(LAN9645X_DEV_4_RES_START, LAN9645X_DEV_RES_SIZE, "dev4"),
	DEFINE_RES_REG_NAMED(LAN9645X_DEV_5_RES_START, LAN9645X_DEV_RES_SIZE, "dev5"),
	DEFINE_RES_REG_NAMED(LAN9645X_DEV_6_RES_START, LAN9645X_DEV_RES_SIZE, "dev6"),
	DEFINE_RES_REG_NAMED(LAN9645X_DEV_7_RES_START, LAN9645X_DEV_RES_SIZE, "dev7"),
	DEFINE_RES_REG_NAMED(LAN9645X_DEV_8_RES_START, LAN9645X_DEV_RES_SIZE, "dev8"),
	DEFINE_RES_REG_NAMED(LAN9645X_QSYS_RES_START, LAN9645X_QSYS_RES_SIZE, "qsys"),
	DEFINE_RES_REG_NAMED(LAN9645X_AFI_RES_START, LAN9645X_AFI_RES_SIZE, "afi"),
	DEFINE_RES_REG_NAMED(LAN9645X_ANA_RES_START, LAN9645X_ANA_RES_SIZE, "ana"),
};

static const struct mfd_cell lan9645x_devs[] = {
	MFD_CELL_OF("lan9645x-pinctrl", lan9645x_pinctrl_resources, NULL, 0, 0,
		    "microchip,lan96455f-pinctrl"),
	MFD_CELL_OF_REG("lan9645x-miim0", lan9645x_miim0_resources, NULL, 0, 0,
			"microchip,lan966x-miim", LAN9645X_MIIM0_RES_START),
	MFD_CELL_OF_REG("lan9645x-miim1", lan9645x_miim1_resources, NULL, 0, 0,
			"microchip,lan966x-miim", LAN9645X_MIIM1_RES_START),
	MFD_CELL_OF("lan9645x-switch", lan9645x_switch_resources, NULL, 0, 0,
		    "microchip,lan96455s-switch"),
};

static void ocelot_core_try_add_regmap(struct device *dev,
				       const struct resource *res)
{
	if (dev_get_regmap(dev, res->name))
		return;

	ocelot_spi_init_regmap(dev, res);
}

static void ocelot_core_try_add_regmaps(struct device *dev,
					const struct mfd_cell *cell)
{
	int i;

	for (i = 0; i < cell->num_resources; i++)
		ocelot_core_try_add_regmap(dev, &cell->resources[i]);
}

int ocelot_core_init(struct device *dev)
{
	struct ocelot_ddata *ddata = dev_get_drvdata(dev);
	const struct mfd_cell *devs;
	int ndevs;

	switch (ddata->chip) {
	case OCELOT_CHIP_VSC7512:
		devs = vsc7512_devs;
		ndevs = ARRAY_SIZE(vsc7512_devs);
		break;
	case OCELOT_CHIP_LAN9645X:
		devs = lan9645x_devs;
		ndevs = ARRAY_SIZE(lan9645x_devs);
		break;
	default:
		return -EINVAL;
	}

	for (int i = 0; i < ndevs; i++)
		ocelot_core_try_add_regmaps(dev, &devs[i]);

	return devm_mfd_add_devices(dev, PLATFORM_DEVID_AUTO, devs, ndevs, NULL, 0, NULL);
}
EXPORT_SYMBOL_NS(ocelot_core_init, "MFD_OCELOT");

MODULE_DESCRIPTION("Externally Controlled Ocelot Chip Driver");
MODULE_AUTHOR("Colin Foster <colin.foster@in-advantage.com>");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("MFD_OCELOT_SPI");
