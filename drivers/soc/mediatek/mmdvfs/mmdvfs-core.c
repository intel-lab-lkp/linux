// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 MediaTek Inc.
 *
 * MediaTek MMDVFS Core Framework
 */

#include <linux/atomic.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/sched/clock.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#include "mmdvfs-internal.h"

static int mmdvfs_register_device(struct mmdvfs_device *mmdvfs);
static void mmdvfs_unregister_device(struct mmdvfs_device *mmdvfs);

struct mmdvfs_device *mmdvfs_find_device_by_version(enum mmdvfs_version_type version);
struct mmdvfs_device *mmdvfs_find_device_any(void);

struct mmdvfs_device *mmdvfs_find_device_any(void)
{
	return mmdvfs_find_device_by_version(MMDVFS_VERSION_HWCCF_DVFS_VOTER);
}
EXPORT_SYMBOL_GPL(mmdvfs_find_device_any);

/**
 * mmdvfs_get_version - Get MMDVFS voting mechanism type
 *
 * Return:
 *   0 - No hardware voter
 *   1 - HWCCF DVFS voter
 */
u32 mmdvfs_get_version(void)
{
	struct mmdvfs_device *mmdvfs;

	mmdvfs = mmdvfs_find_device_any();
	if (!mmdvfs || !mmdvfs->data)
		return MMDVFS_VERSION_NONE;

	return mmdvfs->data->version;
}
EXPORT_SYMBOL_GPL(mmdvfs_get_version);

/*
 * mmdvfs_validate_topology - Validate RC/MUX/User topology consistency
 * @mmdvfs: MMDVFS device structure
 *
 * Return: 0 on success, -EINVAL if topology validation fails
 */
static int mmdvfs_validate_topology(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_data *data = mmdvfs->data;
	int i, j;

	if (!data || !data->mux || !data->rc) {
		mmdvfs_err(mmdvfs->dev, "Invalid data structures for validation\n");
		return -EINVAL;
	}

	for (i = 0; i < data->mux_num; i++) {
		struct mmdvfs_mux *mux = &data->mux[i];
		struct mmdvfs_rc *rc;

		if (!mux->name || strlen(mux->name) == 0) {
			mmdvfs_err(mmdvfs->dev, "MUX %d has empty name\n", i);
			return -EINVAL;
		}

		if (mux->rc >= data->rc_num) {
			mmdvfs_err(mmdvfs->dev,
				   "MUX %d (%s) has invalid RC reference: %d (max: %d)\n",
				   i, mux->name, mux->rc, data->rc_num);
			return -EINVAL;
		}

		rc = &data->rc[mux->rc];

		if (rc->level_num == 0 || rc->level_num > MMDVFS_MAX_LEVELS) {
			mmdvfs_err(mmdvfs->dev,
				   "MUX %d (%s): RC %d has invalid level_num: %d\n",
				   i, mux->name, mux->rc, rc->level_num);
			return -EINVAL;
		}

		if (mux->freq_num == 0 || mux->freq_num > MMDVFS_MAX_LEVELS) {
			mmdvfs_err(mmdvfs->dev,
				   "MUX %d (%s): invalid freq_num: %d\n",
				   i, mux->name, mux->freq_num);
			return -EINVAL;
		}

		for (j = 0; j < mux->freq_num; j++) {
			if (mux->freq[j] == 0) {
				mmdvfs_err(mmdvfs->dev,
					   "MUX %d (%s): incomplete freq table at level %d/%d (freq=0)\n",
					   i, mux->name, j, mux->freq_num);
				return -EINVAL;
			}

			if (j > 0 && mux->freq[j] <= mux->freq[j - 1]) {
				mmdvfs_warn(mmdvfs->dev,
					    "MUX %d (%s): freq not ascending: freq[%d]=%llu <= freq[%d]=%llu\n",
					    i, mux->name, j, mux->freq[j],
					    j - 1, mux->freq[j - 1]);
			}
		}

		mmdvfs_dbg(mmdvfs->dev,
			   "MUX[%d] validated: name=%s, rc=%d, freq_num=%d (RC levels=%d), freq_min=%llu, freq_max=%llu\n",
			   i, mux->name, mux->rc, mux->freq_num,
			   rc->level_num, mux->freq[0],
			   mux->freq[mux->freq_num - 1]);
	}

	for (i = 0; i < data->user_num; i++) {
		struct mmdvfs_user *user = &data->user[i];

		if (!user->name || strlen(user->name) == 0) {
			mmdvfs_err(mmdvfs->dev, "User %d has empty name\n", i);
			return -EINVAL;
		}

		if (user->mux >= data->mux_num) {
			mmdvfs_err(mmdvfs->dev,
				   "User %d (%s) has invalid MUX reference: %d (max: %d)\n",
				   i, user->name, user->mux, data->mux_num);
			return -EINVAL;
		}

		mmdvfs_dbg(mmdvfs->dev,
			   "User[%d] validated: name=%s, id=%d, mux=%d\n",
			   i, user->name, user->id, user->mux);
	}

	mmdvfs_info(mmdvfs->dev, "Topology validation successful\n");
	return 0;
}

