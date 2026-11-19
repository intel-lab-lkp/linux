/* SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause) */
/*
 * Wave6 series multi-standard codec IP - product config definitions
 *
 * Copyright (C) 2026 CHIPS&MEDIA INC
 */

#ifndef __WAVE6_VPUCONFIG_H__
#define __WAVE6_VPUCONFIG_H__

#define WAVE617_CODE	0x6170
#define WAVE627_CODE	0x6270
#define WAVE633_CODE	0x6330
#define WAVE637_CODE	0x6370
#define WAVE663_CODE	0x6630
#define WAVE677_CODE	0x6670

#define W6_VPU_MAX_NUM_CORE		4
#define MAX_NUM_INSTANCE		32

#define W6_MAX_PIC_STRIDE		(4096 * 4)
#define W6_PIC_STRIDE_ALIGNMENT		32
#define W6_FBC_BUF_ALIGNMENT		32
#define W6_DEC_BUF_ALIGNMENT		32
#define W6_DEF_DEC_PIC_WIDTH		720
#define W6_DEF_DEC_PIC_HEIGHT		480
#define W6_MIN_DEC_PIC_WIDTH		64
#define W6_MIN_DEC_PIC_HEIGHT		64
#define W6_MAX_DEC_PIC_WIDTH		4096
#define W6_MAX_DEC_PIC_HEIGHT		4096
#define W6_DEC_PIC_SIZE_STEP		1

#define W6_VPU_POLL_DELAY_US		10
#define W6_VPU_POLL_TIMEOUT		300000
#define W6_BOOT_WAIT_TIMEOUT		10000
#define W6_VPU_TIMEOUT			6000
#define W6_VPU_TIMEOUT_CYCLE_COUNT	(8000000 * 4 * 4)

#define HOST_ENDIAN			VDI_128BIT_LITTLE_ENDIAN
#define VPU_STREAM_ENDIAN		HOST_ENDIAN
#define VPU_SOURCE_ENDIAN		HOST_ENDIAN

#define W6_MAX_REMAP_PAGE_SIZE		(1024 * 1024)
#define W6_MAX_CODE_BUF_SIZE		(4 * 1024 * 1024)
#define W6_CODE_BUF_SIZE		(1 * 1024 * 1024)
#define W6_EXTRA_CODE_BUF_SIZE		(256 * 1024)
#define W6_TEMPBUF_SIZE			(3 * 1024 * 1024)
#define W637DEC_WORKBUF_SIZE		(2 * 512 * 1024)
#define W637DEC_WORKBUF_SIZE_FOR_CQ	(3 * 512 * 1024)

static inline bool wave6_is_product_w_series(u32 code)
{
	return code == WAVE617_CODE || code == WAVE627_CODE ||
	       code == WAVE633_CODE || code == WAVE637_CODE ||
	       code == WAVE663_CODE || code == WAVE677_CODE;
}

#endif /* __WAVE6_VPUCONFIG_H__ */
