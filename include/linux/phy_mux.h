/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef __PHY_MUX_H
#define __PHY_MUX_H

#include <linux/phy.h>

struct device;
struct fwnode_handle;
struct net_device;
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
 * @attached: For PHY_MUX_PORT_PHY, the PHY is attached to the mux's netdev
 */
struct phy_mux_port {
	u32 id;
	struct phy_mux *mux;
	enum phy_mux_port_type type;
	struct phy_device *phydev;
	struct fwnode_handle *fwnode;

	phy_interface_t interface;

	bool attached;
};

/**
 * struct phy_mux_parent_ops - Ops for the device providing the single MII
 *				that's multiplexed, usually the MAC
 * @attach: The mux is attached to the parent.
 * @detach: The mux is going away, the parent must detach from it. Called with
 *	    rtnl held.
 */
struct phy_mux_parent_ops {
	void (*attach)(struct phy_mux *mux, void *priv);
	void (*detach)(struct phy_mux *mux, void *priv);
};

#if IS_ENABLED(CONFIG_PHY_MUX)

struct phy_mux *phy_mux_alloc(struct device *dev, int max_n_ports);
int phy_mux_fwnode_add_ports(struct phy_mux *mux,
			     const struct fwnode_handle *fwnode);
int phy_mux_register(struct phy_mux *mux);
void phy_mux_unregister(struct phy_mux *mux);
void phy_mux_free(struct phy_mux *mux);

int fwnode_phy_mux_attach(const struct fwnode_handle *fwnode,
			  struct net_device *dev, u32 phy_flags,
			  const struct phy_mux_parent_ops *pops, void *priv);
void phy_mux_detach(struct phy_mux *mux);

#else

static inline int
fwnode_phy_mux_attach(const struct fwnode_handle *fwnode,
		      struct net_device *dev, u32 phy_flags,
		      const struct phy_mux_parent_ops *pops, void *priv)
{
	return -EOPNOTSUPP;
}

static inline void phy_mux_detach(struct phy_mux *mux)
{
}

#endif /* CONFIG_PHY_MUX */

#endif /* __PHY_MUX_H */
