// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.

#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <drm/drm_print.h>
#include "qda_drv.h"
#include "qda_gem.h"
#include "qda_memory_dma.h"
#include "qda_memory_manager.h"

static void iommu_device_free(struct kref *ref)
{
	struct qda_iommu_device *iommu_dev = container_of(ref, struct qda_iommu_device, ref);

	/*
	 * Paired with the get_device() taken when the context bank was set up.
	 * The platform device is destroyed when the rpmsg channel goes away,
	 * so this reference is what keeps it alive for buffers that are only
	 * freed afterwards.
	 */
	put_device(iommu_dev->dev);
	kfree(iommu_dev);
}

/**
 * qda_iommu_device_get_buffer() - Account a buffer against a context bank
 * @iommu_dev: Context bank the buffer was allocated or imported from
 *
 * Takes a reference on the context bank for the buffer and counts it, so that
 * the bank is not handed to another session while the buffer still exists.
 */
void qda_iommu_device_get_buffer(struct qda_iommu_device *iommu_dev)
{
	kref_get(&iommu_dev->ref);

	guard(spinlock_irqsave)(&iommu_dev->lock);
	iommu_dev->buffer_count++;
}

/**
 * qda_iommu_device_put_buffer() - Drop a buffer's claim on a context bank
 * @iommu_dev: Context bank the buffer was allocated or imported from
 *
 * Undoes qda_iommu_device_get_buffer(). Once the last buffer is gone and the
 * owning session has been released, the bank returns to the free pool.
 */
void qda_iommu_device_put_buffer(struct qda_iommu_device *iommu_dev)
{
	scoped_guard(spinlock_irqsave, &iommu_dev->lock)
		iommu_dev->buffer_count--;

	kref_put(&iommu_dev->ref, iommu_device_free);
}

/*
 * A bank that no session holds but whose buffers have not gone is not
 * reusable: its address space still describes those buffers, so handing it to
 * another session would place them in that session's address space. A bank
 * that may serve several sessions is handed out again while it is already
 * held, which is the whole point of the extra sessions, but it too is only
 * taken from scratch once it is empty.
 */
static bool iommu_device_take(struct qda_iommu_device *iommu_dev)
{
	guard(spinlock_irqsave)(&iommu_dev->lock);

	if (iommu_dev->session_count >= iommu_dev->max_sessions)
		return false;

	if (!iommu_dev->session_count && iommu_dev->buffer_count)
		return false;

	iommu_dev->session_count++;

	return true;
}

/* Take the first bank that is shareable or not, as @shared asks for */
static struct qda_iommu_device *take_device(struct qda_memory_manager *mem_mgr, bool shared)
{
	int i;

	for (i = 0; i < mem_mgr->max_devices; i++) {
		struct qda_iommu_device *iommu_dev = mem_mgr->devices[i];

		if (!iommu_dev || (iommu_dev->max_sessions > 1) != shared)
			continue;

		if (iommu_device_take(iommu_dev)) {
			kref_get(&iommu_dev->ref);
			return iommu_dev;
		}
	}

	return NULL;
}

static struct qda_iommu_device *assign_available_device(struct qda_memory_manager *mem_mgr)
{
	struct qda_iommu_device *selected_dev;

	/*
	 * Exclusive banks first: a bank that may be shared is only handed out
	 * once every other one is held, so sessions are kept apart for as long
	 * as there is a bank to keep them apart in.
	 */
	selected_dev = take_device(mem_mgr, false);
	if (selected_dev)
		return selected_dev;

	return take_device(mem_mgr, true);
}

/**
 * qda_memory_manager_assign_device() - Give a session a context bank
 * @mem_mgr: Memory manager of the device
 * @session: Session to assign a context bank to
 *
 * Assigns a context bank to @session, which holds it until the session is
 * released. A bank is exclusive to one session unless it has been allowed to
 * serve several, and such a bank is only handed out once every exclusive one
 * is held. Does nothing if the session already has a bank.
 *
 * On success the session owns a reference on the context bank and must
 * release it with qda_memory_manager_release_device().
 *
 * Return: 0 on success, -EBUSY if every context bank is already taken
 */
int qda_memory_manager_assign_device(struct qda_memory_manager *mem_mgr,
				     struct qda_session *session)
{
	struct qda_iommu_device *selected_dev;

	guard(mutex)(&mem_mgr->assignment_lock);

	if (session->assigned_iommu_dev)
		return 0;

	selected_dev = assign_available_device(mem_mgr);
	if (!selected_dev) {
		drm_dbg_driver(&session->qda_dev->drm_dev, "No context bank available\n");
		return -EBUSY;
	}

	session->assigned_iommu_dev = selected_dev;

	return 0;
}

/**
 * qda_memory_manager_release_device() - Release a session's context bank
 * @iommu_dev: Device previously obtained from qda_memory_manager_assign_device()
 *
 * Drops the session's reference and frees a place on the context bank up for
 * the next session.
 */
