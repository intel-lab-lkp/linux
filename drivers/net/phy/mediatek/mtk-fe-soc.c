// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek SoC Fast Ethernet PHYs
 */
#include <linux/module.h>
#include <linux/phy.h>
#include <linux/sys_soc.h>

#include "../phylib.h"

#define MTK_FPHY_ID_MT7620	0x03a29400
#define MTK_FPHY_ID_MT7628	0x03a29410
#define MTK_EXT_PAGE_ACCESS	0x1f

static int mtk_fe_phy_read_page(struct phy_device *phydev)
{
	return __phy_read(phydev, MTK_EXT_PAGE_ACCESS);
}

static int mtk_fe_phy_write_page(struct phy_device *phydev, int page)
{
	return __phy_write(phydev, MTK_EXT_PAGE_ACCESS, page);
}

/* Tuning values from the Ralink initialization sequence used by
 * OpenWrt gsw_mt7620.c (John Crispin, Felix Fietkau and Michael Lee).
 */
static const struct {
	u16 page;
	u8 reg;
	u16 bga;
	u16 qfn;
} mt7620_ephy_tuning[] = {
	{ 0x4000, 17, 0x7444, 0x7444 },
	{ 0x4000, 19, 0x0114, 0x0117 },
	{ 0x4000, 22, 0x10cf, 0x10cf },
	{ 0x4000, 25, 0x6212, 0x6212 },
	{ 0x4000, 26, 0x0777, 0x0777 },
	{ 0x4000, 29, 0x4000, 0x4000 },
	{ 0x4000, 28, 0xc077, 0xc077 },
	{ 0x4000, 24, 0x0000, 0x0000 },
	{ 0x3000, 17, 0x4838, 0x4838 },
	{ 0x2000, 21, 0x0515, 0x0517 },
	{ 0x2000, 22, 0x0053, 0x0fd2 },
	{ 0x2000, 23, 0x00bf, 0x00bf },
	{ 0x2000, 24, 0x0aaf, 0x0aab },
	{ 0x2000, 25, 0x0fad, 0x00ae },
	{ 0x2000, 26, 0x0fc1, 0x0fff },
	{ 0x1000, 17, 0xe7f8, 0xe7f8 },
};

static const u16 mt7620_ephy_local[] = {
	0x1111, 0x1010, 0x1515, 0x0f0f, 0x1313,
};

static int mt7620_ephy_init_shared(struct phy_device *phydev, bool bga)
{
	int i, oldpage, ret, restore;

	/* Global analog registers are accessed through PHY address 1. Keep
	 * the bus locked across page selection, tuning and page restoration.
	 */
	phy_lock_mdio_bus(phydev);
	oldpage = __phy_package_read(phydev, 1, MTK_EXT_PAGE_ACCESS);
	if (oldpage < 0) {
		ret = oldpage;
		goto unlock;
	}

	for (i = 0; i < ARRAY_SIZE(mt7620_ephy_tuning); i++) {
		u16 val = bga ? mt7620_ephy_tuning[i].bga :
				mt7620_ephy_tuning[i].qfn;

		ret = __phy_package_write(phydev, 1, MTK_EXT_PAGE_ACCESS,
					  mt7620_ephy_tuning[i].page);
		if (ret)
			break;
		ret = __phy_package_write(phydev, 1,
					  mt7620_ephy_tuning[i].reg, val);
		if (ret)
			break;
	}

	restore = __phy_package_write(phydev, 1, MTK_EXT_PAGE_ACCESS, oldpage);
	if (!ret)
		ret = restore;
unlock:
	phy_unlock_mdio_bus(phydev);
	return ret;
}

static int mt7620_ephy_config_init(struct phy_device *phydev)
{
	int addr = phydev->mdio.addr;
	int ret;

	ret = phy_write_paged(phydev, 0x8000, 30, 0xa000);
	if (ret)
		return ret;

	return phy_write_paged(phydev, 0xa000, 16, mt7620_ephy_local[addr]);
}

static const struct soc_device_attribute mt7620_ephy_soc_match[] = {
	{ .family = "Ralink", .soc_id = "mt7620a", .data = (void *)1UL },
	{ .family = "Ralink", .soc_id = "mt7620n" },
	{ }
};

static int mt7620_ephy_probe(struct phy_device *phydev)
{
	const struct soc_device_attribute *soc;
	int *init_err;
	int ret;

	/* The switch sets GPC1.PHY_BASE to zero, so MDIO addresses 0-4
	 * index the per-port tuning table directly.
	 */
	if (phydev->mdio.addr >= ARRAY_SIZE(mt7620_ephy_local))
		return -EINVAL;

	soc = soc_device_match(mt7620_ephy_soc_match);
	if (!soc)
		return dev_err_probe(&phydev->mdio.dev, -ENODEV,
				     "MT7620 SoC identification unavailable\n");

	ret = devm_phy_package_join(&phydev->mdio.dev, phydev, 0,
				    sizeof(*init_err));
	if (ret)
		return ret;

	/* The once flag is set before tuning starts. Make sibling probes
	 * wait for the result and propagate any shared MDIO error.
	 */
	init_err = phy_package_get_priv(phydev);
	phy_package_lock(phydev);
	if (phy_package_init_once(phydev))
		*init_err = mt7620_ephy_init_shared(phydev, !!soc->data);
	ret = *init_err;
	phy_package_unlock(phydev);
	if (ret)
		return dev_err_probe(&phydev->mdio.dev, ret,
				     "Failed to tune shared PHY registers\n");

	return 0;
}

static int mt7628_phy_config_init(struct phy_device *phydev)
{
	/*
	 * This undocumented bit is required for the PHYs to be able to
	 * establish 100mbps links.
	 */
	return phy_modify_paged(phydev, 0x8000, 30, BIT(13), BIT(13));
}

static struct phy_driver mtk_soc_fe_phy_driver[] = {
	{
		PHY_ID_MATCH_MODEL(MTK_FPHY_ID_MT7620),
		.name		= "MediaTek MT7620 PHY",
		.flags		= PHY_IS_INTERNAL,
		.probe		= mt7620_ephy_probe,
		.config_init	= mt7620_ephy_config_init,
		.read_page	= mtk_fe_phy_read_page,
		.write_page	= mtk_fe_phy_write_page,
		.suspend	= genphy_suspend,
		.resume		= genphy_resume,
	},
	{
		PHY_ID_MATCH_EXACT(MTK_FPHY_ID_MT7628),
		.name		= "MediaTek MT7628 PHY",
		.config_init	= mt7628_phy_config_init,
		.read_page	= mtk_fe_phy_read_page,
		.write_page	= mtk_fe_phy_write_page,
		.suspend	= genphy_suspend,
		.resume		= genphy_resume,
	},
};

module_phy_driver(mtk_soc_fe_phy_driver);
static const struct mdio_device_id __maybe_unused mtk_soc_fe_phy_tbl[] = {
	{ PHY_ID_MATCH_MODEL(MTK_FPHY_ID_MT7620) },
	{ PHY_ID_MATCH_EXACT(MTK_FPHY_ID_MT7628) },
	{ }
};

MODULE_DESCRIPTION("MediaTek SoC Fast Ethernet PHY driver");
MODULE_AUTHOR("Joris Vaisvila <joey@tinyisr.com>");
MODULE_LICENSE("GPL");

MODULE_DEVICE_TABLE(mdio, mtk_soc_fe_phy_tbl);
