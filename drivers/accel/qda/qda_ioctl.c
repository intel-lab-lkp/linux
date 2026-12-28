// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/string.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/qda_accel.h>
#include "qda_drv.h"
#include "qda_fastrpc.h"
#include "qda_gem.h"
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

/**
 * qda_ioctl_gem_create() - Allocate a buffer the DSP can access
 * @dev: DRM device structure
 * @data: User-space data (struct drm_qda_gem_create)
 * @file_priv: DRM file private data
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_gem_create(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct qda_dev *qdev = qda_dev_from_drm(dev);
	struct drm_qda_gem_create *args = data;
	struct drm_gem_object *gem_obj;

	if (args->pad)
		return -EINVAL;

	gem_obj = qda_gem_create_object(dev, qdev->iommu_mgr, args->size,
					file_priv->driver_priv);
	if (IS_ERR(gem_obj))
		return PTR_ERR(gem_obj);

	return qda_gem_create_handle(file_priv, gem_obj, &args->handle);
}

/**
 * qda_ioctl_gem_mmap_offset() - Get the mmap offset of a buffer
 * @dev: DRM device structure
 * @data: User-space data (struct drm_qda_gem_mmap_offset)
 * @file_priv: DRM file private data
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_gem_mmap_offset(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct drm_qda_gem_mmap_offset *args = data;

	if (args->pad)
		return -EINVAL;

	return drm_gem_dumb_map_offset(file_priv, dev, args->handle, &args->offset);
}

/*
 * A process created again replaces the first, so the memory held for the
 * previous one is dropped. Swapped atomically, as ioctls on one file can run
 * concurrently.
 */
static void qda_session_set_init_mem(struct qda_session *session, struct qda_gem_obj *mem)
{
	struct qda_gem_obj *old;

	drm_gem_object_get(&mem->base);
	old = xchg(&session->init_mem_gem_obj, mem);
	if (old)
		drm_gem_object_put(&old->base);
}

/*
 * @map_obj, when given, returns the buffer a mapping request resolved, with a
 * reference the caller owns. The context drops its own when it goes, so a
 * caller that needs the buffer afterwards has to take one of its own.
 */
static int qda_fastrpc_invoke_obj(u32 type, void *data, struct qda_session *session,
				  struct drm_gem_object **map_obj)
{
	struct qda_dev *qdev = session->qda_dev;
	struct qda_fastrpc_invoke_ctx *ctx;
	int err;

	ctx = qda_fastrpc_context_alloc(qdev);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->type = type;

	err = qda_fastrpc_prepare_args(ctx, session, data);
	if (err)
		goto out_put;

	err = qda_fastrpc_invoke_common(qdev, ctx);
	if (!err)
		qda_fastrpc_return_result(ctx, data);

	/*
	 * The init memory is the process heap: the DSP keeps using it for as
	 * long as the process exists. A create that failed after the DSP had
	 * already mapped the heap must therefore not drop it, so the session
	 * takes it over whichever way the request went, and a later close
	 * still issues the release. Only a successful create switches the
	 * session into the user PD.
	 */
	if (type == QDA_FASTRPC_RMID_INIT_CREATE) {
		qda_session_set_init_mem(session, ctx->init_mem_gem_obj);
		if (!err)
			WRITE_ONCE(session->pd, QDA_USER_PD);
	}

	if (!err && map_obj && ctx->map_obj) {
		drm_gem_object_get(ctx->map_obj);
		*map_obj = ctx->map_obj;
	}

out_put:
	kref_put(&ctx->refcount, qda_fastrpc_context_free);

	return err;
}

static int qda_fastrpc_invoke(u32 type, void *data, struct qda_session *session)
{
	return qda_fastrpc_invoke_obj(type, data, session, NULL);
}

