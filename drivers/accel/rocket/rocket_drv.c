// SPDX-License-Identifier: GPL-2.0-only
/* Copyright 2024-2025 Tomeu Vizoso <tomeu@tomeuvizoso.net> */

#include <drm/drm_accel.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/rocket_accel.h>
#include <linux/clk.h>
#include <linux/component.h>
#include <linux/err.h>
#include <linux/iommu.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

#include "rocket_device.h"
#include "rocket_drv.h"
#include "rocket_gem.h"
#include "rocket_job.h"

/*
 * Facade device, used to expose a single DRM device to userspace, that
 * schedules jobs to any RKNN cores in the system.
 */
static struct platform_device *drm_dev;

static void
rocket_iommu_domain_destroy(struct kref *kref)
{
	struct rocket_iommu_domain *domain = container_of(kref, struct rocket_iommu_domain, kref);

	iommu_domain_free(domain->domain);
	domain->domain = NULL;
	kfree(domain);
}

static struct rocket_iommu_domain*
rocket_iommu_domain_create(struct device *dev)
{
	struct rocket_iommu_domain *domain = kmalloc_obj(*domain);
	void *err;

	if (!domain)
		return ERR_PTR(-ENOMEM);

	domain->domain = iommu_paging_domain_alloc(dev);
	if (IS_ERR(domain->domain)) {
		err = ERR_CAST(domain->domain);
		kfree(domain);
		return err;
	}
	kref_init(&domain->kref);

	return domain;
}

struct rocket_iommu_domain *
rocket_iommu_domain_get(struct rocket_file_priv *rocket_priv)
{
	kref_get(&rocket_priv->domain->kref);
	return rocket_priv->domain;
}

void
rocket_iommu_domain_put(struct rocket_iommu_domain *domain)
{
	kref_put(&domain->kref, rocket_iommu_domain_destroy);
}

static int
rocket_open(struct drm_device *dev, struct drm_file *file)
{
	struct rocket_device *rdev = to_rocket_device(dev);
	struct rocket_file_priv *rocket_priv;
	u64 start, end;
	int ret;

	if (!try_module_get(THIS_MODULE))
		return -EINVAL;

	rocket_priv = kzalloc_obj(*rocket_priv);
	if (!rocket_priv) {
		ret = -ENOMEM;
		goto err_put_mod;
	}

	rocket_priv->rdev = rdev;
	rocket_priv->domain = rocket_iommu_domain_create(rdev->cores[0]->dev);
	if (IS_ERR(rocket_priv->domain)) {
		ret = PTR_ERR(rocket_priv->domain);
		goto err_free;
	}

	file->driver_priv = rocket_priv;

	start = rocket_priv->domain->domain->geometry.aperture_start;
	end = rocket_priv->domain->domain->geometry.aperture_end;
	drm_mm_init(&rocket_priv->mm, start, end - start + 1);
	mutex_init(&rocket_priv->mm_lock);

	ret = rocket_job_open(rocket_priv);
	if (ret)
		goto err_mm_takedown;

	return 0;

err_mm_takedown:
	mutex_destroy(&rocket_priv->mm_lock);
	drm_mm_takedown(&rocket_priv->mm);
	rocket_iommu_domain_put(rocket_priv->domain);
err_free:
	kfree(rocket_priv);
err_put_mod:
	module_put(THIS_MODULE);
	return ret;
}

static void
rocket_postclose(struct drm_device *dev, struct drm_file *file)
{
	struct rocket_file_priv *rocket_priv = file->driver_priv;

	rocket_job_close(rocket_priv);
	mutex_destroy(&rocket_priv->mm_lock);
	drm_mm_takedown(&rocket_priv->mm);
	rocket_iommu_domain_put(rocket_priv->domain);
	kfree(rocket_priv);
	module_put(THIS_MODULE);
}