/*
 * mmdvfs_init_from_soc_data - Initialize from per-SoC topology data
 * @mmdvfs: MMDVFS device structure
 * @soc_data: Per-SoC static topology data
 *
 * Return: 0 on success, negative error code on failure
 */
static int mmdvfs_init_from_soc_data(struct mmdvfs_device *mmdvfs,
				     const struct mmdvfs_soc_data *soc_data)
{
	struct mmdvfs_data *data = mmdvfs->data;
	int i, ret;

	if (!soc_data || soc_data->rc_num == 0 || soc_data->mux_num == 0 ||
	    soc_data->user_num == 0) {
		mmdvfs_err(mmdvfs->dev, "Invalid or missing SoC data\n");
		return -EINVAL;
	}

	if (soc_data->rc_num > MMDVFS_MAX_RCS ||
	    soc_data->mux_num > MMDVFS_MAX_MUXES ||
	    soc_data->user_num > MMDVFS_MAX_USERS) {
		mmdvfs_err(mmdvfs->dev, "SoC data exceeds max limits\n");
		return -EINVAL;
	}

	data->rc = devm_kcalloc(mmdvfs->dev, soc_data->rc_num,
				sizeof(*data->rc), GFP_KERNEL);
	if (!data->rc)
		return -ENOMEM;

	data->mux = devm_kcalloc(mmdvfs->dev, soc_data->mux_num,
				 sizeof(*data->mux), GFP_KERNEL);
	if (!data->mux)
		return -ENOMEM;

	data->user = devm_kcalloc(mmdvfs->dev, soc_data->user_num,
				  sizeof(*data->user), GFP_KERNEL);
	if (!data->user)
		return -ENOMEM;

	for (i = 0; i < soc_data->rc_num; i++)
		data->rc[i] = soc_data->rc_table[i];

	for (i = 0; i < soc_data->mux_num; i++) {
		data->mux[i] = soc_data->mux_table[i];
		mutex_init(&data->mux[i].lock);
	}

	for (i = 0; i < soc_data->user_num; i++) {
		data->user[i] = soc_data->user_table[i];
		data->user[i].mmdvfs = mmdvfs;
	}

	data->rc_num = soc_data->rc_num;
	data->mux_num = soc_data->mux_num;
	data->user_num = soc_data->user_num;

	mmdvfs_dbg(mmdvfs->dev, "Initialized SoC data: rc=%u mux=%u user=%u version=%d\n",
		   soc_data->rc_num, soc_data->mux_num, soc_data->user_num,
		   data->version);

	if (data->ops && data->ops->probe) {
		ret = data->ops->probe(mmdvfs);
		if (ret) {
			mmdvfs_err(mmdvfs->dev, "Platform probe failed: %d\n", ret);
			return ret;
		}
	}

	ret = mmdvfs_validate_topology(mmdvfs);
	if (ret) {
		mmdvfs_err(mmdvfs->dev, "Topology validation failed: %d\n", ret);
		return ret;
	}

	return 0;
}

