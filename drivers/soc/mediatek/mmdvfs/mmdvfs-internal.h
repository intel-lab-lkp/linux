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
#include <linux/kthread.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>

#include "mmdvfs-up-priv.h"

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

/* HWCCF voter configuration - Power User Definitions */
/*
 * VCP Power User Index - must match VCP firmware definition
 * Used by mtk_mmdvfs_enable_vcp() to track per-user power reference count
 */
enum mmdvfs_vcp_pwr_usr {
	VCP_PWR_USR_MMDVFS_INIT = 0,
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

/* IPI function codes used by this driver; values match VCP/MMUP firmware. */
enum mmdvfs_ipi_func {
	FUNC_MMDVFS_INIT = 0,		/* Initialize firmware-side MMDVFS */
	FUNC_MMDVFSRC_INIT = 9,	/* Initialize resource controller */
};

/**
 * struct mmdvfs_vcp_ipi_data - VCP IPI message format
 * @func: Function code
 * @idx: Index parameter
 * @opp: OPP level
 * @ack: High 32-bit of 64-bit parameter
 * @base: Low 32-bit of 64-bit parameter
 *
 * For FUNC_MMDVFS_INIT/MMDVFSRC_INIT, the 64-bit shared memory IOVA is split
 * across ack and base.
 */
struct mmdvfs_vcp_ipi_data {
	u8 func;
	u8 idx;
	u8 opp;
	u8 ack;
	u32 base;
} __packed;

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

/* Forward declarations for internal types */
struct mmdvfs_up_instance;
struct mmdvfs_up_ops;

/**
 * struct mmdvfs_ops - Platform-specific operations
 * @probe: Platform-specific probe function
 * @hw_vote: Submit frequency/voltage vote to hardware
 * @init_hw: Initialize hardware
 * @deinit_hw: Deinitialize hardware
 *
 * MT8196 implements hw_vote through the HWCCF voter.
 */
struct mmdvfs_ops {
	/* Platform-specific probe function to attach IC-related ops */
	int (*probe)(struct mmdvfs_device *mmdvfs);

	int (*hw_vote)(struct mmdvfs_device *mmdvfs, const u8 user_id, const u8 level);
	int (*init_hw)(struct mmdvfs_device *mmdvfs);
	void (*deinit_hw)(struct mmdvfs_device *mmdvfs);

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
 * @up_instances: Multiple UP instances (VCP+MMUP simultaneous support)
 * @up_count: Number of UP instances
 * @init_done: Initialization completion flag
 * @init_task: Async initialization thread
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
	/* Protects UP instance registration. */
	struct mutex lock;

	/* Multiple UP instances (VCP+MMUP simultaneous support) */
	struct mmdvfs_up_instance up_instances[MMDVFS_UP_MAX];
	u8 up_count;

	/* Shared status and control */
	bool init_done;

	/* Async initialization thread */
	struct task_struct *init_task;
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
#if IS_ENABLED(CONFIG_DEBUG_FS)
	struct dentry *debugfs_dir;
#endif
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
 * @vote_requires_up_ready: User votes require the UP backend to be ready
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
	bool vote_requires_up_ready;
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
int mmdvfs_parse_dt(struct mmdvfs_device *mmdvfs);

/* Platform-specific functions to be implemented */
extern const struct mmdvfs_ops mmdvfs_mt8196_ops;

/* Per-SoC topology data */
extern const struct mmdvfs_soc_data mmdvfs_mt8196_soc_data;

/* UP management functions (public API) */
int mmdvfs_up_register(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type);
void mmdvfs_up_unregister(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type);
struct mmdvfs_up_instance *mmdvfs_up_get_instance(struct mmdvfs_device *mmdvfs,
						  enum mmdvfs_up_type type);
const struct mmdvfs_up_ops *mmdvfs_up_get_ops(enum mmdvfs_up_type type);
void *mmdvfs_up_get_priv(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type);
int mmdvfs_up_set_priv(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type, void *priv);
int mmdvfs_up_send_ipi(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type,
		       void *ipi_data, u32 len, const bool vcp);
bool mmdvfs_up_get_cb_ready(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type);

/* Platform-specific operations */
u32 mmdvfs_get_version(void);
void *mmdvfs_get_mmup_base(phys_addr_t *pa);
void *mmdvfs_get_vcp_base(phys_addr_t *pa);
bool mmdvfs_get_mmup_sram_enable(void);
void __iomem *mmdvfs_get_mmup_sram(void);
bool mmdvfs_get_mmup_enable(void);
int mtk_mmdvfs_enable_vcp(const bool enable, const u8 idx);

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

#if IS_ENABLED(CONFIG_DEBUG_FS)
void mmdvfs_debug_init(struct mmdvfs_device *mmdvfs);
void mmdvfs_debug_exit(struct mmdvfs_device *mmdvfs);
#else
static inline void mmdvfs_debug_init(struct mmdvfs_device *mmdvfs) { }
static inline void mmdvfs_debug_exit(struct mmdvfs_device *mmdvfs) { }
#endif

/* VCP power info for debug */
int mmdvfs_vcp_get_power_info(struct mmdvfs_device *mmdvfs, int *power, int *pwr_usage);
bool mmdvfs_vcp_get_mmup_enable(struct mmdvfs_device *mmdvfs);
bool mmdvfs_vcp_get_mmup_sram_enable(struct mmdvfs_device *mmdvfs);
void mmdvfs_vcp_lock_cb_mutex(struct mmdvfs_device *mmdvfs);
void mmdvfs_vcp_unlock_cb_mutex(struct mmdvfs_device *mmdvfs);
int mmdvfs_vcp_release_init(struct mmdvfs_device *mmdvfs);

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
