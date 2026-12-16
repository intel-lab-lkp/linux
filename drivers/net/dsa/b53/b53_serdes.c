// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * Northstar Plus switch SerDes/SGMII PHY main logic
 *
 * Copyright (C) 2018 Florian Fainelli <f.fainelli@gmail.com>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <net/dsa.h>

#include "b53_priv.h"
#include "b53_serdes.h"
#include "b53_regs.h"

static inline struct b53_pcs *pcs_to_b53_pcs(struct phylink_pcs *pcs)
{
	return container_of(pcs, struct b53_pcs, pcs);
}

static u8 b53_serdes_page(struct b53_device *dev)
{
	/* The BCM53134 IMP SerDes is reached through the port 4 MII page */
	if (dev->chip_id == BCM53134_DEVICE_ID)
		return B53_PORT_MII_PAGE(4);

	return B53_SERDES_PAGE;
}

static void b53_serdes_write_blk(struct b53_device *dev, u8 offset, u16 block,
				 u16 value)
{
	u8 page = b53_serdes_page(dev);

	b53_write16(dev, page, B53_SERDES_BLKADDR, block);
	b53_write16(dev, page, offset, value);
}

static u16 b53_serdes_read_blk(struct b53_device *dev, u8 offset, u16 block)
{
	u8 page = b53_serdes_page(dev);
	u16 value;

	b53_write16(dev, page, B53_SERDES_BLKADDR, block);
	b53_read16(dev, page, offset, &value);

	return value;
}

static void b53_serdes_set_lane(struct b53_device *dev, u8 lane)
{
	if (dev->serdes_lane == lane)
		return;

	WARN_ON(lane > 1);

	/* The BCM53134 SerDes has only one lane */
	if (dev->chip_id != BCM53134_DEVICE_ID)
		b53_serdes_write_blk(dev, B53_SERDES_LANE,
				     SERDES_XGXSBLK0_BLOCKADDRESS, lane);
	dev->serdes_lane = lane;
}

static void b53_serdes_write(struct b53_device *dev, u8 lane,
			     u8 offset, u16 block, u16 value)
{
	b53_serdes_set_lane(dev, lane);
	b53_serdes_write_blk(dev, offset, block, value);
}

static u16 b53_serdes_read(struct b53_device *dev, u8 lane,
			   u8 offset, u16 block)
{
	b53_serdes_set_lane(dev, lane);
	return b53_serdes_read_blk(dev, offset, block);
}

/* Force the BCM53134 IMP SerDes to 2.5G fiber mode, sequence from the
 * vendor driver.
 */
static int b53_serdes_53134_config(struct b53_device *dev, u8 lane,
				   phy_interface_t interface)
{
	unsigned int timeout = 10;
	u16 ctrl, sts;
	u32 reg;
	int ret;

	if (interface != PHY_INTERFACE_MODE_2500BASEX)
		return -EINVAL;

	/* do not restart the PLL when it already runs at 2.5G */
	ret = b53_read16(dev, B53_53134_SGMII_PAGE, B53_53134_SGMII_STATUS,
			 &sts);
	if (ret)
		return ret;
	ctrl = b53_serdes_read(dev, lane, B53_SERDES_DIGITAL_MISC1,
			       SERDES_DIGITAL_BLK);
	if ((sts & SGMII_STATUS_PLL_LOCK) && (ctrl & MISC1_FORCE_2P5G))
		return 0;

	ret = b53_read32(dev, B53_53134_SGMII_PAGE, B53_53134_DETECT2P5_CTRL,
			 &reg);
	if (ret)
		return ret;
	reg &= ~DETECT2P5_CTRL_VALUE_MASK;
	reg |= FIELD_PREP(DETECT2P5_CTRL_VALUE_MASK, 1);
	ret = b53_write32(dev, B53_53134_SGMII_PAGE, B53_53134_DETECT2P5_CTRL,
			  reg);
	if (ret)
		return ret;

	ctrl = b53_serdes_read(dev, lane, B53_SERDES_XGXS_CONTROL,
			       SERDES_XGXSBLK0_BLK);
	ctrl &= ~XGXS_CONTROL_START_SEQ;
	b53_serdes_write(dev, lane, B53_SERDES_XGXS_CONTROL,
			 SERDES_XGXSBLK0_BLK, ctrl);

	b53_serdes_write(dev, lane, B53_SERDES_DIGITAL_CONTROL(1),
			 SERDES_DIGITAL_BLK,
			 FIBER_MODE_1000X | SIGNAL_DETECT_EN |
			 INVERT_SIGNAL_DETECT | COMMA_DET_EN);
	b53_serdes_write(dev, lane, B53_SERDES_DIGITAL_MISC1,
			 SERDES_DIGITAL_BLK,
			 MISC1_REFCLK_SEL_50MHZ | MISC1_FORCE_2P5G);
	b53_serdes_write(dev, lane, B53_SERDES_DIGITAL5_MISC6,
			 SERDES_DIGITAL5_BLK, MISC6_OS2_MODE);
	b53_serdes_write(dev, lane, B53_SERDES_MII_REG(MII_BMCR),
			 SERDES_MII_BLK, BMCR_FULLDPLX | BMCR_SPEED1000);

	ctrl |= XGXS_CONTROL_START_SEQ;
	b53_serdes_write(dev, lane, B53_SERDES_XGXS_CONTROL,
			 SERDES_XGXSBLK0_BLK, ctrl);

	do {
		ret = b53_read16(dev, B53_53134_SGMII_PAGE,
				 B53_53134_SGMII_STATUS, &sts);
		if (ret)
			return ret;
		if (sts & SGMII_STATUS_PLL_LOCK)
			break;
		usleep_range(1000, 2000);
	} while (--timeout);

	if (!timeout) {
		dev_err(dev->dev, "IMP SerDes PLL did not lock\n");
		return -ETIMEDOUT;
	}

	dev_dbg(dev->dev, "IMP SerDes status 0x%04x\n", sts);

	return 0;
}

