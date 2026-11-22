// SPDX-License-Identifier: GPL-2.0
/*
 * Xilinx XilSEM EDAC driver
 * Copyright (C) 2023 - 2026, Advanced Micro Devices, Inc.
 */
#include <linux/edac.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/firmware/xlnx-zynqmp.h>
#include <linux/firmware/xlnx-zynqmp-sem.h>
#include <linux/firmware/xlnx-event-manager.h>

#include "edac_module.h"
#include "xilsem_edac.h"

#define EDAC_DEVICE	"Xilsem"

/**
 * xsem_scan_control_show - Shows scan control operation status
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 *
 * Shows the scan control operations status
 * Return: Number of bytes copied.
 */
static ssize_t xsem_scan_control_show(struct edac_device_ctl_info *dci, char *data)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	int ret;

	mutex_lock(&priv->lock);
	ret = scnprintf(data, PAGE_SIZE, "[0x%x][0x%x][0x%x][0x%x][0x%x]\n",
			priv->scan_ctrl_status.hdr, priv->scan_ctrl_status.status,
			priv->scan_ctrl_status.status1, priv->scan_ctrl_status.status2,
			priv->scan_ctrl_status.status3);
	mutex_unlock(&priv->lock);

	return ret;
}

/**
 * xsem_store_prep - Copy a sysfs store() write into a kernel buffer
 * @data:	Pointer to user data
 * @count:	Number of bytes written
 *
 * Return: Pointer to a NUL-terminated kernel copy of data, to be freed by
 * the caller with kfree(), or NULL on allocation failure.
 */
static char *xsem_store_prep(const char *data, size_t count)
{
	char *kern_buff;

	/*
	 * Allocate one extra byte for the NUL terminator: strscpy() copies at
	 * most (size-1) bytes from data and always writes the terminator at
	 * kern_buff[size-1]. A "count"-sized buffer would silently drop the
	 * last byte of a full, non-newline-terminated "count"-byte write.
	 */
	kern_buff = kzalloc(count + 1, GFP_KERNEL);
	if (!kern_buff)
		return NULL;

	strscpy(kern_buff, data, count + 1);

	return kern_buff;
}

/**
 * xsem_parse_token - Parse the next space- or tab-separated token as an unsigned int
 * @inbuf:	Pointer to the remaining unparsed buffer, advanced past the
 *		consumed token
 * @val:	Output value
 *
 * Sequences of spaces and tabs between tokens are skipped.
 *
 * Return: 0 on success, -EINVAL if there is no token left or it is not a
 * valid unsigned integer.
 */
static int xsem_parse_token(char **inbuf, u32 *val)
{
	char *tok;

	do {
		tok = strsep(inbuf, " \t");
	} while (tok && !*tok);

	if (!tok)
		return -EINVAL;

	if (kstrtouint(tok, 0, val))
		return -EINVAL;

	return 0;
}

/**
 * xsem_parse_end - Check that no unparsed input is left
 * @inbuf:	Remaining unparsed buffer, as left by xsem_parse_token()
 *
 * Return: 0 if only whitespace is left, -EINVAL if there are extra values.
 */
static int xsem_parse_end(char *inbuf)
{
	if (!inbuf)
		return 0;

	return *skip_spaces(inbuf) ? -EINVAL : 0;
}

/**
 * xsem_scan_control_store - Set scan control operation
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 * @count:	read the size bytes from buffer
 *
 * User-space interface for doing Xilsem scan operations
 * (initialization, start, stop)
 * Return: count argument if request succeeds, else error code
 */
static ssize_t xsem_scan_control_store(struct edac_device_ctl_info *dci,
				       const char *data, size_t count)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	char *kern_buff, *inbuf;
	u32 cmd;
	int ret;

	kern_buff = xsem_store_prep(data, count);
	if (!kern_buff)
		return -ENOMEM;

	inbuf = kern_buff;

	/* Read Scan command */
	ret = xsem_parse_token(&inbuf, &cmd);
	if (ret)
		goto err;

	ret = xsem_parse_end(inbuf);
	if (ret)
		goto err;

	mutex_lock(&priv->lock);
	ret = zynqmp_pm_xilsem_cntrl_ops(cmd, 0, &priv->scan_ctrl_status);
	mutex_unlock(&priv->lock);
err:
	kfree(kern_buff);

	if (ret)
		return ret;

	return count;
}

