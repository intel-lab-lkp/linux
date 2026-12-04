// SPDX-License-Identifier: GPL-2.0
/*
 * of.c		The helpers for hcd device tree support
 *
 * Copyright (C) 2016 Freescale Semiconductor, Inc.
 *	Author: Peter Chen <peter.chen@freescale.com>
 * Copyright (C) 2017 Johan Hovold <johan@kernel.org>
 */

#include <linux/dev_printk.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/sprintf.h>
#include <linux/types.h>
#include <linux/usb.h>
#include <linux/usb/hcd.h>
#include <linux/usb/of.h>

#include <asm/byteorder.h>

#include "usb.h"

static int usb_of_find_raw_port(struct usb_device *hub, int port1)
{
	if (!hub->parent)
		return usb_hcd_find_raw_port_number(bus_to_hcd(hub->bus), port1);

	return port1;
}

/**
 * usb_of_get_device_node() - get a USB device node
 * @hub: hub to which device is connected
 * @port1: one-based index of hub port
 *
 * Look up the node of a USB device given its parent hub device and one-based
 * hub port number.
 *
 * Return: A pointer to the node with incremented refcount if found, or
 * %NULL otherwise.
 */
struct device_node *usb_of_get_device_node(struct usb_device *hub, int port1)
{
	struct device_node *node;
	int raw_port;
	u32 reg;

	if (!hub->dev.of_node)
		return NULL;

	raw_port = usb_of_find_raw_port(hub, port1);

	for_each_child_of_node(hub->dev.of_node, node) {
		if (of_property_read_u32(node, "reg", &reg))
			continue;

		if (reg == raw_port)
			return node;
	}

	return NULL;
}
EXPORT_SYMBOL_GPL(usb_of_get_device_node);

/**
 * usb_of_has_combined_node() - determine whether a device has a combined node
 * @udev: USB device
 *
 * Determine whether a USB device has a so called combined node which is
 * shared with its sole interface. This is the case if and only if the device
 * has a node and its descriptors report the following:
 *
 *	1) bDeviceClass is 0 or 9, and
 *	2) bNumConfigurations is 1, and
 *	3) bNumInterfaces is 1.
 *
 * Return: True iff the device has a device node and its descriptors match the
 * criteria for a combined node.
 */
bool usb_of_has_combined_node(struct usb_device *udev)
{
	struct usb_device_descriptor *ddesc = &udev->descriptor;
	struct usb_config_descriptor *cdesc;

	if (!udev->dev.of_node)
		return false;

	switch (ddesc->bDeviceClass) {
	case USB_CLASS_PER_INTERFACE:
	case USB_CLASS_HUB:
		if (ddesc->bNumConfigurations == 1) {
			cdesc = &udev->config->desc;
			if (cdesc->bNumInterfaces == 1)
				return true;
		}
	}

	return false;
}
EXPORT_SYMBOL_GPL(usb_of_has_combined_node);

static bool usb_of_has_devices(const struct device_node *np)
{
	for_each_child_of_node_scoped(np, child)
		if (of_property_present(child, "reg"))
			return true;

	return false;
}

/*
 * USB downstream port numbering starts at 1. An OF graph containing port@0
 * or an unnumbered "port" node (such as legacy usb-role-switch or 0-based
 * snps,dwc3 bindings) does not follow the USB port numbering scheme.
 */
static bool usb_of_has_graph(struct device_node *np)
{
	struct device_node *port0;

	if (!of_graph_is_present(np))
		return false;

	port0 = of_graph_get_port_by_id(np, 0);
	if (port0) {
		of_node_put(port0);
		return false;
	}

	return true;
}

/**
 * usb_of_get_connect_type() - get a USB hub's port connect_type
 * @hub: hub to which port is for @port1
 * @port1: one-based index of hub port
 *
 * Get the connect_type of @port1 based on the device node for @hub. If the
 * port's raw port number is described in a valid 1-based OF graph, the
 * connect_type is "hotplug". OF graphs containing port@0 or an unnumbered
 * "port" node are ignored. If the @hub has a child device with a 'reg'
 * property matching the port's raw port number, the connect_type is
 * "hard-wired". If there isn't a valid 1-based OF graph or any child node
 * with a 'reg' property then the connect_type is "unknown". Otherwise, the
 * port is considered "unused" because it isn't described at all.
 *
 * Return: A connect_type for @port1 based on the device node for @hub.
 */
