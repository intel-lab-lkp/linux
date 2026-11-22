// SPDX-License-Identifier: GPL-2.0
/*
 * Firmware layer for XilSEM APIs.
 *
 * Copyright (C), 2026 Advanced Micro Devices, Inc.
 */

#include <linux/export.h>
#include <linux/firmware/xlnx-zynqmp.h>
#include <linux/firmware/xlnx-zynqmp-sem.h>
#include <linux/string.h>

/**
 * zynqmp_pm_xilsem_cntrl_ops - PM call to perform XilSEM operations
 * @cmd:	Command for XilSEM scan control operations
 * @id:	Reserved for future use, must be 0
 * @response:	Output response
 *
 * Return: 0 on success, -EIO on a non-zero firmware status, or another
 *         negative errno. @response is left unchanged if @cmd is invalid.
 *         Otherwise it is cleared first and filled once the firmware call
 *         completes (return value 0 or -EIO).
 */
int zynqmp_pm_xilsem_cntrl_ops(u32 cmd, u32 id, struct xsem_cntrl_ops_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	int ret;

	switch (cmd) {
	case PM_XSEM_CRAM_INIT_SCAN:
	case PM_XSEM_CRAM_START_SCAN:
	case PM_XSEM_CRAM_STOP_SCAN:
	case PM_XSEM_NPI_START_SCAN:
	case PM_XSEM_NPI_STOP_SCAN:
	case PM_XSEM_NPI_ERR_INJECT:
		break;
	default:
		return -EINVAL;
	}

	memset(response, 0, sizeof(*response));

	ret = zynqmp_pm_invoke_fn(PM_XSEM_HEADER | cmd, ret_buf, 1, id);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	/* The call completed, but the firmware may report a failure in the response */
	return response->status ? -EIO : 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_cntrl_ops);

/**
 * zynqmp_pm_xilsem_cram_err_inj - PM call to perform CRAM error injection
 * @id:	Reserved for future use, must be 0
 * @frame:	Frame number to be used for error injection
 * @qword:	Word number to be used for error injection
 * @bit:	Bit location to be used for error injection
 * @row:	CFRAME row number to be used for error injection
 * @response:	Output response
 *
 * Return: 0 on success, -EIO on a non-zero firmware status, or another
 *         negative errno. @response is cleared first and filled once the
 *         firmware call completes (return value 0 or -EIO).
 */
int zynqmp_pm_xilsem_cram_err_inj(u32 id, u32 frame, u32 qword, u32 bit, u32 row,
				  struct xsem_cram_errinj_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	int ret;

	memset(response, 0, sizeof(*response));

	ret = zynqmp_pm_invoke_fn(PM_XSEM_CRAM_ERRINJ, ret_buf, 5, id, frame, qword,
				  bit, row);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	/* The call completed, but the firmware may report a failure in the response */
	return response->status ? -EIO : 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_cram_err_inj);

/**
 * zynqmp_pm_xilsem_cram_read_ecc - PM call to perform CFRAME ECC read
 * @id:	Reserved for future use, must be 0
 * @frame:	Frame number to be used for reading ECC
 * @row:	CFRAME row number to be used for reading ECC
 * @response:	Output response
 *
 * Return: 0 on success, -EIO on a non-zero firmware status, or another
 *         negative errno. @response is cleared first and filled once the
 *         firmware call completes (return value 0 or -EIO).
 */
int zynqmp_pm_xilsem_cram_read_ecc(u32 id, u32 frame, u32 row,
				   struct xsem_cram_readecc_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	int ret;

	memset(response, 0, sizeof(*response));

	ret = zynqmp_pm_invoke_fn(PM_XSEM_CRAM_RD_ECC, ret_buf, 3, id, frame, row);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	/* The call completed, but the firmware may report a failure in the response */
	return response->status ? -EIO : 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_cram_read_ecc);

/**
 * zynqmp_pm_xilsem_read_cfg - PM call to perform Xilsem configuration read
 * @id:	Reserved for future use, must be 0
 * @response:	Output response
 *
 * Return: 0 on success, -EIO on a non-zero firmware status, or another
 *         negative errno. @response is cleared first and filled once the
 *         firmware call completes (return value 0 or -EIO).
 */
int zynqmp_pm_xilsem_read_cfg(u32 id, struct xsem_read_cfg_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	int ret;

	memset(response, 0, sizeof(*response));

	ret = zynqmp_pm_invoke_fn(PM_XSEM_RD_CONFIG, ret_buf, 1, id);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	/* The call completed, but the firmware may report a failure in the response */
	return response->status ? -EIO : 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_read_cfg);