/*
 * mmdvfs_parse_dt - Parse device tree configuration
 * @mmdvfs: MMDVFS device structure
 *
 * Return: 0 on success, negative error code on failure
 */
int mmdvfs_parse_dt(struct mmdvfs_device *mmdvfs)
{
	struct device_node *node = mmdvfs->dev->of_node;

	if (!node) {
		mmdvfs_err(mmdvfs->dev, "No device tree node found\n");
		return -ENODEV;
	}

	mmdvfs_info(mmdvfs->dev, "Device tree parsed (hardware attributes)\n");

	return 0;
}

/*
 * mmdvfs_pm_notifier_callback - PM notifier callback for suspend/resume handling
 * @nb: Notifier block
 * @event: PM event type
 * @data: Event data
 *
 * Return: NOTIFY_DONE
 */
static int mmdvfs_pm_notifier_callback(struct notifier_block *nb, unsigned long event,
				       void *data)
{
	struct mmdvfs_data *mdata =
		container_of(nb, struct mmdvfs_data, pm_notifier);
	struct mmdvfs_device *mmdvfs = dev_get_drvdata(mdata->dev);

	switch (event) {
	case PM_SUSPEND_PREPARE:
		mmdvfs_dbg(mmdvfs->dev, "System suspending...\n");

		if (mdata->ops && mdata->ops->suspend_prepare)
			mdata->ops->suspend_prepare(mmdvfs);

		mdata->pm_suspended = true;
		break;

	case PM_POST_SUSPEND:
		mmdvfs_dbg(mmdvfs->dev, "System resumed\n");

		mdata->pm_suspended = false;

		if (mdata->ops && mdata->ops->post_suspend)
			mdata->ops->post_suspend(mmdvfs);
		break;

	default:
		break;
	}

	return NOTIFY_DONE;
}

/*
 * mmdvfs_probe - Main probe function
 * @pdev: Platform device
 *
 * Return: 0 on success, negative error code on failure
 */
static int mmdvfs_probe(struct platform_device *pdev)
{
	struct mmdvfs_device *mmdvfs;
	struct mmdvfs_data *data;
	const struct mmdvfs_platform_data *pdata;
	int ret;

	mmdvfs = devm_kzalloc(&pdev->dev, sizeof(*mmdvfs), GFP_KERNEL);
	if (!mmdvfs)
		return -ENOMEM;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	mmdvfs->dev = &pdev->dev;
	mmdvfs->data = data;
	data->dev = &pdev->dev;

	mutex_init(&data->lock);

	platform_set_drvdata(pdev, mmdvfs);

	pdata = of_device_get_match_data(&pdev->dev);
	if (!pdata) {
		mmdvfs_err(mmdvfs->dev, "No matching platform data\n");
		return -ENODEV;
	}

	data->ops = pdata->ops;
	data->version = pdata->soc_data->version;

	if (data->version == MMDVFS_VERSION_HWCCF_DVFS_VOTER) {
		data->hwccf_voter_priv = devm_kzalloc(&pdev->dev,
						      sizeof(*data->hwccf_voter_priv),
						      GFP_KERNEL);
		if (!data->hwccf_voter_priv)
			return -ENOMEM;

		data->hwccf_voter_priv->mmdvfs = mmdvfs;
	}

	ret = mmdvfs_parse_dt(mmdvfs);
	if (ret) {
		mmdvfs_err(mmdvfs->dev, "Failed to parse device tree: %d\n", ret);
		return ret;
	}

	ret = mmdvfs_init_from_soc_data(mmdvfs, pdata->soc_data);
	if (ret) {
		mmdvfs_err(mmdvfs->dev, "Failed to initialize from SoC data: %d\n", ret);
		return ret;
	}

	if (data->ops && data->ops->init_hw) {
		ret = data->ops->init_hw(mmdvfs);
		if (ret) {
			mmdvfs_err(mmdvfs->dev, "Failed to initialize hardware: %d\n", ret);
			return ret;
		}
	}

	data->init_done = true;

	ret = mmdvfs_register_clocks(mmdvfs);
	if (ret) {
		mmdvfs_err(mmdvfs->dev, "Failed to register clocks: %d\n", ret);
		goto err_deinit_hw;
	}

	data->pm_notifier.notifier_call = mmdvfs_pm_notifier_callback;
	data->pm_notifier.priority = 0;
	data->pm_suspended = false;
	ret = register_pm_notifier(&data->pm_notifier);
	if (ret) {
		mmdvfs_err(mmdvfs->dev, "Failed to register PM notifier: %d\n", ret);
		goto err_unregister_clocks;
	}
	mmdvfs_info(mmdvfs->dev, "PM notifier registered\n");

	ret = mmdvfs_register_device(mmdvfs);
	if (ret) {
		mmdvfs_err(mmdvfs->dev, "Failed to register device: %d\n", ret);
		goto err_unregister_pm_notifier;
	}

	mmdvfs_info(mmdvfs->dev, "MMDVFS driver probed successfully\n");
	return 0;

err_unregister_pm_notifier:
	unregister_pm_notifier(&data->pm_notifier);

err_unregister_clocks:
	mmdvfs_unregister_clocks(mmdvfs);

err_deinit_hw:
	if (data->ops && data->ops->deinit_hw)
		data->ops->deinit_hw(mmdvfs);

	return ret;
}

