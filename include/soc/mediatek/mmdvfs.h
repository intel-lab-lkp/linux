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
	CCU_PWR_USR_MMDVFS,
	CCU_PWR_USR_IMG,
	CCU_PWR_USR_NUM
};

#if IS_ENABLED(CONFIG_MTK_MMDVFS) && IS_ENABLED(CONFIG_MTK_VCP_RPROC)
int mtk_mmdvfs_enable_ccu(const bool enable, const u8 idx);
int mtk_mmdvfs_camera_notify(const bool enable);
int mtk_mmdvfs_camsv_dc_enable(const u8 idx, const bool enable);
int mtk_mmdvfs_genpd_notify(const u8 idx, const bool enable);
int mtk_mmdvfs_set_avs(const u8 idx, const u32 aging, const u32 fresh);
int mmdvfs_set_lp_mode(bool lp_mode);
u32 mmdvfs_get_version(void);
#else

static inline int mtk_mmdvfs_enable_ccu(const bool enable, const u8 idx)
{
	return -EOPNOTSUPP;
}

static inline int mtk_mmdvfs_camera_notify(const bool enable)
{
	return 0;
}

static inline int mtk_mmdvfs_camsv_dc_enable(const u8 idx, const bool enable)
{
	return 0;
}

static inline int mtk_mmdvfs_genpd_notify(const u8 idx, const bool enable)
{
	return 0;
}

static inline int mtk_mmdvfs_set_avs(const u8 idx, const u32 aging, const u32 fresh)
{
	return 0;
}

static inline int mmdvfs_set_lp_mode(bool lp_mode)
{
	return -EOPNOTSUPP;
}

static inline u32 mmdvfs_get_version(void)
{
	return MMDVFS_VERSION_NONE;
}
#endif

#endif /* MTK_MMDVFS_H */
