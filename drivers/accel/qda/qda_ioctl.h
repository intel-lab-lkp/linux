/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __QDA_IOCTL_H__
#define __QDA_IOCTL_H__

#include "qda_drv.h"

struct qda_init_create_args;
struct qda_mem_map_args;

int qda_ioctl_query(struct drm_device *dev, void *data, struct drm_file *file_priv);
int qda_ioctl_gem_create(struct drm_device *dev, void *data, struct drm_file *file_priv);
int qda_ioctl_gem_mmap_offset(struct drm_device *dev, void *data, struct drm_file *file_priv);
int qda_ioctl_invoke(struct drm_device *dev, void *data, struct drm_file *file_priv);
int qda_ioctl_init_create(struct drm_device *dev, void *data, struct drm_file *file_priv);
int qda_ioctl_mmap(struct drm_device *dev, void *data, struct drm_file *file_priv);
int qda_ioctl_munmap(struct drm_device *dev, void *data, struct drm_file *file_priv);
int qda_ioctl_attach(struct drm_device *dev, void *data, struct drm_file *file_priv);
int qda_ioctl_set_option(struct drm_device *dev, void *data, struct drm_file *file_priv);
int qda_session_set_option(struct qda_session *session, u32 request_id, u32 value);
int qda_session_init_create(struct qda_session *session, struct qda_init_create_args *create);
int qda_session_attach(struct qda_session *session, u32 pd_type, const char *name,
		       u32 namelen);
int qda_get_dsp_capability(struct qda_dev *qdev, struct qda_session *session,
			   u32 attribute_id, u32 *capability);
int qda_session_mem_map(struct qda_session *session, struct qda_mem_map_args *args);
int qda_session_mem_unmap(struct qda_session *session, u32 map_handle);
int qda_session_unmap(struct qda_session *session, struct qda_mapping *mapping);

#endif /* __QDA_IOCTL_H__ */
