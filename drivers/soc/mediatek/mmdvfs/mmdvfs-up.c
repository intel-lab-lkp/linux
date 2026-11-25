// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 MediaTek Inc.
 *
 * MediaTek MMDVFS Microprocessor Abstraction Layer
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/mutex.h>

#include "mmdvfs-internal.h"
#include "mmdvfs-up-priv.h"

/* ========== UP (Microprocessor) Management Functions ========== */

/*
 * mmdvfs_up_register - Register UP instance
 * @mmdvfs: MMDVFS device structure
 * @type: UP type
 *
 * Return: 0 on success, negative error code on failure
 */
int mmdvfs_up_register(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type)
{
	struct mmdvfs_data *data;
	struct mmdvfs_up_instance *up;
	const struct mmdvfs_up_ops *ops;
	int ret = 0;

	if (!mmdvfs || !mmdvfs->data) {
		pr_err("mmdvfs: Invalid device reference\n");
		return -EINVAL;
	}

	data = mmdvfs->data;

	if (data->up_count >= MMDVFS_UP_MAX) {
		mmdvfs_err(mmdvfs->dev, "Maximum UP instances reached\n");
		return -ENOSPC;
	}

	ops = mmdvfs_up_get_ops(type);
	if (!ops) {
		mmdvfs_err(mmdvfs->dev, "UP operations not found for type %d\n", type);
		return -ENODEV;
	}

	mutex_lock(&data->lock);

	for (int i = 0; i < data->up_count; i++) {
		if (data->up_instances[i].type == type) {
			mmdvfs_err(mmdvfs->dev,
				   "UP type %d already registered\n", type);
			ret = -EEXIST;
			goto unlock;
		}
	}

	up = &data->up_instances[data->up_count];
	up->type = type;
	up->ops = ops;
	up->priv_data = NULL;

	data->up_count++;

	if (ops->init) {
		ret = ops->init(mmdvfs);
		if (ret) {
			mmdvfs_err(mmdvfs->dev,
				   "Failed to initialize UP type %d: %d\n",
				   type, ret);
			data->up_count--;
			goto unlock;
		}
	}

	mmdvfs_info(mmdvfs->dev, "Registered UP type %d\n", type);

unlock:
	mutex_unlock(&data->lock);
	return ret;
}

/*
 * mmdvfs_up_unregister - Unregister UP instance
 * @mmdvfs: MMDVFS device structure
 * @type: UP type
 */
void mmdvfs_up_unregister(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type)
{
	struct mmdvfs_data *data;
	struct mmdvfs_up_instance *up;
	int i, found = -1;

	if (!mmdvfs || !mmdvfs->data) {
		pr_err("mmdvfs: Invalid device reference\n");
		return;
	}

	data = mmdvfs->data;

	mutex_lock(&data->lock);

	for (i = 0; i < data->up_count; i++) {
		if (data->up_instances[i].type == type) {
			found = i;
			break;
		}
	}

	if (found < 0) {
		mmdvfs_err(mmdvfs->dev, "UP type %d not found\n", type);
		goto unlock;
	}

	up = &data->up_instances[found];

	if (up->ops && up->ops->deinit)
		up->ops->deinit(mmdvfs);

	for (i = found; i < data->up_count - 1; i++)
		data->up_instances[i] = data->up_instances[i + 1];
	data->up_count--;

	mmdvfs_info(mmdvfs->dev, "Unregistered UP type %d\n", type);

unlock:
	mutex_unlock(&data->lock);
}

/*
 * mmdvfs_up_get_instance - Get UP instance
 * @mmdvfs: MMDVFS device structure
 * @type: UP type
 *
 * Return: Pointer to UP instance, or NULL if not found
 */
