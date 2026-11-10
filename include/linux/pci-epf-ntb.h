/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Control region layout shared by the PCI endpoint NTB function drivers
 * (pci-epf-ntb, pci-epf-vntb) and the host side ntb_hw_epf driver.
 */

#ifndef __LINUX_PCI_EPF_NTB_H
#define __LINUX_PCI_EPF_NTB_H

#include <linux/bits.h>
#include <linux/types.h>

#define EPF_NTB_COMMAND_CONFIGURE_DOORBELL	1
#define EPF_NTB_COMMAND_TEARDOWN_DOORBELL	2
#define EPF_NTB_COMMAND_CONFIGURE_MW		3
#define EPF_NTB_COMMAND_TEARDOWN_MW		4
#define EPF_NTB_COMMAND_LINK_UP			5
#define EPF_NTB_COMMAND_LINK_DOWN		6

/* EPF_NTB_COMMAND_CONFIGURE_DOORBELL argument */
#define EPF_NTB_DB_COUNT_MASK			GENMASK(15, 0)
#define EPF_NTB_MSIX_ENABLE			BIT(16)

#define EPF_NTB_COMMAND_STATUS_OK		1
#define EPF_NTB_COMMAND_STATUS_ERROR		2

#define EPF_NTB_LINK_STATUS_UP			BIT(0)

#define EPF_NTB_MAX_DB_COUNT			32

struct epf_ntb_ctrl {
	u32 command;
	u32 argument;
	u16 command_status;
	u16 link_status;
	u32 topology;
	u64 addr;
	u64 size;
	u32 num_mws;
	u32 mw1_offset;
	u32 spad_offset;
	u32 spad_count;
	u32 db_entry_size;
	u32 db_data[EPF_NTB_MAX_DB_COUNT];
	u32 db_offset[EPF_NTB_MAX_DB_COUNT];
} __packed;

#endif /* __LINUX_PCI_EPF_NTB_H */
