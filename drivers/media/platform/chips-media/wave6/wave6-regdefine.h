/* SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause) */
/*
 * Wave6 series multi-standard codec IP - wave6 register definitions
 *
 * Copyright (C) 2026 CHIPS&MEDIA INC
 */

#ifndef __WAVE6_REGDEFINE_H__
#define __WAVE6_REGDEFINE_H__

#include <linux/bitfield.h>
#include <linux/bits.h>

enum wave6_command {
	W6_CMD_INIT_VPU		= BIT(0),
	W6_CMD_WAKEUP_VPU	= BIT(1),
	W6_CMD_SLEEP_VPU	= BIT(2),
	W6_CMD_INIT_WORK_BUF	= BIT(12),
};

#define W6_REG_BASE	0x00000000

#define W6_VPU_VCPU_CUR_PC				(W6_REG_BASE + 0x0004)
#define W6_VPU_HOST_INT_REQ				(W6_REG_BASE + 0x0038)
#define		HOST_INT_REQ_ON				BIT(0)
#define W6_VPU_REMAP_CTRL_GB				(W6_REG_BASE + 0x0060)
#define		REMAP_CTRL_ON				BIT(31)
#define		REMAP_CTRL_INDEX(x)			FIELD_PREP(GENMASK(15, 12), (x))
#define		REMAP_CTRL_PAGE_SIZE_ON			BIT(11)
#define		REMAP_CTRL_PAGE_SIZE(x)			FIELD_PREP(GENMASK(8, 0), ((x) >> 12))
#define W6_VPU_REMAP_VADDR_GB				(W6_REG_BASE + 0x0064)
#define W6_VPU_REMAP_PADDR_GB				(W6_REG_BASE + 0x0068)
#define W6_VPU_REMAP_CORE_START_GB			(W6_REG_BASE + 0x006C)
#define		REMAP_CORE_START_ON			BIT(0)
#define W6_VPU_BUSY_STATUS				(W6_REG_BASE + 0x0070)
#define		BUSY_STATUS_SET				BIT(0)
#define W6_VPU_RET_PRODUCT_CODE				(W6_REG_BASE + 0x0094)

/* COMMON */
#define W6_COMMAND_GB					(W6_REG_BASE + 0x104)
#define W6_COMMAND					(W6_REG_BASE + 0x200)
#define W6_CMD_INIT_VPU_SEC_AXI_BASE_CORE0		(W6_REG_BASE + 0x364)
#define W6_CMD_INIT_VPU_SEC_AXI_SIZE_CORE0		(W6_REG_BASE + 0x368)
#define W6_CMD_SET_WORK_BUF_ADDR			(W6_REG_BASE + 0x5F0)
#define W6_CMD_SET_WORK_BUF_SIZE			(W6_REG_BASE + 0x5F4)
#define		SET_WORK_BUF_SIZE_ACK			0
#define W6_RET_SUCCESS					(W6_REG_BASE + 0x208)
#define W6_RET_FAIL_REASON				(W6_REG_BASE + 0x20C)

#endif /* __WAVE6_REGDEFINE_H__ */
