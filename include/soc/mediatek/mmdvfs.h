/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 MediaTek Inc.
 *
 * MediaTek MMDVFS (Multimedia Dynamic Voltage and Frequency Scaling) API
 */

#ifndef MTK_MMDVFS_H
#define MTK_MMDVFS_H

#include <linux/errno.h>
#include <linux/io.h>
#include <linux/types.h>

enum mmdvfs_version_type {
	MMDVFS_VERSION_NONE = 0,
	MMDVFS_VERSION_HWCCF_DVFS_VOTER = 1,
};

enum {
	VCP_PWR_USR_MMDVFS_INIT,
	VCP_PWR_USR_MMDVFS_RESERVED1,
	VCP_PWR_USR_MMDVFS_RESERVED2,
	VCP_PWR_USR_MMDVFS_VOTE,
	VCP_PWR_USR_MMDVFS_CCU,
	VCP_PWR_USR_MMDVFS_RST,
	VCP_PWR_USR_MMQOS,
	VCP_PWR_USR_CAM,
	VCP_PWR_USR_IMG,
	VCP_PWR_USR_PDA,
	VCP_PWR_USR_SENIF,
	VCP_PWR_USR_VDEC,
	VCP_PWR_USR_VFMT,
	VCP_PWR_USR_SMI,
	VCP_PWR_USR_DISP,
	VCP_PWR_USR_MDP,
	VCP_PWR_USR_MML,
	VCP_PWR_USR_VENC,
	VCP_PWR_USR_JPEGDEC,
	VCP_PWR_USR_JPEGENC,
	VCP_PWR_USR_NUM
};

#if IS_REACHABLE(CONFIG_MTK_MMDVFS)
int mtk_mmdvfs_enable_vcp(const bool enable, const u8 idx);
u32 mmdvfs_get_version(void);
void *mmdvfs_get_mmup_base(phys_addr_t *pa);
void *mmdvfs_get_vcp_base(phys_addr_t *pa);
bool mmdvfs_get_mmup_sram_enable(void);
void __iomem *mmdvfs_get_mmup_sram(void);
bool mmdvfs_get_mmup_enable(void);
#else

static inline int mtk_mmdvfs_enable_vcp(const bool enable, const u8 idx)
{
	return -ENODEV;
}

static inline u32 mmdvfs_get_version(void)
{
	return MMDVFS_VERSION_NONE;
}

static inline void *mmdvfs_get_mmup_base(phys_addr_t *pa)
{
	return NULL;
}

static inline void *mmdvfs_get_vcp_base(phys_addr_t *pa)
{
	return NULL;
}

static inline bool mmdvfs_get_mmup_sram_enable(void)
{
	return false;
}

static inline void __iomem *mmdvfs_get_mmup_sram(void)
{
	return NULL;
}

static inline bool mmdvfs_get_mmup_enable(void)
{
	return false;
}
#endif

#endif /* MTK_MMDVFS_H */
