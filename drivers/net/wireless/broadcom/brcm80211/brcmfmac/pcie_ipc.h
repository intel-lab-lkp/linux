/* SPDX-License-Identifier: ISC */
/*
 * Copyright (C) 2022 Broadcom
 *
 * PCIe-IPC, the shared memory interface of the BCM43684 firmware. The layouts
 * and values follow bcmpcie.h, pcie_core.h and dhd_pcie.h of Broadcom's DHD
 * driver.
 */
#ifndef BRCMFMAC_PCIE_IPC_H
#define BRCMFMAC_PCIE_IPC_H

#include <linux/bits.h>
#include <linux/types.h>

#include "msgbuf.h"

/* bits 7:0 of the flags, the revision of the interface */
#define BRCMF_PCIE_IPC_REV_BCA			0x80
#define BRCMF_PCIE_IPC_REV_85			0x85

/* flags of the firmware */
#define BRCMF_PCIE_IPC_FLAG_DMA_INDEX		BIT(16)
#define BRCMF_PCIE_IPC_FLAG_2B_INDEX		BIT(20)
#define BRCMF_PCIE_IPC_FLAG_DHDHDR		BIT(21)
#define BRCMF_PCIE_IPC_FLAG_HOSTRDY		BIT(28)

#define BRCMF_PCIE_IPC_FLAGS \
	(BRCMF_PCIE_IPC_FLAG_DMA_INDEX | BRCMF_PCIE_IPC_FLAG_2B_INDEX | \
	 BRCMF_PCIE_IPC_FLAG_DHDHDR | BRCMF_PCIE_IPC_FLAG_HOSTRDY)

/* capabilities, offered in dcap1 and accepted in hcap1 */
#define BRCMF_PCIE_IPC_CAP_HW_COHERENCY		BIT(9)	/* host, always set */
#define BRCMF_PCIE_IPC_CAP_ACWI			BIT(17)
#define BRCMF_PCIE_IPC_CAP_IDMA			BIT(18)
#define BRCMF_PCIE_IPC_CAP_HOST_MEM_EXTN	BIT(19)
#define BRCMF_PCIE_IPC_CAP_FLOWRING_TID		BIT(23)
#define BRCMF_PCIE_IPC_CAP_HWA_RXPOST		BIT(24)
#define BRCMF_PCIE_IPC_CAP_HWA_TXCPL		BIT(25)
#define BRCMF_PCIE_IPC_CAP_HWA_RXCPL		BIT(26)
#define BRCMF_PCIE_IPC_CAP_HWA_TXPOST		BIT(27)

#define BRCMF_PCIE_IPC_CAPS \
	(BRCMF_PCIE_IPC_CAP_ACWI | BRCMF_PCIE_IPC_CAP_IDMA | \
	 BRCMF_PCIE_IPC_CAP_HOST_MEM_EXTN | BRCMF_PCIE_IPC_CAP_FLOWRING_TID | \
	 BRCMF_PCIE_IPC_CAP_HWA_RXPOST | BRCMF_PCIE_IPC_CAP_HWA_TXCPL | \
	 BRCMF_PCIE_IPC_CAP_HWA_RXCPL | BRCMF_PCIE_IPC_CAP_HWA_TXPOST)

/*
 * struct brcmf_pcie_ipc - what the firmware and the host tell each other.
 *
 * Addresses are device addresses, unless named haddr. The host fills in
 * @host_mem_len, @host_mem_haddr, @hcap1, @hcap2 and @host_physaddrhi, the
 * firmware the rest.
 *
 * @flags: revision and flags of the firmware.
 * @console_daddr: firmware console.
 * @max_rx_pkts: number of receive buffers the firmware can use.
 * @dma_rxoffset: offset of the data in received buffers.
 * @h2d_mb_daddr: mailbox data to the firmware.
 * @d2h_mb_daddr: mailbox data from the firmware.
 * @rings_daddr: struct brcmf_pcie_ipc_rings.
 * @host_mem_len: total size of the memory given to the firmware.
 * @host_mem_haddr: table with one host address for each memory user.
 * @host_mem_users: number of memory users in @host_mem_daddr.
 * @host_mem_size: size of @host_mem_daddr.
 * @host_mem_daddr: struct brcmf_pcie_ipc_hme, the memory the firmware needs.
 * @dcap1: capabilities of the firmware.
 * @hcap1: revision and capabilities of the host.
 * @host_physaddrhi: upper half of all host addresses in compact work items.
 */
