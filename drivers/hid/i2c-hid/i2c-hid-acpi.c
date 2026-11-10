/*
 * HID over I2C ACPI Subclass
 *
 * Copyright (c) 2012 Benjamin Tissoires <benjamin.tissoires@gmail.com>
 * Copyright (c) 2012 Ecole Nationale de l'Aviation Civile, France
 * Copyright (c) 2012 Red Hat, Inc
 *
 * This code was forked out of the core code, which was partly based on
 * "USB HID support for Linux":
 *
 *  Copyright (c) 1999 Andreas Gal
 *  Copyright (c) 2000-2005 Vojtech Pavlik <vojtech@suse.cz>
 *  Copyright (c) 2005 Michael Haboustak <mike-@cinci.rr.com> for Concept2, Inc
 *  Copyright (c) 2007-2008 Oliver Neukum
 *  Copyright (c) 2006-2010 Jiri Kosina
 *
 * This file is subject to the terms and conditions of the GNU General Public
 * License.  See the file COPYING in the main directory of this archive for
 * more details.
 */

#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/machine.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/string.h>

#include "i2c-hid.h"
#include "i2c-hid-acpi.h"

struct i2c_hid_acpi {
	struct i2chid_ops ops;
	struct acpi_device *adev;
	struct gpio_desc *power_gpio;
	struct gpio_desc *reset_gpio;
};

static const struct acpi_device_id i2c_hid_acpi_blacklist[] = {
	/*
	 * The CHPN0001 ACPI device, which is used to describe the Chipone
	 * ICN8505 controller, has a _CID of PNP0C50 but is not HID compatible.
	 */
	{ .id = "CHPN0001" },
	/*
	 * The IDEA5002 ACPI device causes high interrupt usage and spurious
	 * wakeups from suspend.
	 */
	{ .id = "IDEA5002" },
	{ }
};

/*
 * Dell Latitude 7400 2-in-1: the touch controller's power enable (GPP_B21)
 * and active-low reset (GPP_B15) are missing from ACPI, and the firmware
 * leaves both low after resume from S3. GPIO offsets use pinctrl-intel's
 * 32-per-group numbering.
 */
static struct gpiod_lookup_table dell_latitude_7400_2in1_touch_gpios = {
	.dev_id = "i2c-WCOM48CA:00",
	.table = {
		GPIO_LOOKUP("INT34BB:00", 53, "power", GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP("INT34BB:00", 47, "reset", GPIO_ACTIVE_LOW),
		{ }
	},
};

static const struct dmi_system_id i2c_hid_acpi_gpio_quirks[] = {
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Dell Inc."),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "Latitude 7400 2-in-1"),
		},
		.driver_data = &dell_latitude_7400_2in1_touch_gpios,
	},
	{ }
};

static int i2c_hid_acpi_power_up(struct i2chid_ops *ops)
{
	struct i2c_hid_acpi *ihid_acpi = container_of(ops, struct i2c_hid_acpi, ops);

	gpiod_set_value_cansleep(ihid_acpi->power_gpio, 1);
	fsleep(10 * USEC_PER_MSEC);
	gpiod_set_value_cansleep(ihid_acpi->reset_gpio, 0);
	msleep(200);

	return 0;
}

static void i2c_hid_acpi_power_down(struct i2chid_ops *ops)
{
	struct i2c_hid_acpi *ihid_acpi = container_of(ops, struct i2c_hid_acpi, ops);

	gpiod_set_value_cansleep(ihid_acpi->reset_gpio, 1);
	gpiod_set_value_cansleep(ihid_acpi->power_gpio, 0);
}

static int i2c_hid_acpi_setup_power_seq(struct device *dev,
					struct i2c_hid_acpi *ihid_acpi)
{
	struct gpiod_lookup_table *gpios;
	const struct dmi_system_id *id;

	id = dmi_first_match(i2c_hid_acpi_gpio_quirks);
	if (!id)
		return 0;

