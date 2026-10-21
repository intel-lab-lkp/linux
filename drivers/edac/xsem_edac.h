/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Xilinx Versal XilSEM (Soft Error Mitigation) EDAC definitions
 * Copyright (C) 2022 - 2026, Advanced Micro Devices, Inc.
 *
 * Constants and data structures for the "xlnx,versal-xilsem" compatible
 * string in versal_edac.c (xsem_edac_probe(), xsem_edac_remove(), and the
 * xsem_* sysfs attributes).
 *
 */
#ifndef _XSEM_EDAC_V2_H
#define _XSEM_EDAC_V2_H

#include <linux/bitfield.h>
#include <linux/firmware/xlnx-zynqmp-sem.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#define VERSAL_XILSEM_EDAC_MSG_SIZE	256
#define VERSAL_XILSEM_EDAC_STRNG	"versal_xilsem"

/* XilSem CE Error log count */
#define XILSEM_MAX_CE_LOG_CNT	7

/** Maximum CRAM error register count */
#define MAX_CRAMERR_REG_CNT		14
/** Maximum NPI slave skip count */
#define MAX_NPI_SLV_SKIP_CNT	8
/** Maximum NPI Error info count */
#define MAX_NPI_ERR_INFO_CNT	2

/* Maximum SLR count */
#define MAX_SLR_ID	3

/* Maximum CFRAME row number */
#define MAX_CFRAME_ROW_ID	4

/** Maximum number of cframe types  */
#define CFRAME_MAX_TYPE	7

/** Mask for getting Type_0, Type_4 frames */
#define CFRAME_TYPE_0_4_MASK	GENMASK(19, 0)

/** Low mask, High mask for getting Type_1, Type_5 frames */
#define CFRAME_TYPE_1_5_MASK_L	GENMASK(31, 20)
#define CFRAME_TYPE_1_5_MASK_H	GENMASK(7, 0)

/** Shift for getting Type_1, Type_5 frames */
#define CFRAME_TYPE_1_5_SHIFT_R		20
#define CFRAME_TYPE_1_5_SHIFT_L		12

/** Mask for getting Type_2, Type_6 frames */
#define CFRAME_TYPE_2_6_MASK	GENMASK(27, 8)

/** Shift for getting Type_2, Type_6 frames */
#define CFRAME_TYPE_2_6_SHIFT_R		0x8

/** Low mask, high mask for getting Type_3 frames */
#define CFRAME_TYPE_3_MASK_L		GENMASK(31, 28)
#define CFRAME_TYPE_3_MASK_H		GENMASK(15, 0)

/** Shift for getting Type_3 */
#define CFRAME_TYPE_3_SHIFT_R	28
#define CFRAME_TYPE_3_SHIFT_L	0x4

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

enum xsem_cmd_id {
	CRAM_INIT_SCAN = 1, /* To initialize CRAM scan */
	CRAM_START_SCAN = 2, /* To start CRAM scan */
	CRAM_STOP_SCAN = 3, /* To stop CRAM scan */
	CRAM_ERR_INJECT = 4, /* To inject CRAM error */
	NPI_START_SCAN = 5, /* To start NPI scan */
	NPI_STOP_SCAN = 6, /* To stop NPI scan */
	NPI_ERR_INJECT = 7, /* To inject NPI error */
};

/* XilSem Module IDs */
#define CRAM_MOD_ID			0x1
#define NPI_MOD_ID			0x2

/**
 * struct xsem_ecc_error_info - ECC error log information
 * @status:	CRAM/NPI scan error status
 * @data0:	Checksum of the error descriptor
 * @data1:	Index of the error descriptor
 * @frame_addr:	Frame location at which error occurred
 * @block_type:	Block type
 * @row_id:	Row number
 * @bit_loc:	Bit position in the Qword
 * @qword:	Qword location in the frame
 */
struct xsem_ecc_error_info {
	u32 status;
	u32 data0;
	u32 data1;
	u32 frame_addr;
	u8 block_type;
	u8 row_id;
	u8 bit_loc;
	u8 qword;
};

/**
 * struct xsem_error_status - ECC status information to report
 * @ce_cnt:	Correctable error count
 * @ue_cnt:	Uncorrectable error count
 * @cram_ue:	True if a CRAM UE was seen in this callback
 * @npi_ue:	True if an NPI UE was seen in this callback
 * @ceinfo:	Correctable error log information
 * @cram_ueinfo: CRAM uncorrectable error log information
 * @npi_ueinfo:	NPI uncorrectable error log information
 */
