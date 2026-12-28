// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/capability.h>
#include <linux/mutex.h>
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
 * meaning later cannot already carry a value an older caller left in it. The
 * check is therefore per type: the bytes a type defines are its own, and only
 * the rest have to be zero.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_query(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct qda_dev *qdev = qda_dev_from_drm(dev);
	struct drm_qda_query *args = data;
	u8 *payload = args->payload.reserved;

	switch (args->query_type) {
	case QDA_QUERY_DSP_NAME:
		/* Takes no input, so the whole payload must be zero */
		if (!mem_is_zero(payload, sizeof(args->payload.reserved)))
			return -EINVAL;

		strscpy(args->payload.dsp_name, qdev->dsp_name,
			sizeof(args->payload.dsp_name));
		return 0;
	case QDA_QUERY_DSP_CAPABILITIES:
		if (!mem_is_zero(payload + sizeof(args->payload.cap),
				 sizeof(args->payload.reserved) - sizeof(args->payload.cap)))
			return -EINVAL;

		return qda_get_dsp_capability(qdev, file_priv->driver_priv,
					      args->payload.cap.attribute_id,
					      &args->payload.cap.capability);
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
	} else if (!err && (type == QDA_FASTRPC_RMID_INIT_ATTACH ||
			    type == QDA_FASTRPC_RMID_INIT_CREATE_STATIC)) {
		/*
		 * The session only moves to the attached domain once the DSP
		 * has accepted it; a failed attach leaves it where it was.
		 * @attached is published after @pd so that anything seeing the
		 * flag also sees the domain it belongs to.
		 */
		WRITE_ONCE(session->pd, ctx->pd);
		smp_store_release(&session->attached, true);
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

	return qda_session_init_create(file_priv->driver_priv, &create);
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
 * Return: 0 on success, -EBUSY if the session has attached to a DSP-resident
 * domain, negative error code on failure
 */
int qda_session_init_create(struct qda_session *session, struct qda_init_create_args *create)
{
	/*
	 * A session reaches exactly one protection domain, so an attached one
	 * cannot also own a process; the attach would be left in place on the
	 * DSP with nothing on this side tracking it.
	 */
	if (smp_load_acquire(&session->attached))
		return -EBUSY;

	return qda_fastrpc_invoke(QDA_FASTRPC_RMID_INIT_CREATE, create, session);
}

/**
 * qda_get_dsp_capability() - Read one DSP capability attribute
 * @qdev: Device whose DSP to query
 * @session: Session the query is issued on if the cache is still empty
 * @attribute_id: Attribute to read
 * @capability: Receives the value of the attribute
 *
 * The attributes are fetched from the DSP once per device and served from the
 * cache afterwards, to every session. The cache is only written by a query
 * that succeeded.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_get_dsp_capability(struct qda_dev *qdev, struct qda_session *session,
			   u32 attribute_id, u32 *capability)
{
	int err;

	if (attribute_id >= QDA_MAX_DSP_ATTRIBUTES)
		return -EOVERFLOW;

	guard(mutex)(&qdev->attr_lock);

	if (!qdev->valid_attributes) {
		err = qda_fastrpc_invoke(QDA_FASTRPC_TYPE_GET_DSP_INFO, qdev->dsp_attributes,
					 session);
		if (err == (int)QDA_FASTRPC_DSP_UNSUPPORTED_API)
			return -EOPNOTSUPP;
		if (err)
			return err;

		qdev->valid_attributes = true;
	}

	*capability = qdev->dsp_attributes[attribute_id];

	return 0;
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
 * qda_session_needs_release() - Does this session still hold DSP-side state?
 * @session: Session being closed
 *
 * True for a session that created a process, and for one that attached to a
 * DSP-resident domain: an attach has no init memory of its own, so the two
 * cases have to be asked about separately.
 *
 * Return: true if qda_release_dsp_process() must be issued
 */
bool qda_session_needs_release(struct qda_session *session)
{
	return READ_ONCE(session->init_mem_gem_obj) || smp_load_acquire(&session->attached);
}

/*
 * Attach to a static PD named by @name. The DSP expects the remote heap with
 * the first attach after it booted and never again, so the heap is sent only
 * until one attach has succeeded; the lock keeps two concurrent first
 * attaches from both sending it.
 */
static int qda_attach_static_pd(struct qda_session *session, const char *name, u32 namelen)
{
	struct qda_dev *qdev = session->qda_dev;
	struct qda_static_pd_args sargs = {
		.name = name,
		.namelen = namelen,
	};
	int err;

	/* @namelen counts the NUL, which must be the only one in the name */
	if (!namelen || namelen > sizeof_field(struct drm_qda_remote_attach, name))
		return -EINVAL;
	if (strnlen(name, namelen) != namelen - 1)
		return -EINVAL;

	/* A session reaches one domain, so it may neither own a process nor attach twice */
	if (qda_session_needs_release(session))
		return -EBUSY;

	/* A DSP with no reserved region has no heap to give the domain */
	if (!qdev->remote_heap_size)
		return -ENODEV;

	guard(mutex)(&qdev->remote_heap_lock);

	if (!qdev->audio_init_mem) {
		sargs.heap.addr = qdev->remote_heap_addr;
		sargs.heap.size = qdev->remote_heap_size;
	}

	err = qda_fastrpc_invoke(QDA_FASTRPC_RMID_INIT_CREATE_STATIC, &sargs, session);
	if (!err)
		qdev->audio_init_mem = true;

	return err;
}

/**
 * qda_session_attach() - Attach a session to a DSP-resident protection domain
 * @session: Session to attach
 * @pd_type: QDA_ATTACH_ROOT_PD, QDA_ATTACH_SENSORS_PD or QDA_ATTACH_AUDIO_PD
 * @name: Kernel copy of the static PD name (QDA_ATTACH_AUDIO_PD only), or NULL
 * @namelen: Length of @name including the NUL, or 0 if the domain is unnamed
 *
 * Shared by the accel UAPI and the legacy shim. The domains this attaches to
 * are shared by every client of the DSP rather than created for the caller,
 * so attaching requires CAP_SYS_ADMIN; the check lives here rather than on
 * the ioctl so that both interfaces are subject to it.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_session_attach(struct qda_session *session, u32 pd_type, const char *name,
		       u32 namelen)
{
	int pd;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	switch (pd_type) {
	case QDA_ATTACH_ROOT_PD:
		pd = QDA_ROOT_PD;
		break;
	case QDA_ATTACH_SENSORS_PD:
		pd = QDA_SENSORS_PD;
		break;
	case QDA_ATTACH_AUDIO_PD:
		return qda_attach_static_pd(session, name, namelen);
	default:
		return -EINVAL;
	}

	/*
	 * Root and Sensors are unnamed domains, so a caller that supplied a
	 * name asked for something this attach does not do.
	 */
	if (namelen)
		return -EINVAL;

	/* A session reaches one domain, so it may neither own a process nor attach twice */
	if (qda_session_needs_release(session))
		return -EBUSY;

	return qda_fastrpc_invoke(QDA_FASTRPC_RMID_INIT_ATTACH, &pd, session);
}

/**
 * qda_ioctl_attach() - Attach to a DSP-resident protection domain
 * @dev: DRM device structure
 * @data: User-space data (struct drm_qda_remote_attach)
 * @file_priv: DRM file private data
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_attach(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct drm_qda_remote_attach *args = data;

	/*
	 * The bytes of @name past @namelen must be zero, which for an unnamed
	 * domain is all of them.
	 */
	if (args->namelen > sizeof(args->name) ||
	    !mem_is_zero(args->name + args->namelen, sizeof(args->name) - args->namelen))
		return -EINVAL;

	return qda_session_attach(file_priv->driver_priv, args->pd_type,
				  args->namelen ? (const char *)args->name : NULL, args->namelen);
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
	struct drm_qda_mem_map *map_req = data;
	struct qda_mem_map_args args = {
		.map = *map_req,
	};
	int err;

	/* Output only; the unmap ioctl takes the handle this returns */
	if (map_req->map_handle)
		return -EINVAL;

	if (map_req->request == QDA_REQUEST_MMAP &&
	    (map_req->attrs || map_req->offset || map_req->dsp_handle)) {
		/*
		 * A plain mapping has no region attributes, offset or
		 * DSP-side identifier, so a caller that set them asked for
		 * something this request does not do.
		 */
		return -EINVAL;
	}

	err = qda_session_mem_map(file_priv->driver_priv, &args);
	if (err)
		return err;

	map_req->vaddrout = args.map.vaddrout;
	map_req->map_handle = args.map.map_handle;

	return 0;
}

