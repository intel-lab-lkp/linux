/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __MEDIA_QCOM_CAM_ICC_H__
#define __MEDIA_QCOM_CAM_ICC_H__

#include <linux/errno.h>

struct device;

#if IS_ENABLED(CONFIG_QCOM_CAM_ICC)

int qcom_cam_icc_link(struct device *client);

#else

static inline int qcom_cam_icc_link(struct device *client)
{
	return -ENODEV;
}

#endif

#endif
