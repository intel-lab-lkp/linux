/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 MediaTek Inc.
 *
 * MediaTek MMDVFS VCP/MMUP Shared Memory Layout
 */

#ifndef __MMDVFS_VCP_MEMORY_H
#define __MMDVFS_VCP_MEMORY_H

/*
 * Shared Memory Register Offsets
 *
 * Base address is obtained via mtk_vcp_ops.vcp_get_mem_virt()
 * Usage: writel(val, mem_base + MEM_VOTE_OPP_PWR(idx));
 *
 * These offsets match the VCP firmware memory layout exactly.
 */

/* Control and sync registers */
#define MEM_LOG_FLAG			0x0
#define MEM_FREERUN			0x4
#define MEM_VSRAM_VOL			0x8

/* IPI sync registers - used for VCP/MMUP communication */
#define MEM_IPI_SYNC_FUNC		0xC
#define MEM_IPI_SYNC_DATA		0x10
#define MEM_VMRC_LOG_FLAG		0x14

/* AVS aging/fresh count registers - 2 users (CAM, VDE/IMG) */
#define MEM_AGING_CNT(x)		(0x20 + 0x4 * (x))
#define MEM_AGING_CNT_COUNT		2
#define MEM_FRESH_CNT(x)		(0x28 + 0x4 * (x))

/*
 * Firmware-owned control slots. Linux initializes them to MAX_OPP so the
 * firmware treats them as inactive; RFC v1 does not expose an AP control API
 * for these slots.
 */
#define MEM_FW_RSVD_OPP_PWR(x)		(0x30 + 0x4 * (x))
#define MEM_FW_RSVD_OPP_PWR_COUNT	4
#define MEM_VOTE_OPP_PWR(x)		(0x40 + 0x4 * (x))

/* User OPP registers - 14 users */
#define MEM_VOTE_OPP_USR(x)		(0x50 + 0x4 * (x))
#define MEM_VOTE_OPP_USR_COUNT		14

/* Low power and VMM ceiling control */
#define MEM_LP_MODE			0x88
#define MEM_VMM_CEIL_ENABLE		0x8C

/* Clock mux control */
#define MEM_CLKMUX_ENABLE		0x90
#define MEM_CLKMUX_ENABLE_DONE		0x94
#define MEM_VMM_EFUSE_LOW		0x98
#define MEM_VMM_EFUSE_HIGH		0x9C

/* VMM OPP voltage and VDISP AVS step - 8 levels */
#define MEM_VMM_OPP_VOLT(x)		(0xA0 + 0x4 * (x))
#define MEM_VDISP_AVS_STEP(x)		(0xC0 + 0x4 * (x))

/* Profile and exception registers */
#define MEM_PROFILE_TIMES		0xE0
#define MEM_VCP_EXC_SEC			0xE4
#define MEM_VCP_EXC_USEC		0xE8
#define MEM_VCP_EXC_VAL			0xEC

/* User OPP timestamp and value - 32 users */
#define MEM_USR_OPP_SEC(x)		(0xF0 + 0x4 * (x))
#define MEM_USR_OPP_USEC(x)		(0x170 + 0x4 * (x))
#define MEM_USR_OPP(x)			(0x1F0 + 0x4 * (x))
#define MEM_USR_FREQ(x)			(0x270 + 0x4 * (x))

/* Mux OPP registers - 16 muxes */
#define MEM_MUX_OPP_SEC(x)		(0x2F0 + 0x4 * (x))
#define MEM_MUX_OPP_USEC(x)		(0x330 + 0x4 * (x))
#define MEM_MUX_OPP(x)			(0x370 + 0x4 * (x))
#define MEM_MUX_MIN(x)			(0x3B0 + 0x4 * (x))
#define MEM_FW_RSVD_CLK(x)		(0x3F0 + 0x4 * (x))

/* Power domain status - 4 domains */
#define MEM_PWR_OPP_SEC(x)		(0x430 + 0x4 * (x))
#define MEM_PWR_OPP_USEC(x)		(0x440 + 0x4 * (x))
#define MEM_PWR_OPP(x)			(0x450 + 0x4 * (x))
#define MEM_PWR_CUR_GEAR(x)		(0x460 + 0x4 * (x))
#define MEM_FW_RSVD_VOL(x)		(0x470 + 0x4 * (x))

/* VMM buck control */
#define MEM_VMM_BUCK_ON			0x480

/* Power domain total time - 4 domains * 8 OPP levels, u64 */
#define MEM_PWR_TOTAL_TIME(x, y)	(0x484 + 0x40 * (x) + 0x8 * (y))

/* Mux callback registers */
#define MEM_MUX_CB_MUX_OPP		0x584
#define MEM_MUX_CB_SEC			0x588
#define MEM_MUX_CB_USEC			0x58C
#define MEM_MUX_CB_END_SEC		0x590
#define MEM_MUX_CB_END_USEC		0x594

/* SRAM offset */
#define MEM_SRAM_OFFSET			0xFFC

#endif /* __MMDVFS_VCP_MEMORY_H */
