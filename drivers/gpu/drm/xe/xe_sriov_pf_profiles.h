/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_SRIOV_PF_PROFILES_H_
#define _XE_SRIOV_PF_PROFILES_H_

#include <linux/types.h>

struct drm_printer;
struct xe_device;
struct xe_vgpu_profile;

int xe_sriov_pf_profiles_init(struct xe_device *xe);
int xe_sriov_pf_profiles_hold(struct xe_device *xe, const char *name);
void xe_sriov_pf_profiles_release(struct xe_device *xe);
void xe_sriov_pf_profiles_print(struct xe_device *xe, struct drm_printer *p);

size_t xe_sriov_pf_profiles_enum_locked(struct xe_device *xe, const char *names[], size_t size);
const struct xe_vgpu_profile *xe_sriov_pf_profiles_find_locked(struct xe_device *xe,
							       const char *name);

#endif
