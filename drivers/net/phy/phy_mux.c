// SPDX-License-Identifier: GPL-2.0+

#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/phy.h>
#include <linux/phy_mux.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/xarray.h>

static LIST_HEAD(phy_muxes);
static DEFINE_MUTEX(phy_mux_mutex);

struct phy_mux {
	struct list_head node;
	struct device *dev;

	struct xarray ports;
	int n_ports;
	int max_n_ports;

};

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

	mux->dev = dev;
	mux->max_n_ports = max_n_ports;

	return mux;
}
EXPORT_SYMBOL_GPL(phy_mux_alloc);

static void phy_mux_port_destroy(struct phy_mux_port *mux_port)
{
	switch (mux_port->type) {
	case PHY_MUX_PORT_PHY:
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

	mux->n_ports++;

	return 0;
}

/**
 * phy_mux_fwnode_add_ports() - Create the ports described under a fwnode
 * @mux: The mux
 * @fwnode: The mux device's fwnode, each child being a port with a
 *	    phy-handle and a phy-mode
 *
 * The PHYs themselves are only looked up when the mux gets attached.
 *
 * Returns: 0 on success or a negative error.
 */
int phy_mux_fwnode_add_ports(struct phy_mux *mux,
			     const struct fwnode_handle *fwnode)
{
	struct fwnode_handle *child, *phy_fwnode;
	struct phy_mux_port *port;
	int ret;

	fwnode_for_each_available_child_node(fwnode, child) {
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

		ret = fwnode_get_phy_mode(child);
		if (ret < 0) {
			phy_mux_port_destroy(port);
			goto err;
		}
		port->interface = ret;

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
 *
 * The mux still has to be freed with phy_mux_free().
 */
void phy_mux_unregister(struct phy_mux *mux)
{
	mutex_lock(&phy_mux_mutex);
	list_del(&mux->node);
	mutex_unlock(&phy_mux_mutex);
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

	xa_for_each(&mux->ports, id, port)
		phy_mux_port_destroy(port);

	xa_destroy(&mux->ports);
	kfree(mux);
}
EXPORT_SYMBOL_GPL(phy_mux_free);
