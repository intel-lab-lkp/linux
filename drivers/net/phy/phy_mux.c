// SPDX-License-Identifier: GPL-2.0+

#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/phy.h>
#include <linux/phy_mux.h>
#include <linux/property.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>

static LIST_HEAD(phy_muxes);
static DEFINE_MUTEX(phy_mux_mutex);

enum phy_mux_state {
	PHY_MUX_STOPPED,
	PHY_MUX_STARTED,
};

struct phy_mux {
	struct list_head node;
	struct device *dev;

	struct net_device *netdev;
	struct device_link *devlink;
	const struct phy_mux_parent_ops *pops;
	void *parent_priv;

	struct xarray ports;
	int n_ports;
	int max_n_ports;

	struct phy_mux_port *current_port;
	struct work_struct state_work;
	enum phy_mux_state state;
};

static void phy_mux_trigger(struct phy_mux *mux)
{
	queue_work(system_freezable_power_efficient_wq, &mux->state_work);
}

static void phy_mux_port_deselect(struct phy_mux_port *port)
{
	if (port->ops && port->ops->deselect)
		port->ops->deselect(port);
}

static void phy_mux_phy_link_change(struct phy_device *phydev, bool up)
{
}

static void phy_mux_port_set_parent_phy(struct phy_mux *mux,
					struct phy_mux_port *port, bool used)
{
	if (port->type != PHY_MUX_PORT_PHY)
		return;

	if (!used)
		port->phydev->phy_link_change = phy_mux_phy_link_change;

	if (mux->netdev)
		mux->netdev->phydev = used ? port->phydev : NULL;
}

static void __phy_mux_deselect_port(struct phy_mux *mux,
				    struct phy_mux_port *port)
{
	if (mux->pops && mux->pops->deselect) {
		mux->pops->deselect(mux, port, mux->parent_priv);
		phy_mux_port_set_parent_phy(mux, port, false);
	}

	phy_mux_port_deselect(port);

	port->selected = false;
}

static int __phy_mux_select_port(struct phy_mux *mux,
				 struct phy_mux_port *port)
{
	int ret;

	if (mux->pops && mux->pops->select) {
		ret = mux->pops->select(mux, port, mux->parent_priv);
		phy_mux_port_set_parent_phy(mux, port, !ret);
		if (ret)
			return ret;
	}

	port->selected = true;

	return 0;
}

static int phy_mux_select(struct phy_mux *mux, struct phy_mux_port *port)
{
	int ret;

	if (mux->current_port == port)
		return 0;

	if (mux->current_port) {
		__phy_mux_deselect_port(mux, mux->current_port);
		mux->current_port = NULL;
	}

	if (!port)
		return 0;

	ret = __phy_mux_select_port(mux, port);
	if (ret)
		return ret;

	mux->current_port = port;

	return 0;
}

static void phy_mux_phy_power_down(struct phy_mux_port *port)
{
	phy_suspend(port->phydev);
}

static const struct phy_mux_port_ops phy_mux_phy_power_ops = {
	.deselect = phy_mux_phy_power_down,
};

static struct phy_mux_port *phy_mux_choose_port(struct phy_mux *mux)
{
	struct phy_mux_port *port;
	unsigned long id;

	xa_for_each(&mux->ports, id, port)
		if (port->has_precedence && port->available)
			return port;

	xa_for_each(&mux->ports, id, port)
		if (port->available)
			return port;

	return NULL;
}

static void phy_mux_state_machine(struct work_struct *work)
{
	struct phy_mux *mux = container_of(work, struct phy_mux, state_work);

	rtnl_lock();

	switch (mux->state) {
	case PHY_MUX_STOPPED:
		break;

	case PHY_MUX_STARTED:
		phy_mux_select(mux, phy_mux_choose_port(mux));
		break;
	}

	rtnl_unlock();
}

/**
 * phy_mux_port_set_available() - Report whether a port has a medium to use
 * @port: The mux port
 * @available: true when there is something to link with on that port
 *
 * The parent of the mux calls this for the SFP cage port, when a module gets
 * plugged or removed. Caller must hold rtnl.
 */
void phy_mux_port_set_available(struct phy_mux_port *port, bool available)
{
	struct phy_mux *mux = port->mux;

	ASSERT_RTNL();

	if (port->available == available)
		return;

	port->available = available;

	if (available && mux->state == PHY_MUX_STARTED) {
		phy_mux_select(mux, phy_mux_choose_port(mux));
		return;
	}

	phy_mux_trigger(mux);
}
EXPORT_SYMBOL_GPL(phy_mux_port_set_available);

/**
 * phy_mux_get_sfp_port() - Get the SFP cage port of a mux
 * @mux: The mux
 *
 * A mux has at most one SFP cage port.
 *
 * Returns: the SFP cage port, or NULL when the mux has none.
 */
