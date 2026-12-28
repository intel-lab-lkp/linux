/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __QDA_DRV_H__
#define __QDA_DRV_H__

#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rpmsg.h>
#include <linux/types.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include "qda_memory_manager.h"
#include "qda_soc.h"

/* Driver identification */
#define QDA_DRIVER_NAME "qda"

/**
 * enum qda_domain - DSP domain an rpmsg channel reaches
 * @QDA_DOMAIN_ADSP: Audio DSP
 * @QDA_DOMAIN_MDSP: Modem DSP
 * @QDA_DOMAIN_SDSP: Sensors DSP
 * @QDA_DOMAIN_CDSP: Compute DSP
 * @QDA_DOMAIN_GDSP: General purpose DSP
 *
 * Behaviour differs per domain in a few places, such as the DMA address
 * width of the context banks and whether unsigned protection domains are
 * supported. The compatible cannot express this: it names the SoC, and
 * every DSP on that SoC shares it. The domain is therefore resolved in the
 * probe, once, and the rest of the driver compares against these values.
 */
enum qda_domain {
	QDA_DOMAIN_ADSP,
	QDA_DOMAIN_MDSP,
	QDA_DOMAIN_SDSP,
	QDA_DOMAIN_CDSP,
	QDA_DOMAIN_GDSP,
};

/**
 * struct qda_session - Per-open-file private data
 *
 * Allocated in qda_open() and stored in drm_file::driver_priv.
 */
struct qda_session {
	/** @qda_dev: Back-pointer to device structure */
	struct qda_dev *qda_dev;
	/** @file: The drm_file this session belongs to */
	struct drm_file *file;
	/** @assigned_iommu_dev: Context bank owned by this session, or NULL */
	struct qda_iommu_device *assigned_iommu_dev;
};

/**
 * struct qda_dev - Main device structure for QDA driver
 *
 * The DRM device is embedded as the first member so that container_of()
 * can recover the qda_dev from any drm_device pointer.
 */
struct qda_dev {
	/** @drm_dev: Embedded DRM device; recover via qda_dev_from_drm() */
	struct drm_device drm_dev;
	/** @rpdev: RPMsg device for communication with the remote processor */
	struct rpmsg_device *rpdev;
	/** @dev: Underlying Linux device */
	struct device *dev;
	/** @cb_devs: Compute context-bank (CB) child devices */
	struct list_head cb_devs;
	/** @iommu_mgr: Registry of this device's context banks */
	struct qda_memory_manager *iommu_mgr;
	/** @import_lock: Serialises PRIME imports, protects @importing_session */
	struct mutex import_lock;
	/**
	 * @importing_session: Session currently importing a buffer. Set only
	 * while @import_lock is held, to pass the session down to the
	 * .gem_prime_import callback, which the DRM core does not hand the
	 * calling file to.
	 */
	struct qda_session *importing_session;
	/** @soc_data: Per-SoC DSP integration parameters */
	const struct qda_soc_data *soc_data;
	/**
	 * @dsp_name: Name of the DSP domain, as given by @label
	 *
	 * Kept verbatim, instance number included, because user space
	 * matches a node to a DSP by this exact string and the legacy shim
	 * names its device nodes after it. Driver behaviour keys on
	 * @domain instead, so the DTB value is interpreted in one place.
	 */
	const char *dsp_name;
	/** @domain: Domain @dsp_name names */
	enum qda_domain domain;
};

/**
 * qda_dev_from_drm - Recover qda_dev from an embedded drm_device pointer
 * @dev: Pointer to the embedded drm_device
 *
 * Return: Pointer to the enclosing qda_dev.
 */
static inline struct qda_dev *qda_dev_from_drm(struct drm_device *dev)
{
	return container_of(dev, struct qda_dev, drm_dev);
}

/* Device allocation (uses devm_drm_dev_alloc internally) */
struct qda_dev *qda_alloc_device(struct device *dev);

/* Core device lifecycle */
int qda_init_device(struct qda_dev *qdev, int num_cbs);
void qda_deinit_device(struct qda_dev *qdev);
int qda_register_device(struct qda_dev *qdev);

#endif /* __QDA_DRV_H__ */
