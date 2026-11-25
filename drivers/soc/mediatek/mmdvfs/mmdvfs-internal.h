/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 MediaTek Inc.
 *
 * MediaTek MMDVFS (MultiMedia Dynamic Voltage and Frequency Scaling) Driver
 */

#ifndef __MMDVFS_H__
#define __MMDVFS_H__

#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/platform_device.h>

struct dentry;

#define MMDVFS_MAX_LEVELS		8
#define MMDVFS_MAX_USERS		64
#define MMDVFS_MAX_MUXES		16
#define MMDVFS_MAX_RCS			4

/* MMDVFS voting mechanism types */
enum mmdvfs_version_type {
	MMDVFS_VERSION_NONE = 0,		/* No hardware voter */
	MMDVFS_VERSION_HWCCF_DVFS_VOTER = 1,	/* HWCCF DVFS voter */
};

#define MAX_OPP				8

/* MMDVFS RC domains */
enum mmdvfs_rc_domain {
	MMDVFS_PWR_VCORE = 0,  /* PWR_MMDVFS_VCORE */
	MMDVFS_PWR_VMM   = 1,  /* PWR_MMDVFS_VMM */
	MMDVFS_PWR_VDISP = 2,  /* PWR_MMDVFS_VDISP */
	MMDVFS_PWR_NUM   = 3   /* PWR_MMDVFS_NUM */
};

/**
 * struct mmdvfs_rc - Resource Controller
 * @id: RC identifier
 * @pa: Physical address base
 * @level_num: Number of supported levels
 * @rc_base: Virtual address base (mapped from pa)
 */
struct mmdvfs_rc {
	u8 id;
	u32 pa;
	u8 level_num;
	void __iomem *rc_base;
};

/**
 * struct mmdvfs_mux - Multiplexer
 * @id: MUX identifier
 * @rc: Associated RC id
 * @pos: Position in RC
 * @shift: Bit shift for this mux in registers
 * @hwccf: HWCCF voter register offsets and update bit
 * @name: MUX name
 * @freq: Frequency table for each level
 * @freq_num: Actual number of frequencies in freq array (from OPP table)
 * @lock: Serialize updates for this MUX
 */
struct mmdvfs_mux {
	u8 id;
	u8 rc;
	u8 pos;
	u8 shift;
	struct {
		u32 hwv_set_ofs;
		u32 hwv_clr_ofs;
		u32 hwv_sta_ofs;
		u32 hwv_upd_ofs;
		u8 hwv_upd_id;
	} hwccf;
	const char *name;
	u64 freq[MMDVFS_MAX_LEVELS];
	u8 freq_num;
	/* Protects this mux vote state. */
	struct mutex lock;
};

/**
 * struct mmdvfs_user - MMDVFS User/Client
 * @id: User identifier
 * @name: User name (e.g., "CAM", "DISP")
 * @mux: Associated MUX id
 * @level: Current level
 * @clk_hw: Clock hardware structure
 * @clk: Clock pointer
 * @mmdvfs: MMDVFS device reference
 */
struct mmdvfs_user {
	u8 id;
	const char *name;
	u8 mux;
	u8 level;
	struct clk_hw clk_hw;
	struct clk *clk;
	struct mmdvfs_device *mmdvfs;
};

/**
 * struct mmdvfs_hwccf_voter_priv - HWCCF DVFS Voter specific data
 * @hwccf_voter_support: HWCCF voter support flag
 * @step_idx: Step index
 * @dpsw_thr: DPSW threshold
 * @mmdvfs: MMDVFS device reference
 * @genpd_wq: GenPD workqueue
 */
struct mmdvfs_hwccf_voter_priv {
	bool hwccf_voter_support;
	u8 step_idx;
	int dpsw_thr;
	struct mmdvfs_device *mmdvfs;
	struct workqueue_struct *genpd_wq;
};

/**
 * struct mmdvfs_ops - Platform-specific operations
 * @probe: Platform-specific probe function
 * @hw_vote: Submit frequency/voltage vote to hardware
 * @get_current_level: Get current hardware level
 * @init_hw: Initialize hardware
 * @deinit_hw: Deinitialize hardware
 * @suspend_prepare: Prepare for suspend
 * @post_suspend: Post-suspend cleanup
 * @camera_notify: Camera power notification
 * @genpd_notify: Generic power domain notification
 * @set_avs: Set AVS (Adaptive Voltage Scaling) parameters
 * @camsv_dc_enable: Enable/disable CAMSV DC mode
 *
 * MT8196 implements hw_vote through the HWCCF voter.
 */
struct mmdvfs_ops {
	/* Platform-specific probe function to attach IC-related ops */
	int (*probe)(struct mmdvfs_device *mmdvfs);

	int (*hw_vote)(struct mmdvfs_device *mmdvfs, const u8 user_id, const u8 level);
	int (*get_current_level)(struct mmdvfs_device *mmdvfs, u32 pwr_id);
	int (*dvfsrc_rg_dump)(struct mmdvfs_device *mmdvfs);
	int (*dvfsrc_record_dump)(struct mmdvfs_device *mmdvfs);
	int (*init_hw)(struct mmdvfs_device *mmdvfs);
	void (*deinit_hw)(struct mmdvfs_device *mmdvfs);

	/* Power management operations */
	void (*suspend_prepare)(struct mmdvfs_device *mmdvfs);
	void (*post_suspend)(struct mmdvfs_device *mmdvfs);

