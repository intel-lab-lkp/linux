// SPDX-License-Identifier: GPL-2.0-only
/* Copyright 2024-2025 Tomeu Vizoso <tomeu@tomeuvizoso.net> */

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>
#include <linux/array_size.h>
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>

#include "rocket_device.h"

struct rocket_device *rocket_device_init(struct platform_device *pdev,
					 const struct drm_driver *rocket_drm_driver,
					 const struct rocket_soc_data *soc_data)
{
	struct device *dev = &pdev->dev;
	struct rocket_device *rdev;
	struct drm_device *ddev;
	int err;

	rdev = devm_drm_dev_alloc(dev, rocket_drm_driver, struct rocket_device, ddev);
	if (IS_ERR(rdev))
		return rdev;

	ddev = &rdev->ddev;
	dev_set_drvdata(dev, rdev);

	rdev->soc_data = soc_data;
	rdev->max_cores = soc_data->num_cores;

	rdev->cores = drmm_kzalloc(ddev, array_size(soc_data->num_cores,
					 sizeof(*rdev->cores)), GFP_KERNEL);
	if (!rdev->cores)
		return ERR_PTR(-ENOMEM);

	for (unsigned int i = 0; i < rdev->max_cores; i++)
		mutex_init(&rdev->cores[i].vm_lock);

	dma_set_max_seg_size(dev, UINT_MAX);

	err = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(soc_data->dma_bits));
	if (err)
		return ERR_PTR(err);

	/*
	 * Tie the mutex lifetimes to the DRM device, not the platform
	 * device: the devres group is released when the last core unbinds,
	 * while GEM BOs of still-open fds can outlive it.
	 */
	err = drmm_mutex_init(ddev, &rdev->sched_lock);
	if (err)
		return ERR_PTR(-ENOMEM);

	err = drmm_mutex_init(ddev, &rdev->reset_lock);
	if (err)
		return ERR_PTR(-ENOMEM);

	err = drm_dev_register(ddev, 0);
	if (err)
		return ERR_PTR(err);

	return rdev;
}

void rocket_device_fini(struct rocket_device *rdev)
{
	WARN_ON(rdev->num_cores > 0);

	drm_dev_unregister(&rdev->ddev);
}