void qda_memory_manager_release_device(struct qda_iommu_device *iommu_dev)
{
	scoped_guard(spinlock_irqsave, &iommu_dev->lock)
		iommu_dev->session_count--;

	kref_put(&iommu_dev->ref, iommu_device_free);
}

/**
 * qda_memory_manager_alloc() - Allocate a buffer for a session
 * @mem_mgr: Memory manager of the device
 * @gem_obj: GEM object to back with the allocation
 * @session: Session the buffer belongs to
 *
 * Allocates from the context bank the session owns, assigning it one on its
 * first allocation.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_memory_manager_alloc(struct qda_memory_manager *mem_mgr, struct qda_gem_obj *gem_obj,
			     struct qda_session *session)
{
	int ret;

	ret = qda_memory_manager_assign_device(mem_mgr, session);
	if (ret)
		return ret;

	return qda_dma_alloc(session->assigned_iommu_dev, gem_obj, gem_obj->size);
}

/**
 * qda_memory_manager_free() - Release a buffer
 * @gem_obj: GEM object to free
 *
 * The buffer remembers the context bank it was allocated from, so no
 * memory manager is needed here.
 */
void qda_memory_manager_free(struct qda_gem_obj *gem_obj)
{
	qda_dma_free(gem_obj);
}

/**
 * qda_memory_manager_register_device() - Add a context bank to the registry
 * @mem_mgr: Memory manager of the device
 * @iommu_dev: Context bank to register
 *
 * Return: 0 on success, -ENOSPC if the registry is full
 */
int qda_memory_manager_register_device(struct qda_memory_manager *mem_mgr,
				       struct qda_iommu_device *iommu_dev)
{
	int i;

	spin_lock_init(&iommu_dev->lock);
	kref_init(&iommu_dev->ref);
	iommu_dev->session_count = 0;
	iommu_dev->max_sessions = 1;

	guard(mutex)(&mem_mgr->assignment_lock);
	for (i = 0; i < mem_mgr->max_devices; i++) {
		if (!mem_mgr->devices[i]) {
			mem_mgr->devices[i] = iommu_dev;
			return 0;
		}
	}

	return -ENOSPC;
}

/**
 * qda_memory_manager_unregister_device() - Remove a context bank
 * @mem_mgr: Memory manager of the device
 * @iommu_dev: Context bank to unregister
 *
 * Takes the registry's reference away. The object itself stays alive until
 * any session still holding it is released.
 */
void qda_memory_manager_unregister_device(struct qda_memory_manager *mem_mgr,
					  struct qda_iommu_device *iommu_dev)
{
	int i;

	scoped_guard(mutex, &mem_mgr->assignment_lock) {
		for (i = 0; i < mem_mgr->max_devices; i++) {
			if (mem_mgr->devices[i] == iommu_dev) {
				mem_mgr->devices[i] = NULL;
				break;
			}
		}
	}

	kref_put(&iommu_dev->ref, iommu_device_free);
}

/**
 * qda_memory_manager_set_max_sessions() - Let a context bank serve several sessions
 * @iommu_dev: Context bank to raise the limit of
 * @max_sessions: Sessions the bank may serve at once
 *
 * Sessions sharing a context bank share its SMMU address space, so this gives
 * up the isolation between them; see Documentation/accel/qda/qda.rst. It
 * exists for DSPs with too few context banks to give every process one, where
 * the alternative is to refuse the session outright. Call before the accel
 * device is registered, while no session can hold the bank.
 */
void qda_memory_manager_set_max_sessions(struct qda_iommu_device *iommu_dev,
					 unsigned int max_sessions)
{
	guard(spinlock_irqsave)(&iommu_dev->lock);

	iommu_dev->max_sessions = max(max_sessions, 1U);
}

/**
 * qda_memory_manager_init() - Initialise the context bank registry
 * @mem_mgr: Memory manager to initialise
 * @max_devices: Number of context banks to make room for
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_memory_manager_init(struct qda_memory_manager *mem_mgr, int max_devices)
{
	if (max_devices <= 0)
		return -EINVAL;

	mem_mgr->devices = kcalloc(max_devices, sizeof(*mem_mgr->devices), GFP_KERNEL);
	if (!mem_mgr->devices)
		return -ENOMEM;

	mem_mgr->max_devices = max_devices;
	mutex_init(&mem_mgr->assignment_lock);

	return 0;
}

/**
 * qda_memory_manager_exit() - Tear down the context bank registry
 * @mem_mgr: Memory manager to tear down
 *
 * Context banks are unregistered as their devices are destroyed, so the
 * registry is expected to be empty by the time this runs.
 */
void qda_memory_manager_exit(struct qda_memory_manager *mem_mgr)
{
	kfree(mem_mgr->devices);
	mem_mgr->devices = NULL;
	mem_mgr->max_devices = 0;
	mutex_destroy(&mem_mgr->assignment_lock);
}
