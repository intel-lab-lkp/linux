/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef __PHY_MUX_H
#define __PHY_MUX_H

#include <linux/phy.h>

struct device;
struct fwnode_handle;
struct phy_mux;
struct phy_mux_port;

enum phy_mux_port_type {
	PHY_MUX_PORT_PHY,
};

/**
 * struct phy_mux_port - One of the multiplexed channels of a MII multiplexer
 * @id: Identifier of the port, unique within the mux
 * @mux: The mux this port belongs to
 * @type: What sits behind that port
 * @phydev: For PHY_MUX_PORT_PHY, the PHY device behind the port, while the
 *	    mux is attached
 * @fwnode: For PHY_MUX_PORT_PHY, the firmware node of that PHY
 * @interface: The MII mode the link runs in when this port is selected
 */
struct phy_mux_port {
	u32 id;
	struct phy_mux *mux;
	enum phy_mux_port_type type;
	struct phy_device *phydev;
	struct fwnode_handle *fwnode;

	phy_interface_t interface;
};

struct phy_mux *phy_mux_alloc(struct device *dev, int max_n_ports);
int phy_mux_fwnode_add_ports(struct phy_mux *mux,
			     const struct fwnode_handle *fwnode);
int phy_mux_register(struct phy_mux *mux);
void phy_mux_unregister(struct phy_mux *mux);
void phy_mux_free(struct phy_mux *mux);

#endif /* __PHY_MUX_H */