/**
 * xsem_cram_injecterr_show - Shows CRAM error injection status
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 *
 * Shows CRAM error injection status
 * Return: Number of bytes copied.
 */
static ssize_t xsem_cram_injecterr_show(struct edac_device_ctl_info *dci, char *data)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	int ret;

	mutex_lock(&priv->lock);
	ret = scnprintf(data, PAGE_SIZE, "[0x%x][0x%x]\n", priv->cram_errinj_status.hdr,
			priv->cram_errinj_status.status);
	mutex_unlock(&priv->lock);

	return ret;
}

/**
 * xsem_cram_injecterr_store - Start error injection
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 * @count:	read the size bytes from buffer
 *
 * User-space interface for doing CRAM error injection
 * Return: count argument if request succeeds, else error code
 */
static ssize_t xsem_cram_injecterr_store(struct edac_device_ctl_info *dci,
					 const char *data, size_t count)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	char *kern_buff, *inbuf;
	u32 row, frame, qword, bitloc;
	int ret;

	kern_buff = xsem_store_prep(data, count);
	if (!kern_buff)
		return -ENOMEM;

	inbuf = kern_buff;

	/* Read Frame number */
	ret = xsem_parse_token(&inbuf, &frame);
	if (ret)
		goto err;

	/* Read Qword number */
	ret = xsem_parse_token(&inbuf, &qword);
	if (ret)
		goto err;

	/* Read Bit location */
	ret = xsem_parse_token(&inbuf, &bitloc);
	if (ret)
		goto err;

	/* Read Row number */
	ret = xsem_parse_token(&inbuf, &row);
	if (ret)
		goto err;

	ret = xsem_parse_end(inbuf);
	if (ret)
		goto err;

	if (row > MAX_CFRAME_ROW_ID) {
		ret = -EINVAL;
		goto err;
	}

	mutex_lock(&priv->lock);
	ret = zynqmp_pm_xilsem_cram_err_inj(0, frame, qword, bitloc, row,
					    &priv->cram_errinj_status);
	mutex_unlock(&priv->lock);
err:
	kfree(kern_buff);

	if (ret)
		return ret;

	return count;
}

/**
 * xsem_cram_framecc_read_show - Shows CRAM Frame ECC
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 *
 * Shows CRAM Frame ECC value
 * Return: Number of bytes copied.
 */
static ssize_t xsem_cram_framecc_read_show(struct edac_device_ctl_info *dci,
					   char *data)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	int offset = 0;

	mutex_lock(&priv->lock);
	offset += scnprintf(data + offset, PAGE_SIZE - offset,
			    "Read Frame ECC Cmd: [0x%x]\n", priv->cram_frame_ecc.hdr);
	offset += scnprintf(data + offset, PAGE_SIZE - offset,
			    "Frame ECC Word_0: [0x%x]\n", priv->cram_frame_ecc.ecc0);
	offset += scnprintf(data + offset, PAGE_SIZE - offset,
			    "Frame ECC Word_1: [0x%x]\n", priv->cram_frame_ecc.ecc1);
	offset += scnprintf(data + offset, PAGE_SIZE - offset,
			    "Cmd Status: [0x%x]\n", priv->cram_frame_ecc.status);
	mutex_unlock(&priv->lock);

	return offset;
}

/**
 * xsem_cram_framecc_read_store - Read CRAM Frame ECC
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 * @count:	read the size bytes from buffer
 *
 * User-space interface for reading CRAM frame ECC
 * Return: count argument if request succeeds, else error code
 */
static ssize_t xsem_cram_framecc_read_store(struct edac_device_ctl_info *dci,
					    const char *data, size_t count)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	char *kern_buff, *inbuf;
	u32 frameaddr, row;
	int ret;

	kern_buff = xsem_store_prep(data, count);
	if (!kern_buff)
		return -ENOMEM;

	inbuf = kern_buff;

	/* Read Frame address */
	ret = xsem_parse_token(&inbuf, &frameaddr);
	if (ret)
		goto err;

	/* Read Row number */
	ret = xsem_parse_token(&inbuf, &row);
	if (ret)
		goto err;

	ret = xsem_parse_end(inbuf);
	if (ret)
		goto err;

	if (row > MAX_CFRAME_ROW_ID) {
		ret = -EINVAL;
		goto err;
	}

	mutex_lock(&priv->lock);
	ret = zynqmp_pm_xilsem_cram_read_ecc(0, frameaddr, row, &priv->cram_frame_ecc);
	mutex_unlock(&priv->lock);