/**
 * qda_ioctl_invoke() - Run a method on the DSP
 * @dev: DRM device structure
 * @data: User-space data (struct drm_qda_invoke_args)
 * @file_priv: DRM file private data
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_invoke(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	return qda_fastrpc_invoke(QDA_FASTRPC_RMID_INVOKE_DYNAMIC, data, file_priv->driver_priv);
}

/**
 * qda_ioctl_init_create() - Create a DSP process
 * @dev: DRM device structure
 * @data: User-space data (struct drm_qda_init_create)
 * @file_priv: DRM file private data
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_init_create(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct qda_init_create_args create = {
		.init = *(struct drm_qda_init_create *)data,
	};

	return qda_fastrpc_invoke(QDA_FASTRPC_RMID_INIT_CREATE, &create, file_priv->driver_priv);
}

/**
 * qda_session_init_create() - Create a DSP process from an imported ELF buffer
 * @session: Session to create the process for
 * @create: Creation parameters; @create->init.filehandle and @create->init.file
 *          must be zero
 *
 * For sessions with no handle table to name the ELF buffer by, such as those
 * of the legacy shim.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_session_init_create(struct qda_session *session, struct qda_init_create_args *create)
{
	return qda_fastrpc_invoke(QDA_FASTRPC_RMID_INIT_CREATE, create, session);
}

/**
 * qda_release_dsp_process() - Tear down a session's DSP process
 * @session: Session whose process is released
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_release_dsp_process(struct qda_session *session)
{
	return qda_fastrpc_invoke(QDA_FASTRPC_RMID_INIT_RELEASE, NULL, session);
}

/**
 * qda_ioctl_mmap() - Map a buffer into the DSP's address space
 * @dev: DRM device structure
 * @data: User-space data (struct drm_qda_mem_map)
 * @file_priv: DRM file private data
 *
 * Fields a request type does not use must be zero, so that a field given a
 * meaning later cannot already carry a value an older caller left in it.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_mmap(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct qda_session *session = file_priv->driver_priv;
	struct drm_qda_mem_map *map_req = data;
	struct drm_gem_object *map_obj = NULL;
	u32 type;
	int err;

	/* Output only; the unmap ioctl takes the handle this returns */
	if (map_req->map_handle)
		return -EINVAL;

	switch (map_req->request) {
	case QDA_REQUEST_MMAP:
		/*
		 * A plain mapping has no region attributes, offset or
		 * DSP-side identifier, so a caller that set them asked for
		 * something this request does not do.
		 */
		if (map_req->attrs || map_req->offset || map_req->dsp_handle)
			return -EINVAL;

		type = QDA_FASTRPC_RMID_INIT_MMAP;
		break;
	case QDA_REQUEST_MEM_MAP:
		type = QDA_FASTRPC_RMID_INIT_MEM_MAP;
		break;
	default:
		return -EINVAL;
	}

	err = qda_fastrpc_invoke_obj(type, data, session, &map_obj);
	if (err)
		return err;

	if (!map_obj)
		return -EINVAL;

	/*
	 * Record the mapping now that the DSP has made it, so that the unmap
	 * can name it by handle and the buffer it maps stays referenced for as
	 * long as the DSP has it. qda_fastrpc_invoke() resolved the buffer and
	 * left it in @map_obj for exactly this.
	 */
	err = qda_session_mapping_add(session, map_obj, map_req->request, map_req->dsp_handle,
				      map_req->vaddrout, map_req->size, &map_req->map_handle);
	if (err) {
		/*
		 * The mapping cannot be named, so it would be unreachable:
		 * take it down again rather than leave the DSP holding a
		 * mapping nothing can remove.
		 */
		struct qda_mapping orphan = {
			.request = map_req->request,
			.dsp_handle = map_req->dsp_handle,
			.vaddr = map_req->vaddrout,
			.size = map_req->size,
		};

		qda_session_unmap(session, &orphan);
	}

	drm_gem_object_put(map_obj);

	return err;
}

/**
 * qda_session_unmap() - Ask the DSP to drop a mapping
 * @session: Session the mapping belongs to
 * @mapping: Mapping to remove, as recorded when it was made
 *
 * Everything the DSP is told comes from @mapping, so a caller only has to
 * name the mapping rather than describe it.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_session_unmap(struct qda_session *session, struct qda_mapping *mapping)
{
	u32 type = mapping->request == QDA_REQUEST_MEM_MAP ?
		   QDA_FASTRPC_RMID_INIT_MEM_UNMAP : QDA_FASTRPC_RMID_INIT_MUNMAP;

	return qda_fastrpc_invoke(type, mapping, session);
}

/**
 * qda_ioctl_munmap() - Remove a buffer's mapping from the DSP's address space
 * @dev: DRM device structure
 * @data: User-space data (struct drm_qda_mem_unmap)
 * @file_priv: DRM file private data
 *
 * The caller only names the mapping; the address, length and request type
 * come from what the driver recorded when it made it. The mapping leaves the
 * session's table before the DSP is asked, so a second unmap of the same
 * handle finds nothing rather than racing the first, and the buffer is
 * released only once the DSP has confirmed it is done with the mapping.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_munmap(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct qda_session *session = file_priv->driver_priv;
	struct drm_qda_mem_unmap *unmap_req = data;
	struct qda_mapping *mapping;
	int err;

	if (unmap_req->pad)
		return -EINVAL;

	mapping = qda_session_mapping_take(session, unmap_req->map_handle);
	if (!mapping)
		return -ENOENT;

	err = qda_session_unmap(session, mapping);
	if (err) {
		/*
		 * The DSP still has the mapping, so put it back for the unmap
		 * to be retried, rather than dropping the buffer it holds.
		 */
		if (xa_err(xa_store(&session->mappings, unmap_req->map_handle,
				    mapping, GFP_KERNEL)))
			qda_session_mapping_free(mapping);

		return err;
	}

	qda_session_mapping_free(mapping);

	return 0;
}