struct mmdvfs_up_instance *
mmdvfs_up_get_instance(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type)
{
	struct mmdvfs_data *data;
	int i;

	if (!mmdvfs || !mmdvfs->data) {
		pr_err("mmdvfs: Invalid device reference\n");
		return NULL;
	}

	data = mmdvfs->data;

	for (i = 0; i < data->up_count; i++) {
		if (data->up_instances[i].type == type)
			return &data->up_instances[i];
	}

	return NULL;
}

void *mmdvfs_up_get_priv(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type)
{
	struct mmdvfs_up_instance *up;

	up = mmdvfs_up_get_instance(mmdvfs, type);
	if (!up)
		return NULL;

	return up->priv_data;
}

int mmdvfs_up_set_priv(struct mmdvfs_device *mmdvfs,
		       enum mmdvfs_up_type type, void *priv)
{
	struct mmdvfs_up_instance *up;

	up = mmdvfs_up_get_instance(mmdvfs, type);
	if (!up)
		return -ENODEV;

	up->priv_data = priv;
	return 0;
}

/*
 * mmdvfs_up_get_ops - Get UP operations
 * @type: UP type
 *
 * Return: Pointer to UP operations, or NULL if not found
 */
const struct mmdvfs_up_ops *mmdvfs_up_get_ops(enum mmdvfs_up_type type)
{
	switch (type) {
	case MMDVFS_UP_VCP:
		return &mmdvfs_vcp_ops;
	default:
		pr_err("mmdvfs: Unknown UP type %d\n", type);
		return NULL;
	}
}

/*
 * mmdvfs_up_send_ipi - Send IPI to UP
 * @mmdvfs: MMDVFS device structure
 * @type: UP type
 * @data: IPI data
 * @len: Data length
 * @vcp: true = use VCP, false = auto select VCP/MMUP
 */
int mmdvfs_up_send_ipi(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type,
		       void *ipi_data, u32 len, const bool vcp)
{
	struct mmdvfs_up_instance *up;
	int ret = 0;

	if (!mmdvfs) {
		pr_err("mmdvfs: Invalid device reference\n");
		return -EINVAL;
	}

	mmdvfs_dbg(mmdvfs->dev, "[VCP_IPI] send_ipi: type=%d len=%u vcp=%d\n",
		   type, len, vcp);

	up = mmdvfs_up_get_instance(mmdvfs, type);
	if (!up) {
		mmdvfs_err(mmdvfs->dev, "UP type %d not found\n", type);
		return -ENODEV;
	}
	if (!mmdvfs_up_get_cb_ready(mmdvfs, type))
		return -EAGAIN;

	if (up->ops && up->ops->send_ipi) {
		ret = up->ops->send_ipi(mmdvfs, ipi_data, len, vcp);
		mmdvfs_dbg(mmdvfs->dev, "[VCP_IPI] send_ipi returned ret=%d\n", ret);
	} else {
		mmdvfs_err(mmdvfs->dev,
			   "UP send_ipi operation not implemented for type %d\n",
			   type);
		ret = -EOPNOTSUPP;
	}

	return ret;
}

/*
 * mmdvfs_up_get_cb_ready - Get UP callback ready status
 * @mmdvfs: MMDVFS device structure
 * @type: UP type
 *
 * Returns: true if UP callbacks are ready, false otherwise
 *
 * This function queries the UP layer to check if the microprocessor
 * callback system is ready (VCP_EVENT_READY has been received).
 * Used by async init kthread to wait for UP initialization.
 */
bool mmdvfs_up_get_cb_ready(struct mmdvfs_device *mmdvfs, enum mmdvfs_up_type type)
{
	struct mmdvfs_up_instance *up;

	if (!mmdvfs) {
		pr_err("mmdvfs: Invalid device reference\n");
		return false;
	}

	up = mmdvfs_up_get_instance(mmdvfs, type);
	if (!up) {
		mmdvfs_err(mmdvfs->dev, "UP type %d not found\n", type);
		return false;
	}

	if (up->ops && up->ops->get_cb_ready)
		return up->ops->get_cb_ready(mmdvfs);

	/* If not implemented, assume ready */
	return true;
}