	/* GPIO lookup tables are keyed by device name */
	gpios = id->driver_data;
	if (strcmp(dev_name(dev), gpios->dev_id))
		return 0;

	/*
	 * Hold the controller in reset until power_up() releases it. Leave
	 * power as the firmware set it up, so the reset happens with stable
	 * power. Owning the GPIOs also makes pinctrl-intel save and restore
	 * them across suspend; power_down() drives both low first. The lookup
	 * table is only needed while requesting them.
	 */
	gpiod_add_lookup_table(gpios);
	ihid_acpi->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	ihid_acpi->power_gpio = devm_gpiod_get(dev, "power", GPIOD_OUT_HIGH);
	gpiod_remove_lookup_table(gpios);

	if (IS_ERR(ihid_acpi->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ihid_acpi->reset_gpio),
				     "failed to get reset GPIO\n");
	if (IS_ERR(ihid_acpi->power_gpio))
		return dev_err_probe(dev, PTR_ERR(ihid_acpi->power_gpio),
				     "failed to get power GPIO\n");

	ihid_acpi->ops.power_up = i2c_hid_acpi_power_up;
	ihid_acpi->ops.power_down = i2c_hid_acpi_power_down;

	return 0;
}

static void i2c_hid_acpi_restore_sequence(struct i2chid_ops *ops)
{
	struct i2c_hid_acpi *ihid_acpi = container_of(ops, struct i2c_hid_acpi, ops);

	i2c_hid_acpi_get_descriptor(ihid_acpi->adev);
}

static void i2c_hid_acpi_shutdown_tail(struct i2chid_ops *ops)
{
	struct i2c_hid_acpi *ihid_acpi = container_of(ops, struct i2c_hid_acpi, ops);

	acpi_device_set_power(ihid_acpi->adev, ACPI_STATE_D3_COLD);
}

static int i2c_hid_acpi_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct acpi_device *adev = ACPI_COMPANION(dev);
	struct i2c_hid_acpi *ihid_acpi;
	u16 hid_descriptor_address;
	int ret;

	if (acpi_match_device_ids(adev, i2c_hid_acpi_blacklist) == 0)
		return -ENODEV;

	ret = i2c_hid_acpi_get_descriptor(adev);
	if (ret < 0)
		return ret;
	hid_descriptor_address = ret;

	ihid_acpi = devm_kzalloc_obj(dev, *ihid_acpi);
	if (!ihid_acpi)
		return -ENOMEM;

	ihid_acpi->adev = adev;
	ihid_acpi->ops.shutdown_tail = i2c_hid_acpi_shutdown_tail;
	ihid_acpi->ops.restore_sequence = i2c_hid_acpi_restore_sequence;

	ret = i2c_hid_acpi_setup_power_seq(dev, ihid_acpi);
	if (ret)
		return ret;

	acpi_device_fix_up_power(adev);

	return i2c_hid_core_probe(client, &ihid_acpi->ops,
				  hid_descriptor_address, 0);
}

static const struct acpi_device_id i2c_hid_acpi_match[] = {
	{ .id = "ACPI0C50" },
	{ .id = "PNP0C50" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, i2c_hid_acpi_match);

static struct i2c_driver i2c_hid_acpi_driver = {
	.driver = {
		.name	= "i2c_hid_acpi",
		.pm	= &i2c_hid_core_pm,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
		.acpi_match_table = i2c_hid_acpi_match,
	},

	.probe		= i2c_hid_acpi_probe,
	.remove		= i2c_hid_core_remove,
	.shutdown	= i2c_hid_core_shutdown,
};

module_i2c_driver(i2c_hid_acpi_driver);

MODULE_DESCRIPTION("HID over I2C ACPI driver");
MODULE_AUTHOR("Benjamin Tissoires <benjamin.tissoires@gmail.com>");
MODULE_LICENSE("GPL");
