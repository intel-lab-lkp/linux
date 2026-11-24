// SPDX-License-Identifier: GPL-2.0+
/*
 * Synology x86 NAS LEDs driver
 *
 * Inspired by platform/x86/meraki-mx100.c
 *
 * Copyright (C) 2026 Ondrej Zary <linux@zary.sk>
 */

#define pr_fmt(fmt)	KBUILD_MODNAME ": " fmt

#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/gpio/machine.h>
#include <linux/gpio/property.h>
#include <linux/mfd/lpc_ich.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/property.h>
#include <linux/string.h>

static const struct software_node synology_gpio_leds_node = {
	.name = "synology-leds",
};

static const struct property_entry synology_hdd1_green_led_props[] = {
	PROPERTY_ENTRY_STRING("label", "synology:green:hdd1"),
	PROPERTY_ENTRY_GPIO("gpios", &lpc_ich_gpio_swnode, 16, GPIO_ACTIVE_HIGH),
	{ }
};

static const struct software_node synology_hdd1_green_led_node = {
	.name = "hdd1-green-led",
	.parent = &synology_gpio_leds_node,
	.properties = synology_hdd1_green_led_props,
};

static const struct property_entry synology_hdd1_amber_led_props[] = {
	PROPERTY_ENTRY_STRING("label", "synology:amber:hdd1"),
	PROPERTY_ENTRY_GPIO("gpios", &lpc_ich_gpio_swnode, 18, GPIO_ACTIVE_HIGH),
	{ }
};

static const struct software_node synology_hdd1_amber_led_node = {
	.name = "hdd1-amber-led",
	.parent = &synology_gpio_leds_node,
	.properties = synology_hdd1_amber_led_props,
};

static const struct property_entry synology_hdd2_green_led_props[] = {
	PROPERTY_ENTRY_STRING("label", "synology:green:hdd2"),
	PROPERTY_ENTRY_GPIO("gpios", &lpc_ich_gpio_swnode, 20, GPIO_ACTIVE_HIGH),
	{ }
};

static const struct software_node synology_hdd2_green_led_node = {
	.name = "hdd2-green-led",
	.parent = &synology_gpio_leds_node,
	.properties = synology_hdd2_green_led_props,
};

static const struct property_entry synology_hdd2_amber_led_props[] = {
	PROPERTY_ENTRY_STRING("label", "synology:amber:hdd2"),
	PROPERTY_ENTRY_GPIO("gpios", &lpc_ich_gpio_swnode, 32, GPIO_ACTIVE_HIGH),
	{ }
};

static const struct software_node synology_hdd2_amber_led_node = {
	.name = "hdd2-amber-led",
	.parent = &synology_gpio_leds_node,
	.properties = synology_hdd2_amber_led_props,
};

static const struct property_entry synology_hdd3_green_led_props[] = {
	PROPERTY_ENTRY_STRING("label", "synology:green:hdd3"),
	PROPERTY_ENTRY_GPIO("gpios", &lpc_ich_gpio_swnode, 33, GPIO_ACTIVE_HIGH),
	{ }
};

static const struct software_node synology_hdd3_green_led_node = {
	.name = "hdd3-green-led",
	.parent = &synology_gpio_leds_node,
	.properties = synology_hdd3_green_led_props,
};

static const struct property_entry synology_hdd3_amber_led_props[] = {
	PROPERTY_ENTRY_STRING("label", "synology:amber:hdd3"),
	PROPERTY_ENTRY_GPIO("gpios", &lpc_ich_gpio_swnode, 34, GPIO_ACTIVE_HIGH),
	{ }
};

static const struct software_node synology_hdd3_amber_led_node = {
	.name = "hdd3-amber-led",
	.parent = &synology_gpio_leds_node,
	.properties = synology_hdd3_amber_led_props,
};

static const struct property_entry synology_hdd4_green_led_props[] = {
	PROPERTY_ENTRY_STRING("label", "synology:green:hdd4"),
	PROPERTY_ENTRY_GPIO("gpios", &lpc_ich_gpio_swnode, 49, GPIO_ACTIVE_HIGH),
	{ }
};

static const struct software_node synology_hdd4_green_led_node = {
	.name = "hdd4-green-led",
	.parent = &synology_gpio_leds_node,
	.properties = synology_hdd4_green_led_props,
};

static const struct property_entry synology_hdd4_amber_led_props[] = {
	PROPERTY_ENTRY_STRING("label", "synology:amber:hdd4"),
	PROPERTY_ENTRY_GPIO("gpios", &lpc_ich_gpio_swnode, 55, GPIO_ACTIVE_HIGH),
	{ }
};

static const struct software_node synology_hdd4_amber_led_node = {
	.name = "hdd4-amber-led",
	.parent = &synology_gpio_leds_node,
	.properties = synology_hdd4_amber_led_props,
};

