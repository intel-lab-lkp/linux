// SPDX-License-Identifier: GPL-2.0
/*
 * GPIO-controlled 2:1 USB High-Speed (USB 2.0) role-switch relay driver
 *
 * Supports 2:1 USB 2.0 analog switches such as the onsemi FSUSB30 that
 * multiplex a dual-role USB controller's HS D+/D- lines between a USB
 * connector and an alternate path (e.g. an onboard USB hub).
 */

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/role.h>

struct gpio_usb_hs_switch {
	struct device *dev;
	struct gpio_desc *enable_gpio;
	struct gpio_desc *select_gpio;
	struct usb_role_switch *role_sw;
	struct usb_role_switch *parent_role_sw;
	enum usb_role role;
	bool connector_on_ch2;
};

static struct fwnode_handle *
gpio_usb_hs_switch_get_remote(const struct fwnode_handle *fwnode, u32 port)
{
	struct fwnode_handle *ep __free(fwnode_handle) =
		fwnode_graph_get_endpoint_by_id(fwnode, port, 0,
						FWNODE_GRAPH_ENDPOINT_NEXT);
	if (!ep)
		return NULL;

	return fwnode_graph_get_remote_port_parent(ep);
}

static bool gpio_usb_hs_switch_is_connector(const struct fwnode_handle *fwnode)
{
	return fwnode &&
	       (fwnode_device_is_compatible(fwnode, "usb-c-connector") ||
		fwnode_device_is_compatible(fwnode, "usb-b-connector"));
}

static int gpio_usb_hs_switch_parse_ports(struct gpio_usb_hs_switch *sw)
{
	struct fwnode_handle *fwnode = dev_fwnode(sw->dev);
	struct fwnode_handle *ch1 __free(fwnode_handle) =
		gpio_usb_hs_switch_get_remote(fwnode, 1);
	struct fwnode_handle *ch2 __free(fwnode_handle) =
		gpio_usb_hs_switch_get_remote(fwnode, 2);
	bool ch1_con, ch2_con;

	if (!ch1 && !ch2)
		return dev_err_probe(sw->dev, -EINVAL,
				     "neither port@1 nor port@2 is connected\n");

	ch1_con = gpio_usb_hs_switch_is_connector(ch1);
	ch2_con = gpio_usb_hs_switch_is_connector(ch2);
	if (ch1_con && ch2_con)
		return dev_err_probe(sw->dev, -EINVAL,
				     "both switched ports cannot be connectors\n");

	sw->connector_on_ch2 = ch2_con || (!ch1 && ch2);

	return 0;
}

static void gpio_usb_hs_switch_select(struct gpio_usb_hs_switch *sw,
				      enum usb_role role)
{
	bool select_ch2 = (role == USB_ROLE_NONE) ? !sw->connector_on_ch2
						  : sw->connector_on_ch2;

	gpiod_set_value_cansleep(sw->select_gpio, select_ch2);
}

static int gpio_usb_hs_switch_set(struct usb_role_switch *role_sw,
				  enum usb_role role)
{
	struct gpio_usb_hs_switch *sw = usb_role_switch_get_drvdata(role_sw);
	int ret;

	gpio_usb_hs_switch_select(sw, role);

	ret = usb_role_switch_set_role(sw->parent_role_sw, role);
	if (ret) {
		gpio_usb_hs_switch_select(sw, sw->role);
		return ret;
	}

	sw->role = role;

	return 0;
}

static void gpio_usb_hs_switch_disable(void *data)
{
	struct gpio_desc *enable_gpio = data;

	gpiod_set_value_cansleep(enable_gpio, 0);
}

static void gpio_usb_hs_switch_put_parent(void *data)
{
	usb_role_switch_put(data);
}

static void gpio_usb_hs_switch_unregister(void *data)
{
	usb_role_switch_unregister(data);
}

static int gpio_usb_hs_switch_probe(struct platform_device *pdev)
{
	struct usb_role_switch_desc desc = { };
	struct device *dev = &pdev->dev;
	struct gpio_usb_hs_switch *sw;
	enum gpiod_flags init_flags;
	int ret;

	sw = devm_kzalloc_obj(dev, *sw);
	if (!sw)
		return -ENOMEM;

	sw->dev = dev;
	sw->role = USB_ROLE_NONE;

	ret = gpio_usb_hs_switch_parse_ports(sw);
	if (ret)
		return ret;

	sw->parent_role_sw = usb_role_switch_get(dev);
	if (IS_ERR(sw->parent_role_sw))
		return dev_err_probe(dev, PTR_ERR(sw->parent_role_sw),
				     "failed to get parent USB role switch\n");
	if (!sw->parent_role_sw)
		return dev_err_probe(dev, -ENODEV,
				     "no parent USB role switch found\n");

	ret = devm_add_action_or_reset(dev, gpio_usb_hs_switch_put_parent,
				       sw->parent_role_sw);
	if (ret)
		return ret;

	ret = devm_regulator_get_enable_optional(dev, "vcc");
	if (ret < 0 && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to enable vcc supply\n");

	init_flags = sw->connector_on_ch2 ? GPIOD_OUT_LOW : GPIOD_OUT_HIGH;
	sw->select_gpio = devm_gpiod_get(dev, "select", init_flags);
	if (IS_ERR(sw->select_gpio))
		return dev_err_probe(dev, PTR_ERR(sw->select_gpio),
				     "failed to get select GPIO\n");

	sw->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(sw->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(sw->enable_gpio),
				     "failed to get enable GPIO\n");

	if (sw->enable_gpio) {
		ret = devm_add_action_or_reset(dev, gpio_usb_hs_switch_disable,
					       sw->enable_gpio);
		if (ret)
			return ret;
	}

	desc.fwnode = dev_fwnode(dev);
	desc.set = gpio_usb_hs_switch_set;
	desc.driver_data = sw;
	desc.allow_userspace_control = true;

	sw->role_sw = usb_role_switch_register(dev, &desc);
	if (IS_ERR(sw->role_sw))
		return dev_err_probe(dev, PTR_ERR(sw->role_sw),
				     "failed to register USB role switch\n");

	return devm_add_action_or_reset(dev, gpio_usb_hs_switch_unregister,
					sw->role_sw);
}

static const struct of_device_id gpio_usb_hs_switch_of_match[] = {
	{ .compatible = "gpio-usb-hs-switch" },
	{ }
};
MODULE_DEVICE_TABLE(of, gpio_usb_hs_switch_of_match);

static struct platform_driver gpio_usb_hs_switch_driver = {
	.probe = gpio_usb_hs_switch_probe,
	.driver = {
		.name = "gpio-usb-hs-switch",
		.of_match_table = gpio_usb_hs_switch_of_match,
	},
};
module_platform_driver(gpio_usb_hs_switch_driver);

MODULE_AUTHOR("Yating Zhou <tingsyscl@icloud.com>");
MODULE_DESCRIPTION("GPIO-controlled 2:1 USB High-Speed switch driver");
MODULE_LICENSE("GPL");
