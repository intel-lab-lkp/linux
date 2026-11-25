// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 MediaTek Inc.
 *
 * MediaTek MMDVFS Clock Provider
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/clkdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "mmdvfs-internal.h"

/* clkdev uses a 16-byte con_id buffer, including the trailing NUL. */
#define MMDVFS_CLKDEV_CON_ID_MAX	16

static const char *mmdvfs_get_clkdev_name(const char *name, char *buf, size_t size)
{
	if (strlen(name) < MMDVFS_CLKDEV_CON_ID_MAX)
		return name;

	return NULL;
}

/*
 * mmdvfs_set_rate - Set operating frequency for a multimedia clock
 * @hw: Clock hardware handle
 * @rate: Requested frequency in Hz
 * @parent_rate: Parent clock frequency (unused)
 *
 * Return: 0 on success, negative error code on failure
 */
static int mmdvfs_set_rate(struct clk_hw *hw, unsigned long rate,
			   unsigned long parent_rate)
{
	struct mmdvfs_user *user = to_mmdvfs_user(hw);
	struct mmdvfs_device *mmdvfs;
	struct mmdvfs_data *data;
	struct mmdvfs_mux *mux;
	struct mmdvfs_rc *rc;
	u8 level = 0;
	int i, ret = 0;

	if (!user) {
		pr_err("mmdvfs: Invalid user reference\n");
		return -EINVAL;
	}

	mmdvfs = user->mmdvfs;
	if (!mmdvfs || !mmdvfs->data) {
		pr_err("mmdvfs: Invalid device reference for user %s\n",
		       user->name ?: "unknown");
		return -EINVAL;
	}

	data = mmdvfs->data;

	if (!data->init_done)
		return -EPROBE_DEFER;

	if (!mmdvfs_is_valid_user_id(user->id) ||
	    !mmdvfs_is_valid_mux_id(user->mux)) {
		mmdvfs_err(mmdvfs->dev, "Invalid user config: id=%d, mux=%d\n",
			   user->id, user->mux);
		return -EINVAL;
	}

	if (rate == 0) {
		mmdvfs_dbg(mmdvfs->dev, "Zero rate request for user %s\n",
			   user->name);
		return 0;
	}

	mux = &data->mux[user->mux];
	if (!mmdvfs_is_valid_rc_id(mux->rc)) {
		mmdvfs_err(mmdvfs->dev, "Invalid mux config: rc=%d for user %s\n",
			   mux->rc, user->name);
		return -EINVAL;
	}

	rc = &data->rc[mux->rc];
	if (rc->level_num == 0 || rc->level_num > MMDVFS_MAX_LEVELS) {
		mmdvfs_err(mmdvfs->dev, "Invalid RC level_num=%d for user %s\n",
			   rc->level_num, user->name);
		return -EINVAL;
	}

	if (mux->freq_num == 0 || mux->freq_num > MMDVFS_MAX_LEVELS) {
		mmdvfs_err(mmdvfs->dev, "Invalid MUX freq_num=%d for user %s\n",
			   mux->freq_num, user->name);
		return -EINVAL;
	}

	for (i = 0; i < mux->freq_num && i < MMDVFS_MAX_LEVELS; i++) {
		if (rate <= mux->freq[i]) {
			level = i;
			break;
		}
	}

	if (i == mux->freq_num)
		level = mux->freq_num - 1;

	if (!mmdvfs_is_valid_level(level)) {
		mmdvfs_err(mmdvfs->dev, "Invalid level=%d for rate=%lu, user=%s\n",
			   level, rate, user->name);
		return -EINVAL;
	}

	if (user->level == level) {
		mmdvfs_dbg(mmdvfs->dev, "user %s: already at level %d, skip\n",
			   user->name, level);
		return 0;
	}

	mmdvfs_dbg(mmdvfs->dev, "user %s: rate %lu -> level %d (freq=%llu)\n",
		   user->name, rate, level, mux->freq[level]);

	mutex_lock(&mux->lock);

	if (data->ops && data->ops->hw_vote) {
		ret = data->ops->hw_vote(mmdvfs, user->id, level);
		if (!ret) {
			user->level = level;
			mmdvfs_dbg(mmdvfs->dev,
				   "Hardware vote successful for user %s\n",
				   user->name);
		} else {
			mmdvfs_err(mmdvfs->dev,
				   "Hardware vote failed for user %s: %d\n",
				   user->name, ret);
		}
	} else {
		mmdvfs_err(mmdvfs->dev,
			   "Hardware voting mechanism not implemented\n");
		ret = -EOPNOTSUPP;
	}

	mutex_unlock(&mux->lock);

	return ret;
}

/*
 * mmdvfs_recalc_rate - Recalculate current operating frequency
 * @hw: Clock hardware handle
 * @parent_rate: Parent clock frequency (unused)
 *
 * Return: Current frequency in Hz, or 0 on error
 */
