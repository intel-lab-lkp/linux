/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Control region layout shared by the PCI endpoint NTB function drivers
 * (pci-epf-ntb, pci-epf-vntb) and the host side ntb_hw_epf driver.
 */

#ifndef __LINUX_PCI_EPF_NTB_H
#define __LINUX_PCI_EPF_NTB_H

#include <linux/bits.h>
#include <linux/dma/edma.h>
#include <linux/stddef.h>
#include <linux/types.h>

#define EPF_NTB_COMMAND_CONFIGURE_DOORBELL	1
#define EPF_NTB_COMMAND_TEARDOWN_DOORBELL	2
#define EPF_NTB_COMMAND_CONFIGURE_MW		3
#define EPF_NTB_COMMAND_TEARDOWN_MW		4
#define EPF_NTB_COMMAND_LINK_UP			5
#define EPF_NTB_COMMAND_LINK_DOWN		6
#define EPF_NTB_COMMAND_SETUP_DMA_BAR		7

/* EPF_NTB_COMMAND_CONFIGURE_DOORBELL argument */
#define EPF_NTB_DB_COUNT_MASK			GENMASK(15, 0)
#define EPF_NTB_MSIX_ENABLE			BIT(16)

/* LINK_UP argument: the host honors the MW/DMA BAR boundary. */
#define EPF_NTB_LINK_UP_DMA_MW_SUPPORTED		BIT(0)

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

/*
 * DMA wire extension produced by pci-epf-vntb and consumed by
 * ntb_hw_epf. It immediately follows struct epf_ntb_ctrl.
 */
#define EPF_NTB_DMA_CTRL_OFFSET		sizeof(struct epf_ntb_ctrl)

#define EPF_NTB_DMA_MAGIC		0x414d444e /* "NDMA": NTB DMA */
#define EPF_NTB_DMA_REVISION		1
#define EPF_NTB_DMA_TYPE_DW_EDMA	1

struct epf_ntb_dma_region_ctrl {
	u32 bar;
	u32 offset;
	u32 size;
} __packed;

struct epf_ntb_dma_chan_ctrl {
	struct epf_ntb_dma_region_ctrl desc;
	u32 desc_addr_lo;
	u32 desc_addr_hi;
} __packed;

struct epf_ntb_dma_ctrl {
	u32 magic;
	u16 revision;
	u16 length;
	u32 type;
	/* BAR range occupied by resources without a fixed BAR assignment. */
	struct epf_ntb_dma_region_ctrl submap;
	struct epf_ntb_dma_region_ctrl reg;
	struct epf_ntb_dma_chan_ctrl chan[EDMA_MAX_RD_CH];
} __packed;

/* Common header needed even when endpoint DMA is unavailable. */
#define EPF_NTB_DMA_CTRL_COMMON_SIZE	offsetof(struct epf_ntb_dma_ctrl, reg)

#endif /* __LINUX_PCI_EPF_NTB_H */