static const struct software_node *synology_swnodes[] = {
	&synology_gpio_leds_node,
	&synology_hdd1_green_led_node,
	&synology_hdd1_amber_led_node,
	&synology_hdd2_green_led_node,
	&synology_hdd2_amber_led_node,
	&synology_hdd3_green_led_node,
	&synology_hdd3_amber_led_node,
	&synology_hdd4_green_led_node,
	&synology_hdd4_amber_led_node,
	NULL
};

static const struct dmi_system_id synology_systems[] __initconst = {
	{
		.ident = "DS411+",	/* DS411+II is the same with faster CPU */
		.matches = {
			/* Synology did not put anything in DMI strings */
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "To Be Filled By O.E.M."),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "To Be Filled By O.E.M."),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "To be filled by O.E.M."),
			/* match the BIOS date and then confirm by onboard devices during init */
			DMI_EXACT_MATCH(DMI_BIOS_DATE, "05/21/2012"),
		},
	},
	{}
};
MODULE_DEVICE_TABLE(dmi, synology_systems);

struct synology_pci_dev {
	unsigned int bus;
	unsigned int devfn;
	struct pci_device_id id;
};

/* onboard PCI devices found in DS411+ to confirm the machine type (after DMI match) */
static const struct synology_pci_dev ds411plus_pci_devices[] __initconst = {
	/* 00:00.0 Host bridge: Intel Corporation Atom Processor D4xx/D5xx/N4xx/N5xx DMI Bridge */
	{ 0, PCI_DEVFN(0, 0), { PCI_DEVICE_SUB(PCI_VENDOR_ID_INTEL, 0xa000,
					       PCI_VENDOR_ID_INTEL, 0xa000) } },
	/* 00:1f.0 ISA bridge: Intel Corporation 82801IR (ICH9R) LPC Interface Controller */
	{ 0, PCI_DEVFN(0x1f, 0), { PCI_DEVICE_SUB(PCI_VENDOR_ID_INTEL, 0x2916,
						  PCI_VENDOR_ID_INTEL, 0x2916) } },
	/* 02:00.0 Mass storage controller: Silicon Image, Inc. SiI 3531 Serial ATA Controller */
	{ 2, PCI_DEVFN(0x00, 0), { PCI_DEVICE_SUB(PCI_VENDOR_ID_CMD, 0x3531,
						  PCI_VENDOR_ID_CMD, 0x3531) } },
	/* 03:00.0 Ethernet controller: Intel Corporation 82574L Gigabit Network Connection */
	{ 3, PCI_DEVFN(0x00, 0), { PCI_DEVICE_SUB(PCI_VENDOR_ID_INTEL, 0x10d3,
						  PCI_VENDOR_ID_INTEL, 0x0000) } },
	{}
};

/* check if all PCI devices in the list are present at specified locations */
static bool __init synology_pci_devices_present(const struct synology_pci_dev *list)
{
	const struct synology_pci_dev *d;

	for (d = list; d->id.vendor; d++) {
		struct pci_dev *pdev = pci_get_domain_bus_and_slot(0, d->bus, d->devfn);

		if (!pdev)
			return false;

		bool matched = d->id.vendor == pdev->vendor &&
			       d->id.device == pdev->device &&
			       d->id.subvendor == pdev->subsystem_vendor &&
			       d->id.subdevice == pdev->subsystem_device;

		pci_dev_put(pdev);
		if (!matched)
			return false;
	}

	return true;
}

static struct platform_device *synology_leds_pdev;

static int __init synology_init(void)
{
	struct platform_device_info leds_info = {
		.name = "leds-gpio",
		.id = PLATFORM_DEVID_NONE,
	};
	int err;

	const struct dmi_system_id *dmi = dmi_first_match(synology_systems);

	if (!dmi)
		return -ENODEV;

	/* DS411+ DMI match is too generic, confirm by onboard PCI devices */
	if (!strcmp(dmi->ident, "DS411+") && !synology_pci_devices_present(ds411plus_pci_devices))
		return -ENODEV;

	pr_info("Detected Synology NAS %s\n", dmi->ident);

	err = software_node_register_node_group(synology_swnodes);
	if (err) {
		pr_err("failed to register software nodes: %d\n", err);
		return err;
	}

	leds_info.fwnode = software_node_fwnode(&synology_gpio_leds_node);
	synology_leds_pdev = platform_device_register_full(&leds_info);
	err = PTR_ERR_OR_ZERO(synology_leds_pdev);
	if (err) {
		pr_err("error registering platform device: %pe\n", synology_leds_pdev);
		goto err_unregister;
	}

	return 0;

err_unregister:
	software_node_unregister_node_group(synology_swnodes);
	return err;
}
module_init(synology_init);

static void __exit synology_exit(void)
{
	platform_device_unregister(synology_leds_pdev);
	software_node_unregister_node_group(synology_swnodes);
}
module_exit(synology_exit);

MODULE_AUTHOR("Ondrej Zary <linux@zary.sk>");
MODULE_DESCRIPTION("Synology x86 NAS Platform Driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("LPC_ICH");