struct phy_mux_port *phy_mux_get_sfp_port(struct phy_mux *mux)
{
	struct phy_mux_port *port;
	unsigned long id;

	xa_for_each(&mux->ports, id, port)
		if (port->type == PHY_MUX_PORT_SFP)
			return port;

	return NULL;
}
EXPORT_SYMBOL_GPL(phy_mux_get_sfp_port);

/**
 * fwnode_phy_mux_find_sfp_port() - Find the SFP cage port of a mux
 * @fwnode: The mux device's fwnode
 *
 * Returns: the fwnode of the port carrying an sfp property, with a reference
 * held, or NULL.
 */
struct fwnode_handle *
fwnode_phy_mux_find_sfp_port(const struct fwnode_handle *fwnode)
{
	struct fwnode_handle *child;

	fwnode_for_each_available_child_node(fwnode, child)
		if (fwnode_property_present(child, "sfp"))
			return child;

	return NULL;
}
EXPORT_SYMBOL_GPL(fwnode_phy_mux_find_sfp_port);

static int phy_mux_port_bind_phy(struct phy_mux_port *mux_port)
{
	struct phy_device *phydev;

	phydev = fwnode_phy_find_device(mux_port->fwnode);
	if (!phydev)
		return -EPROBE_DEFER;

	if (phydev->mux_port) {
		put_device(&phydev->mdio.dev);
		return -EBUSY;
	}

	mux_port->phydev = phydev;
	phydev->mux_port = mux_port;

	return 0;
}

static void phy_mux_port_unbind_phy(struct phy_mux_port *mux_port)
{
	struct phy_device *phydev = mux_port->phydev;

	if (!phydev)
		return;

	phydev->mux_port = NULL;
	mux_port->phydev = NULL;

	put_device(&phydev->mdio.dev);
}

static void phy_mux_detach_phys(struct phy_mux *mux)
{
	struct phy_mux_port *port;
	unsigned long id;

	xa_for_each(&mux->ports, id, port) {
		if (!port->attached)
			continue;

		phy_detach(port->phydev);
		phy_mux_port_unbind_phy(port);
		port->attached = false;
	}
}

/**
 * phy_mux_attach() - Attach the mux to its parent
 * @mux: The mux
 * @dev: The net_device the mux leads to
 * @phy_flags: PHY device flags, for the PHYs sitting behind the mux
 * @pops: The parent's callbacks
 * @priv: Passed back to @pops
 *
 * All the PHYs behind the mux are looked up and attached to @dev, and stay
 * attached until phy_mux_detach(). The parent only gets to use the one that
 * is selected.
 *
 * Returns: 0 on success, -EBUSY if already attached, -EPROBE_DEFER if a PHY
 * isn't there yet, or a negative error.
 */
static int phy_mux_attach(struct phy_mux *mux, struct net_device *dev,
			  u32 phy_flags,
			  const struct phy_mux_parent_ops *pops, void *priv)
{
	struct phy_mux_port *port;
	bool has_phys = false;
	unsigned long id;
	int ret;

	if (mux->netdev)
		return -EBUSY;

	xa_for_each(&mux->ports, id, port) {
		if (port->type != PHY_MUX_PORT_PHY)
			continue;

		ret = phy_mux_port_bind_phy(port);
		if (ret)
			goto err_detach;

		ret = phy_attach_direct(dev, port->phydev, phy_flags,
					port->interface);
		if (ret) {
			phy_mux_port_unbind_phy(port);
			goto err_detach;
		}

		port->phydev->phy_link_change = phy_mux_phy_link_change;
		port->attached = true;
		has_phys = true;
	}

	if (has_phys)
		dev->phydev = NULL;

	xa_for_each(&mux->ports, id, port)
		phy_mux_port_deselect(port);

	if (dev->dev.parent)
		mux->devlink = device_link_add(dev->dev.parent, mux->dev,
					       DL_FLAG_STATELESS);

	mux->pops = pops;
	mux->parent_priv = priv;
	mux->netdev = dev;

	if (pops && pops->attach)
		pops->attach(mux, priv);

	return 0;

err_detach:
	phy_mux_detach_phys(mux);

	return ret;
}

/**
 * fwnode_phy_mux_attach() - Find a mux from its firmware node and attach it
 * @fwnode: The mux device's fwnode
 * @dev: The net_device the mux leads to
 * @phy_flags: PHY device flags, for the PHYs sitting behind the mux
 * @pops: The parent's callbacks
 * @priv: Passed back to @pops
 *
 * The parent gets the mux through its attach callback, called before the
 * mux can be unregistered.
 *
 * Returns: 0 on success, -EPROBE_DEFER if no mux is registered yet for that
 * node, or a negative error.
 */
