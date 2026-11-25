// SPDX-License-Identifier: GPL-2.0
/*
 * NXP S32G SerDes XPCS support for pcs-xpcs
 *
 * Copyright 2026 NXP
 */
#include <linux/math.h>
#include <linux/mii.h>
#include <linux/pcs/pcs-xpcs.h>
#include <linux/phylink.h>
#include "pcs-xpcs.h"

/*
 * DW_VR_MII_LINK_TIMER_CTRL holds bits [23:8] of a 24 bit count of 8 ns
 * cycles; the low byte is fixed at 0x7d.
 */
#define S32G_LINK_TIMER_CYCLE_NS	8
#define S32G_LINK_TIMER_LOW		0x7d

int nxp_s32g_sgmii_pma_config(struct dw_xpcs *xpcs)
{
	int cycles = phylink_get_link_timer_ns(PHY_INTERFACE_MODE_SGMII) /
		     S32G_LINK_TIMER_CYCLE_NS;
	int ret;

	ret = xpcs_write(xpcs, MDIO_MMD_VEND2, DW_VR_MII_LINK_TIMER_CTRL,
			 DIV_ROUND_CLOSEST(cycles - S32G_LINK_TIMER_LOW, 256));
	if (ret < 0)
		return ret;

	/* The timer value is used only once the override is set after it */
	ret = xpcs_modify(xpcs, MDIO_MMD_VEND2, DW_VR_MII_DIG_CTRL1,
			  DW_VR_MII_DIG_CTRL1_CL37_TMR_OVR_RIDE,
			  DW_VR_MII_DIG_CTRL1_CL37_TMR_OVR_RIDE);
	if (ret < 0)
		return ret;

	ret = xpcs_read(xpcs, MDIO_MMD_VEND2, MII_BMCR);
	if (ret < 0)
		return ret;

	if (!(ret & BMCR_ANENABLE))
		return 0;

	/* pcs-xpcs restarted AN before this hook, with the old timer */
	return xpcs_modify(xpcs, MDIO_MMD_VEND2, MII_BMCR, BMCR_ANRESTART,
			   BMCR_ANRESTART);
}
