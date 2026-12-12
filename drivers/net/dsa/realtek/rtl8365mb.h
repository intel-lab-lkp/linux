/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _RTL8365MB_H
#define _RTL8365MB_H

#include "realtek.h"

enum rtl8365mb_family {
	RTL8365MB_FAMILY_C,
	RTL8365MB_FAMILY_D,
};

struct dsa_switch;
struct netlink_ext_ack;
struct rtl8365mb_jam_tbl_entry;
struct rtl8365mb_vlan4k;
struct rtl8365mb_l2_uc;
struct rtl8365mb_l2_mc;

/**
 * struct rtl8365mb_family_info - family-specific data and operations
 * @family: silicon family identifier
 * @jam_table: family-specific initialization jam table, or NULL if the
 *	family needs none (family D)
 * @jam_size: number of entries in @jam_table, 0 if @jam_table is NULL
 * @ext_config_forcemode: program an external interface force-mode register
 * @vlan_4k_read: read a 4K VLAN table entry
 * @vlan_4k_write: write a 4K VLAN table entry
 * @vlan_port_get_pvid: read a port PVID
 * @vlan_port_reset_pvid: restore a port PVID to its default
 * @vlan_pvid_port_set: add a port to a PVID
 * @vlan_pvid_port_clear: remove a port from a PVID
 * @l2_entry_size: number of words in an L2 table entry
 * @l2_data_to_uc: unpack a unicast L2 table entry
 * @l2_uc_to_data: pack a unicast L2 table entry
 * @l2_data_to_mc: unpack a multicast L2 table entry
 * @l2_mc_to_data: pack a multicast L2 table entry
 * @qos_iprio_to_hw: convert a traffic type to a hardware priority
 * @qos_hw_to_iprio: convert a hardware priority to a traffic type
 * @qos_set_untag_pcp: program the per-port untagged PCP, or NULL if the
 *	family has no configurable untagged PCP (family D)
 */
struct rtl8365mb_family_info {
	enum rtl8365mb_family family;
	const struct rtl8365mb_jam_tbl_entry *jam_table;
	size_t jam_size;
	int (*ext_config_forcemode)(struct realtek_priv *priv, int port,
				    bool link, int speed, int duplex,
				    bool tx_pause, bool rx_pause);
	int (*vlan_4k_read)(struct realtek_priv *priv, u16 vid,
			    struct rtl8365mb_vlan4k *vlan4k);
	int (*vlan_4k_write)(struct realtek_priv *priv,
			     const struct rtl8365mb_vlan4k *vlan4k);
	int (*vlan_port_get_pvid)(struct realtek_priv *priv, int port,
				  u16 *pvid);
	int (*vlan_port_reset_pvid)(struct realtek_priv *priv, int port);
	int (*vlan_pvid_port_set)(struct dsa_switch *ds, int port, u16 vid,
				  struct netlink_ext_ack *extack);
	int (*vlan_pvid_port_clear)(struct dsa_switch *ds, int port, u16 vid);
	size_t l2_entry_size;
	void (*l2_data_to_uc)(const u16 *data, struct rtl8365mb_l2_uc *uc);
	void (*l2_uc_to_data)(const struct rtl8365mb_l2_uc *uc, u16 *data);
	void (*l2_data_to_mc)(const u16 *data, struct rtl8365mb_l2_mc *mc);
	void (*l2_mc_to_data)(const struct rtl8365mb_l2_mc *mc, u16 *data);
	int (*qos_iprio_to_hw)(u8 iprio);
	int (*qos_hw_to_iprio)(u8 hw);
	int (*qos_set_untag_pcp)(struct realtek_priv *priv, int port,
				 u8 untag_pcp);
};

const struct rtl8365mb_family_info *
rtl8365mb_get_family_info(struct realtek_priv *priv);

int rtl8365mb_d_ext_config_forcemode(struct realtek_priv *priv, int port,
				     bool link, int speed, int duplex,
				     bool tx_pause, bool rx_pause);

static inline bool rtl8365mb_is_d(struct realtek_priv *priv)
{
	return rtl8365mb_get_family_info(priv)->family == RTL8365MB_FAMILY_D;
}

#endif /* _RTL8365MB_H */