struct brcmf_pcie_ipc {
	__le32			flags;
	__le32			trap_daddr;
	__le32			assert_exp_daddr;
	__le32			assert_file_daddr;
	__le32			assert_line;
	__le32			console_daddr;
	__le32			msgtrace_daddr;
	__le32			fwid;
	__le16			max_tx_pkts;
	__le16			max_rx_pkts;
	__le32			dma_rxoffset;
	__le32			h2d_mb_daddr;
	__le32			d2h_mb_daddr;
	__le32			rings_daddr;
	__le32			host_mem_len;
	struct msgbuf_buf_addr	host_mem_haddr;
	__le16			host_mem_users;
	__le16			host_mem_size;
	__le32			host_mem_daddr;
	__le32			rsvd0;
	__le32			buzzz_daddr;
	__le32			dcap1;
	__le32			dcap2;
	__le32			hcap1;
	__le32			hcap2;
	__le32			host_physaddrhi;
	__le32			rsvd1[7];
};

/*
 * struct brcmf_pcie_ipc_rings - the message rings.
 *
 * Starts like struct brcmf_pcie_dhi_ringinfo, up to the ring counts.
 *
 * @max_h2d_rings: rings to the firmware, common ones and flowrings.
 * @max_d2h_rings: rings from the firmware.
 * @max_flowrings: flowrings alone.
 * @rxpost_data_buf_len: size of every receive buffer, set by the host.
 */
struct brcmf_pcie_ipc_rings {
	__le32			ring_mem_daddr;
	__le32			h2d_w_idx_daddr;
	__le32			h2d_r_idx_daddr;
	__le32			d2h_w_idx_daddr;
	__le32			d2h_r_idx_daddr;
	struct msgbuf_buf_addr	h2d_w_idx_haddr;
	struct msgbuf_buf_addr	h2d_r_idx_haddr;
	struct msgbuf_buf_addr	d2h_w_idx_haddr;
	struct msgbuf_buf_addr	d2h_r_idx_haddr;
	__le16			max_h2d_rings;
	__le16			max_d2h_rings;
	__le16			max_flowrings;
	__le16			max_interfaces;
	u8			txpost_format;
	u8			rxpost_format;
	u8			txcpl_format;
	u8			rxcpl_format;
	__le16			rxpost_data_buf_len;
	__le16			rxcpl_dataoffset;
	struct msgbuf_buf_addr	ifrm_w_idx_haddr;
	__le32			rsvd[13];
};

/* format of the items in a data ring, as the firmware reports it */
#define BRCMF_PCIE_IPC_FORMAT_COMPACT		1

/* Host memory extension: memory of the host the firmware uses as its own */
#define BRCMF_PCIE_IPC_HME_PAGE_SIZE		4096
#define BRCMF_PCIE_IPC_HME_USERS_MAX		16

/* the part of a split firmware image that runs from host memory */
#define BRCMF_PCIE_IPC_HME_FLAG_HYBRIDFW	BIT(0)

struct brcmf_pcie_ipc_hme_user {
	u8			user_id;
	u8			align_bits;
	u8			bound_bits;
	u8			rsvd;
	__le16			flags;
	__le16			pages;
	char			name[8];
};

struct brcmf_pcie_ipc_hme {
	u8			version;
	u8			users;
	__le16			size;
	__le32			bytes;
	struct msgbuf_buf_addr	haddr;
	struct brcmf_pcie_ipc_hme_user user[];
};

/*
 * Doorbells of DMA channel 2. Mailbox 0 makes the implicit DMA engine fetch a
 * group of ring indices from host memory, mailbox 1 passes an index to the
 * hardware accelerator (HWA), which serves the receive and completion rings.
 */
#define BRCMF_PCIE_IPC_DB_GROUP			GENMASK(3, 0)
#define BRCMF_PCIE_IPC_DB_TYPE			GENMASK(7, 4)
#define BRCMF_PCIE_IPC_DB_TYPE_IDMA		1
#define BRCMF_PCIE_IPC_DB_TYPE_HWA_RXPOST	5
#define BRCMF_PCIE_IPC_DB_TYPE_HWA_TXCPL	6
#define BRCMF_PCIE_IPC_DB_TYPE_HWA_RXCPL	7
#define BRCMF_PCIE_IPC_DB_INDEX_NUM		GENMASK(15, 8)
#define BRCMF_PCIE_IPC_DB_INDEX_VAL		GENMASK(31, 16)

/*
 * Group 0 has the read indices of the D2H rings, the others the write indices
 * of the H2D rings: 32 in each of them, and all that are left in the last one.
 */
#define BRCMF_PCIE_IPC_IDMA_GROUP_D2H		0
#define BRCMF_PCIE_IPC_IDMA_GROUP_H2D		1
#define BRCMF_PCIE_IPC_IDMA_GROUP_MAX		15
#define BRCMF_PCIE_IPC_IDMA_GROUP_SIZE		32

#endif /* BRCMFMAC_PCIE_IPC_H */