err:
	kfree(kern_buff);

	if (ret)
		return ret;

	return count;
}

/**
 * xsem_read_status_show - Shows CRAM & NPI scan status
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 *
 * Shows CRAM & NPI scan status
 * Return: Number of bytes copied.
 */
static ssize_t xsem_read_status_show(struct edac_device_ctl_info *dci, char *data)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	int ret;

	mutex_lock(&priv->lock);
	ret = scnprintf(data, PAGE_SIZE, "[0x%x][0x%x][0x%x]\n",
			priv->xilsem_status[0], priv->xilsem_status[1],
			priv->xilsem_status[2]);
	mutex_unlock(&priv->lock);

	return ret;
}

/**
 * xsem_read_status_store - Read CRAM & NPI scan status
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 * @count:	read the size bytes from buffer
 *
 * User-space interface for reading Xilsem status
 * Return: count argument if read succeeds, else error code
 */
static ssize_t xsem_read_status_store(struct edac_device_ctl_info *dci,
				      const char *data, size_t count)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	unsigned long flags;
	u32 module;

	if (kstrtouint(data, 0, &module))
		return -EINVAL;

	if (module != CRAM_MOD_ID && module != NPI_MOD_ID) {
		edac_printk(KERN_ERR, EDAC_DEVICE, "Invalid module %u\n", module);
		return -EINVAL;
	}

	mutex_lock(&priv->lock);
	/*
	 * CRAM_STS_INFO_OFFSET/CRAM_CE_COUNT_OFFSET (CRAM_MOD_ID) and
	 * priv->baseaddr's base register (NPI_MOD_ID) are also read from
	 * hardirq context by xsem_geterror_info() via xsem_err_callback().
	 * priv->lock is a mutex and provides no protection against that IRQ
	 * preempting this critical section on the same CPU, so take the
	 * same irq-safe cnt_lock xsem_err_callback() holds around its MMIO
	 * reads to keep this snapshot consistent.
	 */
	raw_spin_lock_irqsave(&priv->cnt_lock, flags);
	if (module == CRAM_MOD_ID) {
		priv->xilsem_status[0] = readl(priv->baseaddr + CRAM_STS_INFO_OFFSET);
		priv->xilsem_status[1] = readl(priv->baseaddr + CRAM_CE_COUNT_OFFSET);
		priv->xilsem_status[2] = 0;
	} else {
		priv->xilsem_status[0] = readl(priv->baseaddr);
		priv->xilsem_status[1] = readl(priv->baseaddr + NPI_SCAN_COUNT);
		priv->xilsem_status[2] = readl(priv->baseaddr + NPI_SCAN_HB_COUNT);
	}
	raw_spin_unlock_irqrestore(&priv->cnt_lock, flags);
	mutex_unlock(&priv->lock);

	return count;
}

/**
 * xsem_read_config_show - Shows CRAM & NPI configuration
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 *
 * Shows CRAM & NPI configuration
 * Return: Number of bytes copied.
 */
static ssize_t xsem_read_config_show(struct edac_device_ctl_info *dci, char *data)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	int offset = 0;

	mutex_lock(&priv->lock);
	offset += scnprintf(data + offset, PAGE_SIZE - offset, "Read Config Cmd: [0x%x]\n",
			    priv->xilsem_cfg.hdr);
	offset += scnprintf(data + offset, PAGE_SIZE - offset, "CRAM Scan Config: [0x%x]\n",
			    priv->xilsem_cfg.cram_cfg);
	offset += scnprintf(data + offset, PAGE_SIZE - offset, "NPI Scan Config: [0x%x]\n",
			    priv->xilsem_cfg.npi_cfg);
	offset += scnprintf(data + offset, PAGE_SIZE - offset, "Cmd Status: [0x%x]\n",
			    priv->xilsem_cfg.status);
	mutex_unlock(&priv->lock);

	return offset;
}

/**
 * xsem_read_config_store - Read CRAM & NPI configuration
 * @dci:	Pointer to the edac device struct
 * @data:	Pointer to user data
 * @count:	read the size bytes from buffer
 *
 * User-space interface for reading Xilsem configuration
 * Return: count argument if request succeeds, else error code
 */
