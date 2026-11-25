// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 MediaTek Inc. */

#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/seq_file.h>

#include "mmdvfs-internal.h"

static const char *mmdvfs_status_rc_name(u8 id)
{
	switch (id) {
	case MMDVFS_PWR_VCORE:
		return "VCORE";
	case MMDVFS_PWR_VMM:
		return "VMM";
	case MMDVFS_PWR_VDISP:
		return "VDISP";
	default:
		return "UNKNOWN";
	}
}

static const char *mmdvfs_status_power_user_name(int id)
{
	static const char *const names[VCP_PWR_USR_NUM] = {
		[VCP_PWR_USR_MMDVFS_INIT] = "INIT",
		[VCP_PWR_USR_MMDVFS_VOTE] = "VOTE",
		[VCP_PWR_USR_MMDVFS_CCU] = "CCU",
		[VCP_PWR_USR_MMDVFS_RST] = "RST",
		[VCP_PWR_USR_MMQOS] = "MMQOS",
		[VCP_PWR_USR_CAM] = "CAM",
		[VCP_PWR_USR_IMG] = "IMG",
		[VCP_PWR_USR_PDA] = "PDA",
		[VCP_PWR_USR_SENIF] = "SENIF",
		[VCP_PWR_USR_VDEC] = "VDEC",
		[VCP_PWR_USR_VFMT] = "VFMT",
		[VCP_PWR_USR_SMI] = "SMI",
		[VCP_PWR_USR_DISP] = "DISP",
		[VCP_PWR_USR_MDP] = "MDP",
		[VCP_PWR_USR_MML] = "MML",
		[VCP_PWR_USR_VENC] = "VENC",
		[VCP_PWR_USR_JPEGDEC] = "JPEGDEC",
		[VCP_PWR_USR_JPEGENC] = "JPEGENC",
	};

	return id >= 0 && (unsigned int)id < ARRAY_SIZE(names) && names[id] ?
		       names[id] :
		       "OTHER";
}

static int mmdvfs_status_show(struct seq_file *s, void *unused)
{
	struct mmdvfs_device *mmdvfs = s->private;
	struct mmdvfs_data *data;
	int pwr_usage[VCP_PWR_USR_NUM] = {};
	int vcp_power = 0, active_power_users = 0, active_users = 0;
	int ret, rc_idx, mux_idx, user_idx, i;

	if (!mmdvfs || !mmdvfs->data) {
		seq_puts(s, "ERROR: Device not ready\n");
		return 0;
	}

	data = mmdvfs->data;
	seq_puts(s, "=== MMDVFS Status ===\n\n");
	seq_puts(s, "Version: ");
	switch (data->version) {
	case MMDVFS_VERSION_HWCCF_DVFS_VOTER:
		seq_puts(s, "HWCCF DVFS Voter\n");
		break;
	case MMDVFS_VERSION_NONE:
		seq_puts(s, "No hardware voter\n");
		break;
	default:
		seq_printf(s, "Unknown (%u)\n", data->version);
		break;
	}
	seq_printf(s, "Initialized: %s\n", data->init_done ? "yes" : "no");
	seq_printf(s, "Total: %u RCs, %u MUXes, %u Users\n", data->rc_num,
		   data->mux_num, data->user_num);

	seq_puts(s, "\n--- Power Management ---\n");
	ret = mmdvfs_vcp_get_power_info(mmdvfs, &vcp_power, pwr_usage);
	if (ret)
		seq_printf(s, "VCP Power Refcount: unavailable (%d)\n", ret);
	else
		seq_printf(s, "VCP Power Refcount: %d\n", vcp_power);
	if (!ret) {
		for (i = 0; i < VCP_PWR_USR_NUM; i++)
			if (pwr_usage[i] > 0)
				active_power_users++;
		if (active_power_users) {
			seq_printf(s, "VCP Power Users (%d active):\n",
				   active_power_users);
			for (i = 0; i < VCP_PWR_USR_NUM; i++) {
				if (pwr_usage[i] > 0)
					seq_printf(s, "  [%2d] %s: %d\n", i,
						   mmdvfs_status_power_user_name(i),
						   pwr_usage[i]);
			}
		}
	}

	seq_puts(s, "\n--- Active Users (level > 0) ---\n");
	for (user_idx = 0; user_idx < data->user_num; user_idx++) {
		struct mmdvfs_user *user = &data->user[user_idx];
		struct mmdvfs_mux *mux;

		if (user->level == 0 || user->level == 0xff ||
		    user->mux >= data->mux_num)
			continue;
		mux = &data->mux[user->mux];
		if (mux->rc >= data->rc_num)
			continue;
		seq_printf(s, "User[%2u] %-20s RC=%s MUX=%s lvl=%u\n", user->id,
			   user->name ?: "(null)",
			   mmdvfs_status_rc_name(data->rc[mux->rc].id),
			   mux->name ?: "(null)", user->level);
		active_users++;
	}
	if (!active_users)
		seq_puts(s, "(No active users)\n");
	else
		seq_printf(s, "Total: %d active users\n", active_users);

	seq_puts(s, "\n--- Resource Controllers ---\n");
	for (rc_idx = 0; rc_idx < data->rc_num; rc_idx++) {
		struct mmdvfs_rc *rc = &data->rc[rc_idx];
		int mux_count = 0;
		u8 freq_num = 0;

		for (mux_idx = 0; mux_idx < data->mux_num; mux_idx++) {
			struct mmdvfs_mux *mux = &data->mux[mux_idx];

			if (mux->rc != rc_idx)
				continue;
			mux_count++;
			if (!freq_num)
				freq_num = mux->freq_num;
		}
		seq_printf(s, "RC[%u] %s (freq_num=%u, muxes=%u)\n", rc->id,
			   mmdvfs_status_rc_name(rc->id), freq_num, mux_count);

		for (mux_idx = 0; mux_idx < data->mux_num; mux_idx++) {
			struct mmdvfs_mux *mux = &data->mux[mux_idx];
			int user_count = 0;

			if (mux->rc != rc_idx)
				continue;
			for (user_idx = 0; user_idx < data->user_num;
			     user_idx++)
				if (data->user[user_idx].mux == mux_idx)
					user_count++;
			seq_printf(s, "  +- MUX[%u] %s (users=%u)\n", mux->id,
				   mux->name ?: "(null)", user_count);
			for (user_idx = 0; user_idx < data->user_num;
			     user_idx++) {
				struct mmdvfs_user *user =
					&data->user[user_idx];

				if (user->mux != mux_idx)
					continue;
				seq_printf(s,
					   "     |-- User[%2u] %s (level=%u)\n",
					   user->id, user->name ?: "(null)",
					   user->level);
			}
		}
		seq_puts(s, "\n");
	}

	return 0;
}

DEFINE_SHOW_ATTRIBUTE(mmdvfs_status);

void mmdvfs_debug_init(struct mmdvfs_device *mmdvfs)
{
	struct dentry *dir, *file;

	dir = debugfs_create_dir("mtk_mmdvfs", NULL);
	if (IS_ERR_OR_NULL(dir))
		return;

	file = debugfs_create_file("status", 0444, dir, mmdvfs,
				   &mmdvfs_status_fops);
	if (IS_ERR_OR_NULL(file)) {
		debugfs_remove(dir);
		return;
	}

	mmdvfs->debugfs_dir = dir;
}

void mmdvfs_debug_exit(struct mmdvfs_device *mmdvfs)
{
	debugfs_remove_recursive(mmdvfs->debugfs_dir);
	mmdvfs->debugfs_dir = NULL;
}
