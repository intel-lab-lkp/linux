/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __PHY_MIPI_CPHY_H_
#define __PHY_MIPI_CPHY_H_

#include <linux/errno.h>
#include <linux/types.h>

#define PHY_MIPI_CPHY_MAX_TRIOS		3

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

/**
 * phy_mipi_cphy_config_validate() - Validate a MIPI C-PHY configuration
 * @cfg: configuration to check
 *
 * Return: 0 if @cfg has a symbol rate and one to three trios, -EINVAL
 * otherwise.
 */
static inline int
phy_mipi_cphy_config_validate(const struct phy_configure_opts_mipi_cphy *cfg)
{
	if (!cfg->symbol_rate)
		return -EINVAL;

	if (cfg->trios < 1 || cfg->trios > PHY_MIPI_CPHY_MAX_TRIOS)
		return -EINVAL;

	return 0;
}

/**
 * phy_mipi_cphy_get_default_config_for_link_freq() - C-PHY configuration
 * from a link frequency
 * @link_freq: link frequency in Hz
 * @trios: number of active trios
 * @cfg: configuration to fill
 *
 * A C-PHY link frequency is half the symbol rate on each trio, the
 * convention V4L2 uses for the link frequency of a C-PHY transmitter.
 *
 * Return: 0 on success, -EINVAL if the resulting configuration is invalid.
 */
static inline int
phy_mipi_cphy_get_default_config_for_link_freq(u64 link_freq,
					       unsigned int trios,
					       struct phy_configure_opts_mipi_cphy *cfg)
{
	if (trios > PHY_MIPI_CPHY_MAX_TRIOS)
		return -EINVAL;

	cfg->symbol_rate = link_freq * 2;
	cfg->trios = trios;

	return phy_mipi_cphy_config_validate(cfg);
}

/**
 * phy_mipi_cphy_link_freq() - Link frequency of a MIPI C-PHY configuration
 * @cfg: configuration
 *
 * Return: the link frequency in Hz, half the symbol rate on each trio.
 */
static inline u64
phy_mipi_cphy_link_freq(const struct phy_configure_opts_mipi_cphy *cfg)
{
	return cfg->symbol_rate / 2;
}

#endif /* __PHY_MIPI_CPHY_H_ */