static ssize_t xsem_read_config_store(struct edac_device_ctl_info *dci,
				      const char *data, size_t count)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	int ret;

	mutex_lock(&priv->lock);
	ret = zynqmp_pm_xilsem_read_cfg(0, &priv->xilsem_cfg);
	mutex_unlock(&priv->lock);

	if (ret)
		return ret;

	return count;
}

/**
 * xsem_handle_error - Handle XilSem error types CE and UE
 * @dci:	Pointer to the edac device controller instance
 * @p:		Pointer to the xilsem error status structure
 *
 * Handles the correctable and uncorrectable error.
 */
static void xsem_handle_error(struct edac_device_ctl_info *dci, struct xsem_error_status *p)
{
	struct xsem_ecc_error_info *pinf;
	char message[XILSEM_EDAC_MSG_SIZE];
	u32 i;

	for (i = 0; i < p->ce_located; i++) {
		pinf = &p->ceinfo[i];
		snprintf(message, XILSEM_EDAC_MSG_SIZE,
			 "\nXILSEM CRAM error type :%s\n"
			 "\nFrame_Addr: [0x%X]\t Row_num: [0x%X]\t Bit_loc: [0x%X]\t Qword: [0x%X]\n",
			 "CE", pinf->frame_addr, pinf->row_id,
			 pinf->bit_loc, pinf->qword);
		edac_device_handle_ce(dci, 0, 0, message);
	}

	if (p->ce_unlocated) {
		snprintf(message, XILSEM_EDAC_MSG_SIZE,
			 "\nXILSEM CRAM error type :%s\n"
			 "\nLocation not available, log overwritten\n", "CE");
		edac_device_handle_ce_count(dci, p->ce_unlocated, 0, 0, message);
	}

	/*
	 * CRAM and NPI UEs are tracked in separate info structs (not one
	 * shared field) and reported independently, so a callback that sees
	 * both at once still reports both instead of one silently
	 * overwriting the other.
	 */
	if (p->cram_ue) {
		pinf = &p->cram_ueinfo;
		snprintf(message, XILSEM_EDAC_MSG_SIZE,
			 "\nXILSEM error type :%s\nstatus: [0x%X]",
			 "UE (CRAM)", pinf->status);
		edac_device_handle_ue(dci, 0, 0, message);
	}

	if (p->npi_ue) {
		pinf = &p->npi_ueinfo;
		snprintf(message, XILSEM_EDAC_MSG_SIZE,
			 "\nXILSEM error type :%s\n"
			 "status: [0x%X]\nError_Info0: [0x%X]\n"
			 "Error_Info1: [0x%X]",
			 "UE (NPI)", pinf->status, pinf->data0, pinf->data1);
		edac_device_handle_ue(dci, 0, 0, message);
	}
}

/**
 * xsem_read_ce_log - Read one entry of the PLM correctable error log
 * @priv:	Pointer to the xilsem private data
 * @slot:	Log slot, 0 to XILSEM_MAX_CE_LOG_CNT - 1
 * @info:	Output error information
 */
static void xsem_read_ce_log(struct xsem_edac_priv *priv, u32 slot,
			     struct xsem_ecc_error_info *info)
{
	u32 error_word_0, error_word_1;

	error_word_0 = readl(priv->baseaddr + CRAM_CE_ADDRL0_OFFSET + (slot * 8U));
	error_word_1 = readl(priv->baseaddr + CRAM_CE_ADDRH0_OFFSET + (slot * 8U));

	/* Frame is at 22:0 bits of SEM_CRAMERR_ADDRH0 reg */
	info->frame_addr = FIELD_GET(CRAM_ERR_FRAME_MASK, error_word_1);

	/* row is at 26:23 bits of SEM_CRAMERR_ADDRH0 reg */
	info->row_id = FIELD_GET(CRAM_ERR_ROW_MASK, error_word_1);

	/* bit is at 22:16 bits of SEM_CRAMERR_ADDRL0 reg */
	info->bit_loc = FIELD_GET(CRAM_ERR_BIT_MASK, error_word_0);

	/* Qword is at 27:23 bits of SEM_CRAMERR_ADDRL0 reg */
	info->qword = FIELD_GET(CRAM_ERR_QWRD_MASK, error_word_0);
}

/**
 * xsem_geterror_info - Get the current ecc error info
 * @dci:	Pointer to the edac device controller instance
 * @p:		Pointer to the Xilsem error status structure
 * @mask:	mask indicates the error type
 *
 * Determines there is any ecc error or not
 */