/*
 * mmdvfs_remove - Remove function
 * @pdev: Platform device
 *
 * Return: 0 on success
 */
static void mmdvfs_remove(struct platform_device *pdev)
{
	struct mmdvfs_device *mmdvfs = platform_get_drvdata(pdev);
	struct mmdvfs_data *data = mmdvfs->data;

	unregister_pm_notifier(&data->pm_notifier);
	mmdvfs_dbg(mmdvfs->dev, "PM notifier unregistered\n");

	mmdvfs_unregister_clocks(mmdvfs);

	if (data->ops && data->ops->deinit_hw)
		data->ops->deinit_hw(mmdvfs);

	mmdvfs_unregister_device(mmdvfs);

	mmdvfs_info(mmdvfs->dev, "MMDVFS driver removed\n");
}

/* Platform data definitions for device match table */
#if IS_ENABLED(CONFIG_MTK_MMDVFS_MT8196)
static const struct mmdvfs_platform_data mmdvfs_mt8196_pdata = {
	.soc_data = &mmdvfs_mt8196_soc_data,
	.ops = &mmdvfs_mt8196_ops,
};
#endif

static const struct of_device_id mmdvfs_of_match[] = {
#if IS_ENABLED(CONFIG_MTK_MMDVFS_MT8196)
	{
		.compatible = "mediatek,mt8196-mmdvfs",
		.data = &mmdvfs_mt8196_pdata,
	},
#endif
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mmdvfs_of_match);

static struct platform_driver mmdvfs_driver = {
	.probe = mmdvfs_probe,
	.remove = mmdvfs_remove,
	.driver = {
		.name = "mediatek-mmdvfs",
		.of_match_table = mmdvfs_of_match,
	},
};

module_platform_driver(mmdvfs_driver);

/* Device lookup mechanism to replace global variable */
static DEFINE_MUTEX(mmdvfs_device_list_lock);
static LIST_HEAD(mmdvfs_device_list);

struct mmdvfs_device_node {
	struct list_head list;
	struct mmdvfs_device *mmdvfs;
};

struct mmdvfs_device *mmdvfs_find_device_by_version(enum mmdvfs_version_type version)
{
	struct mmdvfs_device_node *node;
	struct mmdvfs_device *found = NULL;

