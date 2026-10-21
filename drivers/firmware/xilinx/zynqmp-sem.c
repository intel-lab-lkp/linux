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
#include <linux/wordpart.h>

/**
 * xsem_narrow_dma_addr - Validate and narrow a coherent DMA address for the
 *			  XilSEM SMC calling convention
 * @bufaddr:	Coherent DMA buffer address. Must be representable in 32 bits
 *		(e.g. obtained under dma_set_mask_and_coherent(..,
 *		DMA_BIT_MASK(32))) - the XilSEM SMC calls cross the calling
 *		convention as a single u32, so any upper bits are rejected
 *		rather than silently dropped.
 * @out:	Output: the lower 32 bits of bufaddr. Valid only if this
 *		function returns 0.
 *
 * Return: 0 on success, -EINVAL if bufaddr is not representable in 32 bits.
 */
static int xsem_narrow_dma_addr(dma_addr_t bufaddr, u32 *out)
{
	if (upper_32_bits(bufaddr))
		return -EINVAL;

	*out = lower_32_bits(bufaddr);

	return 0;
}

/**
 * zynqmp_pm_xilsem_cntrl_ops - PM call to perform XilSEM operations
 * @cmd:	Command for XilSEM scan control operations
 * @slrid:	SLR (Super Logic Region, i.e. die) id on which scan operation to be done
 * @response:	Output response
 *
 * Return: Returns 0 on success or error value on failure.
 */
int zynqmp_pm_xilsem_cntrl_ops(u32 cmd, u32 slrid, struct xsem_cntrl_ops_response *response)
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

	ret = zynqmp_pm_invoke_fn(PM_XSEM_HEADER | cmd, ret_buf, 1, slrid);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	return 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_cntrl_ops);

/**
 * zynqmp_pm_xilsem_cram_err_inj - PM call to perform CRAM error injection
 * @slrid:	SLR id to inject error in CRAM
 * @frame:	Frame number to be used for error injection
 * @qword:	Word number to be used for error injection
 * @bit:	Bit location to be used for error injection
 * @row:	CFRAME row number to be used for error injection
 * @response:	Output response
 *
 * Return: Returns 0 on success or error value on failure.
 */
int zynqmp_pm_xilsem_cram_err_inj(u32 slrid, u32 frame, u32 qword, u32 bit, u32 row,
				  struct xsem_cram_errinj_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	int ret;

	ret = zynqmp_pm_invoke_fn(PM_XSEM_CRAM_ERRINJ, ret_buf, 5, slrid, frame, qword, bit, row);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	return 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_cram_err_inj);

/**
 * zynqmp_pm_xilsem_cram_read_ecc - PM call to perform CFRAME ECC read
 * @slrid:	SLR id on which Frame ECC read to be done
 * @frame:	Frame number to be used for reading ECC
 * @row:	CFRAME row number to be used for reading ECC
 * @response:	Output response
 *
 * Return: Returns 0 on success or error value on failure.
 */
int zynqmp_pm_xilsem_cram_read_ecc(u32 slrid, u32 frame, u32 row,
				   struct xsem_cram_readecc_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	int ret;

	ret = zynqmp_pm_invoke_fn(PM_XSEM_CRAM_RD_ECC, ret_buf, 3, slrid, frame, row);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	return 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_cram_read_ecc);

/**
 * zynqmp_pm_xilsem_read_cfg - PM call to perform Xilsem configuration read
 * @slrid:	SLR id for which configuration to be read
 * @response:	Output response
 *
 * Return: Returns 0 on success or error value on failure.
 */
int zynqmp_pm_xilsem_read_cfg(u32 slrid, struct xsem_read_cfg_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	int ret;

	ret = zynqmp_pm_invoke_fn(PM_XSEM_RD_CONFIG, ret_buf, 1, slrid);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	return 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_read_cfg);

/**
 * zynqmp_pm_xilsem_read_ssit_status - PM call to perform Xilsem SSIT status
 * @slrid:	SLR id for which ECC read to be done
 * @bufaddr:	Coherent DMA buffer address to get the status information.
 *		See xsem_narrow_dma_addr().
 * @response:	Output response
 *
 * Return: Returns 0 on success or error value on failure.
 */
int zynqmp_pm_xilsem_read_ssit_status(u32 slrid, dma_addr_t bufaddr,
				      struct xsem_read_ssit_status_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	u32 addr;
	int ret;

	ret = xsem_narrow_dma_addr(bufaddr, &addr);
	if (ret)
		return ret;

	ret = zynqmp_pm_invoke_fn(PM_XSEM_SSIT_RD_STS, ret_buf, 2, slrid, addr);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	return 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_read_ssit_status);

/**
 * zynqmp_pm_xilsem_cram_get_crc - PM call to perform CRAM Row CRC read
 * @slrid:	SLR id for which CRC read to be done
 * @rowindex:	CFRAME row number to be used for reading CRC
 * @response:	Output response
 *
 * Return: Returns 0 on success or error value on failure.
 */
int zynqmp_pm_xilsem_cram_get_crc(u32 slrid, u32 rowindex,
				  struct xsem_cram_getcrc_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	int ret;

	ret = zynqmp_pm_invoke_fn(PM_XSEM_SSIT_GET_CRC, ret_buf, 2, slrid, rowindex);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	return 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_cram_get_crc);

/**
 * zynqmp_pm_xilsem_cram_ssit_tot_frames - PM call to perform total frames read
 * @slrid:	SLR id for which total frames read to be done
 * @row:	CFRAME row number to be used for reading ECC
 * @bufaddr:	Coherent DMA buffer address to get total frames data.
 *		See xsem_narrow_dma_addr().
 * @response:	Output response
 *
 * Return: Returns 0 on success or error value on failure.
 */
int zynqmp_pm_xilsem_cram_ssit_tot_frames(u32 slrid, u32 row, dma_addr_t bufaddr,
					  struct xsem_cram_ssit_totframes_response *response)
{
	u32 ret_buf[PAYLOAD_ARG_CNT];
	u32 addr;
	int ret;

	ret = xsem_narrow_dma_addr(bufaddr, &addr);
	if (ret)
		return ret;

	ret = zynqmp_pm_invoke_fn(PM_XSEM_SSIT_GET_FRAMES, ret_buf, 3, slrid, row, addr);
	if (ret)
		return ret;

	memcpy(response, &ret_buf[1], sizeof(*response));

	return 0;
}
EXPORT_SYMBOL_GPL(zynqmp_pm_xilsem_cram_ssit_tot_frames);