static void xsem_geterror_info(struct edac_device_ctl_info *dci, struct xsem_error_status *p,
			       u32 mask)
{
	struct xsem_edac_priv *priv = dci->pvt_info;
	u32 ce_total, ce_unreported, slot, i;

	if (mask & priv->cram_ce_mask) {
		/* Read CRAM total correctable error count */
		ce_total = readl(priv->baseaddr + CRAM_CE_COUNT_OFFSET);

		/*
		 * The PLM raises an event after it has updated the CE count,
		 * and keeps the locations of the last XILSEM_MAX_CE_LOG_CNT
		 * CEs in a circular log. One event can stand for several CEs:
		 * the PLM raises one event per corrected frame, which can hold
		 * up to four CEs, and it can merge events raised back to back.
		 * A callback can also run after more CEs have happened. So
		 * report every CE since the last report, taken from the count,
		 * and report nothing if the count has not changed.
		 *
		 * The PLM clears the XilSEM RTCA, including the count and the
		 * log, when a new bitstream is loaded, so a count below the
		 * last one means the count started again from zero. A reload
		 * is not detected if the count has already reached the last
		 * one when the callback runs, as the RTCA has no reload
		 * counter to tell it.
		 */
		if (ce_total < priv->ce_total_reported)
			ce_unreported = ce_total;
		else
			ce_unreported = ce_total - priv->ce_total_reported;
		priv->ce_total_reported = ce_total;

		/* Locations older than the log size have been overwritten */
		if (ce_unreported > XILSEM_MAX_CE_LOG_CNT) {
			p->ce_unlocated = ce_unreported - XILSEM_MAX_CE_LOG_CNT;
			ce_unreported = XILSEM_MAX_CE_LOG_CNT;
		}

		/* CE number n (counting from 1) is logged in slot (n - 1) % log size */
		for (i = 0; i < ce_unreported; i++) {
			slot = (ce_total - ce_unreported + i) % XILSEM_MAX_CE_LOG_CNT;
			xsem_read_ce_log(priv, slot, &p->ceinfo[i]);
		}
		p->ce_located = ce_unreported;
	}

	/*
	 * The event manager invokes this callback once per event bit, so
	 * @mask normally has a single CE or UE bit set. Each UE source keeps
	 * its own cram_ueinfo/npi_ueinfo, so xsem_handle_error() reports them
	 * separately even if more than one bit is set.
	 */
	if (mask & priv->cram_ue_mask) {
		p->cram_ue = true;
		p->cram_ueinfo.status = readl(priv->baseaddr + CRAM_STS_INFO_OFFSET);
	}
	if (mask & priv->npi_ue_mask) {
		p->npi_ue = true;
		p->npi_ueinfo.data0 = readl(priv->baseaddr + NPI_ERR0_INFO_OFFSET);
		p->npi_ueinfo.data1 = readl(priv->baseaddr + NPI_ERR1_INFO_OFFSET);
		p->npi_ueinfo.status = readl(priv->baseaddr);
	}

	if (!(mask & (priv->cram_ce_mask | priv->cram_ue_mask | priv->npi_ue_mask)))
		edac_printk(KERN_ERR, EDAC_DEVICE, "Invalid Event received %x\n", mask);
}

/**
 * xsem_err_callback - Handle Correctable and Uncorrectable errors.
 * @payload:	payload data.
 * @data:	controller data.
 *
 * Handles ECC correctable and uncorrectable errors.
 */
static void xsem_err_callback(const u32 *payload, void *data)
{
	struct edac_device_ctl_info *dci = (struct edac_device_ctl_info *)data;
	struct xsem_error_status stat;
	struct xsem_edac_priv *priv;
	unsigned long flags;
	u32 event;

	priv = dci->pvt_info;
	memset(&stat, 0, sizeof(stat));
	/* Read payload to get the event type */
	event = payload[2];
	edac_printk(KERN_INFO, EDAC_DEVICE, "Event received %x\n", event);

	/*
	 * CRAM and NPI events can invoke this callback concurrently on
	 * multiple CPUs. xsem_geterror_info() reads MMIO registers that
	 * xsem_read_status_store() also reads in process context. priv->lock
	 * is a mutex and cannot exclude this hardirq callback, so both paths
	 * take the irq-safe cnt_lock around those register reads.
	 *
	 * cnt_lock is also held across xsem_handle_error(). That serializes
	 * the calls to edac_device_handle_ce()/ue(), which update non-atomic
	 * u32 counters in the shared EDAC device info, and prevents lost
	 * updates when callbacks run concurrently on multiple CPUs.
	 */
	raw_spin_lock_irqsave(&priv->cnt_lock, flags);
	xsem_geterror_info(dci, &stat, event);
	xsem_handle_error(dci, &stat);
	raw_spin_unlock_irqrestore(&priv->cnt_lock, flags);
}

