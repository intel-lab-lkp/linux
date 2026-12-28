// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/auxiliary_bus.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <drm/drm_accel.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_print.h>
#include <drm/qda_accel.h>

#include "qda_drv.h"
#include "qda_fastrpc.h"
#include "qda_gem.h"
#include "qda_ioctl.h"
#include "qda_prime.h"

/**
 * qda_session_alloc() - Create a session on a device
 * @qdev: Device to create the session on
 *
 * The caller holds the initial reference and drops it with qda_session_put().
 *
 * Return: The new session, or ERR_PTR on failure
 */
struct qda_session *qda_session_alloc(struct qda_dev *qdev)
{
	struct qda_session *session;

	session = kzalloc_obj(*session);
	if (!session)
		return ERR_PTR(-ENOMEM);

	session->qda_dev = qdev;
	/*
	 * Wraps after 2^31 sessions on one device, which no real workload
	 * reaches: a session lasts as long as the file it was opened on.
	 */
	session->remote_session_id = atomic_inc_return(&qdev->session_id_seq);
	INIT_LIST_HEAD(&session->msg_buf_pool);
	mutex_init(&session->msg_buf_pool_lock);
	/* ALLOC1 so handle 0 is never issued and names no mapping */
	xa_init_flags(&session->mappings, XA_FLAGS_ALLOC1);
	kref_init(&session->ref);

	return session;
}
EXPORT_SYMBOL_FOR_MODULES(qda_session_alloc, "qda_fastrpc_shim");

static int qda_open(struct drm_device *dev, struct drm_file *file)
{
	struct qda_dev *qdev = qda_dev_from_drm(dev);
	struct qda_session *session;

	session = qda_session_alloc(qdev);
	if (IS_ERR(session))
		return PTR_ERR(session);

	session->file = file;
	file->driver_priv = session;

	return 0;
}

/*
 * Runs once the owner and every invocation of the session are gone, so the
 * context bank is held for as long as the DSP may still write into a buffer
 * allocated from it.
 */
static void qda_session_release(struct kref *ref)
{
	struct qda_session *session = container_of(ref, struct qda_session, ref);

	qda_session_msg_buf_pool_destroy(session);
	qda_session_mappings_destroy(session);

	if (session->init_mem_gem_obj)
		drm_gem_object_put(&session->init_mem_gem_obj->base);

	if (session->assigned_iommu_dev)
		qda_memory_manager_release_device(session->assigned_iommu_dev);

	mutex_destroy(&session->msg_buf_pool_lock);
	kfree(session);
}

/**
 * qda_session_get() - Take a reference on a session
 * @session: Session to reference
 */
void qda_session_get(struct qda_session *session)
{
	kref_get(&session->ref);
}
EXPORT_SYMBOL_FOR_MODULES(qda_session_get, "qda_fastrpc_shim");

/**
 * qda_session_put() - Drop a reference on a session
 * @session: Session to release
 */
void qda_session_put(struct qda_session *session)
{
	kref_put(&session->ref, qda_session_release);
}
EXPORT_SYMBOL_FOR_MODULES(qda_session_put, "qda_fastrpc_shim");

/**
 * qda_session_mapping_add() - Record a mapping the DSP has made
 * @session: Session the mapping belongs to
 * @obj: Buffer that was mapped
 * @request: QDA_REQUEST_* the mapping was made with
 * @dsp_handle: Identifier the DSP tracks the buffer by, for MEM_MAP
 * @vaddr: Address the DSP reported it mapped the buffer at
 * @size: Length the DSP was told to map
 * @handle: Returned handle naming the mapping
 *
 * Takes a reference on @obj, so the buffer outlives the GEM handle it was
 * named by and the DSP cannot be left using memory that has been freed. The
 * reference is dropped by qda_session_mapping_free().
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_session_mapping_add(struct qda_session *session, struct drm_gem_object *obj,
			    u32 request, s32 dsp_handle, u64 vaddr, u64 size, u32 *handle)
{
	struct qda_mapping *mapping;
	u32 id;
	int ret;

	mapping = kzalloc_obj(*mapping);
	if (!mapping)
		return -ENOMEM;

	mapping->request = request;
	mapping->dsp_handle = dsp_handle;
	mapping->vaddr = vaddr;
	mapping->size = size;

	ret = xa_alloc(&session->mappings, &id, mapping, xa_limit_32b, GFP_KERNEL);
	if (ret) {
		kfree(mapping);
		return ret;
	}

	drm_gem_object_get(obj);
	mapping->obj = obj;
	*handle = id;

	return 0;
}

/**
 * qda_session_mapping_take() - Remove a mapping from the session and return it
 * @session: Session the mapping belongs to
 * @handle: Handle the map ioctl returned
 *
 * The mapping leaves the table before the DSP is asked to unmap it, so a
 * second unmap of the same handle finds nothing rather than racing the first.
 * The caller owns the returned mapping and either frees it with
 * qda_session_mapping_free() once the DSP has dropped it, or puts it back if
 * the DSP refused.
 *
 * Return: The mapping, or NULL if @handle names none
 */