struct xsem_error_status {
	u32 ce_cnt;
	u32 ue_cnt;
	bool cram_ue;
	bool npi_ue;
	struct xsem_ecc_error_info ceinfo;
	struct xsem_ecc_error_info cram_ueinfo;
	struct xsem_ecc_error_info npi_ueinfo;
};

/**
 * struct xsem_ssit_status - SSIT status information
 * @npi_status: NPI Status
 * @slvskpcnt: NPI Slave skip count
 * @scancnt: NPI Scan count
 * @hbcnt: NPI Heartbeat count
 * @err_info: NPI Error Information
 * @cram_status: Cram Status
 * @err_addr: Address of corrected error location
 * @errcnt: Corrected Error count.
 */
struct xsem_ssit_status {
	u32 npi_status;
	u32 slvskpcnt[MAX_NPI_SLV_SKIP_CNT];
	u32 scancnt;
	u32 hbcnt;
	u32 err_info[MAX_NPI_ERR_INFO_CNT];
	u32 cram_status;
	u32 err_addr[MAX_CRAMERR_REG_CNT];
	u32 errcnt;
};

/**
 * struct xsem_edac_priv - Xilsem private instance data
 * @baseaddr:	Base address of the XilSem PLM RTCA module
 * @cram_get_frames_status:	Buffer for get total frames command
 * @cram_get_crc_status:	Buffer for CRC read command
 * @xilsem_ssit_status:	Buffer for SLR status command
 * @cram_errinj_status:	Buffer for CRAM error injection
 * @cram_total_frames:	Buffer for total cframes data
 * @scan_ctrl_status:	Buffer for scan ctrl commands
 * @cram_frame_ecc:	Buffer for CRAM frame ECC
 * @xilsem_status:	Buffer for CRAM & NPI status
 * @xilsem_cfg:	Buffer for CRAM & NPI configuration
 * @sw_event_node_id:	Error event node Id
 * @cram_ce_mask: Event bit mask for CRAM correctable error
 * @cram_ue_mask: Event bit mask for CRAM uncorrectable error
 * @npi_ue_mask: Event bit mask for NPI uncorrectable error
 * @ce_cnt:	Correctable Error count
 * @ue_cnt:	Uncorrectable Error count
 * @slr_info:	Pointer to get SSIT status information
 * @lock:	Serializes sysfs show/store access to the buffers above,
 *		which are shared between all xsem_* sysfs callbacks.
 * @cnt_lock:	irq-safe lock protecting ce_cnt/ue_cnt and the CRAM/NPI status
 *		MMIO registers, which are read from both xsem_err_callback()
 *		(hardirq context, via xsem_geterror_info()) and process
 *		context (xsem_read_status_store()); priv->lock is a mutex
 *		and cannot provide that protection. Also held across
 *		xsem_handle_error() in xsem_err_callback(), since that calls
 *		edac_device_handle_ce()/ue(), which update plain u32 counters
 *		in EDAC core state with no locking of their own - without
 *		this, two concurrent invocations of this callback (e.g. from
 *		different SLRs, on different CPUs) could race on those
 *		counters.
 */
struct xsem_edac_priv {
	void __iomem *baseaddr;
	struct xsem_cram_ssit_totframes_response cram_get_frames_status;
	struct xsem_cram_getcrc_response cram_get_crc_status;
	struct xsem_read_ssit_status_response xilsem_ssit_status;
	struct xsem_cram_errinj_response cram_errinj_status;
	u32 cram_total_frames[7];
	struct xsem_cntrl_ops_response scan_ctrl_status;
	struct xsem_cram_readecc_response cram_frame_ecc;
	u32 xilsem_status[4];
	struct xsem_read_cfg_response xilsem_cfg;
	u32 sw_event_node_id;
	u32 cram_ce_mask;
	u32 cram_ue_mask;
	u32 npi_ue_mask;
	u32 ce_cnt;
	u32 ue_cnt;
	struct xsem_ssit_status *slr_info;
	struct mutex lock;	/* protects the status fields above, read from sysfs show() */
	raw_spinlock_t cnt_lock;	/* protects ce_cnt/ue_cnt and CRAM/NPI status regs */
};

#endif /* _XSEM_EDAC_V2_H */