	mutex_lock(&mmdvfs_device_list_lock);
	list_for_each_entry(node, &mmdvfs_device_list, list) {
		if (node->mmdvfs && node->mmdvfs->data &&
		    node->mmdvfs->data->version == version) {
			found = node->mmdvfs;
			break;
		}
	}
	mutex_unlock(&mmdvfs_device_list_lock);

	return found;
}
EXPORT_SYMBOL_GPL(mmdvfs_find_device_by_version);

static int mmdvfs_register_device(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_device_node *node;

	node = kzalloc_obj(*node, GFP_KERNEL);
	if (!node)
		return -ENOMEM;

	node->mmdvfs = mmdvfs;

	mutex_lock(&mmdvfs_device_list_lock);
	list_add(&node->list, &mmdvfs_device_list);
	mutex_unlock(&mmdvfs_device_list_lock);

	return 0;
}

static void mmdvfs_unregister_device(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_device_node *node, *tmp;

	mutex_lock(&mmdvfs_device_list_lock);
	list_for_each_entry_safe(node, tmp, &mmdvfs_device_list, list) {
		if (node->mmdvfs == mmdvfs) {
			list_del(&node->list);
			kfree(node);
			break;
		}
	}
	mutex_unlock(&mmdvfs_device_list_lock);
}

int mtk_mmdvfs_camera_notify(bool enable)
{
	struct mmdvfs_device *mmdvfs;

	mmdvfs = mmdvfs_find_device_any();
	if (!mmdvfs || !mmdvfs->data || !mmdvfs->data->ops ||
	    !mmdvfs->data->ops->camera_notify)
		return -EOPNOTSUPP;

	return mmdvfs->data->ops->camera_notify(mmdvfs, enable);
}
EXPORT_SYMBOL_GPL(mtk_mmdvfs_camera_notify);

int mtk_mmdvfs_genpd_notify(u8 idx, bool enable)
{
	struct mmdvfs_device *mmdvfs;

	mmdvfs = mmdvfs_find_device_any();
	if (!mmdvfs || !mmdvfs->data || !mmdvfs->data->ops ||
	    !mmdvfs->data->ops->genpd_notify)
		return -EOPNOTSUPP;

	return mmdvfs->data->ops->genpd_notify(mmdvfs, idx, enable);
}
EXPORT_SYMBOL_GPL(mtk_mmdvfs_genpd_notify);

int mtk_mmdvfs_set_avs(u8 idx, u32 aging, u32 fresh)
{
	struct mmdvfs_device *mmdvfs;

	mmdvfs = mmdvfs_find_device_any();
	if (!mmdvfs || !mmdvfs->data || !mmdvfs->data->ops ||
	    !mmdvfs->data->ops->set_avs)
		return -EOPNOTSUPP;

	return mmdvfs->data->ops->set_avs(mmdvfs, idx, aging, fresh);
}
EXPORT_SYMBOL_GPL(mtk_mmdvfs_set_avs);

int mmdvfs_set_lp_mode(bool enable)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(mmdvfs_set_lp_mode);

int mtk_mmdvfs_camsv_dc_enable(const u8 idx, const bool enable)
{
	struct mmdvfs_device *mmdvfs;

	mmdvfs = mmdvfs_find_device_any();
	if (!mmdvfs || !mmdvfs->data || !mmdvfs->data->ops ||
	    !mmdvfs->data->ops->camsv_dc_enable)
		return -EOPNOTSUPP;

	return mmdvfs->data->ops->camsv_dc_enable(mmdvfs, idx, enable);
}
EXPORT_SYMBOL_GPL(mtk_mmdvfs_camsv_dc_enable);

int mtk_mmdvfs_enable_ccu(const bool enable, const u8 idx)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(mtk_mmdvfs_enable_ccu);

MODULE_DESCRIPTION("MediaTek MMDVFS Driver");
MODULE_AUTHOR("MediaTek Inc.");
MODULE_LICENSE("GPL");