enum usb_port_connect_type usb_of_get_connect_type(struct usb_device *hub, int port1)
{
	struct device_node *np = hub->dev.of_node;
	struct device_node *child, *ep, *remote_np;
	enum usb_port_connect_type connect_type;
	bool has_graph = usb_of_has_graph(np);

	/* Only set connect_type if binding has ports/hardwired devices. */
	if (!has_graph && !usb_of_has_devices(np))
		return USB_PORT_CONNECT_TYPE_UNKNOWN;

	/* Assume port is unused if there's a graph or a child node. */
	connect_type = USB_PORT_NOT_USED;

	/*
	 * Hotplug ports are connected to an available remote node, e.g.
	 * usb-a-connector compatible node, in the OF graph.
	 */
	if (has_graph) {
		int raw_port = usb_of_find_raw_port(hub, port1);

		ep = of_graph_get_endpoint_by_regs(np, raw_port, -1);
		if (ep) {
			remote_np = of_graph_get_remote_port_parent(ep);
			of_node_put(ep);
			if (of_device_is_available(remote_np))
				connect_type = USB_PORT_CONNECT_TYPE_HOT_PLUG;
			of_node_put(remote_np);
		}
	}

	/*
	 * Hard-wired ports are child nodes with a reg property corresponding
	 * to the port number, i.e. a usb device.
	 */
	child = usb_of_get_device_node(hub, port1);
	if (of_device_is_available(child))
		connect_type = USB_PORT_CONNECT_TYPE_HARD_WIRED;
	of_node_put(child);

	return connect_type;
}
EXPORT_SYMBOL_GPL(usb_of_get_connect_type);

/**
 * usb_of_get_interface_node() - get a USB interface node
 * @udev: USB device of interface
 * @config: configuration value
 * @ifnum: interface number
 *
 * Look up the node of a USB interface given its USB device, configuration
 * value and interface number.
 *
 * Return: A pointer to the node with incremented refcount if found, or
 * %NULL otherwise.
 */
struct device_node *
usb_of_get_interface_node(struct usb_device *udev, u8 config, u8 ifnum)
{
	struct device_node *node;
	u32 reg[2];

	for_each_child_of_node(udev->dev.of_node, node) {
		if (of_property_read_u32_array(node, "reg", reg, 2))
			continue;

		if (reg[0] == ifnum && reg[1] == config)
			return node;
	}

	return NULL;
}
EXPORT_SYMBOL_GPL(usb_of_get_interface_node);

/**
 * usb_of_check_device_compatible() - check USB device node compatible string
 * @udev: USB device
 *
 * Check if the device node associated with @udev has the correct compatible.
 */
void usb_of_check_device_compatible(struct usb_device *udev)
{
	struct device_node *np = udev->dev.of_node;
	u16 vid, pid;
	char buf[20];

	/* root hubs use the host controller's node and don't have USB compatibles */
	if (!udev->parent)
		return;

	if (!np)
		return;

	/* compatible string is not required */
	if (!of_property_present(np, "compatible"))
		return;

	vid = le16_to_cpu(udev->descriptor.idVendor);
	pid = le16_to_cpu(udev->descriptor.idProduct);

	snprintf(buf, sizeof(buf), "usb%x,%x", vid, pid);
	if (of_device_is_compatible(np, buf))
		return;

	/* binding says leading zeros must be suppressed, but some made it in. */
	snprintf(buf, sizeof(buf), "usb%04x,%04x", vid, pid);
	if (of_device_is_compatible(np, buf))
		return;

	dev_warn(&udev->dev, "%pOF: compatible string does not match expected usb%x,%x\n",
		 np, vid, pid);
}