static int b53_serdes_config(struct phylink_pcs *pcs, unsigned int neg_mode,
			     phy_interface_t interface,
			     const unsigned long *advertising,
			     bool permit_pause_to_mac)
{
	struct b53_device *dev = pcs_to_b53_pcs(pcs)->dev;
	u8 lane = pcs_to_b53_pcs(pcs)->lane;
	u16 reg;

	if (dev->chip_id == BCM53134_DEVICE_ID)
		return b53_serdes_53134_config(dev, lane, interface);

	reg = b53_serdes_read(dev, lane, B53_SERDES_DIGITAL_CONTROL(1),
			      SERDES_DIGITAL_BLK);
	if (interface == PHY_INTERFACE_MODE_1000BASEX)
		reg |= FIBER_MODE_1000X;
	else
		reg &= ~FIBER_MODE_1000X;
	b53_serdes_write(dev, lane, B53_SERDES_DIGITAL_CONTROL(1),
			 SERDES_DIGITAL_BLK, reg);

	return 0;
}

static void b53_serdes_an_restart(struct phylink_pcs *pcs)
{
	struct b53_device *dev = pcs_to_b53_pcs(pcs)->dev;
	u8 lane = pcs_to_b53_pcs(pcs)->lane;
	u16 reg;

	reg = b53_serdes_read(dev, lane, B53_SERDES_MII_REG(MII_BMCR),
			      SERDES_MII_BLK);
	reg |= BMCR_ANRESTART;
	b53_serdes_write(dev, lane, B53_SERDES_MII_REG(MII_BMCR),
			 SERDES_MII_BLK, reg);
}

static void b53_serdes_53134_get_state(struct b53_device *dev,
				       struct phylink_link_state *state)
{
	u16 sts;

	if (b53_read16(dev, B53_53134_SGMII_PAGE, B53_53134_SGMII_STATUS,
		       &sts)) {
		state->link = false;
		return;
	}

	state->link = !!(sts & SGMII_STATUS_LNK_STAT);
	state->speed = sts & SGMII_STATUS_SPD_2P5G ? SPEED_2500 : SPEED_1000;
	state->duplex = DUPLEX_FULL;
}

static void b53_serdes_get_state(struct phylink_pcs *pcs, unsigned int neg_mode,
				 struct phylink_link_state *state)
{
	struct b53_device *dev = pcs_to_b53_pcs(pcs)->dev;
	u8 lane = pcs_to_b53_pcs(pcs)->lane;
	u16 dig, bmsr;

	if (dev->chip_id == BCM53134_DEVICE_ID) {
		b53_serdes_53134_get_state(dev, state);
		return;
	}

	dig = b53_serdes_read(dev, lane, B53_SERDES_DIGITAL_STATUS,
			      SERDES_DIGITAL_BLK);
	bmsr = b53_serdes_read(dev, lane, B53_SERDES_MII_REG(MII_BMSR),
			       SERDES_MII_BLK);

	switch ((dig >> SPEED_STATUS_SHIFT) & SPEED_STATUS_MASK) {
	case SPEED_STATUS_10:
		state->speed = SPEED_10;
		break;
	case SPEED_STATUS_100:
		state->speed = SPEED_100;
		break;
	case SPEED_STATUS_1000:
		state->speed = SPEED_1000;
		break;
	default:
	case SPEED_STATUS_2500:
		state->speed = SPEED_2500;
		break;
	}

	state->duplex = dig & DUPLEX_STATUS ? DUPLEX_FULL : DUPLEX_HALF;
	state->an_complete = !!(bmsr & BMSR_ANEGCOMPLETE);
	state->link = !!(dig & LINK_STATUS);
	if (dig & PAUSE_RESOLUTION_RX_SIDE)
		state->pause |= MLO_PAUSE_RX;
	if (dig & PAUSE_RESOLUTION_TX_SIDE)
		state->pause |= MLO_PAUSE_TX;
}

