/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __QDA_MEMORY_MANAGER_H__
#define __QDA_MEMORY_MANAGER_H__

#include <linux/device.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>

struct qda_dev;
struct qda_gem_obj;
struct qda_session;
struct qda_soc_data;

/**
 * struct qda_iommu_device - A context bank available for memory allocation
 *
 * Wraps one compute context bank device. A context bank serves at most
 * @max_sessions sessions at a time, which is one for all but the shared ADSP
 * bank; that is what keeps the buffers of one session out of the address
 * space of another.
 *
 * The object outlives its registration: a session keeps a reference through
 * @ref, so the context bank can be unregistered while a session still holds
 * it.
 */
struct qda_iommu_device {
	/**
	 * @dev: The context bank device to allocate from. A reference is
	 * held on it for as long as this object lives, because the platform
	 * device is destroyed when the rpmsg channel goes away while buffers
	 * allocated from it may still be freed afterwards.
	 */
	struct device *dev;
	/** @qdev: Back-pointer to the parent QDA device */
	struct qda_dev *qdev;
	/** @sid: Stream ID the DSP identifies this context bank by */
	u32 sid;
	/**
	 * @soc_data: SoC parameters needed to translate between DMA and
	 * DSP-visible addresses. Held here so that freeing a buffer does not
	 * have to reach the device through @qdev.
	 */
	const struct qda_soc_data *soc_data;
	/** @session_count: Sessions currently holding this context bank */
	unsigned int session_count;
	/**
	 * @max_sessions: Sessions this context bank may serve at once. One,
	 * unless qda_memory_manager_set_max_sessions() has raised it.
	 */
	unsigned int max_sessions;
	/**
	 * @buffer_count: Buffers still allocated or imported from this
	 * context bank. The bank only takes a first session again once this
	 * drops to zero, so a buffer that outlives its session cannot be
	 * placed in the address space of the next owner.
	 */
	unsigned int buffer_count;
	/** @ref: Reference count controlling when the object is freed */
	struct kref ref;
	/** @lock: Protects @session_count, @max_sessions and @buffer_count */
	spinlock_t lock;
};

/**
 * struct qda_memory_manager - Registry of the device's context banks
 *
 * Holds every context bank of one QDA device and hands them out to sessions,
 * one each unless a bank has been allowed to serve several.
 */
struct qda_memory_manager {
	/** @devices: Array of registered context banks, sized to @max_devices */
	struct qda_iommu_device **devices;
	/** @max_devices: Capacity of the @devices array */
	int max_devices;
	/** @assignment_lock: Protects registration and assignment */
	struct mutex assignment_lock;
};

int qda_memory_manager_init(struct qda_memory_manager *mem_mgr, int max_devices);
void qda_memory_manager_exit(struct qda_memory_manager *mem_mgr);

int qda_memory_manager_register_device(struct qda_memory_manager *mem_mgr,
				       struct qda_iommu_device *iommu_dev);
void qda_memory_manager_unregister_device(struct qda_memory_manager *mem_mgr,
					  struct qda_iommu_device *iommu_dev);
void qda_memory_manager_set_max_sessions(struct qda_iommu_device *iommu_dev,
					 unsigned int max_sessions);

int qda_memory_manager_assign_device(struct qda_memory_manager *mem_mgr,
				     struct qda_session *session);
void qda_memory_manager_release_device(struct qda_iommu_device *iommu_dev);

void qda_iommu_device_get_buffer(struct qda_iommu_device *iommu_dev);
void qda_iommu_device_put_buffer(struct qda_iommu_device *iommu_dev);

int qda_memory_manager_alloc(struct qda_memory_manager *mem_mgr,
			     struct qda_gem_obj *gem_obj,
			     struct qda_session *session);
void qda_memory_manager_free(struct qda_gem_obj *gem_obj);

#endif /* __QDA_MEMORY_MANAGER_H__ */
