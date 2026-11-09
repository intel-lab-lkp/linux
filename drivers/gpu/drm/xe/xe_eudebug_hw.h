/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2023-2025 Intel Corporation
 */

#ifndef _XE_EUDEBUG_HW_H_
#define _XE_EUDEBUG_HW_H_

#include <linux/types.h>

struct xe_eudebug;
struct xe_hw_engine;
struct xe_gt;

#if IS_ENABLED(CONFIG_DRM_XE_EUDEBUG)

void xe_eudebug_init_hw_engine(struct xe_hw_engine *hwe, bool enable);

#endif /* CONFIG_DRM_XE_EUDEBUG */

#endif /* _XE_EUDEBUG_HW_H_ */
