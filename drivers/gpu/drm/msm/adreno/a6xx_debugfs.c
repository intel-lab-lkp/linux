// SPDX-License-Identifier: GPL-2.0-only

#include <linux/types.h>
#include <linux/debugfs.h>

#include <drm/drm_file.h>

#include "a6xx_gpu.h"

void a6xx_debugfs_init(struct msm_gpu *gpu, struct drm_minor *minor)
{
	struct adreno_gpu *adreno_gpu = to_adreno_gpu(gpu);
	struct a6xx_gpu *a6xx_gpu = to_a6xx_gpu(adreno_gpu);

	if (!minor)
		return;

	if (!(adreno_gpu->info->quirks & ADRENO_QUIRK_IFPC))
		return;

	debugfs_create_u32("ifpc_count", 0444, minor->debugfs_root,
			   &a6xx_gpu->ifpc_count);
}