static const struct drm_ioctl_desc rocket_drm_driver_ioctls[] = {
#define ROCKET_IOCTL(n, func) \
	DRM_IOCTL_DEF_DRV(ROCKET_##n, rocket_ioctl_##func, 0)

	ROCKET_IOCTL(CREATE_BO, create_bo),
	ROCKET_IOCTL(SUBMIT, submit),
	ROCKET_IOCTL(PREP_BO, prep_bo),
	ROCKET_IOCTL(FINI_BO, fini_bo),
};

DEFINE_DRM_ACCEL_FOPS(rocket_accel_driver_fops);

/*
 * Rocket driver version:
 * - 1.0 - initial interface
 */
static const struct drm_driver rocket_drm_driver = {
	.driver_features	= DRIVER_COMPUTE_ACCEL | DRIVER_GEM,
	.open			= rocket_open,
	.postclose		= rocket_postclose,
	.gem_create_object	= rocket_gem_create_object,
	.ioctls			= rocket_drm_driver_ioctls,
	.num_ioctls		= ARRAY_SIZE(rocket_drm_driver_ioctls),
	.fops			= &rocket_accel_driver_fops,
	.name			= "rocket",
	.desc			= "rocket DRM",
};

static int rocket_core_bind(struct device *dev, struct device *master, void *data)
{
	struct rocket_device *rdev = data;
	struct rocket_core *core = dev_get_drvdata(dev);
	int ret;

	core->rdev = rdev;
	core->index = rdev->num_cores;

	ret = rocket_core_init(core);
	if (ret)
		return ret;

	rdev->cores[rdev->num_cores++] = core;

	return 0;
}

static void rocket_core_unbind(struct device *dev, struct device *master, void *data)
{
	struct rocket_device *rdev = data;
	struct rocket_core *core = dev_get_drvdata(dev);

	rocket_core_fini(core);
	rdev->cores[core->index] = NULL;
	rdev->num_cores--;
}

static const struct component_ops rocket_core_ops = {
	.bind = rocket_core_bind,
	.unbind = rocket_core_unbind,
};

static int rocket_probe(struct platform_device *pdev)
{
	struct rocket_core *core;
	int ret;

	core = devm_kzalloc(&pdev->dev, sizeof(*core), GFP_KERNEL);
	if (!core)
		return -ENOMEM;

	core->dev = &pdev->dev;
	platform_set_drvdata(pdev, core);

	ret = rocket_core_probe(core);
	if (ret)
		return ret;

	return component_add(&pdev->dev, &rocket_core_ops);
}

static void rocket_remove(struct platform_device *pdev)
{
	component_del(&pdev->dev, &rocket_core_ops);
}

static const struct of_device_id dt_match[] = {
	{ .compatible = "rockchip,rk3588-rknn-core" },
	{}
};
MODULE_DEVICE_TABLE(of, dt_match);

static int rocket_device_runtime_resume(struct device *dev)
{
	struct rocket_core *core = dev_get_drvdata(dev);
	int err;

	err = clk_bulk_prepare_enable(ARRAY_SIZE(core->clks), core->clks);
	if (err) {
		dev_err(dev, "failed to enable (%d) clocks for core %d\n", err, core->index);
		return err;
	}

	return 0;
}

static int rocket_device_runtime_suspend(struct device *dev)
{
	struct rocket_core *core = dev_get_drvdata(dev);

	if (!rocket_job_is_idle(core))
		return -EBUSY;

	clk_bulk_disable_unprepare(ARRAY_SIZE(core->clks), core->clks);

	return 0;
}

EXPORT_GPL_DEV_PM_OPS(rocket_pm_ops) = {
	RUNTIME_PM_OPS(rocket_device_runtime_suspend, rocket_device_runtime_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};

static struct platform_driver rocket_driver = {
	.probe = rocket_probe,
	.remove = rocket_remove,
	.driver	 = {
		.name = "rocket",
		.pm = pm_ptr(&rocket_pm_ops),
		.of_match_table = dt_match,
	},
};

static int rocket_bind(struct device *dev)
{
	struct rocket_device *rdev;
	int ret;

	rdev = rocket_device_init(dev, &rocket_drm_driver);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev),
				     "failed to initialize rocket device\n");

	ret = component_bind_all(dev, rdev);
	if (ret)
		return ret;

	ret = drm_dev_register(&rdev->ddev, 0);
	if (ret)
		goto err_unbind;

	return 0;

err_unbind:
	component_unbind_all(dev, rdev);
	return ret;
}

static void rocket_unbind(struct device *dev)
{
	struct rocket_device *rdev = dev_get_drvdata(dev);

	drm_dev_unplug(&rdev->ddev);
	component_unbind_all(dev, rdev);
}

static const struct component_master_ops rocket_master_ops = {
	.bind = rocket_bind,
	.unbind = rocket_unbind,
};

static int rocket_facade_probe(struct platform_device *pdev)
{
	struct component_match *match = NULL;
	struct device_node *np;

	for_each_matching_node(np, dt_match) {
		if (!of_device_is_available(np))
			continue;

		component_match_add_release(&pdev->dev, &match,
					    component_release_of,
					    component_compare_of,
					    of_node_get(np));
	}

	if (!match)
		return -ENODEV;

	return component_master_add_with_match(&pdev->dev, &rocket_master_ops,
					       match);
}

static void rocket_facade_remove(struct platform_device *pdev)
{
	component_master_del(&pdev->dev, &rocket_master_ops);
}

static struct platform_driver rocket_facade_driver = {
	.probe = rocket_facade_probe,
	.remove = rocket_facade_remove,
	.driver	 = {
		.name = "rknn",
	},
};

static int __init rocket_register(void)
{
	int ret;

	ret = platform_driver_register(&rocket_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&rocket_facade_driver);
	if (ret)
		goto err_unregister_core;

	drm_dev = platform_device_register_simple("rknn", -1, NULL, 0);
	if (IS_ERR(drm_dev)) {
		ret = PTR_ERR(drm_dev);
		goto err_unregister_drm;
	}

	return 0;

err_unregister_drm:
	platform_driver_unregister(&rocket_facade_driver);
err_unregister_core:
	platform_driver_unregister(&rocket_driver);
	return ret;
}

static void __exit rocket_unregister(void)
{
	platform_device_unregister(drm_dev);
	platform_driver_unregister(&rocket_facade_driver);
	platform_driver_unregister(&rocket_driver);
}

module_init(rocket_register);
module_exit(rocket_unregister);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DRM driver for the Rockchip NPU IP");
MODULE_AUTHOR("Tomeu Vizoso");
