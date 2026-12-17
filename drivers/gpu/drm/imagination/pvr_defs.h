/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright (c) 2023 Imagination Technologies Ltd. */

#ifndef PVR_DEFS_H
#define PVR_DEFS_H

#include "pvr_rogue_cr_defs.h"

#include <linux/bitops.h>
#include <linux/sizes.h>

#define PVR_FW_MAX_NUM_OSIDS (8U)
#define PVR_FW_HOST_DRIVER_ID (0U)
#define PVR_FW_GUEST_DRIVER_ID_START (1U)

#define PVR_FW_THREAD_0 (0U)
#define PVR_FW_THREAD_1 (1U)

#define PVR_GET_CACHE_LINE_SIZE(x) ((((s32)(x)) > 0) ? ((x) / 8) : (0))

#define PVR_MAX_HW_GEOM_FRAG_CONTEXTS 2U

#define ROGUE_CR_SOFT_RESET_DUST_n_CORE_EN    \
	(ROGUE_CR_SOFT_RESET_DUST_A_CORE_EN | \
	 ROGUE_CR_SOFT_RESET_DUST_B_CORE_EN | \
	 ROGUE_CR_SOFT_RESET_DUST_C_CORE_EN | \
	 ROGUE_CR_SOFT_RESET_DUST_D_CORE_EN | \
	 ROGUE_CR_SOFT_RESET_DUST_E_CORE_EN | \
	 ROGUE_CR_SOFT_RESET_DUST_F_CORE_EN | \
	 ROGUE_CR_SOFT_RESET_DUST_G_CORE_EN | \
	 ROGUE_CR_SOFT_RESET_DUST_H_CORE_EN)

/* SOFT_RESET Rascal and DUSTs bits */
#define ROGUE_CR_SOFT_RESET_RASCALDUSTS_EN    \
	(ROGUE_CR_SOFT_RESET_RASCAL_CORE_EN | \
	 ROGUE_CR_SOFT_RESET_DUST_n_CORE_EN)

/* SOFT_RESET steps as defined in the TRM */
#define ROGUE_S7_SOFT_RESET_DUSTS (ROGUE_CR_SOFT_RESET_DUST_n_CORE_EN)

#define ROGUE_S7_SOFT_RESET_JONES                                 \
	(ROGUE_CR_SOFT_RESET_PM_EN | ROGUE_CR_SOFT_RESET_VDM_EN | \
	 ROGUE_CR_SOFT_RESET_ISP_EN)

#define ROGUE_S7_SOFT_RESET_JONES_ALL                             \
	(ROGUE_S7_SOFT_RESET_JONES | ROGUE_CR_SOFT_RESET_BIF_EN | \
	 ROGUE_CR_SOFT_RESET_SLC_EN | ROGUE_CR_SOFT_RESET_GARTEN_EN)

#define ROGUE_S7_SOFT_RESET2                                                  \
	(ROGUE_CR_SOFT_RESET2_BLACKPEARL_EN | ROGUE_CR_SOFT_RESET2_PIXEL_EN | \
	 ROGUE_CR_SOFT_RESET2_CDM_EN | ROGUE_CR_SOFT_RESET2_VERTEX_EN)

#define PVR_BIF_PM_PHYSICAL_PAGE_SIZE SZ_4K
#define PVR_BIF_PM_PHYSICAL_PAGE_ALIGNSHIFT __ffs(PVR_BIF_PM_PHYSICAL_PAGE_SIZE)

#define PVR_BIF_PM_VIRTUAL_PAGE_SIZE SZ_16K
#define PVR_BIF_PM_VIRTUAL_PAGE_ALIGNSHIFT __ffs(PVR_BIF_PM_VIRTUAL_PAGE_SIZE)

#define ROGUE_BIF_PM_FREELIST_BASE_ADDR_ALIGNSIZE (16U)

/*
 * To get the number of required Dusts, divide the number of
 * clusters by 2 and round up
 */
#define PVR_REQ_NUM_DUSTS(CLUSTERS) (((CLUSTERS) + 1U) / 2U)

/*
 * To get the number of required Bernado/Phantom(s), divide
 * the number of clusters by 4 and round up
 */
#define PVR_REQ_NUM_PHANTOMS(CLUSTERS) (((CLUSTERS) + 3U) / 4U)
#define PVR_REQ_NUM_BERNADOS(CLUSTERS) (((CLUSTERS) + 3U) / 4U)
#define PVR_REQ_NUM_BLACKPEARLS(CLUSTERS) (((CLUSTERS) + 3U) / 4U)

/*
 * FW MMU contexts
 */
#define PVR_MMU_CONTEXT_MAPPING_FWPRIV (0x0) /* FW code/private data */
#define PVR_MMU_CONTEXT_MAPPING_FWIF (0x0) /* Host/FW data */

#define PVR_CR_REPEAT_X(REG, N) \
	((REG##_REPEAT_BASE) + (N) * (REG##_REPEAT_OFFSET))

#define ROGUE_MAX_COMPUTE_SHARED_REGISTERS (2 * 1024)
#define ROGUE_MAX_VERTEX_SHARED_REGISTERS 1024
#define ROGUE_MAX_PIXEL_SHARED_REGISTERS 1024
#define ROGUE_CSRM_LINE_SIZE_IN_DWORDS (64 * 4 * 4)

#define ROGUE_CDMCTRL_USC_COMMON_SIZE_ALIGNSIZE 64
#define ROGUE_CDMCTRL_USC_COMMON_SIZE_UPPER 256

/*
 * The maximum amount of local memory which can be allocated by a single kernel
 * (in dwords/32-bit registers).
 *
 * ROGUE_CDMCTRL_USC_COMMON_SIZE_ALIGNSIZE is in bytes so we divide by four.
 */
#define ROGUE_MAX_PER_KERNEL_LOCAL_MEM_SIZE_REGS    \
	((ROGUE_CDMCTRL_USC_COMMON_SIZE_ALIGNSIZE * \
	  ROGUE_CDMCTRL_USC_COMMON_SIZE_UPPER) >> 2)

/* MList entry stride in bytes */
#define PVR_MLIST_ENTRY_STRIDE 4U

/* VCE, TE and Alist */
#define PVR_NUM_PM_ADDRESS_SPACES 3U

#endif /* PVR_DEFS_H */