static const struct edac_dev_sysfs_attribute xsem_edac_sysfs_attributes[] = {
	{
		.attr = {
			.name = "xsem_scan_control_ops",
			.mode = (0644)
		},
		.show = xsem_scan_control_show,
		.store = xsem_scan_control_store},
	{
		.attr = {
			.name = "xsem_cram_injecterr",
			.mode = (0644)
		},
		.show = xsem_cram_injecterr_show,
		.store = xsem_cram_injecterr_store},
	{
		.attr = {
			.name = "xsem_cram_framecc_read",
			.mode = (0644)
		},
		.show = xsem_cram_framecc_read_show,
		.store = xsem_cram_framecc_read_store},
	{
		.attr = {
			.name = "xsem_read_status",
			.mode = (0644)
		},
		.show = xsem_read_status_show,
		.store = xsem_read_status_store},
	{
		.attr = {
			.name = "xsem_read_config",
			.mode = (0644)
		},
		.show = xsem_read_config_show,
		.store = xsem_read_config_store},
	{
		.attr = {.name = NULL}
	}
};

/**
 * xsem_edac_probe - Check controller and bind driver.
 * @pdev:	platform device.
 *
 * Probe a specific controller instance for binding with the driver.
 *
 * Return: 0 if the controller instance was successfully bound to the
 * driver; otherwise, < 0 on error.
 */
