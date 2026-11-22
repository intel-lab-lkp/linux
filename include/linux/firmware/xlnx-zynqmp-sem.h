/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Firmware layer for XilSEM APIs.
 *
 * Copyright (C), 2026 Advanced Micro Devices, Inc.
 */

#ifndef __FIRMWARE_ZYNQMP_SEM_H__
#define __FIRMWARE_ZYNQMP_SEM_H__

#include <linux/errno.h>
#include <linux/types.h>

/* XilSEM commands */
#define PM_XSEM_HEADER			0x300
#define PM_XSEM_CRAM_ERRINJ		0x304
#define PM_XSEM_RD_CONFIG		0x309
#define PM_XSEM_CRAM_RD_ECC		0x30B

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
 * @status:	Error code or status, non-zero if the firmware reported a failure
 * @id:	Reserved for future use
 * @status1:	Reserved for future use
 * @status2:	Reserved for future use
 * @status3:	Reserved for future use
 */
struct xsem_cntrl_ops_response {
	u32 hdr;
	u32 status;
	u32 id;
	u32 status1;
	u32 status2;
	u32 status3;
};

/**
 * struct xsem_cram_errinj_response - Response to zynqmp_pm_xilsem_cram_err_inj()
 * @hdr:	Command header
 * @status:	Error code or status, non-zero if the firmware reported a failure
 * @id:	Reserved for future use
 */
struct xsem_cram_errinj_response {
	u32 hdr;
	u32 status;
	u32 id;
};

/**
 * struct xsem_cram_readecc_response - Response to zynqmp_pm_xilsem_cram_read_ecc()
 * @hdr:	Frame ECC read command header
 * @ecc0:	First ECC word
 * @ecc1:	Second ECC word
 * @status:	Status, non-zero if the firmware reported a failure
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
 * @status:	Status, non-zero if the firmware reported a failure
 */
struct xsem_read_cfg_response {
	u32 hdr;
	u32 cram_cfg;
	u32 npi_cfg;
	u32 status;
};

#if IS_REACHABLE(CONFIG_ZYNQMP_FIRMWARE)
int zynqmp_pm_xilsem_cntrl_ops(u32 cmd, u32 id, struct xsem_cntrl_ops_response *response);
int zynqmp_pm_xilsem_cram_err_inj(u32 id, u32 frame, u32 qword, u32 bit, u32 row,
				  struct xsem_cram_errinj_response *response);
int zynqmp_pm_xilsem_cram_read_ecc(u32 id, u32 frame, u32 row,
				   struct xsem_cram_readecc_response *response);
int zynqmp_pm_xilsem_read_cfg(u32 id, struct xsem_read_cfg_response *response);
#else
static inline int zynqmp_pm_xilsem_cntrl_ops(u32 cmd, u32 id,
					     struct xsem_cntrl_ops_response *response)
{
	return -ENODEV;
}

static inline int zynqmp_pm_xilsem_cram_err_inj(u32 id, u32 frame, u32 qword, u32 bit,
						u32 row,
						struct xsem_cram_errinj_response *response)
{
	return -ENODEV;
}

static inline int zynqmp_pm_xilsem_cram_read_ecc(u32 id, u32 frame, u32 row,
						 struct xsem_cram_readecc_response *response)
{
	return -ENODEV;
}

static inline int zynqmp_pm_xilsem_read_cfg(u32 id,
					    struct xsem_read_cfg_response *response)
{
	return -ENODEV;
}
#endif

#endif /* __FIRMWARE_ZYNQMP_SEM_H__ */
