// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2025-2026 NXP
 * This P3H2X4X driver file contain functions for I3C virtual Bus creation, connect/disconnect
 * hub network and read/write.
 */
#include <linux/i3c/hub.h>
#include <linux/mfd/p3h2840.h>
#include <linux/regmap.h>

#include "p3h2840_i3c_hub.h"

#if IS_ENABLED(CONFIG_I2C_SLAVE)
static const struct i3c_ibi_setup p3h2x4x_ibireq = {
	.handler = p3h2x4x_ibi_handler,
	.max_payload_len = P3H2X4X_MAX_PAYLOAD_LEN,
	.num_slots = P3H2X4X_NUM_SLOTS,
};
#endif

static inline struct tp_bus *
p3h2x4x_bus_from_controller(struct i3c_master_controller *controller)
{
	struct i3c_hub_controller *hub_controller;

	hub_controller = container_of(controller, struct i3c_hub_controller, controller);

	return container_of(hub_controller, struct tp_bus, hub_controller);
}

/*
 * An I3C target port is connected just before its virtual controller is
 * registered and stays connected afterwards, so always_enable is set for it
 * and these callbacks become no-ops. They only toggle routing for ports that
 * are not connected permanently.
 */
static void p3h2x4x_hub_enable_port(struct i3c_master_controller *controller)
{
	struct tp_bus *bus = p3h2x4x_bus_from_controller(controller);
	struct p3h2x4x_i3c_hub_dev *p3h2x4x_i3c_hub = bus->p3h2x4x_i3c_hub;

	if (p3h2x4x_i3c_hub->hub_config.tp_config[bus->tp_port].always_enable)
		return;

	regmap_set_bits(p3h2x4x_i3c_hub->regmap, P3H2X4X_TP_NET_CON_CONF, bus->tp_mask);
}

static void p3h2x4x_hub_disable_port(struct i3c_master_controller *controller)
{
	struct tp_bus *bus = p3h2x4x_bus_from_controller(controller);
	struct p3h2x4x_i3c_hub_dev *p3h2x4x_i3c_hub = bus->p3h2x4x_i3c_hub;

	if (p3h2x4x_i3c_hub->hub_config.tp_config[bus->tp_port].always_enable)
		return;

	regmap_clear_bits(p3h2x4x_i3c_hub->regmap, P3H2X4X_TP_NET_CON_CONF, bus->tp_mask);
}

static const struct i3c_hub_ops p3h2x4x_hub_ops = {
	.enable_port = p3h2x4x_hub_enable_port,
	.disable_port = p3h2x4x_hub_disable_port,
};

static void p3h2x4x_unregister_i3c_master(void *data)
{
	struct i3c_master_controller *controller = data;

	i3c_master_unregister(controller);
}

static void p3h2x4x_disconnect_i3c_ports(void *data)
{
	struct p3h2x4x_i3c_hub_dev *hub = data;
	int ret;

	ret = regmap_write(hub->regmap, P3H2X4X_TP_NET_CON_CONF, 0);
	if (ret)
		dev_warn(hub->dev,
			 "Failed to disconnect I3C target ports: %d\n", ret);
}

#if IS_ENABLED(CONFIG_I2C_SLAVE)
static void p3h2x4x_free_ibi(void *data)
{
	struct i3c_device *i3cdev = data;

	i3c_device_disable_ibi(i3cdev);
	i3c_device_free_ibi(i3cdev);
}
#endif

/*
 * SETDASA-configured targets are represented on their respective virtual
 * I3C buses. Targets discovered by ENTDAA are handled by the physical
 * parent controller.
 *
 * All configured I3C ports share the parent address domain; independent
 * per-port DAA domains are not provided.
 */

/**
 * p3h2x4x_tp_i3c_algo - Register I3C virtual masters for I3C target ports.
 * @p3h2x4x_hub: p3h2x4x device structure.
 * Return: 0 in case of success, negative error code on failure.
 */