static int xsem_edac_probe(struct platform_device *pdev)
{
	struct xsem_edac_priv *priv;
	void __iomem *plmrtca_baseaddr;
	struct edac_device_ctl_info *dci;
	u32 family_code;
	int rc;

	plmrtca_baseaddr = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(plmrtca_baseaddr))
		return PTR_ERR(plmrtca_baseaddr);

	dci = edac_device_alloc_ctl_info(sizeof(*priv), XILSEM_EDAC_STRNG,
					 1, XILSEM_EDAC_STRNG, 1, 0,
					 edac_device_alloc_index());
	if (!dci) {
		edac_printk(KERN_ERR, EDAC_DEVICE, "Unable to allocate EDAC device\n");
		return -ENOMEM;
	}

	priv = dci->pvt_info;
	platform_set_drvdata(pdev, dci);
	dci->dev = &pdev->dev;
	priv->baseaddr = plmrtca_baseaddr;
	dci->mod_name = "xilsem_edac";
	dci->ctl_name = XILSEM_EDAC_STRNG;
	dci->dev_name = dev_name(&pdev->dev);

	mutex_init(&priv->lock);
	raw_spin_lock_init(&priv->cnt_lock);

	/*
	 * Only Versal and Versal NET monolithic devices are supported. The
	 * firmware interface has no way to report the device topology, so this
	 * cannot be checked here; it is documented in the binding and the ABI.
	 */
	rc = zynqmp_pm_get_family_info(&family_code);
	if (rc) {
		/*
		 * -ENODEV means the firmware driver hasn't registered yet on
		 * a real ARCH_ZYNQMP build - defer and retry. On a
		 * COMPILE_TEST build without CONFIG_ZYNQMP_FIRMWARE reachable
		 * the stub always returns -ENODEV, so deferring would retry
		 * forever for no reason; let it fail outright there instead.
		 */
		if (rc == -ENODEV && IS_REACHABLE(CONFIG_ZYNQMP_FIRMWARE))
			rc = -EPROBE_DEFER;
		goto free_dev_ctl;
	}

	if (family_code == PM_VERSAL_NET_FAMILY_CODE) {
		priv->sw_event_node_id = VERSAL_NET_EVENT_ERROR_SW_ERR;
		priv->cram_ce_mask = XPM_VERSAL_NET_EVENT_ERROR_MASK_XSEM_CRAM_CE;
		priv->cram_ue_mask = XPM_VERSAL_NET_EVENT_ERROR_MASK_XSEM_CRAM_UE;
		priv->npi_ue_mask = XPM_VERSAL_NET_EVENT_ERROR_MASK_XSEM_NPI_UE;
	} else if (family_code == PM_VERSAL_FAMILY_CODE) {
		priv->sw_event_node_id = VERSAL_EVENT_ERROR_SW_ERR;
		priv->cram_ce_mask = XPM_VERSAL_EVENT_ERROR_MASK_XSEM_CRAM_CE_5;
		priv->cram_ue_mask = XPM_VERSAL_EVENT_ERROR_MASK_XSEM_CRAM_UE_6;
		priv->npi_ue_mask = XPM_VERSAL_EVENT_ERROR_MASK_XSEM_NPI_UE_7;
	} else {
		/*
		 * Bail out here instead of continuing to register an event
		 * with a zero node id/mask (what edac_device_alloc_ctl_info()
		 * leaves in priv) for a family we don't recognize.
		 */
		edac_printk(KERN_ERR, EDAC_DEVICE, "Invalid Device family code %u\n",
			    family_code);
		rc = -ENODEV;
		goto free_dev_ctl;
	}
	/*
	 * Report only CEs that happen from now on. Read the baseline before the
	 * sysfs attributes appear, so that a CE injected through them is not
	 * folded into it. A CE before the event is registered is reported with
	 * the next event.
	 */
	priv->ce_total_reported = readl(priv->baseaddr + CRAM_CE_COUNT_OFFSET);

	/*
	 * Publish the sysfs attributes only once the per-family event
	 * constants are resolved, otherwise a write from userspace during probe
	 * could start hardware scanning before this state exists.
	 */
	dci->sysfs_attributes = xsem_edac_sysfs_attributes;
	rc = edac_device_add_device(dci);
	if (rc) {
		/* edac_device_add_device() returns a bare 1 on failure, not a negative errno */
		rc = -ENODEV;
		goto free_dev_ctl;
	}

	/*
	 * Register the error event as the last step, so that nothing can fail
	 * after the callback is live and dci is never freed while the callback
	 * is registered on the probe path.
	 */
	rc = xlnx_register_event(PM_NOTIFY_CB, priv->sw_event_node_id,
				 priv->cram_ce_mask | priv->cram_ue_mask | priv->npi_ue_mask,
				 false, xsem_err_callback, dci);
	if (rc) {
		/*
		 * xlnx_register_event() returns -EACCES if the event manager
		 * driver is not probed yet. In this case, defer
		 * xsem_edac_probe().
		 */
		if (rc == -EACCES)
			rc = -EPROBE_DEFER;
		goto del_dev;
	}

	return 0;

del_dev:
	edac_device_del_device(&pdev->dev);
free_dev_ctl:
	edac_device_free_ctl_info(dci);

	return rc;
}

/**
 * xsem_edac_remove - Unbind driver from controller.
 * @pdev:	Platform device.
 */
static void xsem_edac_remove(struct platform_device *pdev)
{
	struct edac_device_ctl_info *dci = platform_get_drvdata(pdev);
	struct xsem_edac_priv *priv = dci->pvt_info;

	/*
	 * On failure the callback is already gone: the event manager was
	 * removed and dropped it, or only the firmware unregistration failed
	 * after the callback was removed.
	 */
	xlnx_unregister_event(PM_NOTIFY_CB, priv->sw_event_node_id,
			      priv->cram_ce_mask | priv->cram_ue_mask | priv->npi_ue_mask,
			      xsem_err_callback, dci);
	edac_device_del_device(&pdev->dev);
	edac_device_free_ctl_info(dci);
}

static const struct of_device_id xsem_edac_match[] = {
	{ .compatible = "xlnx,xilsem" },
	{ /* end of table */ }
};
MODULE_DEVICE_TABLE(of, xsem_edac_match);

static struct platform_driver xilinx_xilsem_edac_driver = {
	.driver = {
		.name = "xilsem-edac",
		.of_match_table = xsem_edac_match,
	},
	.probe = xsem_edac_probe,
	.remove = xsem_edac_remove,
};

module_platform_driver(xilinx_xilsem_edac_driver);

MODULE_AUTHOR("Advanced Micro Devices, Inc.");
MODULE_DESCRIPTION("Xilinx XilSEM EDAC driver");
MODULE_LICENSE("GPL");