	/* HWCCF DVFS voter - Extended operations */
	int (*camera_notify)(struct mmdvfs_device *mmdvfs, bool enable);
	int (*genpd_notify)(struct mmdvfs_device *mmdvfs, u8 idx, bool enable);
	int (*set_avs)(struct mmdvfs_device *mmdvfs, u8 idx, u32 aging, u32 fresh);
	int (*camsv_dc_enable)(struct mmdvfs_device *mmdvfs, u8 idx, bool enable);
};

/**
 * struct mmdvfs_data - Main MMDVFS data structure
 * @dev: Device pointer
 * @rc: Array of Resource Controllers
 * @mux: Array of Multiplexers
 * @user: Array of Users
 * @ops: Platform-specific operations
 * @version: Hardware voting mechanism
 * @platform_data: Platform-specific private data
 * @rc_num: Number of RCs
 * @mux_num: Number of MUXes
 * @user_num: Number of Users
 * @lock: Device-wide mutex for synchronization
 * @hwccf_voter_priv: HWCCF DVFS Voter private data (dynamically allocated)
 * @init_done: Initialization completion flag
 * @pm_notifier: Suspend/resume notifier
 * @pm_suspended: Whether system suspend is in progress
 */
struct mmdvfs_data {
	struct device *dev;
	struct mmdvfs_rc *rc;
	struct mmdvfs_mux *mux;
	struct mmdvfs_user *user;
	const struct mmdvfs_ops *ops;
	enum mmdvfs_version_type version;
	void *platform_data;
	u8 rc_num;
	u8 mux_num;
	u8 user_num;
	/* Protects device-wide state. */
	struct mutex lock;

	/* Hardware-specific private data (dynamically allocated) */
	struct mmdvfs_hwccf_voter_priv *hwccf_voter_priv;

	/* Shared status and control */
	bool init_done;

	/* PM notifier for suspend/resume handling */
	struct notifier_block pm_notifier;
	bool pm_suspended;

};

/**
 * struct mmdvfs_device - MMDVFS device structure
 * @dev: Device pointer
 * @data: MMDVFS data
 * @clk_data: Clock provider data
 */
struct mmdvfs_device {
	struct device *dev;
	struct mmdvfs_data *data;
	struct clk_hw_onecell_data *clk_data;
};

/* Helper macros */
#define to_mmdvfs_user(hw) container_of(hw, struct mmdvfs_user, clk_hw)

/**
 * struct mmdvfs_soc_data - Per-SoC topology and configuration data
 * @rc_table: Array of RC (Resource Controller) configurations
 * @rc_num: Number of RCs in this SoC
 * @mux_table: Array of MUX (Multiplexer) configurations
 * @mux_num: Number of MUXes in this SoC
 * @user_table: Array of User/Client configurations
 * @user_num: Number of Users in this SoC
 * @version: MMDVFS voting mechanism
 *
 * This structure defines the per-SoC topology statically in code.
 * Allocated and configured by each per-SoC driver file.
 */
struct mmdvfs_soc_data {
	const struct mmdvfs_rc *rc_table;
	u8 rc_num;
	const struct mmdvfs_mux *mux_table;
	u8 mux_num;
	const struct mmdvfs_user *user_table;
	u8 user_num;
	enum mmdvfs_version_type version;
};

/**
 * struct mmdvfs_platform_data - Platform-specific data for device match table
 * @soc_data: SoC topology and configuration data
 * @ops: Platform-specific operations
 *
 * This structure is used in of_device_id match table to associate
 * compatible strings with their corresponding SoC data and operations.
 */
struct mmdvfs_platform_data {
	const struct mmdvfs_soc_data *soc_data;
	const struct mmdvfs_ops *ops;
};

/* Core functions */
int mmdvfs_register_clocks(struct mmdvfs_device *mmdvfs);
void mmdvfs_unregister_clocks(struct mmdvfs_device *mmdvfs);
int mmdvfs_parse_dt(struct mmdvfs_device *mmdvfs);

/* Platform-specific functions to be implemented */
extern const struct mmdvfs_ops mmdvfs_mt8196_ops;

/* Per-SoC topology data */
extern const struct mmdvfs_soc_data mmdvfs_mt8196_soc_data;

/* Platform-specific operations */
u32 mmdvfs_get_version(void);
int mtk_mmdvfs_enable_ccu(const bool enable, const u8 idx);
int mtk_mmdvfs_camera_notify(bool enable);
int mtk_mmdvfs_camsv_dc_enable(const u8 idx, const bool enable);
int mtk_mmdvfs_genpd_notify(u8 idx, bool enable);
int mtk_mmdvfs_set_avs(u8 idx, u32 aging, u32 fresh);
int mmdvfs_set_lp_mode(bool enable);

/* Utility functions */
static inline bool mmdvfs_is_valid_user_id(u8 user_id)
{
	return user_id < MMDVFS_MAX_USERS;
}

static inline bool mmdvfs_is_valid_level(u8 level)
{
	return level < MMDVFS_MAX_LEVELS;
}

static inline bool mmdvfs_is_valid_rc_id(u8 rc_id)
{
	return rc_id < MMDVFS_MAX_RCS;
}

static inline bool mmdvfs_is_valid_mux_id(u8 mux_id)
{
	return mux_id < MMDVFS_MAX_MUXES;
}

/* Logging macros */
#define mmdvfs_dbg(dev, fmt, args...) \
	dev_dbg(dev, "[mmdvfs] " fmt, ##args)
#define mmdvfs_info(dev, fmt, args...) \
	dev_info(dev, "[mmdvfs] " fmt, ##args)
#define mmdvfs_warn(dev, fmt, args...) \
	dev_warn(dev, "[mmdvfs] " fmt, ##args)
#define mmdvfs_err(dev, fmt, args...) \
	dev_err(dev, "[mmdvfs] " fmt, ##args)

#endif /* __MMDVFS_H__ */