int p3h2x4x_tp_i3c_algo(struct p3h2x4x_i3c_hub_dev *p3h2x4x_hub)
{
	struct i3c_master_controller *parent = i3c_dev_get_master(p3h2x4x_hub->i3cdev->desc);
	struct p3h2x4x *p3h2x4x = dev_get_drvdata(p3h2x4x_hub->dev->parent);
	u8 tp, ntwk_mask = 0;
	int ret;

	p3h2x4x_hub->hub = devm_kzalloc(p3h2x4x_hub->dev,
					sizeof(*p3h2x4x_hub->hub),
					GFP_KERNEL);
	if (!p3h2x4x_hub->hub)
		return -ENOMEM;

	i3c_hub_init(p3h2x4x_hub->hub,
		     &p3h2x4x_hub_ops,
		     p3h2x4x_hub->i3cdev);

	/*
	 * Reserve every port's assigned addresses before any registration, as
	 * registration runs DAA on the shared parent and would otherwise let
	 * one port consume a later port's address.
	 */
	for (tp = 0; tp < p3h2x4x->num_target_ports; tp++) {
		if (!p3h2x4x_hub->tp_bus[tp].of_node ||
		    p3h2x4x_hub->hub_config.tp_config[tp].mode != P3H2X4X_TP_MODE_I3C)
			continue;

		struct i3c_hub_controller *hub_controller =
				&p3h2x4x_hub->tp_bus[tp].hub_controller;
		struct i3c_master_controller *controller = &hub_controller->controller;

		hub_controller->parent = parent;
		hub_controller->hub = p3h2x4x_hub->hub;

		dev_set_drvdata(&controller->dev, hub_controller);

		ret = i3c_hub_reserve_parent_addrslots_from_dt(hub_controller,
							       p3h2x4x_hub->tp_bus[tp].of_node);
		if (ret)
			return ret;
	}

	/*
	 * Register the route-disconnect action before the first port is
	 * connected. The devm actions unwind in reverse, so the virtual
	 * controllers are unregistered before their routes are cleared.
	 */
	ret = devm_add_action_or_reset(p3h2x4x_hub->dev,
				       p3h2x4x_disconnect_i3c_ports,
				       p3h2x4x_hub);
	if (ret)
		return ret;

	/*
	 * Connect each I3C target port just before registering its virtual
	 * controller, and keep it connected: an unconnected port cannot
	 * answer the parent DAA forwarded by an earlier registration, so its
	 * targets stay available for SETDASA. An independently triggered
	 * parent DAA bypasses the routing lock and may claim them instead.
	 */
	for (tp = 0; tp < p3h2x4x->num_target_ports; tp++) {
		if (!p3h2x4x_hub->tp_bus[tp].of_node ||
		    p3h2x4x_hub->hub_config.tp_config[tp].mode != P3H2X4X_TP_MODE_I3C)
			continue;

		struct i3c_master_controller *controller =
				&p3h2x4x_hub->tp_bus[tp].hub_controller.controller;
		u8 next_mask = ntwk_mask | p3h2x4x_hub->tp_bus[tp].tp_mask;

		/*
		 * Hold the routing lock so an already registered port cannot
		 * update the same register from its hub callbacks while this
		 * write is in flight. always_enable is set only after the
		 * route is programmed, so a callback never relies on a
		 * connection that does not exist yet.
		 */
		scoped_guard(mutex, &p3h2x4x_hub->hub->lock) {
			ret = regmap_write(p3h2x4x_hub->regmap,
					   P3H2X4X_TP_NET_CON_CONF, next_mask);
			if (ret)
				return ret;

			ntwk_mask = next_mask;
			p3h2x4x_hub->hub_config.tp_config[tp].always_enable = true;
		}

		/*
		 * The routing lock must be released here: registration runs
		 * CCCs and DAA through the hub callbacks, which take it again.
		 */
		ret = i3c_master_register_fwnode(controller,
						 p3h2x4x_hub->dev,
						 of_fwnode_handle(p3h2x4x_hub->tp_bus[tp].of_node),
						 &i3c_hub_master_ops,
						 false);
		if (ret)
			return ret;

		ret = devm_add_action_or_reset(p3h2x4x_hub->dev,
					       p3h2x4x_unregister_i3c_master,
					       controller);
		if (ret)
			return ret;

		p3h2x4x_hub->tp_bus[tp].is_registered = true;
	}

#if IS_ENABLED(CONFIG_I2C_SLAVE)
	p3h2x4x_hub->slave_rx_buffer = devm_kzalloc(p3h2x4x_hub->dev,
						    P3H2X4X_SMBUS_TARGET_PAYLOAD_SIZE,
						    GFP_KERNEL);
	if (!p3h2x4x_hub->slave_rx_buffer)
		return -ENOMEM;

	ret = i3c_device_request_ibi(p3h2x4x_hub->i3cdev, &p3h2x4x_ibireq);
	if (ret) {
		dev_warn(p3h2x4x_hub->dev,
			 "IBI not available, SMBus slave mode disabled\n");
		p3h2x4x_hub->ibi_ready = false;
	} else {
		ret = i3c_device_enable_ibi(p3h2x4x_hub->i3cdev);
		if (ret) {
			i3c_device_free_ibi(p3h2x4x_hub->i3cdev);
			dev_warn(p3h2x4x_hub->dev,
				 "Failed to enable IBI, SMBus slave mode disabled\n");
			p3h2x4x_hub->ibi_ready = false;
		} else {
			p3h2x4x_hub->ibi_ready = true;

			ret = devm_add_action_or_reset(p3h2x4x_hub->dev,
						       p3h2x4x_free_ibi,
						       p3h2x4x_hub->i3cdev);
			if (ret) {
				p3h2x4x_hub->ibi_ready = false;
				return ret;
			}
		}
	}
#endif

	return 0;
}