struct qda_mapping *qda_session_mapping_take(struct qda_session *session, u32 handle)
{
	return xa_erase(&session->mappings, handle);
}

/**
 * qda_session_mapping_free() - Release a mapping and the buffer it held
 * @mapping: Mapping previously removed with qda_session_mapping_take()
 *
 * Only call this once the DSP is known not to be using the mapping any more,
 * since it drops the reference that keeps the buffer alive.
 */
void qda_session_mapping_free(struct qda_mapping *mapping)
{
	drm_gem_object_put(mapping->obj);
	kfree(mapping);
}

/**
 * qda_session_mappings_destroy() - Release every mapping a session still has
 * @session: Session being torn down
 *
 * Runs with the session's last reference gone, so nothing can add a mapping
 * while the table is emptied. Only the buffer references are released here:
 * releasing the session's process has already made the DSP drop every
 * mapping it held for it.
 */
void qda_session_mappings_destroy(struct qda_session *session)
{
	struct qda_mapping *mapping;
	unsigned long id;

	xa_for_each(&session->mappings, id, mapping) {
		xa_erase(&session->mappings, id);
		qda_session_mapping_free(mapping);
	}

	xa_destroy(&session->mappings);
}

static void qda_postclose(struct drm_device *dev, struct drm_file *file)
{
	struct qda_session *session = file->driver_priv;

	/*
	 * The mappings are not taken down one by one first: releasing the
	 * process makes the DSP drop every mapping it held for it, while an
	 * unmap issued against a process that is going away is refused, and
	 * freeing the buffer after such a refusal would leave the DSP using
	 * memory that has been freed. What the session still holds is released
	 * with it, by qda_session_mappings_destroy().
	 *
	 * Only a session that created a process or attached to a DSP-resident
	 * domain has something to release. The release is attempted whether or
	 * not the device is still plugged: the init memory is the process
	 * heap, which the DSP uses for as long as the process exists, so it
	 * must not be dropped while the DSP may still be writing into it. If
	 * the transport is gone the request fails, which is the one case where
	 * the DSP is known not to be using it any more.
	 */
	if (qda_session_needs_release(session))
		qda_release_dsp_process(session);

	qda_session_put(session);
}

DEFINE_DRM_ACCEL_FOPS(qda_accel_fops);

static const struct drm_ioctl_desc qda_ioctls[] = {
	DRM_IOCTL_DEF_DRV(QDA_QUERY, qda_ioctl_query, 0),
	DRM_IOCTL_DEF_DRV(QDA_GEM_CREATE, qda_ioctl_gem_create, 0),
	DRM_IOCTL_DEF_DRV(QDA_GEM_MMAP_OFFSET, qda_ioctl_gem_mmap_offset, 0),
	DRM_IOCTL_DEF_DRV(QDA_REMOTE_INVOKE, qda_ioctl_invoke, 0),
	DRM_IOCTL_DEF_DRV(QDA_REMOTE_SESSION_CREATE, qda_ioctl_init_create, 0),
	DRM_IOCTL_DEF_DRV(QDA_REMOTE_MMAP, qda_ioctl_mmap, 0),
	DRM_IOCTL_DEF_DRV(QDA_REMOTE_MUNMAP, qda_ioctl_munmap, 0),
	DRM_IOCTL_DEF_DRV(QDA_REMOTE_SESSION_ATTACH, qda_ioctl_attach, 0),
	DRM_IOCTL_DEF_DRV(QDA_SET_OPTION, qda_ioctl_set_option, 0),
};

