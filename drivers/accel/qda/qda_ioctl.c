// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/string.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/qda_accel.h>
#include "qda_drv.h"
#include "qda_ioctl.h"

/**
 * qda_ioctl_query() - Query a property of the DSP
 * @dev: DRM device structure
 * @data: User-space data (struct drm_qda_query)
 * @file_priv: DRM file private data
 *
 * The payload a query type does not use must be zero, so that a field given a
 * meaning later cannot already carry a value an older caller left in it.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_query(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct qda_dev *qdev = qda_dev_from_drm(dev);
	struct drm_qda_query *args = data;

	if (!mem_is_zero(args->payload.reserved, sizeof(args->payload.reserved)))
		return -EINVAL;

	switch (args->query_type) {
	case QDA_QUERY_DSP_NAME:
		strscpy(args->payload.dsp_name, qdev->dsp_name,
			sizeof(args->payload.dsp_name));
		return 0;
	default:
		return -EINVAL;
	}
}
