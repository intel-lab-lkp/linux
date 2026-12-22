// SPDX-License-Identifier: GPL-2.0-only
/*
 * UFS Host driver for Synopsys Designware Core
 *
 * Copyright (C) 2015-2016 Synopsys, Inc. (www.synopsys.com)
 *
 * Authors: Joao Pinto <jpinto@synopsys.com>
 */

#include <linux/iopoll.h>
#include <linux/module.h>

#include <ufs/ufshcd.h>
#include <ufs/unipro.h>

#include "ufshcd-dwc.h"
#include "ufshci-dwc.h"

#define DWC_PHY_RX_ACK_POLL_US		10
#define DWC_PHY_RX_ACK_TIMEOUT_US	USEC_PER_SEC

int ufshcd_dwc_dme_set_attrs(struct ufs_hba *hba,
				const struct ufshcd_dme_attr_val *v, int n)
{
	int ret = 0;
	int attr_node = 0;

	for (attr_node = 0; attr_node < n; attr_node++) {
		ret = ufshcd_dme_set_attr(hba, v[attr_node].attr_sel,
			ATTR_SET_NOR, v[attr_node].mib_val, v[attr_node].peer);

		if (ret)
			return ret;
	}

	return 0;
}
EXPORT_SYMBOL(ufshcd_dwc_dme_set_attrs);

/**
 * ufshcd_dwc_program_clk_div() - program clock divider.
 * @hba: Private Structure pointer
 * @divider_val: clock divider value to be programmed
 *
 */
void ufshcd_dwc_program_clk_div(struct ufs_hba *hba, u32 divider_val)
{
	ufshcd_writel(hba, divider_val, DWC_UFS_REG_HCLKDIV);
}
EXPORT_SYMBOL(ufshcd_dwc_program_clk_div);

/**
 * ufshcd_dwc_link_is_up() - check if link is up.
 * @hba: private structure pointer
 *
 * Return: 0 on success, a negative errno value on failure.
 */
int ufshcd_dwc_link_is_up(struct ufs_hba *hba)
{
	u32 dme_result = 0;
	int ret;

	ret = ufshcd_dme_get(hba, UIC_ARG_MIB(VS_POWERSTATE), &dme_result);
	if (ret)
		return ret > 0 ? -EIO : ret;

	if (dme_result == UFSHCD_LINK_IS_UP) {
		ufshcd_set_link_active(hba);
		return 0;
	}

	return -ENOLINK;
}
EXPORT_SYMBOL(ufshcd_dwc_link_is_up);

/**
 * ufshcd_dwc_connection_setup() - configure unipro attributes.
 * @hba: pointer to drivers private data
 *
 * This function configures both the local side (host) and the peer side
 * (device) unipro attributes to establish the connection to application/
 * cport.
 * This function is not required if the hardware is properly configured to
 * have this connection setup on reset. But invoking this function does no
 * harm and should be fine even working with any ufs device.
 *
 * Return: 0 on success non-zero value on failure.
 */
static int ufshcd_dwc_connection_setup(struct ufs_hba *hba)
{
	static const struct ufshcd_dme_attr_val setup_attrs[] = {
		{ UIC_ARG_MIB(T_CONNECTIONSTATE), 0, DME_LOCAL },
		{ UIC_ARG_MIB(N_DEVICEID), 0, DME_LOCAL },
		{ UIC_ARG_MIB(N_DEVICEID_VALID), 0, DME_LOCAL },
		{ UIC_ARG_MIB(T_PEERDEVICEID), 1, DME_LOCAL },
		{ UIC_ARG_MIB(T_PEERCPORTID), 0, DME_LOCAL },
		{ UIC_ARG_MIB(T_TRAFFICCLASS), 0, DME_LOCAL },
		{ UIC_ARG_MIB(T_CPORTFLAGS), 0x6, DME_LOCAL },
		{ UIC_ARG_MIB(T_CPORTMODE), 1, DME_LOCAL },
		{ UIC_ARG_MIB(T_CONNECTIONSTATE), 1, DME_LOCAL },
		{ UIC_ARG_MIB(T_CONNECTIONSTATE), 0, DME_PEER },
		{ UIC_ARG_MIB(N_DEVICEID), 1, DME_PEER },
		{ UIC_ARG_MIB(N_DEVICEID_VALID), 1, DME_PEER },
		{ UIC_ARG_MIB(T_PEERDEVICEID), 1, DME_PEER },
		{ UIC_ARG_MIB(T_PEERCPORTID), 0, DME_PEER },
		{ UIC_ARG_MIB(T_TRAFFICCLASS), 0, DME_PEER },
		{ UIC_ARG_MIB(T_CPORTFLAGS), 0x6, DME_PEER },
		{ UIC_ARG_MIB(T_CPORTMODE), 1, DME_PEER },
		{ UIC_ARG_MIB(T_CONNECTIONSTATE), 1, DME_PEER }
	};

	return ufshcd_dwc_dme_set_attrs(hba, setup_attrs, ARRAY_SIZE(setup_attrs));
}