static const struct drm_driver qda_drm_driver = {
	.driver_features = DRIVER_GEM | DRIVER_COMPUTE_ACCEL,
	.fops = &qda_accel_fops,
	.open = qda_open,
	.postclose = qda_postclose,
	.ioctls = qda_ioctls,
	.num_ioctls = ARRAY_SIZE(qda_ioctls),
	.gem_prime_import = qda_gem_prime_import,
	.gem_prime_import_sg_table = qda_gem_prime_import_sg_table,
	.prime_fd_to_handle = qda_prime_fd_to_handle,
	.name = QDA_DRIVER_NAME,
	.desc = "Qualcomm DSP Accelerator Driver",
};

struct qda_dev *qda_alloc_device(struct device *dev)
{
	struct qda_dev *qdev;

	qdev = devm_drm_dev_alloc(dev, &qda_drm_driver, struct qda_dev, drm_dev);
	if (IS_ERR(qdev))
		return ERR_CAST(qdev);

	INIT_LIST_HEAD(&qdev->cb_devs);
	mutex_init(&qdev->import_lock);
	mutex_init(&qdev->remote_heap_lock);
	mutex_init(&qdev->attr_lock);
	xa_init_flags(&qdev->ctx_xa, XA_FLAGS_ALLOC1);
	qdev->ctx_next = 1;
	atomic64_set(&qdev->ctx_seq, 0);
	atomic_set(&qdev->session_id_seq, 0);

	return qdev;
}

int qda_init_device(struct qda_dev *qdev, int num_cbs)
{
	int ret;

	qdev->iommu_mgr = devm_kzalloc(qdev->dev, sizeof(*qdev->iommu_mgr), GFP_KERNEL);
	if (!qdev->iommu_mgr)
		return -ENOMEM;

	ret = qda_memory_manager_init(qdev->iommu_mgr, num_cbs);
	if (ret)
		drm_err(&qdev->drm_dev, "Failed to initialize memory manager: %d\n", ret);

	return ret;
}

void qda_deinit_device(struct qda_dev *qdev)
{
	qda_memory_manager_exit(qdev->iommu_mgr);
	xa_destroy(&qdev->ctx_xa);
	mutex_destroy(&qdev->attr_lock);
	mutex_destroy(&qdev->remote_heap_lock);
	mutex_destroy(&qdev->import_lock);
}

int qda_register_device(struct qda_dev *qdev)
{
	int ret;

	ret = drm_dev_register(&qdev->drm_dev, 0);
	if (ret) {
		drm_err(&qdev->drm_dev, "Failed to register DRM device: %d\n", ret);
		return ret;
	}

	/*
	 * The legacy FastRPC interface is served by a separate module, which
	 * needs a device per DSP domain to bind to. Put one on the auxiliary
	 * bus and let the driver core handle discovery, ordering and module
	 * loading; the module is optional, so failing to create it is not
	 * fatal to the accel interface.
	 *
	 * The auxiliary bus names devices <modname>.<name>.<id> and requires
	 * the name to be unique across the bus, so every DSP domain needs its
	 * own id. The accel minor index is unique per registered device.
	 */
	qdev->legacy_auxdev = auxiliary_device_create(qdev->dev, KBUILD_MODNAME,
						      QDA_LEGACY_AUXDEV_NAME, qdev,
						      qdev->drm_dev.accel->index);
	if (!qdev->legacy_auxdev)
		drm_warn(&qdev->drm_dev, "Failed to create legacy FastRPC device\n");

	return 0;
}

void qda_unregister_device(struct qda_dev *qdev)
{
	if (qdev->legacy_auxdev) {
		auxiliary_device_destroy(qdev->legacy_auxdev);
		qdev->legacy_auxdev = NULL;
	}
}

MODULE_AUTHOR("Qualcomm AI Infra Team");
MODULE_DESCRIPTION("Qualcomm DSP Accelerator Driver");
MODULE_LICENSE("GPL");