/**
 * qda_session_mem_map() - Map a buffer into the DSP's address space
 * @session: Session to map for
 * @args: Mapping parameters; @args->map.vaddrout and @args->map.map_handle
 *        are filled in on success
 *
 * Records the mapping so the unmap can name it by handle, and so the buffer
 * stays referenced for as long as the DSP has it mapped. Callers with no
 * handle table, such as the legacy shim, supply @args->obj instead of naming
 * the buffer by handle.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_session_mem_map(struct qda_session *session, struct qda_mem_map_args *args)
{
	struct drm_gem_object *map_obj = NULL;
	u32 type;
	int err;

	switch (args->map.request) {
	case QDA_REQUEST_MMAP:
		type = QDA_FASTRPC_RMID_INIT_MMAP;
		break;
	case QDA_REQUEST_MEM_MAP:
		type = QDA_FASTRPC_RMID_INIT_MEM_MAP;
		break;
	default:
		return -EINVAL;
	}

	err = qda_fastrpc_invoke_obj(type, args, session, &map_obj);
	if (err)
		return err;

	if (!map_obj)
		return -EINVAL;

	/*
	 * The request resolved the buffer and left it in @map_obj for exactly
	 * this: the mapping takes its own reference, so the buffer outlives
	 * the handle or fd it was named by.
	 */
	err = qda_session_mapping_add(session, map_obj, args->map.request, args->map.dsp_handle,
				      args->map.vaddrout, args->map.size, &args->map.map_handle);
	if (err) {
		/*
		 * The mapping cannot be named, so it would be unreachable:
		 * take it down again rather than leave the DSP holding a
		 * mapping nothing can remove.
		 */
		struct qda_mapping orphan = {
			.request = args->map.request,
			.dsp_handle = args->map.dsp_handle,
			.vaddr = args->map.vaddrout,
			.size = args->map.size,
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
	struct drm_qda_mem_unmap *unmap_req = data;

	if (unmap_req->pad)
		return -EINVAL;

	return qda_session_mem_unmap(file_priv->driver_priv, unmap_req->map_handle);
}

/**
 * qda_session_set_option() - Set a per-session option
 * @session: Session to update
 * @request_id: Option to set (QDA_SET_OPTION_*)
 * @value: Option-specific value
 *
 * Shared by the accel UAPI and the legacy shim's FASTRPC_IOCTL_SET_OPTION.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_session_set_option(struct qda_session *session, u32 request_id, u32 value)
{
	switch (request_id) {
	case QDA_SET_OPTION_POLL_MODE:
		if (!session->qda_dev->poll_mode_supported)
			return -EOPNOTSUPP;

		if (value == QDA_POLL_MODE_ENABLE)
			WRITE_ONCE(session->poll_mode, true);
		else if (value == QDA_POLL_MODE_DISABLE)
			WRITE_ONCE(session->poll_mode, false);
		else
			return -EINVAL;

		return 0;
	default:
		return -EINVAL;
	}
}

/**
 * qda_ioctl_set_option() - Set a per-file option
 * @dev: DRM device structure
 * @data: User-space data (struct drm_qda_set_option)
 * @file_priv: DRM file private data
 *
 * The payload an option does not use must be zero, so that a field given a
 * meaning later cannot already carry a value an older caller left in it. The
 * check is therefore per option: the bytes an option defines are its own, and
 * only the rest have to be zero.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_ioctl_set_option(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct drm_qda_set_option *args = data;

	switch (args->request_id) {
	case QDA_SET_OPTION_POLL_MODE:
		/* POLL_MODE owns @value, so only the payload past it must be zero */
		if (!mem_is_zero(args->payload.reserved + sizeof(args->payload.value),
				 sizeof(args->payload.reserved) - sizeof(args->payload.value)))
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	return qda_session_set_option(file_priv->driver_priv, args->request_id,
				      args->payload.value);
}

/**
 * qda_session_mem_unmap() - Remove a mapping, naming it by handle
 * @session: Session the mapping belongs to
 * @map_handle: Handle the map call returned
 *
 * The mapping leaves the session's table before the DSP is asked, so a second
 * unmap of the same handle finds nothing rather than racing the first, and the
 * buffer is released only once the DSP has confirmed it is done with it. A
 * mapping the DSP refuses to drop stays recorded so the unmap can be retried.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_session_mem_unmap(struct qda_session *session, u32 map_handle)
{
	struct qda_mapping *mapping;
	int err;

	mapping = qda_session_mapping_take(session, map_handle);
	if (!mapping)
		return -ENOENT;

	err = qda_session_unmap(session, mapping);
	if (err) {
		/*
		 * The DSP still has the mapping, so put it back for the unmap
		 * to be retried, rather than dropping the buffer it holds.
		 */
		if (xa_err(xa_store(&session->mappings, map_handle, mapping, GFP_KERNEL)))
			qda_session_mapping_free(mapping);

		return err;
	}

	qda_session_mapping_free(mapping);

	return 0;
}
