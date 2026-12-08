// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

#include <drm/drm_managed.h>

#include "xe_assert.h"
#include "xe_device.h"
#include "xe_sriov.h"
#include "xe_sriov_pf_helpers.h"
#include "xe_sriov_pf_profiles.h"
#include "xe_sriov_printk.h"

/**
 * DOC: VGPU Profile
 *
 * The VGPU Profile declares the possible usage of the underlying SR-IOV capable
 * hardware for the specific workloads that would meet expected performance.
 *
 * The definition of each VGPU Profile includes at least:
 *
 *  * name of the profile
 *  * number of supported VFs
 *  * configuration details for the PF
 *  * configuration details for each VF
 *
 * While most of the PF and VFs configuration tuning could be done manually
 * using already exposed sriov_admin sysfs attributes, some of the parameters
 * might be either assigned by the PF in suboptimal way or are not available
 * over the sysfs at all, but require debugfs tweaks instead.
 *
 * The VGPU PF configuration includes, if applicable:
 *
 *  * execution quantum,
 *  * preemption timeout,
 *  * scheduling priority.
 *
 * Similarly, the VGPU VFs configuration includes, if applicable:
 *
 *  * execution quantum,
 *  * preemption timeout,
 *  * scheduling priority,
 *  * GGTT size (on each tile),
 *  * VRAM size (total, split evenly between tiles),
 *  * GuC context and doorbells.
 *
 * Each VGPU Profile definition is associated with one or more PCI device IDs
 * of the PF, so only profiles compatible with the given device can be selected.
 */

static void vgpu_profile_fini(struct xe_vgpu_profile *profile)
{
	kfree(profile->name);
	kfree(profile->desc);
	kfree(profile->devids);
	list_del(&profile->link);
}

static void vgpu_profile_free(struct xe_vgpu_profile *profile)
{
	vgpu_profile_fini(profile);
	kfree(profile);
}

static struct xe_vgpu_profile *find_profile(const struct list_head *head, const char *name)
{
	struct xe_vgpu_profile *profile;

	list_for_each_entry(profile, head, link) {
		if (sysfs_streq(name, profile->name))
			return profile;
	}

	return NULL;
}

static void delete_profiles(struct list_head *head)
{
	struct xe_vgpu_profile *profile, *next;

	list_for_each_entry_safe(profile, next, head, link)
		vgpu_profile_free(profile);
}

static unsigned int pf_num_profiles(struct xe_device *xe)
{
	xe_assert(xe, IS_SRIOV_PF(xe));
	lockdep_assert_held(xe_sriov_pf_master_mutex(xe));

	return list_count_nodes(&xe->sriov.pf.profiles.profiles);
}

/**
 * xe_sriov_pf_profiles_hold() - Hold VGPU profiles if the profile is available.
 * @xe: the PF &xe_device
 * @name: name of the VGPU profile that must be available
 *
 * Prevent VGPU profiles from being replaced or deleted, until released by
 * xe_sriov_pf_profiles_release(), so the profile can be used later.
 *
 * Return: 0 on success or -EINVAL if the profile is not available.
 */
int xe_sriov_pf_profiles_hold(struct xe_device *xe, const char *name)
{
	xe_assert(xe, IS_SRIOV_PF(xe));
	guard(mutex)(xe_sriov_pf_master_mutex(xe));

	if (!find_profile(&xe->sriov.pf.profiles.profiles, name))
		return -EINVAL;

	xe->sriov.pf.profiles.holds++;
	return 0;
}

/**
 * xe_sriov_pf_profiles_release() - Release VGPU profiles.
 * @xe: the PF &xe_device
 *
 * Release VGPU profiles held by xe_sriov_pf_profiles_hold().
 */
void xe_sriov_pf_profiles_release(struct xe_device *xe)
{
	xe_assert(xe, IS_SRIOV_PF(xe));
	guard(mutex)(xe_sriov_pf_master_mutex(xe));

	xe_assert(xe, xe->sriov.pf.profiles.holds);
	xe->sriov.pf.profiles.holds--;
}

static void pf_delete_profiles(struct xe_device *xe)
{
	xe_assert(xe, IS_SRIOV_PF(xe));
	lockdep_assert_held(xe_sriov_pf_master_mutex(xe));

	delete_profiles(&xe->sriov.pf.profiles.profiles);

	xe_assert(xe, !pf_num_profiles(xe));
}

static void action_pf_profiles_fini(struct drm_device *drm, void *arg)
{
	struct xe_device *xe = arg;

	guard(mutex)(xe_sriov_pf_master_mutex(xe));
	pf_delete_profiles(xe);
}

/**
 * xe_sriov_pf_profiles_init() - Initialize VGPU Profile Manager.
 * @xe: the PF &xe_device
 *
 * Return: 0 on success or a negative error code on failure.
 */
