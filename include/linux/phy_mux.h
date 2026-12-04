/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef __PHY_MUX_H
#define __PHY_MUX_H

#include <linux/phy.h>

struct device;
struct fwnode_handle;
struct net_device;
struct phy_mux;
struct phy_mux_port;

/**
 * struct phy_mux_port_ops - ops for the multiplexed mii ports of the mux
 * @deselect: Disconnect the port from the MII
 */
struct phy_mux_port_ops {
	void (*deselect)(struct phy_mux_port *port);
};

enum phy_mux_port_type {
	PHY_MUX_PORT_PHY,
	PHY_MUX_PORT_SFP,
};

/**
 * struct phy_mux_port - One of the multiplexed channels of a MII multiplexer
 * @id: Identifier of the port, unique within the mux
 * @mux: The mux this port belongs to
 * @type: What sits behind that port
 * @phydev: For PHY_MUX_PORT_PHY, the PHY device behind the port, while the
 *	    mux is attached
 * @fwnode: For PHY_MUX_PORT_PHY, the firmware node of that PHY. For
 *	    PHY_MUX_PORT_SFP, the port's own firmware node, carrying the sfp
 *	    property.
 * @ops: How to drive that port
 * @interface: The MII mode the link runs in when this port is selected
 * @available: The port can be used (e.g. an SFP module is plugged)
 * @has_precedence: The port is selected as soon as it is available, whatever
 *		  the other ports do.
 * @attached: For PHY_MUX_PORT_PHY, the PHY is attached to the mux's netdev
 * @selected: The port currently drives the MII
 */
struct phy_mux_port {
	u32 id;
	struct phy_mux *mux;
	enum phy_mux_port_type type;
	struct phy_device *phydev;
	struct fwnode_handle *fwnode;

	const struct phy_mux_port_ops *ops;
	phy_interface_t interface;

	bool available;
	bool has_precedence;
	bool attached;
	bool selected;
};

/**
 * struct phy_mux_parent_ops - Ops for the device providing the single MII
 *				that's multiplexed, usually the MAC
 * @attach: The mux is attached to the parent.
 * @select: A port was selected, the parent must now use it (e.g. connect
 *	    to its PHY)
 * @deselect: The port is no longer in use
 * @detach: The mux is going away, the parent must detach from it. Called with
 *	    rtnl held.
 */
struct phy_mux_parent_ops {
	void (*attach)(struct phy_mux *mux, void *priv);
	int (*select)(struct phy_mux *mux, struct phy_mux_port *port,
		      void *priv);
	void (*deselect)(struct phy_mux *mux, struct phy_mux_port *port,
			 void *priv);
	void (*detach)(struct phy_mux *mux, void *priv);
};

#if IS_ENABLED(CONFIG_PHY_MUX)

struct phy_mux *phy_mux_alloc(struct device *dev, int max_n_ports);
int phy_mux_fwnode_add_ports(struct phy_mux *mux,
			     const struct fwnode_handle *fwnode,
			     int (*init_port)(struct phy_mux_port *port,
					      struct fwnode_handle *child));
int phy_mux_register(struct phy_mux *mux);
void phy_mux_unregister(struct phy_mux *mux);
void phy_mux_free(struct phy_mux *mux);

int fwnode_phy_mux_attach(const struct fwnode_handle *fwnode,
			  struct net_device *dev, u32 phy_flags,
			  const struct phy_mux_parent_ops *pops, void *priv);
void phy_mux_detach(struct phy_mux *mux);
void phy_mux_start(struct phy_mux *mux);
void phy_mux_stop(struct phy_mux *mux);
void phy_mux_set_mac_managed_pm(struct phy_mux *mux);
struct fwnode_handle *
fwnode_phy_mux_find_sfp_port(const struct fwnode_handle *fwnode);
struct phy_mux_port *phy_mux_get_sfp_port(struct phy_mux *mux);
void phy_mux_port_set_available(struct phy_mux_port *port, bool available);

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

static inline void phy_mux_start(struct phy_mux *mux)
{
}

static inline void phy_mux_stop(struct phy_mux *mux)
{
}

static inline void phy_mux_set_mac_managed_pm(struct phy_mux *mux)
{
}

static inline struct fwnode_handle *
fwnode_phy_mux_find_sfp_port(const struct fwnode_handle *fwnode)
{
	return NULL;
}

static inline struct phy_mux_port *phy_mux_get_sfp_port(struct phy_mux *mux)
{
	return NULL;
}

static inline void phy_mux_port_set_available(struct phy_mux_port *port,
					      bool available)
{
}

#endif /* CONFIG_PHY_MUX */

#endif /* __PHY_MUX_H */
