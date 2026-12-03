/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026 ASPEED Technology Inc.
 *
 * AST2700 specific MIPI I3C HCI definitions
 */

#ifndef VENDOR_ASPEED_H
#define VENDOR_ASPEED_H

#include <linux/bitfield.h>

#include "ext_caps.h"
#include "hci.h"

struct platform_device;

/*
 * The AST2700 vendor extended capability points to an in-house control
 * block and a PHY programming window inside the controller's register
 * space, plus the core clock and reset lines the AST2700 binding
 * specifies. All of it is ASPEED-specific, so struct aspeed_i3c_vendor_data
 * stays private to aspeed.c; everyone else reaches it only through the
 * functions below.
 */
struct aspeed_i3c_vendor_data;

static inline struct aspeed_i3c_vendor_data *to_aspeed_vendor_data(struct i3c_hci *hci)
{
	return hci->vendor_data;
}

int hci_extcap_vendor_ASPEED(struct i3c_hci *hci, void __iomem *base);
int aspeed_i3c_alloc_resources(struct i3c_hci *hci, struct platform_device *pdev);
bool aspeed_i3c_vendor_cap_found(struct i3c_hci *hci);
void aspeed_i3c_set_daa_index(struct i3c_hci *hci, unsigned int dat_idx);
u32 aspeed_i3c_read(struct i3c_hci *hci, u32 reg);
void aspeed_i3c_write(struct i3c_hci *hci, u32 reg, u32 val);
int aspeed_i3c_phy_init(struct i3c_hci *hci);
void aspeed_i3c_ibi_grow_threshold(struct i3c_hci *hci, unsigned int ibi_max_len);
void aspeed_i3c_ibi_restore_threshold(struct i3c_hci *hci);
unsigned int aspeed_i3c_avail_tx_entries(struct i3c_hci *hci);

#define ASPEED_I3C_CTRL				0x00
#define ASPEED_I3C_CTRL_CLOCK_STALL_EN		BIT(14)
#define ASPEED_I3C_CTRL_INIT			BIT(4)
#define ASPEED_I3C_CTRL_INIT_MODE		GENMASK(1, 0)
#define   ASPEED_I3C_INIT_MST_MODE		0

#define ASPEED_I3C_MST_MRL			0x08
#define ASPEED_I3C_IBI_TERMINATE_EN		BIT(16)
#define ASPEED_I3C_IBI_TERMINATE_LEN		GENMASK(15, 0)

#define ASPEED_I3C_DAA_INDEX0			0x10
#define ASPEED_I3C_DAA_INDEX1			0x14
#define ASPEED_I3C_DAA_INDEX2			0x18
#define ASPEED_I3C_DAA_INDEX3			0x1c

#define ASPEED_I3C_QUEUE_PTR0			0xd8
#define   ASPEED_I3C_QUEUE_PTR0_TX_R		GENMASK(24, 20)
#define   ASPEED_I3C_QUEUE_PTR0_TX_W		GENMASK(16, 12)
#define ASPEED_I3C_TX_QUEUE_ENTRIES		32

#define ASPEED_I3C_INTR_STATUS			0xe0
#define ASPEED_I3C_INTR_STATUS_ENABLE		0xe4
#define ASPEED_I3C_INTR_SIGNAL_ENABLE		0xe8
#define ASPEED_I3C_INTR_SUM_STATUS		0xf0
#define   ASPEED_INTR_SUM_INHOUSE		BIT(3)
#define   ASPEED_INTR_SUM_RHS			BIT(2)
#define   ASPEED_INTR_SUM_PIO			BIT(1)
#define   ASPEED_INTR_SUM_CAP			BIT(0)

#define ASPEED_I3C_PHY_SW_FORCE_CTRL		0x04
#define   ASPEED_I3C_PHY_SW_FORCE_SCL_PU_EN	BIT(28)
#define   ASPEED_I3C_PHY_SW_FORCE_SDA_PU_EN	BIT(24)
#define   ASPEED_I3C_PHY_SW_FORCE_SCL_PU_VAL	GENMASK(10, 8)
#define   ASPEED_I3C_PHY_SW_FORCE_SDA_PU_VAL	GENMASK(2, 0)

#define ASPEED_I3C_PHY_I2C_FM_CTRL0		0x08
#define   ASPEED_I3C_PHY_I2C_FM_CTRL0_CAS	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I2C_FM_CTRL0_SU_STO	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I2C_FM_CTRL1		0x0c
#define   ASPEED_I3C_PHY_I2C_FM_CTRL1_SCL_H	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I2C_FM_CTRL1_SCL_L	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I2C_FM_CTRL2		0x10
#define   ASPEED_I3C_PHY_I2C_FM_CTRL2_ACK_H	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I2C_FM_CTRL2_ACK_L	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I2C_FM_CTRL3		0x14
#define   ASPEED_I3C_PHY_I2C_FM_CTRL3_HD_DAT	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I2C_FM_CTRL3_AHD_DAT	GENMASK(10, 0)