void b53_serdes_link_set(struct b53_device *dev, int port, unsigned int mode,
			 phy_interface_t interface, bool link_up)
{
	u8 lane = b53_serdes_map_lane(dev, port);
	u16 reg;

	if (lane == B53_INVALID_LANE)
		return;

	reg = b53_serdes_read(dev, lane, B53_SERDES_MII_REG(MII_BMCR),
			      SERDES_MII_BLK);
	if (link_up)
		reg &= ~BMCR_PDOWN;
	else
		reg |= BMCR_PDOWN;
	b53_serdes_write(dev, lane, B53_SERDES_MII_REG(MII_BMCR),
			 SERDES_MII_BLK, reg);
}
EXPORT_SYMBOL(b53_serdes_link_set);

static unsigned int b53_serdes_inband_caps(struct phylink_pcs *pcs,
					   phy_interface_t interface)
{
	/* the BCM53134 IMP SerDes is forced to 2.5G, no in-band AN */
	if (pcs_to_b53_pcs(pcs)->dev->chip_id == BCM53134_DEVICE_ID)
		return LINK_INBAND_DISABLE;

	return 0;
}

static const struct phylink_pcs_ops b53_pcs_ops = {
	.pcs_inband_caps = b53_serdes_inband_caps,
	.pcs_get_state = b53_serdes_get_state,
	.pcs_config = b53_serdes_config,
	.pcs_an_restart = b53_serdes_an_restart,
};

void b53_serdes_phylink_get_caps(struct b53_device *dev, int port,
				 struct phylink_config *config)
{
	u8 lane = b53_serdes_map_lane(dev, port);

	if (lane == B53_INVALID_LANE)
		return;

	switch (lane) {
	case 0:
		/* It appears lane 0 supports 2500base-X and 1000base-X */
		__set_bit(PHY_INTERFACE_MODE_2500BASEX,
			  config->supported_interfaces);
		config->mac_capabilities |= MAC_2500FD;
		fallthrough;
	case 1:
		/* It appears lane 1 only supports 1000base-X and SGMII */
		__set_bit(PHY_INTERFACE_MODE_1000BASEX,
			  config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_SGMII,
			  config->supported_interfaces);
		config->mac_capabilities |= MAC_1000FD;
		break;
	default:
		break;
	}
}
EXPORT_SYMBOL(b53_serdes_phylink_get_caps);

struct phylink_pcs *b53_serdes_phylink_mac_select_pcs(struct b53_device *dev,
						      int port,
						      phy_interface_t interface)
{
	u8 lane = b53_serdes_map_lane(dev, port);

	if (lane == B53_INVALID_LANE || lane >= B53_N_PCS ||
	    !dev->pcs[lane].dev)
		return NULL;

	if (!phy_interface_mode_is_8023z(interface) &&
	    interface != PHY_INTERFACE_MODE_SGMII)
		return NULL;

	return &dev->pcs[lane].pcs;
}
EXPORT_SYMBOL(b53_serdes_phylink_mac_select_pcs);

int b53_serdes_init(struct b53_device *dev, int port)
{
	u8 lane = b53_serdes_map_lane(dev, port);
	struct b53_pcs *pcs;
	u16 id0, msb, lsb;

	if (lane == B53_INVALID_LANE)
		return -EINVAL;

	id0 = b53_serdes_read(dev, lane, B53_SERDES_ID0, SERDES_ID0);
	msb = b53_serdes_read(dev, lane, B53_SERDES_MII_REG(MII_PHYSID1),
			      SERDES_MII_BLK);
	lsb = b53_serdes_read(dev, lane, B53_SERDES_MII_REG(MII_PHYSID2),
			      SERDES_MII_BLK);
	if (id0 == 0 || id0 == 0xffff) {
		dev_err(dev->dev, "SerDes not initialized, check settings\n");
		return -ENODEV;
	}

	dev_info(dev->dev,
		 "SerDes lane %d, model: %d, rev %c%d (OUI: 0x%08x)\n",
		 lane, id0 & SERDES_ID0_MODEL_MASK,
		 (id0 >> SERDES_ID0_REV_LETTER_SHIFT) + 0x41,
		 (id0 >> SERDES_ID0_REV_NUM_SHIFT) & SERDES_ID0_REV_NUM_MASK,
		 (u32)msb << 16 | lsb);

	pcs = &dev->pcs[lane];
	pcs->dev = dev;
	pcs->lane = lane;
	pcs->pcs.ops = &b53_pcs_ops;
	/* without a link interrupt phylink has to poll */
	pcs->pcs.poll = !dev->ops->irq_enable;

	return 0;
}
EXPORT_SYMBOL(b53_serdes_init);

MODULE_AUTHOR("Florian Fainelli <f.fainelli@gmail.com>");
MODULE_DESCRIPTION("B53 Switch SerDes driver");
MODULE_LICENSE("Dual BSD/GPL");