/**
 * ufshcd_dwc_link_startup_notify() - program clock divider.
 * @hba: private structure pointer
 * @status: Callback notify status
 *
 * Return: 0 on success, non-zero value on failure.
 */
int ufshcd_dwc_link_startup_notify(struct ufs_hba *hba,
					enum ufs_notify_change_status status)
{
	int err = 0;

	if (status == PRE_CHANGE) {
		ufshcd_dwc_program_clk_div(hba, DWC_UFS_REG_HCLKDIV_DIV_125);

		err = ufshcd_vops_phy_initialization(hba);
		if (err) {
			dev_err(hba->dev, "Phy setup failed (%d)\n", err);
			goto out;
		}
	} else { /* POST_CHANGE */
		err = ufshcd_dwc_link_is_up(hba);
		if (err) {
			dev_err(hba->dev, "Link is not up\n");
			goto out;
		}

		err = ufshcd_dwc_connection_setup(hba);
		if (err)
			dev_err(hba->dev, "Connection setup failed (%d)\n",
									err);
	}

out:
	return err;
}
EXPORT_SYMBOL(ufshcd_dwc_link_startup_notify);

/**
 * ufshcd_dwc_phy_reg_write() - Write a DWC M-PHY CREG register
 * @hba: private structure pointer
 * @addr: M-PHY CREG register address
 * @val: value to write
 *
 * Write a 16-bit M-PHY CREG register through the Synopsys DesignWare
 * UniPro indirect register access interface.
 *
 * Return: 0 on success, a negative errno value on failure.
 */
int ufshcd_dwc_phy_reg_write(struct ufs_hba *hba, u32 addr, u32 val)
{
	const struct ufshcd_dme_attr_val phy_write_attrs[] = {
		{ UIC_ARG_MIB(CBCREGADDRLSB), (u8)addr,        DME_LOCAL },
		{ UIC_ARG_MIB(CBCREGADDRMSB), (u8)(addr >> 8), DME_LOCAL },
		{ UIC_ARG_MIB(CBCREGWRLSB),   (u8)val,         DME_LOCAL },
		{ UIC_ARG_MIB(CBCREGWRMSB),   (u8)(val >> 8),  DME_LOCAL },
		{ UIC_ARG_MIB(CBCREGRDWRSEL), 1,               DME_LOCAL },
		{ UIC_ARG_MIB(VS_MPHYCFGUPDT), 1,              DME_LOCAL }
	};
	int ret;

	ret = ufshcd_dwc_dme_set_attrs(hba, phy_write_attrs,
				       ARRAY_SIZE(phy_write_attrs));

	/* A positive value is a UIC result code, not an errno. */
	return ret > 0 ? -EIO : ret;
}
EXPORT_SYMBOL(ufshcd_dwc_phy_reg_write);

/**
 * ufshcd_dwc_phy_reg_read() - Read a DWC M-PHY CREG register
 * @hba: private structure pointer
 * @addr: M-PHY CREG register address
 * @val: pointer where the read value is stored
 *
 * Read a 16-bit M-PHY CREG register through the Synopsys DesignWare
 * UniPro indirect register access interface.
 *
 * Return: 0 on success, a negative errno value on failure.
 */
int ufshcd_dwc_phy_reg_read(struct ufs_hba *hba, u32 addr, u32 *val)
{
	const struct ufshcd_dme_attr_val phy_read_attrs[] = {
		{ UIC_ARG_MIB(CBCREGADDRLSB), (u8)addr,        DME_LOCAL },
		{ UIC_ARG_MIB(CBCREGADDRMSB), (u8)(addr >> 8), DME_LOCAL },
		{ UIC_ARG_MIB(CBCREGRDWRSEL), 0,               DME_LOCAL },
		{ UIC_ARG_MIB(VS_MPHYCFGUPDT), 1,              DME_LOCAL }
	};
	u32 mib_val;
	int ret;

	ret = ufshcd_dwc_dme_set_attrs(hba, phy_read_attrs,
				       ARRAY_SIZE(phy_read_attrs));
	if (ret)
		goto out;

	ret = ufshcd_dme_get(hba, UIC_ARG_MIB(CBCREGRDLSB), &mib_val);
	if (ret)
		goto out;

	*val = mib_val;
	ret = ufshcd_dme_get(hba, UIC_ARG_MIB(CBCREGRDMSB), &mib_val);
	if (ret)
		goto out;

	*val |= (mib_val << 8);

out:
	/* A positive value is a UIC result code, not an errno. */
	return ret > 0 ? -EIO : ret;
}
EXPORT_SYMBOL(ufshcd_dwc_phy_reg_read);