#define ASPEED_I3C_PHY_I2C_FMP_CTRL0		0x18
#define   ASPEED_I3C_PHY_I2C_FMP_CTRL0_CAS	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I2C_FMP_CTRL0_SU_STO	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I2C_FMP_CTRL1		0x1c
#define   ASPEED_I3C_PHY_I2C_FMP_CTRL1_SCL_H	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I2C_FMP_CTRL1_SCL_L	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I2C_FMP_CTRL2		0x20
#define   ASPEED_I3C_PHY_I2C_FMP_CTRL2_ACK_H	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I2C_FMP_CTRL2_ACK_L	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I2C_FMP_CTRL3		0x24
#define   ASPEED_I3C_PHY_I2C_FMP_CTRL3_HD_DAT	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I2C_FMP_CTRL3_AHD_DAT	GENMASK(10, 0)

#define ASPEED_I3C_PHY_I3C_OD_CTRL0		0x28
#define   ASPEED_I3C_PHY_I3C_OD_CTRL0_CAS	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I3C_OD_CTRL0_CBP	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I3C_OD_CTRL1		0x2c
#define   ASPEED_I3C_PHY_I3C_OD_CTRL1_SCL_H	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I3C_OD_CTRL1_SCL_L	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I3C_OD_CTRL2		0x30
#define   ASPEED_I3C_PHY_I3C_OD_CTRL2_ACK_H	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I3C_OD_CTRL2_ACK_L	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I3C_OD_CTRL3		0x34
#define   ASPEED_I3C_PHY_I3C_OD_CTRL3_HD_DAT	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I3C_OD_CTRL3_AHD_DAT	GENMASK(10, 0)
#define ASPEED_I3C_PHY_I3C_OD_CTRL4		0xd8
#define   ASPEED_I3C_PHY_I3C_OD_CTRL4_DAP	GENMASK(26, 16)

#define ASPEED_I3C_PHY_I3C_SDR0_CTRL0		0x38
#define ASPEED_I3C_PHY_I3C_SDR1_CTRL0		0x44
#define ASPEED_I3C_PHY_I3C_SDR2_CTRL0		0x50
#define ASPEED_I3C_PHY_I3C_SDR3_CTRL0		0x5c
#define ASPEED_I3C_PHY_I3C_SDR4_CTRL0		0x68
#define   ASPEED_I3C_PHY_I3C_CTRL0_SCL_H	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I3C_CTRL0_SCL_L	GENMASK(10, 0)
#define   ASPEED_I3C_PHY_I3C_CTRL1_TBIT_H	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I3C_CTRL1_TBIT_L	GENMASK(10, 0)
#define   ASPEED_I3C_PHY_I3C_CTRL2_HD_PP	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_I3C_CTRL2_TBIT_HD_PP	GENMASK(10, 0)

#define ASPEED_I3C_PHY_I3C_DDR_CTRL0		0x74
#define ASPEED_I3C_PHY_I3C_DDR_CTRL1		0x78
#define ASPEED_I3C_PHY_I3C_DDR_CTRL2		0x7c

#define ASPEED_I3C_PHY_SR_P_PREPARE_CTRL	0x80
#define   ASPEED_I3C_PHY_SR_P_PREPARE_HD	GENMASK(26, 16)
#define   ASPEED_I3C_PHY_SR_P_PREPARE_SCL_L	GENMASK(10, 0)

#define ASPEED_I3C_PHY_PULLUP_EN		0x98

#define ASPEED_I3C_PHY_CTRL1_OFFSET		0x04
#define ASPEED_I3C_PHY_CTRL2_OFFSET		0x08

#define ASPEED_I3C_PHY_CNT_MAX			GENMASK(10, 0)

#define ASPEED_I3C_PHY_I2C_FM_CAS_NS		1130
#define ASPEED_I3C_PHY_I2C_FM_SU_STO_NS		1370
#define ASPEED_I3C_PHY_I2C_FM_SCL_H_NS		1130
#define ASPEED_I3C_PHY_I2C_FM_SCL_L_NS		1370
#define ASPEED_I3C_PHY_I2C_FM_HD_DAT_NS		10
#define ASPEED_I3C_PHY_I2C_FM_AHD_DAT_NS	10

#define ASPEED_I3C_PHY_I2C_FMP_CAS_NS		380
#define ASPEED_I3C_PHY_I2C_FMP_SU_STO_NS	620
#define ASPEED_I3C_PHY_I2C_FMP_SCL_H_NS		380
#define ASPEED_I3C_PHY_I2C_FMP_SCL_L_NS		620
#define ASPEED_I3C_PHY_I2C_FMP_HD_DAT_NS	10
#define ASPEED_I3C_PHY_I2C_FMP_AHD_DAT_NS	10

#define ASPEED_I3C_PHY_OD_SCL_H_NS		380
#define ASPEED_I3C_PHY_OD_SCL_L_NS		620
#define ASPEED_I3C_PHY_HD_DAT_NS		10
#define ASPEED_I3C_PHY_AHD_DAT_NS		10
#define ASPEED_I3C_PHY_OD_DAP_NS		12

#define ASPEED_I3C_PHY_SR_P_HD_NS		16
#define ASPEED_I3C_PHY_SR_P_SCL_L_NS		40

/*
 * MIPI I3C minimum timing for the open-drain start/stop, in tenths of a
 * nanosecond to keep the fractional spec values (tCAS >= 38.4 ns,
 * tCBP >= 19.2 ns) in integer arithmetic.
 */
#define ASPEED_I3C_PHY_OD_MIN_CAS_NS_X10	384
#define ASPEED_I3C_PHY_OD_MIN_CBP_NS_X10	192

#endif