int
fwnode_phy_mux_attach(const struct fwnode_handle *fwnode,
		      struct net_device *dev, u32 phy_flags,
		      const struct phy_mux_parent_ops *pops, void *priv)
{
	int ret = -EPROBE_DEFER;
	struct phy_mux *mux;

	mutex_lock(&phy_mux_mutex);
	list_for_each_entry(mux, &phy_muxes, node) {
		if (dev_fwnode(mux->dev) != fwnode)
			continue;

		ret = phy_mux_attach(mux, dev, phy_flags, pops, priv);
		break;
	}
	mutex_unlock(&phy_mux_mutex);

	return ret;
}
EXPORT_SYMBOL_GPL(fwnode_phy_mux_attach);

/**
 * phy_mux_detach() - Detach the mux from its parent
 * @mux: The mux
 *
 * The mux is stopped and its PHYs are detached. Caller must hold rtnl when
 * the mux was started.
 */
void phy_mux_detach(struct phy_mux *mux)
{
	if (!mux->netdev)
		return;

	phy_mux_stop(mux);
	phy_mux_detach_phys(mux);

	if (mux->devlink) {
		device_link_del(mux->devlink);
		mux->devlink = NULL;
	}

	mux->pops = NULL;
	mux->parent_priv = NULL;
	mux->netdev = NULL;
}
EXPORT_SYMBOL_GPL(phy_mux_detach);

/**
 * phy_mux_set_mac_managed_pm() - Leave the PM of the PHYs to the MAC driver
 * @mux: The mux, attached
 */
void phy_mux_set_mac_managed_pm(struct phy_mux *mux)
{
	struct phy_mux_port *port;
	unsigned long id;

	xa_for_each(&mux->ports, id, port)
		if (port->attached)
			port->phydev->mac_managed_pm = true;
}
EXPORT_SYMBOL_GPL(phy_mux_set_mac_managed_pm);

/**
 * phy_mux_start() - Start selecting ports
 * @mux: The mux, attached
 *
 * To be called when the parent is ready to use the PHY of the selected
 * port, typically when the interface is brought up. Caller must hold rtnl.
 */
void phy_mux_start(struct phy_mux *mux)
{
	mux->state = PHY_MUX_STARTED;
	phy_mux_trigger(mux);
}
EXPORT_SYMBOL_GPL(phy_mux_start);

/**
 * phy_mux_stop() - Deselect the port in use and stop selecting ports
 * @mux: The mux
 *
 * Does nothing when the mux isn't started. Caller must hold rtnl otherwise.
 */
void phy_mux_stop(struct phy_mux *mux)
{
	if (mux->state < PHY_MUX_STARTED)
		return;

	mux->state = PHY_MUX_STOPPED;
	phy_mux_select(mux, NULL);

	cancel_work(&mux->state_work);
}
EXPORT_SYMBOL_GPL(phy_mux_stop);

/**
 * phy_mux_alloc() - Allocate a mux
 * @dev: The mux device
 * @max_n_ports: How many ports the mux accepts
 *
 * The mux is freed with phy_mux_free().
 *
 * Returns: the mux, or an ERR_PTR.
 */
struct phy_mux *phy_mux_alloc(struct device *dev, int max_n_ports)
{
	struct phy_mux *mux;

	mux = kzalloc_obj(*mux);
	if (!mux)
		return ERR_PTR(-ENOMEM);

	xa_init_flags(&mux->ports, XA_FLAGS_ALLOC1);
	INIT_WORK(&mux->state_work, phy_mux_state_machine);

	mux->dev = dev;
	mux->max_n_ports = max_n_ports;

	return mux;
}
EXPORT_SYMBOL_GPL(phy_mux_alloc);

static void phy_mux_port_destroy(struct phy_mux_port *mux_port)
{
	switch (mux_port->type) {
	case PHY_MUX_PORT_PHY:
		phy_mux_port_unbind_phy(mux_port);
		fwnode_handle_put(mux_port->fwnode);
		break;
	case PHY_MUX_PORT_SFP:
		fwnode_handle_put(mux_port->fwnode);
		break;
	}

	kfree(mux_port);
}

/**
 * phy_mux_register_port() - Add a port to a mux
 * @mux: The mux, not registered yet
 * @port: The port, allocated with kzalloc(). The mux owns it from then on
 *	  and frees it in phy_mux_free().
 *
 * Returns: 0 on success, -EBUSY if the mux is full, or a negative error.
 */
static int phy_mux_register_port(struct phy_mux *mux,
				 struct phy_mux_port *port)
{
	int ret;

	if (mux->n_ports >= mux->max_n_ports)
		return -EBUSY;