static unsigned long mmdvfs_recalc_rate(struct clk_hw *hw,
					unsigned long parent_rate)
{
	struct mmdvfs_user *user = to_mmdvfs_user(hw);
	struct mmdvfs_device *mmdvfs;
	struct mmdvfs_data *data;
	struct mmdvfs_mux *mux;

	if (!user) {
		pr_err("mmdvfs: Invalid user reference in recalc_rate\n");
		return 0;
	}

	mmdvfs = user->mmdvfs;
	if (!mmdvfs || !mmdvfs->data) {
		pr_err("mmdvfs: Invalid device reference for user %s in recalc_rate\n",
		       user->name ?: "unknown");
		return 0;
	}

	data = mmdvfs->data;

	if (!mmdvfs_is_valid_user_id(user->id) ||
	    !mmdvfs_is_valid_mux_id(user->mux)) {
		mmdvfs_err(mmdvfs->dev, "Invalid user config in recalc_rate\n");
		return 0;
	}

	if (!mmdvfs_is_valid_level(user->level)) {
		mmdvfs_err(mmdvfs->dev,
			   "Invalid level=%d for user=%s in recalc_rate\n",
			   user->level, user->name);
		return 0;
	}

	mux = &data->mux[user->mux];

	return mux->freq[user->level];
}

/*
 * mmdvfs_round_rate - Round requested frequency to supported value
 * @hw: Clock hardware handle
 * @rate: Requested frequency in Hz
 * @parent_rate: Parent clock frequency (unused, may be NULL)
 *
 * Return: Rounded frequency in Hz, or negative error code
 */
static long mmdvfs_round_rate(struct clk_hw *hw, unsigned long rate,
			      unsigned long *parent_rate)
{
	struct mmdvfs_user *user = to_mmdvfs_user(hw);
	struct mmdvfs_device *mmdvfs;
	struct mmdvfs_data *data;
	struct mmdvfs_mux *mux;
	struct mmdvfs_rc *rc;
	int i;

	if (!user) {
		pr_err("mmdvfs: Invalid user reference in round_rate\n");
		return -EINVAL;
	}

	mmdvfs = user->mmdvfs;
	if (!mmdvfs || !mmdvfs->data) {
		pr_err("mmdvfs: Invalid device reference for user %s in round_rate\n",
		       user->name ?: "unknown");
		return -EINVAL;
	}

	data = mmdvfs->data;

	if (!mmdvfs_is_valid_user_id(user->id) ||
	    !mmdvfs_is_valid_mux_id(user->mux)) {
		mmdvfs_err(mmdvfs->dev, "Invalid user config in round_rate\n");
		return -EINVAL;
	}

	if (rate == 0) {
		mmdvfs_dbg(mmdvfs->dev,
			   "Zero rate request in round_rate for user %s\n",
			   user->name);
		return 0;
	}

	mux = &data->mux[user->mux];
	if (!mmdvfs_is_valid_rc_id(mux->rc)) {
		mmdvfs_err(mmdvfs->dev,
			   "Invalid mux config in round_rate\n");
		return -EINVAL;
	}

	rc = &data->rc[mux->rc];
	if (rc->level_num == 0 || rc->level_num > MMDVFS_MAX_LEVELS) {
		mmdvfs_err(mmdvfs->dev,
			   "Invalid RC level_num in round_rate\n");
		return -EINVAL;
	}

	if (mux->freq_num == 0 || mux->freq_num > MMDVFS_MAX_LEVELS) {
		mmdvfs_err(mmdvfs->dev,
			   "Invalid MUX freq_num in round_rate\n");
		return -EINVAL;
	}

	for (i = 0; i < mux->freq_num && i < MMDVFS_MAX_LEVELS; i++) {
		if (rate <= mux->freq[i]) {
			mmdvfs_dbg(mmdvfs->dev,
				   "round_rate: user %s, rate %lu -> %llu\n",
				   user->name, rate, mux->freq[i]);
			return mux->freq[i];
		}
	}

	if (mux->freq_num > 0) {
		unsigned long max_freq = mux->freq[mux->freq_num - 1];

		mmdvfs_dbg(mmdvfs->dev,
			   "round_rate: user %s, rate %lu -> %lu (max)\n",
			   user->name, rate, max_freq);
		return max_freq;
	}

	return -EINVAL;
}

static int mmdvfs_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	long rate;

	rate = mmdvfs_round_rate(hw, req->rate, &req->best_parent_rate);
	if (rate < 0)
		return rate;

	req->rate = rate;

	return 0;
}

static const struct clk_ops mmdvfs_req_ops = {
	.set_rate	= mmdvfs_set_rate,
	.determine_rate	= mmdvfs_determine_rate,
	.recalc_rate	= mmdvfs_recalc_rate,
};

/*
 * mmdvfs_register_clocks - Register clock providers for MMDVFS
 * @mmdvfs: MMDVFS device structure
 *
 * Return: 0 on success, negative error code on failure
 */
