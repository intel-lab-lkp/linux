// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/fcntl.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_prime.h>
#include "qda_drv.h"
#include "qda_fastrpc.h"
#include "qda_gem.h"
#include "qda_ioctl.h"
#include "qda_legacy_ops.h"
#include "qda_prime.h"

/*
 * A session the shim creates has no DRM file behind it, and so nothing
 * holding the DRM device. Take a reference here: the device is allocated
 * against the rpmsg device and would otherwise be freed on remove while a
 * /dev/fastrpc-* file is still open on it.
 */
static struct qda_session *legacy_session_create(struct qda_dev *qdev)
{
	struct qda_session *session;

	session = qda_session_alloc(qdev);
	if (!IS_ERR(session))
		drm_dev_get(&qdev->drm_dev);

	return session;
}

static void legacy_session_destroy(struct qda_session *session)
{
	struct drm_device *drm_dev = &session->qda_dev->drm_dev;

	qda_session_put(session);
	drm_dev_put(drm_dev);
}

/*
 * The ELF image of a legacy caller is named by file descriptor, so it arrives
 * already imported. An image passed as a bare pointer has no buffer to
 * resolve, so it is only accepted when there is none, i.e. an empty image.
 */
static int legacy_init_create(struct qda_session *session, struct drm_gem_object *elf_obj,
			      u32 filelen, u32 attrs, u32 siglen)
{
	struct qda_init_create_args create = {
		.init = {
			.filelen = filelen,
			.attrs = attrs,
			.siglen = siglen,
		},
		.elf_obj = elf_obj,
	};

	if (!elf_obj && filelen)
		return -EOPNOTSUPP;

	return qda_session_init_create(session, &create);
}

/*
 * The init memory is the process heap, which the DSP uses for as long as the
 * process exists, so the release is attempted whether or not the transport is
 * still there: dropping the heap early would take memory the DSP may still be
 * writing into. A request that fails because the channel has gone is the one
 * case where the DSP is known to be finished with it, so no unplug check is
 * made here either.
 */
static int legacy_release(struct qda_session *session)
{
	/* Only a created process or an accepted attach leaves anything to release */
	if (!qda_session_needs_release(session))
		return 0;

	return qda_release_dsp_process(session);
}

static int legacy_mmap(struct qda_session *session, struct drm_gem_object *obj,
		       u64 vaddrin, u64 size, u32 flags, u64 *vaddrout, u32 *map_handle)
{
	struct qda_mem_map_args args = {
		.map = {
			.request = QDA_REQUEST_MMAP,
			.flags = flags,
			.vaddrin = vaddrin,
			.size = size,
		},
		.obj = obj,
	};
	int err;

	err = qda_session_mem_map(session, &args);
	if (err)
		return err;

	*vaddrout = args.map.vaddrout;
	*map_handle = args.map.map_handle;

	return 0;
}

static int legacy_mem_map(struct qda_session *session, struct drm_gem_object *obj, u32 flags,
			  u32 attrs, u64 offset, u64 vaddrin, u64 size, s32 dsp_handle,
			  u64 *vaddrout, u32 *map_handle)
{
	struct qda_mem_map_args args = {
		.map = {
			.request = QDA_REQUEST_MEM_MAP,
			.flags = flags,
			.attrs = attrs,
			.offset = offset,
			.dsp_handle = dsp_handle,
			.vaddrin = vaddrin,
			.size = size,
		},
		.obj = obj,
	};
	int err;

	err = qda_session_mem_map(session, &args);
	if (err)
		return err;

	*vaddrout = args.map.vaddrout;
	*map_handle = args.map.map_handle;

	return 0;
}

/*
 * The mapping holds the buffer itself, so the shim only has to name it: the
 * address and length the DSP is told come from what the driver recorded.
 */
static int legacy_unmap(struct qda_session *session, u32 map_handle)
{
	return qda_session_mem_unmap(session, map_handle);
}

/*
 * Allocate a buffer for a legacy request that names none of its own, such as
 * a map request that asks the kernel to grow the DSP's heap. The caller owns
 * the returned reference.
 */
static struct drm_gem_object *legacy_alloc_obj(struct qda_session *session, u64 size)
{
	struct qda_dev *qdev = session->qda_dev;

	return qda_gem_create_object(&qdev->drm_dev, qdev->iommu_mgr, size, session);
}

/*
 * As the GEM_CREATE ioctl, but exporting a DMA-BUF rather than installing a
 * handle: a session the shim created has no DRM file to hold handles, and the
 * legacy interface hands buffers to user space as file descriptors anyway.
 */
static struct dma_buf *legacy_alloc_dmabuf(struct qda_session *session, u64 size)
{
	struct qda_dev *qdev = session->qda_dev;
	struct drm_gem_object *gem_obj;
	struct dma_buf *dmabuf;

	gem_obj = qda_gem_create_object(&qdev->drm_dev, qdev->iommu_mgr, size, session);
	if (IS_ERR(gem_obj))
		return ERR_CAST(gem_obj);

	/* O_RDWR so the fd can be mapped writable */
	dmabuf = drm_gem_prime_export(gem_obj, O_RDWR);

	/* The DMA-BUF took its own reference if the export succeeded */
	drm_gem_object_put(gem_obj);

	return dmabuf;
}

/*
 * As the PRIME import path, without the handle: same reason as above. The
 * caller owns the returned reference.
 */
static struct drm_gem_object *legacy_import_dmabuf(struct qda_session *session,
						   struct dma_buf *dmabuf)
{
	return qda_prime_import_dmabuf(&session->qda_dev->drm_dev, session, dmabuf);
}

static int legacy_invoke(struct qda_session *session, u32 handle, u32 sc,
			 struct qda_legacy_invoke_arg *args)
{
	return qda_fastrpc_invoke_legacy(session->qda_dev, session, handle, sc, args);
}

static int legacy_get_dsp_info(struct qda_session *session, u32 attribute_id, u32 *capability)
{
	return qda_get_dsp_capability(session->qda_dev, session, attribute_id, capability);
}

const struct qda_legacy_ops qda_legacy_ops_table = {
	.session_create = legacy_session_create,
	.session_destroy = legacy_session_destroy,
	.init_create = legacy_init_create,
	.attach = qda_session_attach,
	.set_option = qda_session_set_option,
	.release = legacy_release,
	.mmap = legacy_mmap,
	.mem_map = legacy_mem_map,
	.unmap = legacy_unmap,
	.alloc_obj = legacy_alloc_obj,
	.alloc_dmabuf = legacy_alloc_dmabuf,
	.import_dmabuf = legacy_import_dmabuf,
	.invoke = legacy_invoke,
	.get_dsp_info = legacy_get_dsp_info,
};
EXPORT_SYMBOL_FOR_MODULES(qda_legacy_ops_table, "qda_fastrpc_shim");
