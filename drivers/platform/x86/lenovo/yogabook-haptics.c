// SPDX-License-Identifier: GPL-2.0-or-later
/* Missing actuator properties on the Windows Lenovo Yoga Book. */

#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/dmi.h>
#include <linux/gpio/machine.h>
#include <linux/gpio/property.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/property.h>
#include <linux/xarray.h>

#include <dt-bindings/input/ti-drv260x.h>

struct yb1_actuator {
	const char *name;
	const char *controller;
	unsigned int pin;
};

/* A replacement client can reuse the name before the old removal completes. */
static DEFINE_XARRAY(yb1_providers);

static const struct yb1_actuator yb1_actuators[] = {
	{ "i2c-DRV2604:00", "INT33FF:00", 79 },
	{ "i2c-DRV2604:01", "INT33FF:01", 47 },
};

static int yb1_add_properties(struct device *dev, struct fwnode_handle *gpio,
			      unsigned int pin)
{
	const struct property_entry props[] = {
		PROPERTY_ENTRY_U32("mode", DRV260X_LRA_MODE),
		PROPERTY_ENTRY_U32("library-sel", DRV260X_LIB_EMPTY),
		/* Keep the 205 Hz AAC ELV1030A below the overdrive clamp. */
		PROPERTY_ENTRY_U32("vib-rated-mv", 1800),
		PROPERTY_ENTRY_GPIO("enable-gpios", gpio, pin, GPIO_ACTIVE_HIGH),
		{ }
	};
	struct fwnode_handle *node __free(fwnode_handle) =
		fwnode_create_software_node(props, NULL);

	if (IS_ERR(node))
		return PTR_ERR(node);

	/* i2c_unregister_device() removes the client's software node. */
	return device_add_software_node(dev, to_software_node(node));
}

static int yb1_i2c_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct device *dev = data;
	struct device *provider;
	const struct yb1_actuator *act;
	int ret;

	if (action != BUS_NOTIFY_ADD_DEVICE && action != BUS_NOTIFY_REMOVED_DEVICE)
		return NOTIFY_DONE;

	if (!i2c_verify_client(dev))
		return NOTIFY_DONE;

	for (act = yb1_actuators; act < yb1_actuators + ARRAY_SIZE(yb1_actuators); act++)
		if (!strcmp(dev_name(dev), act->name))
			break;
	if (act == yb1_actuators + ARRAY_SIZE(yb1_actuators))
		return NOTIFY_DONE;

	if (action == BUS_NOTIFY_REMOVED_DEVICE) {
		put_device(xa_erase(&yb1_providers, (unsigned long)dev));
		return NOTIFY_DONE;
	}

	if (!has_acpi_companion(dev) || device_property_present(dev, "mode"))
		return NOTIFY_DONE;

	provider = acpi_bus_find_device_by_name(act->controller);
	if (!provider) {
		dev_err(dev, "missing GPIO controller %s\n", act->controller);
		return NOTIFY_DONE;
	}

	/* Keep the borrowed GPIO reference alive for this particular client. */
	ret = xa_insert(&yb1_providers, (unsigned long)dev, provider, GFP_KERNEL);
	if (!ret) {
		ret = yb1_add_properties(dev, acpi_fwnode_handle(to_acpi_device(provider)),
					 act->pin);
		if (ret)
			xa_erase(&yb1_providers, (unsigned long)dev);
	}
	if (ret) {
		put_device(provider);
		dev_err(dev, "failed to add actuator properties: %d\n", ret);
	}

	return NOTIFY_DONE;
}

static struct notifier_block yb1_i2c_notifier = {
	.notifier_call = yb1_i2c_notify,
};

static int __init yb1_haptics_init(void)
{
	if (!dmi_match(DMI_PRODUCT_NAME, "Lenovo YB1-X91L") &&
	    !dmi_match(DMI_PRODUCT_NAME, "Lenovo YB1-X91F"))
		return 0;

	return bus_register_notifier(&i2c_bus_type, &yb1_i2c_notifier);
}

/* After I2C core initialization and before ACPI enumerates the adapters. */
arch_initcall(yb1_haptics_init);