	ret = xa_alloc(&mux->ports, &port->id, port, xa_limit_16b, GFP_KERNEL);
	if (ret)
		return ret;

	port->available = true;

	mux->n_ports++;

	return 0;
}

static int phy_mux_add_sfp_port(struct phy_mux *mux,
				struct fwnode_handle *child,
				int (*init_port)(struct phy_mux_port *port,
						 struct fwnode_handle *child))
{
	struct phy_mux_port *port;
	int ret;

	if (phy_mux_get_sfp_port(mux))
		return -EBUSY;

	port = kzalloc_obj(*port);
	if (!port)
		return -ENOMEM;

	port->type = PHY_MUX_PORT_SFP;
	port->fwnode = fwnode_handle_get(child);
	port->mux = mux;

	if (init_port) {
		ret = init_port(port, child);
		if (ret) {
			phy_mux_port_destroy(port);
			return ret;
		}
	}

	ret = phy_mux_register_port(mux, port);
	if (ret) {
		phy_mux_port_destroy(port);
		return ret;
	}

	port->available = false;

	return 0;
}

/**
 * phy_mux_fwnode_add_ports() - Create the ports described under a fwnode
 * @mux: The mux
 * @fwnode: The mux device's fwnode, each child being a port with either a
 *	    phy-handle and a phy-mode, or an sfp property
 * @init_port: Optional driver callback to parse the rest of a port's node
 *
 * The PHYs themselves are only looked up when the mux gets attached.
 *
 * Returns: 0 on success or a negative error.
 */
int phy_mux_fwnode_add_ports(struct phy_mux *mux,
			     const struct fwnode_handle *fwnode,
			     int (*init_port)(struct phy_mux_port *port,
					      struct fwnode_handle *child))
{
	struct fwnode_handle *child, *phy_fwnode;
	struct phy_mux_port *port;
	int ret;

	fwnode_for_each_available_child_node(fwnode, child) {
		if (fwnode_property_present(child, "sfp")) {
			ret = phy_mux_add_sfp_port(mux, child, init_port);
			if (ret)
				goto err;

			continue;
		}

		phy_fwnode = fwnode_get_phy_node(child);
		if (IS_ERR(phy_fwnode)) {
			ret = PTR_ERR(phy_fwnode);
			goto err;
		}

		port = kzalloc_obj(*port);
		if (!port) {
			fwnode_handle_put(phy_fwnode);
			ret = -ENOMEM;
			goto err;
		}

		port->type = PHY_MUX_PORT_PHY;
		port->fwnode = phy_fwnode;
		port->mux = mux;
		port->ops = &phy_mux_phy_power_ops;

		ret = fwnode_get_phy_mode(child);
		if (ret < 0) {
			phy_mux_port_destroy(port);
			goto err;
		}
		port->interface = ret;

		if (init_port) {
			ret = init_port(port, child);
			if (ret) {
				phy_mux_port_destroy(port);
				goto err;
			}
		}

		ret = phy_mux_register_port(mux, port);
		if (ret) {
			phy_mux_port_destroy(port);
			goto err;
		}
	}

	return 0;

err:
	fwnode_handle_put(child);
	return ret;
}
EXPORT_SYMBOL_GPL(phy_mux_fwnode_add_ports);

/**
 * phy_mux_register() - Make the mux available to its parent
 * @mux: The mux, with all its ports added
 *
 * Returns: 0 on success or a negative error.
 */
int phy_mux_register(struct phy_mux *mux)
{
	mutex_lock(&phy_mux_mutex);
	list_add(&mux->node, &phy_muxes);
	mutex_unlock(&phy_mux_mutex);

	return 0;
}
EXPORT_SYMBOL_GPL(phy_mux_register);

/**
 * phy_mux_unregister() - Make the mux unavailable to its parent
 * @mux: The mux, registered
 */
void phy_mux_unregister(struct phy_mux *mux)
{
	mutex_lock(&phy_mux_mutex);
	list_del(&mux->node);
	mutex_unlock(&phy_mux_mutex);

	rtnl_lock();
	if (mux->netdev && mux->pops && mux->pops->detach)
		mux->pops->detach(mux, mux->parent_priv);
	phy_mux_stop(mux);
	rtnl_unlock();
}
EXPORT_SYMBOL_GPL(phy_mux_unregister);

/**
 * phy_mux_free() - Free a mux and its ports
 * @mux: The mux, not registered
 */
void phy_mux_free(struct phy_mux *mux)
{
	struct phy_mux_port *port;
	unsigned long id;

	disable_work_sync(&mux->state_work);

	xa_for_each(&mux->ports, id, port)
		phy_mux_port_destroy(port);

	xa_destroy(&mux->ports);
	kfree(mux);
}
EXPORT_SYMBOL_GPL(phy_mux_free);
