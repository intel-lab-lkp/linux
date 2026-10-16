/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __PHY_MIPI_CPHY_H_
#define __PHY_MIPI_CPHY_H_

#include <linux/types.h>

/**
 * struct phy_configure_opts_mipi_cphy - MIPI C-PHY configuration set
 *
 * This structure is used to represent the configuration state of a
 * MIPI C-PHY phy.
 */
struct phy_configure_opts_mipi_cphy {
	/**
	 * @symbol_rate:
	 *
	 * Symbol rate on each trio, in symbols per second.
	 */
	u64			symbol_rate;

	/**
	 * @trios:
	 *
	 * Number of active trios.
	 */
	u8			trios;
};

#endif /* __PHY_MIPI_CPHY_H_ */