int mmdvfs_register_clocks(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_data *data;
	struct clk_init_data init = {};
	int i, ret;

	if (!mmdvfs || !mmdvfs->dev) {
		pr_err("mmdvfs: Invalid device reference in register_clocks\n");
		return -EINVAL;
	}

	data = mmdvfs->data;
	if (!data) {
		mmdvfs_err(mmdvfs->dev,
			   "Invalid data reference in register_clocks\n");
		return -EINVAL;
	}

	if (data->user_num == 0 || data->user_num > MMDVFS_MAX_USERS) {
		mmdvfs_err(mmdvfs->dev, "Invalid user count: %d (max: %d)\n",
			   data->user_num, MMDVFS_MAX_USERS);
		return -EINVAL;
	}

	if (!data->user) {
		mmdvfs_err(mmdvfs->dev, "User array not allocated\n");
		return -EINVAL;
	}

	mmdvfs->clk_data = devm_kzalloc(mmdvfs->dev,
					struct_size(mmdvfs->clk_data, hws,
						    data->user_num),
					GFP_KERNEL);
	if (!mmdvfs->clk_data) {
		mmdvfs_err(mmdvfs->dev,
			   "Failed to allocate clock data structure\n");
		return -ENOMEM;
	}

	mmdvfs->clk_data->num = data->user_num;

	for (i = 0; i < data->user_num; i++) {
		struct mmdvfs_user *user = &data->user[i];
		char clkdev_name[MMDVFS_CLKDEV_CON_ID_MAX];
		const char *con_id;

		if (!user) {
			mmdvfs_err(mmdvfs->dev, "User %d is NULL\n", i);
			ret = -EINVAL;
			goto cleanup_clocks;
		}

		user->mmdvfs = mmdvfs;

		if (!user->name || strlen(user->name) == 0) {
			mmdvfs_err(mmdvfs->dev, "User %d has invalid name\n",
				   i);
			ret = -EINVAL;
			goto cleanup_clocks;
		}

		if (!mmdvfs_is_valid_user_id(user->id) ||
		    !mmdvfs_is_valid_mux_id(user->mux)) {
			mmdvfs_err(mmdvfs->dev,
				   "Invalid user config: name=%s, id=%d, mux=%d\n",
				   user->name, user->id, user->mux);
			ret = -EINVAL;
			goto cleanup_clocks;
		}

		if (user->mux >= data->mux_num || !data->mux) {
			mmdvfs_err(mmdvfs->dev,
				   "User %s references invalid mux %d (max: %d)\n",
				   user->name, user->mux, data->mux_num);
			ret = -EINVAL;
			goto cleanup_clocks;
		}

		memset(&init, 0, sizeof(init));
		init.name = user->name;
		init.ops = &mmdvfs_req_ops;
		init.flags = CLK_GET_RATE_NOCACHE;
		init.num_parents = 0;
		init.parent_names = NULL;

		user->clk_hw.init = &init;

		ret = devm_clk_hw_register(mmdvfs->dev, &user->clk_hw);
		if (ret) {
			mmdvfs_err(mmdvfs->dev,
				   "Failed to register clock %s (user %d): %d\n",
				   user->name, i, ret);
			goto cleanup_clocks;
		}

		mmdvfs->clk_data->hws[i] = &user->clk_hw;

		if (user->clk_hw.clk) {
			con_id = mmdvfs_get_clkdev_name(user->name,
							clkdev_name,
							sizeof(clkdev_name));
			if (!con_id) {
				mmdvfs_warn(mmdvfs->dev,
					    "Skip clkdev alias for long clock name %s\n",
					    user->name);
			} else {
				ret = devm_clk_hw_register_clkdev(mmdvfs->dev,
								  &user->clk_hw,
								  con_id, NULL);
				if (ret) {
					mmdvfs_err(mmdvfs->dev,
						   "Failed to register clkdev for %s: %d\n",
						   con_id, ret);
					/* Non-fatal, continue */
				}
			}
		}

		mmdvfs_dbg(mmdvfs->dev, "Registered %s id=%d mux=%d\n",
			   user->name, user->id, user->mux);
	}

	ret = devm_of_clk_add_hw_provider(mmdvfs->dev, of_clk_hw_onecell_get,
					  mmdvfs->clk_data);
	if (ret) {
		mmdvfs_err(mmdvfs->dev,
			   "Failed to register clock provider: %d\n", ret);
		goto cleanup_clocks;
	}

	mmdvfs_info(mmdvfs->dev, "Successfully registered %d MMDVFS clocks\n",
		    data->user_num);

	return 0;

cleanup_clocks:
	mmdvfs->clk_data = NULL;
	mmdvfs_err(mmdvfs->dev, "Clock registration failed, cleanup completed\n");
	return ret;
}

/*
 * mmdvfs_unregister_clocks - Unregister clock providers
 * @mmdvfs: MMDVFS device structure
 */
void mmdvfs_unregister_clocks(struct mmdvfs_device *mmdvfs)
{
	if (mmdvfs && mmdvfs->dev)
		mmdvfs_dbg(mmdvfs->dev, "MMDVFS clocks unregistered\n");
}
