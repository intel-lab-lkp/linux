/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Firmware layer for XilSEM APIs.
 *
 * Copyright (C), 2026 Advanced Micro Devices, Inc.
 */

#ifndef __FIRMWARE_ZYNQMP_SEM_H__
#define __FIRMWARE_ZYNQMP_SEM_H__

#include <linux/types.h>

/* XilSEM commands */
#define PM_XSEM_HEADER			0x300
#define PM_XSEM_CRAM_ERRINJ		0x304
#define PM_XSEM_RD_CONFIG		0x309
#define PM_XSEM_CRAM_RD_ECC		0x30B
#define PM_XSEM_SSIT_GET_CRC		0x30C
#define PM_XSEM_SSIT_RD_STS		0x30D
#define PM_XSEM_SSIT_GET_FRAMES		0x30E

/*
 * Valid cmd values for zynqmp_pm_xilsem_cntrl_ops(). CRAM error injection
 * has its own dedicated firmware call (zynqmp_pm_xilsem_cram_err_inj()) and
 * must not be reachable through this generic entry point, so it is
 * deliberately not a member of this enum.
 */
enum pm_xsem_cntrl_op {
	PM_XSEM_CRAM_INIT_SCAN = 1,
	PM_XSEM_CRAM_START_SCAN = 2,
	PM_XSEM_CRAM_STOP_SCAN = 3,
	PM_XSEM_NPI_START_SCAN = 5,
	PM_XSEM_NPI_STOP_SCAN = 6,
	PM_XSEM_NPI_ERR_INJECT = 7,
};

/**
 * struct xsem_cntrl_ops_response - Response to zynqmp_pm_xilsem_cntrl_ops()
 * @hdr:	Command header
 * @status:	Error code or status
 * @slrid:	SLR id
 * @status1:	Reserved for future use
 * @status2:	Reserved for future use
 * @status3:	Reserved for future use
 */
struct xsem_cntrl_ops_response {
	u32 hdr;
	u32 status;
	u32 slrid;
	u32 status1;
	u32 status2;
	u32 status3;
};

/**
 * struct xsem_cram_errinj_response - Response to zynqmp_pm_xilsem_cram_err_inj()
 * @hdr:	Command header
 * @status:	Error code or status
 * @slrid:	SLR id
 */
struct xsem_cram_errinj_response {
	u32 hdr;
	u32 status;
	u32 slrid;
};

/**
 * struct xsem_cram_readecc_response - Response to zynqmp_pm_xilsem_cram_read_ecc()
 * @hdr:	Frame ECC read command header
 * @ecc0:	First ECC word
 * @ecc1:	Second ECC word
 * @status:	Status
 */
struct xsem_cram_readecc_response {
	u32 hdr;
	u32 ecc0;
	u32 ecc1;
	u32 status;
};

/**
 * struct xsem_read_cfg_response - Response to zynqmp_pm_xilsem_read_cfg()
 * @hdr:	Config read command header
 * @cram_cfg:	CRAM scan configuration
 * @npi_cfg:	NPI scan configuration
 * @status:	Status
 */
struct xsem_read_cfg_response {
	u32 hdr;
	u32 cram_cfg;
	u32 npi_cfg;
	u32 status;
};

/**
 * struct xsem_read_ssit_status_response - Response to
 *					    zynqmp_pm_xilsem_read_ssit_status()
 * @hdr:	Status read command header
 * @slrid:	SLR id
 */
struct xsem_read_ssit_status_response {
	u32 hdr;
	u32 slrid;
};

/**
 * struct xsem_cram_getcrc_response - Response to zynqmp_pm_xilsem_cram_get_crc()
 * @hdr:	Get CRC command header
 * @crc0:	First CRC word
 * @crc1:	Second CRC word
 * @crc2:	Third CRC word
 * @crc3:	Fourth CRC word
 * @status:	Status
 */
struct xsem_cram_getcrc_response {
	u32 hdr;
	u32 crc0;
	u32 crc1;
	u32 crc2;
	u32 crc3;
	u32 status;
};

/**
 * struct xsem_cram_ssit_totframes_response - Response to
 *					       zynqmp_pm_xilsem_cram_ssit_tot_frames()
 * @hdr:	Total frames command header
 * @slrid:	SLR id
 * @row:	CFRAME row number
 * @status:	Status
 */
struct xsem_cram_ssit_totframes_response {
	u32 hdr;
	u32 slrid;
	u32 row;
	u32 status;
};

#if IS_REACHABLE(CONFIG_ZYNQMP_FIRMWARE)
int zynqmp_pm_xilsem_cntrl_ops(u32 cmd, u32 slrid, struct xsem_cntrl_ops_response *response);
int zynqmp_pm_xilsem_cram_err_inj(u32 slrid, u32 frame, u32 qword, u32 bit, u32 row,
				  struct xsem_cram_errinj_response *response);
int zynqmp_pm_xilsem_cram_read_ecc(u32 slrid, u32 frame, u32 row,
				   struct xsem_cram_readecc_response *response);
int zynqmp_pm_xilsem_read_cfg(u32 slrid, struct xsem_read_cfg_response *response);
int zynqmp_pm_xilsem_read_ssit_status(u32 slrid, dma_addr_t bufaddr,
				      struct xsem_read_ssit_status_response *response);
int zynqmp_pm_xilsem_cram_get_crc(u32 slrid, u32 rowindex,
				  struct xsem_cram_getcrc_response *response);
int zynqmp_pm_xilsem_cram_ssit_tot_frames(u32 slrid, u32 row, dma_addr_t bufaddr,
					  struct xsem_cram_ssit_totframes_response *response);
#else
static inline int zynqmp_pm_xilsem_cntrl_ops(u32 cmd, u32 slrid,
					     struct xsem_cntrl_ops_response *response)
{
	return -ENODEV;
}

static inline int zynqmp_pm_xilsem_cram_err_inj(u32 slrid, u32 frame, u32 qword, u32 bit, u32 row,
						struct xsem_cram_errinj_response *response)
{
	return -ENODEV;
}

static inline int zynqmp_pm_xilsem_cram_read_ecc(u32 slrid, u32 frame, u32 row,
						 struct xsem_cram_readecc_response *response)
{
	return -ENODEV;
}

static inline int zynqmp_pm_xilsem_read_cfg(u32 slrid, struct xsem_read_cfg_response *response)
{
	return -ENODEV;
}

static inline int zynqmp_pm_xilsem_read_ssit_status(u32 slrid, dma_addr_t bufaddr,
						    struct xsem_read_ssit_status_response *response)
{
	return -ENODEV;
}

static inline int zynqmp_pm_xilsem_cram_get_crc(u32 slrid, u32 rowindex,
						struct xsem_cram_getcrc_response *response)
{
	return -ENODEV;
}

static inline int
zynqmp_pm_xilsem_cram_ssit_tot_frames(u32 slrid, u32 row, dma_addr_t bufaddr,
				      struct xsem_cram_ssit_totframes_response *response)
{
	return -ENODEV;
}
#endif

#endif /* __FIRMWARE_ZYNQMP_SEM_H__ */
