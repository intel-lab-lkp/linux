/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Xilinx XilSEM (Soft Error Mitigation) EDAC definitions
 * Copyright (C) 2023 - 2026, Advanced Micro Devices, Inc.
 *
 * Constants and data structures for the XilSEM EDAC driver (xilsem_edac.c):
 * the "xlnx,xilsem" compatible, xsem_edac_probe(), xsem_edac_remove() and
 * the xsem_* sysfs attributes.
 *
 */
#ifndef _XILSEM_EDAC_H
#define _XILSEM_EDAC_H

#include <linux/bitfield.h>
#include <linux/firmware/xlnx-zynqmp-sem.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#define XILSEM_EDAC_MSG_SIZE	256
#define XILSEM_EDAC_STRNG	"xilsem"

/* XilSem CE Error log count */
#define XILSEM_MAX_CE_LOG_CNT	7

/* Maximum CFRAME row number */
#define MAX_CFRAME_ROW_ID	4

/* XilSem_CRAM scan error info registers */
#define CRAM_STS_INFO_OFFSET	0x34
#define CRAM_CE_ADDRL0_OFFSET	0x38
#define CRAM_CE_ADDRH0_OFFSET	0x3C
#define CRAM_CE_COUNT_OFFSET	0x70

/* XilSem_NPI_Scan uncorrectable error info registers */
#define NPI_SCAN_COUNT			0x24
#define NPI_SCAN_HB_COUNT		0x28
#define NPI_ERR0_INFO_OFFSET	0x2C
#define NPI_ERR1_INFO_OFFSET	0x30

/* XilSem bit masks for extracting error details */
#define CRAM_ERR_ROW_MASK	GENMASK(26, 23)
#define CRAM_ERR_BIT_MASK	GENMASK(22, 16)
#define CRAM_ERR_QWRD_MASK	GENMASK(27, 23)
#define CRAM_ERR_FRAME_MASK	GENMASK(22, 0)

/* XilSem Module IDs */
#define CRAM_MOD_ID			0x1
#define NPI_MOD_ID			0x2

/**
 * struct xsem_ecc_error_info - ECC error log information
 * @status:	CRAM/NPI scan error status
 * @data0:	Checksum of the error descriptor (NPI UE only)
 * @data1:	Index of the error descriptor (NPI UE only)
 * @frame_addr:	Frame location at which error occurred
 * @row_id:	Row number
 * @bit_loc:	Bit position in the Qword
 * @qword:	Qword location in the frame
 */
struct xsem_ecc_error_info {
	u32 status;
	u32 data0;
	u32 data1;
	u32 frame_addr;
	u8 row_id;
	u8 bit_loc;
	u8 qword;
};

/**
 * struct xsem_error_status - ECC status information to report
 * @ce_located:	Number of correctable errors with a location in @ceinfo
 * @ce_unlocated:	Correctable errors whose location was overwritten in the PLM log
 *		before it was read
 * @cram_ue:	True if a CRAM UE was seen in this callback
 * @npi_ue:	True if an NPI UE was seen in this callback
 * @ceinfo:	Correctable error log information, oldest first
 * @cram_ueinfo: CRAM uncorrectable error log information
 * @npi_ueinfo:	NPI uncorrectable error log information
 */
struct xsem_error_status {
	u32 ce_located;
	u32 ce_unlocated;
	bool cram_ue;
	bool npi_ue;
	struct xsem_ecc_error_info ceinfo[XILSEM_MAX_CE_LOG_CNT];
	struct xsem_ecc_error_info cram_ueinfo;
	struct xsem_ecc_error_info npi_ueinfo;
};

/**
 * struct xsem_edac_priv - Xilsem private instance data
 * @baseaddr:	Base address of the XilSem PLM RTCA module
 * @cram_errinj_status:	Buffer for CRAM error injection
 * @scan_ctrl_status:	Buffer for scan ctrl commands
 * @cram_frame_ecc:	Buffer for CRAM frame ECC
 * @xilsem_status:	Buffer for CRAM & NPI status
 * @xilsem_cfg:	Buffer for CRAM & NPI configuration
 * @sw_event_node_id:	Error event node Id
 * @cram_ce_mask: Event bit mask for CRAM correctable error
 * @cram_ue_mask: Event bit mask for CRAM uncorrectable error
 * @npi_ue_mask: Event bit mask for NPI uncorrectable error
 * @ce_total_reported:	Total CRAM correctable error count at the last report, protected
 *		by cnt_lock
 * @lock:	Serializes sysfs show/store access to the buffers above,
 *		which are shared between all xsem_* sysfs callbacks.
 * @cnt_lock:	irq-safe lock protecting the CRAM/NPI status MMIO registers,
 *		which are read from both xsem_err_callback() (hardirq) and
 *		xsem_read_status_store() (process context), where priv->lock, a
 *		mutex, cannot be used. Also held across xsem_handle_error() to
 *		serialize the calls into the EDAC core.
 */
struct xsem_edac_priv {
	void __iomem *baseaddr;
	struct xsem_cram_errinj_response cram_errinj_status;
	struct xsem_cntrl_ops_response scan_ctrl_status;
	struct xsem_cram_readecc_response cram_frame_ecc;
	u32 xilsem_status[3];
	struct xsem_read_cfg_response xilsem_cfg;
	u32 sw_event_node_id;
	u32 cram_ce_mask;
	u32 cram_ue_mask;
	u32 npi_ue_mask;
	u32 ce_total_reported;
	struct mutex lock;	/* protects the status fields above, read from sysfs show() */
	raw_spinlock_t cnt_lock;	/* protects CRAM/NPI status regs */
};

#endif /* _XILSEM_EDAC_H */