/**
 * ufshcd_dwc_phy_rx_ack() - Read the rx_ack level of an M-PHY RX lane
 * @hba: private structure pointer
 * @lane: RX lane index
 *
 * Return: the rx_ack level (0 or 1) on success, a negative errno on failure.
 */
static int ufshcd_dwc_phy_rx_ack(struct ufs_hba *hba, u32 lane)
{
	u32 reg;
	int ret;

	ret = ufshcd_dwc_phy_reg_read(hba, RX_PCS_OUT(lane), &reg);
	if (ret)
		return ret;

	return reg & MPHY_RX_ACK_MASK;
}

/**
 * ufshcd_dwc_phy_rx_req() - Drive rx_req on the active lanes and wait for rx_ack
 * @hba: private structure pointer
 * @lanes: number of M-PHY lanes to handle
 * @rx_req: rx_req level to drive, 1 to assert and 0 to deassert
 *
 * Return: 0 on success, a negative errno value on failure.
 */
static int ufshcd_dwc_phy_rx_req(struct ufs_hba *hba, u32 lanes, u32 rx_req)
{
	u32 reg, lane;
	int ret, ack;

	for (lane = 0; lane < lanes; lane++) {
		ret = ufshcd_dwc_phy_reg_read(hba, RX_OVRD_IN_1(lane), &reg);
		if (ret)
			return ret;

		reg |= MPHY_RX_OVRD_EN;
		if (rx_req)
			reg |= MPHY_RX_OVRD_VAL;
		else
			reg &= ~MPHY_RX_OVRD_VAL;

		ret = ufshcd_dwc_phy_reg_write(hba, RX_OVRD_IN_1(lane), reg);
		if (ret)
			return ret;

		ret = read_poll_timeout(ufshcd_dwc_phy_rx_ack, ack,
					ack < 0 || ack == rx_req,
					DWC_PHY_RX_ACK_POLL_US,
					DWC_PHY_RX_ACK_TIMEOUT_US, false,
					hba, lane);
		if (ack < 0)
			return ack;

		if (ret) {
			dev_err(hba->dev, "lane %u: rx_ack did not reach %u\n",
				lane, rx_req);
			return ret;
		}
	}

	return 0;
}

/**
 * ufshcd_dwc_phy_rx_ratesel() - Run the M-PHY RX rate-select handshake
 * @hba: private structure pointer
 * @lanes: number of M-PHY lanes to handle
 *
 * Assert rx_req and wait for rx_ack, deassert rx_req and wait for rx_ack
 * to drop, then release the rx_req override on every lane.
 *
 * Return: 0 on success, a negative errno value on failure.
 */
int ufshcd_dwc_phy_rx_ratesel(struct ufs_hba *hba, u32 lanes)
{
	u32 lane, reg;
	int ret;

	ret = ufshcd_dwc_phy_rx_req(hba, lanes, 1);
	if (ret)
		return ret;

	ret = ufshcd_dwc_phy_rx_req(hba, lanes, 0);
	if (ret)
		return ret;

	/* Remove rx_req override */
	for (lane = 0; lane < lanes; lane++) {
		ret = ufshcd_dwc_phy_reg_read(hba, RX_OVRD_IN_1(lane), &reg);
		if (ret)
			return ret;

		reg &= ~MPHY_RX_OVRD_EN;
		ret = ufshcd_dwc_phy_reg_write(hba, RX_OVRD_IN_1(lane), reg);
		if (ret)
			return ret;
	}

	return 0;
}
EXPORT_SYMBOL(ufshcd_dwc_phy_rx_ratesel);

MODULE_AUTHOR("Joao Pinto <Joao.Pinto@synopsys.com>");
MODULE_DESCRIPTION("UFS Host driver for Synopsys Designware Core");
MODULE_LICENSE("Dual BSD/GPL");
