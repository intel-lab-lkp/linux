/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2020-2026 System on Chip engineering, S.L.
 * Copyright (c) 2026 Linutronix GmbH
 * Author: Vasilij Strassheim <v.strassheim@linutronix.de>
 */

#ifndef SOCE_SWIP_H
#define SOCE_SWIP_H

#include <linux/mutex.h>
#include <linux/types.h>

#include <net/dsa.h>

#define SWIP_MAX_NUM_PORTS 31

struct swip_features {
	u32 num_ports;
	bool port_vlan;
	bool stp;
};

struct swip_dsa_local {
	void __iomem *dsa;
	void __iomem *ports;
	void __iomem *vlan;
	void __iomem *stp;
};

struct swip_priv {
	struct swip_dsa_local local;
	struct swip_features features;
	struct mutex feature_lock; /* Serializes multi-register feature updates */
	u32 *vlan_members;
	struct dsa_switch ds;
};

#endif /* SOCE_SWIP_H */
