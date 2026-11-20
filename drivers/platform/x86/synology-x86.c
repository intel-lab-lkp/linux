// SPDX-License-Identifier: GPL-2.0+
/*
 * Synology x86 NAS platform driver
 *
 * Inspired by platform/x86/meraki-mx100.c
 *
 * Copyright (C) 2026 Ondrej Zary <linux@zary.sk>
 */

#include <linux/array_size.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/gpio/machine.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/pci_ids.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/string.h>

static const struct gpio_led synology_leds[] = {
	{ .name = "synology:green:hdd1"	},
	{ .name = "synology:amber:hdd1" },
	{ .name = "synology:green:hdd2" },
	{ .name = "synology:amber:hdd2"	},
	{ .name = "synology:green:hdd3" },
	{ .name = "synology:amber:hdd3"	},
	{ .name = "synology:green:hdd4" },
	{ .name = "synology:amber:hdd4" },
};

static const struct gpio_led_platform_data synology_leds_pdata = {
	.num_leds	= ARRAY_SIZE(synology_leds),
	.leds		= synology_leds,
};

#define GPIO_ICH_DRIVER_NAME "gpio_ich"

static struct gpiod_lookup_table synology_leds_table = {
	.dev_id = "leds-gpio",
	.table = {
		GPIO_LOOKUP_IDX(GPIO_ICH_DRIVER_NAME, 16, NULL, 0, GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP_IDX(GPIO_ICH_DRIVER_NAME, 18, NULL, 1, GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP_IDX(GPIO_ICH_DRIVER_NAME, 20, NULL, 2, GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP_IDX(GPIO_ICH_DRIVER_NAME, 32, NULL, 3, GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP_IDX(GPIO_ICH_DRIVER_NAME, 33, NULL, 4, GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP_IDX(GPIO_ICH_DRIVER_NAME, 34, NULL, 5, GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP_IDX(GPIO_ICH_DRIVER_NAME, 49, NULL, 6, GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP_IDX(GPIO_ICH_DRIVER_NAME, 55, NULL, 7, GPIO_ACTIVE_HIGH),
		{}
	}
};

static const struct dmi_system_id synology_systems[] __initconst = {
	{
		.ident = "DS411+",	/* DS411+II is the same with faster CPU */
		.matches = {
			/* Synology did not put anything in DMI strings */
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "To Be Filled By O.E.M."),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "To Be Filled By O.E.M."),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "To be filled by O.E.M."),
			DMI_EXACT_MATCH(DMI_BIOS_DATE, "05/21/2012"),
		},
	},
	{}
};
MODULE_DEVICE_TABLE(dmi, synology_systems);

static struct platform_device *synology_leds_pdev;

static int __init synology_init(void)
{
	int ret;

	static const struct pci_device_id pci_sii3531[] = {
		{ PCI_DEVICE_SUB(PCI_VENDOR_ID_CMD, 0x3531, PCI_VENDOR_ID_CMD, 0x3531) },
		{ }
	};

	static const struct pci_device_id pci_i82574l[] = {
		{ PCI_DEVICE_SUB(PCI_VENDOR_ID_INTEL, 0x10d3, PCI_VENDOR_ID_INTEL, 0x0000) },
		{ }
	};

	const struct dmi_system_id *dmi = dmi_first_match(synology_systems);

	if (!dmi)
		return -ENODEV;

	/* DS411+ DMI match is too generic, confirm by onboard PCI devices */
	if (!strcmp(dmi->ident, "DS411+")) {
		if (!pci_dev_present(pci_sii3531) ||
		    !pci_dev_present(pci_i82574l))
			return -ENODEV;
	}

	pr_info("Detected Synology NAS %s\n", dmi->ident);

	gpiod_add_lookup_table(&synology_leds_table);

	synology_leds_pdev = platform_device_register_data(NULL,
		"leds-gpio", PLATFORM_DEVID_NONE, &synology_leds_pdata,
		sizeof(synology_leds_pdata));
	if (IS_ERR(synology_leds_pdev)) {
		pr_err("error registering platform device: %pe\n", synology_leds_pdev);
		ret = PTR_ERR(synology_leds_pdev);
		goto err;
	}

	return 0;

err:
	gpiod_remove_lookup_table(&synology_leds_table);
	return ret;
}
module_init(synology_init);

static void __exit synology_exit(void)
{
	platform_device_unregister(synology_leds_pdev);
	gpiod_remove_lookup_table(&synology_leds_table);
}
module_exit(synology_exit);

MODULE_AUTHOR("Ondrej Zary <linux@zary.sk>");
MODULE_DESCRIPTION("Synology x86 NAS Platform Driver");
MODULE_LICENSE("GPL");