int xe_sriov_pf_profiles_init(struct xe_device *xe)
{
	xe_assert(xe, IS_SRIOV_PF(xe));

	INIT_LIST_HEAD(&xe->sriov.pf.profiles.profiles);

	return drmm_add_action_or_reset(&xe->drm, action_pf_profiles_fini, xe);
}

/**
 * xe_sriov_pf_profiles_enum_locked() - Enumerate available VGPU profiles.
 * @xe: the PF &xe_device
 * @names: array where to store VGPU profile names
 * @size: size of the @names array
 *
 * Only up to @size names will be stored in the @names array.
 * Note: The caller must hold the master PF mutex.
 *
 * Return: number of the available VGPU profiles.
 */
size_t xe_sriov_pf_profiles_enum_locked(struct xe_device *xe, const char *names[], size_t size)
{
	const struct list_head *head = &xe->sriov.pf.profiles.profiles;
	struct xe_vgpu_profile *profile;
	size_t ret = 0;

	xe_assert(xe, IS_SRIOV_PF(xe));
	lockdep_assert_held(xe_sriov_pf_master_mutex(xe));

	list_for_each_entry(profile, head, link) {
		if (ret < size)
			names[ret] = profile->name;
		ret++;
	}

	return ret;
}

/**
 * xe_sriov_pf_profiles_find_locked() - Find the VGPU profile.
 * @xe: the PF &xe_device
 * @name: name of the VGPU profile to find
 *
 * Note: The caller must hold the master PF mutex.
 *
 * Return: the VGPU Profile definition or NULL if not found.
 */
const struct xe_vgpu_profile *xe_sriov_pf_profiles_find_locked(struct xe_device *xe,
							       const char *name)
{
	xe_assert(xe, IS_SRIOV_PF(xe));
	lockdep_assert_held(xe_sriov_pf_master_mutex(xe));

	return find_profile(&xe->sriov.pf.profiles.profiles, name);
}

static void vgpu_profile_print(const struct xe_vgpu_profile *profile,
			       struct drm_printer *p)
{
	unsigned int n;

	drm_printf(p, "Name: %s\n", profile->name);
	drm_printf(p, "Description: %s\n",
		   profile->desc && *profile->desc ? profile->desc : "(none)");
	drm_puts(p, "Device IDs:");
	for (n = 0; n < profile->num_devids; n++)
		drm_printf(p, " %#06x", profile->devids[n]);
	drm_puts(p, "\n");
	drm_printf(p, "Number of VFs: %u\n", profile->num_vfs);
	drm_printf(p, "PF configuration: EQ %u%s, PT %u%s, PRIORITY %u%s\n",
		   profile->pf.eq, xe_sriov_pf_exec_quantum_unit(profile->pf.eq),
		   profile->pf.pt, xe_sriov_pf_preempt_timeout_unit(profile->pf.pt),
		   profile->pf.priority, xe_sriov_pf_sched_priority_unit(profile->pf.priority));
	drm_printf(p, "VF configuration: EQ %u%s, PT %u%s, PRIORITY %u%s\n",
		   profile->vf.eq, xe_sriov_pf_exec_quantum_unit(profile->vf.eq),
		   profile->vf.pt, xe_sriov_pf_preempt_timeout_unit(profile->vf.pt),
		   profile->vf.priority, xe_sriov_pf_sched_priority_unit(profile->vf.priority));
	drm_printf(p, "VF resources: CTXs %u, DBs %u, GGTT %llu%s, VRAM %llu%s\n",
		   profile->vf.num_ctxs,
		   profile->vf.num_dbs,
		   profile->vf.ggtt_size / SZ_1K,
		   profile->vf.ggtt_size ? "KiB per tile" : "(invalid)",
		   profile->vf.vram_size / SZ_1M,
		   profile->vf.vram_size ? "MiB total" : "(none)");
}

/**
 * xe_sriov_pf_profiles_print() - Print details about available profiles.
 * @xe: the PF &xe_device
 * @p: the &drm_printer
 *
 * This function is for PF use only.
 */
void xe_sriov_pf_profiles_print(struct xe_device *xe, struct drm_printer *p)
{
	const struct list_head *head = &xe->sriov.pf.profiles.profiles;
	struct xe_vgpu_profile *profile;

	xe_assert(xe, IS_SRIOV_PF(xe));
	guard(mutex)(xe_sriov_pf_master_mutex(xe));

	drm_printf(p, "Number of profiles: %u\n", pf_num_profiles(xe));
	list_for_each_entry(profile, head, link) {
		drm_puts(p, "----\n");
		vgpu_profile_print(profile, p);
	}
}
