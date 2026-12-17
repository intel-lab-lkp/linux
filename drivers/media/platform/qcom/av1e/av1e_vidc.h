/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_VIDC_H__
#define __AV1E_VIDC_H__

struct v4l2_file_operations;
struct v4l2_ioctl_ops;

extern const struct v4l2_file_operations av1e_v4l2_file_ops;
extern const struct v4l2_ioctl_ops av1e_v4l2_ioctl_ops_enc;

#endif
