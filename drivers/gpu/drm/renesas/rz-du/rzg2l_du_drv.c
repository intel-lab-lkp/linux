// SPDX-License-Identifier: GPL-2.0+
/*
 * RZ/G2L Display Unit DRM driver
 *
 * Copyright (C) 2023 Renesas Electronics Corporation
 *
 * Based on rcar_du_drv.c
 */

#include <linux/component.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_of.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#include "rzg2l_du_drv.h"
#include "rzg2l_du_kms.h"

/* -----------------------------------------------------------------------------
 * Device Information
 */

static const struct rzg2l_du_device_info rzg2l_du_r9a07g043u_info = {
	.channels_mask = BIT(0),
	.routes = {
		[RZG2L_DU_OUTPUT_DPAD0] = {
			.possible_outputs = BIT(0),
			.port = 0,
		},
	},
	.mode_clock_min = 20875,
	.mode_clock_max = 83500,
};

static const struct rzg2l_du_device_info rzg2l_du_r9a07g044_info = {
	.channels_mask = BIT(0),
	.routes = {
		[RZG2L_DU_OUTPUT_DSI0] = {
			.possible_outputs = BIT(0),
			.port = 0,
		},
		[RZG2L_DU_OUTPUT_DPAD0] = {
			.possible_outputs = BIT(0),
			.port = 1,
		}
	},
	.mode_clock_min = 20875,
	.mode_clock_max = 83500,
};

static const struct rzg2l_du_device_info rzg2l_du_r9a08g046_info = {
	.channels_mask = BIT(0),
	.routes = {
		[RZG2L_DU_OUTPUT_DSI0] = {
			.possible_outputs = BIT(0),
			.port = 0,
		},
		[RZG2L_DU_OUTPUT_DPAD0] = {
			.possible_outputs = BIT(0),
			.port = 1,
		},
		[RZG2L_DU_OUTPUT_LVDS0] = {
			.possible_outputs = BIT(0),
			.port = 2,
		},
	},
	.mode_clock_min = 5440,
	.mode_clock_max = 87000,
};

static const struct rzg2l_du_device_info rzg2l_du_r9a09g047_info = {
	.channels_mask = BIT(0),
	.routes = {
		[RZG2L_DU_OUTPUT_DSI0] = {
			.possible_outputs = BIT(0),
			.port = 0,
		},
		[RZG2L_DU_OUTPUT_DPAD0] = {
			.possible_outputs = BIT(0),
			.port = 1,
		},
		[RZG2L_DU_OUTPUT_LVDS0] = {
			.possible_outputs = BIT(0),
			.port = 2,
		},
		[RZG2L_DU_OUTPUT_LVDS1] = {
			.possible_outputs = BIT(0),
			.port = 3,
		},
	},
	.features = RZG2L_DU_FEATURE_COMPONENT,
	.mode_clock_min = 5400,
	.mode_clock_max = 87000,
};

static const struct rzg2l_du_device_info rzg2l_du_r9a09g057_info = {
	.channels_mask = BIT(0),
	.routes = {
		[RZG2L_DU_OUTPUT_DSI0] = {
			.possible_outputs = BIT(0),
			.port = 0,
		},
	},
};

static const struct rzg2l_du_device_info rzg2l_du_r9a09g077_info = {
	.channels_mask = BIT(0),
	.routes = {
		[RZG2L_DU_OUTPUT_DPAD0] = {
			.possible_outputs = BIT(0),
			.port = 0,
		},
	},
	.features = RZG2L_DU_FEATURE_DPIO_OE,
	.mode_clock_min = 5000,
	.mode_clock_max = 100000,
};

static const struct of_device_id rzg2l_du_of_table[] = {
	{ .compatible = "renesas,r9a07g043u-du", .data = &rzg2l_du_r9a07g043u_info },
	{ .compatible = "renesas,r9a07g044-du", .data = &rzg2l_du_r9a07g044_info },
	{ .compatible = "renesas,r9a08g046-du", .data = &rzg2l_du_r9a08g046_info },
	{ .compatible = "renesas,r9a09g047-du", .data = &rzg2l_du_r9a09g047_info },
	{ .compatible = "renesas,r9a09g057-du", .data = &rzg2l_du_r9a09g057_info },
	{ .compatible = "renesas,r9a09g077-du", .data = &rzg2l_du_r9a09g077_info },
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, rzg2l_du_of_table);

const char *rzg2l_du_output_name(enum rzg2l_du_output output)
{
	static const char * const names[] = {
		[RZG2L_DU_OUTPUT_DSI0] = "DSI0",
		[RZG2L_DU_OUTPUT_DPAD0] = "DPAD0",
		[RZG2L_DU_OUTPUT_LVDS0] = "LVDS0",
		[RZG2L_DU_OUTPUT_LVDS1] = "LVDS1"
	};

	if (output >= ARRAY_SIZE(names))
		return "UNKNOWN";

	return names[output];
}

/* -----------------------------------------------------------------------------
 * DRM operations
 */

DEFINE_DRM_GEM_DMA_FOPS(rzg2l_du_fops);

static const struct drm_driver rzg2l_du_driver = {
	.driver_features	= DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	DRM_GEM_DMA_DRIVER_OPS_WITH_DUMB_CREATE(rzg2l_du_dumb_create),
	DRM_FBDEV_DMA_DRIVER_OPS,
	.fops			= &rzg2l_du_fops,
	.name			= "rzg2l-du",
	.desc			= "Renesas RZ/G2L Display Unit",
	.major			= 1,
	.minor			= 0,
};

/* -----------------------------------------------------------------------------
 * Power management
 */

static int rzg2l_du_pm_suspend(struct device *dev)
{
	return drm_mode_config_helper_suspend(dev_get_drvdata(dev));
}

static int rzg2l_du_pm_resume(struct device *dev)
{
	return drm_mode_config_helper_resume(dev_get_drvdata(dev));
}

static DEFINE_SIMPLE_DEV_PM_OPS(rzg2l_du_pm_ops,
				rzg2l_du_pm_suspend, rzg2l_du_pm_resume);

/* -----------------------------------------------------------------------------
 * DU instance
 */

static int rzg2l_du_instance_init(struct device *dev, struct drm_device *ddev)
{
	struct rzg2l_du_device *rcdu;
	int ret;

	rcdu = drmm_kzalloc(ddev, sizeof(*rcdu), GFP_KERNEL);
	if (!rcdu)
		return -ENOMEM;

	rcdu->dev = dev;
	rcdu->info = of_device_get_match_data(dev);
	rcdu->ddev = ddev;

	rcdu->mmio = devm_platform_ioremap_resource(to_platform_device(dev), 0);
	if (IS_ERR(rcdu->mmio))
		return PTR_ERR(rcdu->mmio);

	rcdu->index = ddev->mode_config.num_crtc;

	ret = rzg2l_du_modeset_init_du(rcdu);
	if (ret < 0)
		return ret;

	if (WARN_ON(drm_crtc_index(&rcdu->crtcs[0].crtc) != rcdu->index))
		return -EINVAL;

	return 0;
}

static int rzg2l_du_instance_bind(struct device *dev, struct device *master,
				  void *data)
{
	return rzg2l_du_instance_init(dev, data);
}

static const struct component_ops rzg2l_du_instance_ops = {
	.bind = rzg2l_du_instance_bind,
};

/* -----------------------------------------------------------------------------
 * DRM device
 */

struct rzg2l_du_drm {
	struct drm_device ddev;
};

static int rzg2l_du_drm_init(struct device *dev, bool has_components)
{
	struct rzg2l_du_drm *rzgdrm;
	struct drm_device *ddev;
	int ret;

	rzgdrm = devm_drm_dev_alloc(dev, &rzg2l_du_driver,
				    struct rzg2l_du_drm, ddev);
	if (IS_ERR(rzgdrm))
		return PTR_ERR(rzgdrm);

	ddev = &rzgdrm->ddev;

	ret = rzg2l_du_modeset_init_drm(ddev);
	if (ret < 0)
		goto error;

	ret = rzg2l_du_instance_init(dev, ddev);
	if (ret < 0)
		goto error;

	if (has_components) {
		ret = component_bind_all(dev, ddev);
		if (ret < 0)
			goto error;
	}

	ret = rzg2l_du_modeset_init_finish(ddev);
	if (ret < 0)
		goto error_fini;

	/*
	 * Register the DRM device with the core and the connectors with
	 * sysfs.
	 */
	ret = drm_dev_register(ddev, 0);
	if (ret)
		goto error_fini;

	dev_set_drvdata(dev, ddev);

	drm_info(ddev, "Device %s probed\n", dev_name(dev));

	drm_client_setup(ddev, NULL);

	return 0;

error_fini:
	drm_kms_helper_poll_fini(ddev);
	if (has_components)
		component_unbind_all(dev, ddev);
error:
	/*
	 * Don't use dev_err_probe(), as it would overwrite the probe deferral
	 * reason recorded while initializing the DRM/KMS objects.
	 */
	if (ret != -EPROBE_DEFER)
		dev_err(dev, "failed to initialize DRM/KMS (%d)\n", ret);

	return ret;
}

static void rzg2l_du_drm_fini(struct device *dev, bool has_components)
{
	struct drm_device *ddev = dev_get_drvdata(dev);

	drm_dev_unregister(ddev);
	drm_atomic_helper_shutdown(ddev);
	drm_kms_helper_poll_fini(ddev);

	if (has_components)
		component_unbind_all(dev, ddev);

	dev_set_drvdata(dev, NULL);
}

/* -----------------------------------------------------------------------------
 * Component master
 */

static int rzg2l_du_master_bind(struct device *dev)
{
	return rzg2l_du_drm_init(dev, true);
}

static void rzg2l_du_master_unbind(struct device *dev)
{
	rzg2l_du_drm_fini(dev, true);
}

static const struct component_master_ops rzg2l_du_master_ops = {
	.bind = rzg2l_du_master_bind,
	.unbind = rzg2l_du_master_unbind,
};

static bool rzg2l_du_is_master(struct device *dev,
			       struct component_match **match)
{
	const struct rzg2l_du_device_info *info = of_device_get_match_data(dev);
	const struct of_device_id *of_id;
	bool is_master = false;

	/* first available matching DU instance is the master */
	for_each_available_child_of_node_scoped(dev->of_node->parent, np) {
		of_id = of_match_node(dev->driver->of_match_table, np);
		if (!of_id || of_id->data != info)
			continue;

		if (!is_master) {
			if (np != dev->of_node)
				return false;

			is_master = true;
			if (!match)
				break;

			continue;
		}

		drm_of_component_match_add(dev, match, component_compare_of, np);
		if (IS_ERR(*match))
			break;
	}

	return is_master;
}

static int rzg2l_du_instance_probe(struct device *dev)
{
	const struct rzg2l_du_device_info *info = of_device_get_match_data(dev);
	struct component_match *match = NULL;

	if (!(info->features & RZG2L_DU_FEATURE_COMPONENT))
		return rzg2l_du_drm_init(dev, false);

	if (!rzg2l_du_is_master(dev, &match))
		return component_add(dev, &rzg2l_du_instance_ops);

	if (IS_ERR(match))
		return PTR_ERR(match);

	if (!match)
		return rzg2l_du_drm_init(dev, false);

	return component_master_add_with_match(dev, &rzg2l_du_master_ops, match);
}

static void rzg2l_du_instance_remove(struct device *dev)
{
	const struct rzg2l_du_device_info *info = of_device_get_match_data(dev);

	if (info->features & RZG2L_DU_FEATURE_COMPONENT) {
		if (!rzg2l_du_is_master(dev, NULL)) {
			component_del(dev, &rzg2l_du_instance_ops);
			return;
		}

		component_master_del(dev, &rzg2l_du_master_ops);
	}

	if (dev_get_drvdata(dev))
		rzg2l_du_drm_fini(dev, false);
}

/* -----------------------------------------------------------------------------
 * Platform driver
 */

static void rzg2l_du_remove(struct platform_device *pdev)
{
	rzg2l_du_instance_remove(&pdev->dev);
}

static void rzg2l_du_shutdown(struct platform_device *pdev)
{
	drm_atomic_helper_shutdown(platform_get_drvdata(pdev));
}

static int rzg2l_du_probe(struct platform_device *pdev)
{
	int ret;

	if (drm_firmware_drivers_only())
		return -ENODEV;

	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	return rzg2l_du_instance_probe(&pdev->dev);
}

static struct platform_driver rzg2l_du_platform_driver = {
	.probe		= rzg2l_du_probe,
	.remove		= rzg2l_du_remove,
	.shutdown	= rzg2l_du_shutdown,
	.driver		= {
		.pm	= pm_sleep_ptr(&rzg2l_du_pm_ops),
		.name	= "rzg2l-du",
		.of_match_table = rzg2l_du_of_table,
	},
};

module_platform_driver(rzg2l_du_platform_driver);

MODULE_AUTHOR("Biju Das <biju.das.jz@bp.renesas.com>");
MODULE_DESCRIPTION("Renesas RZ/G2L Display Unit DRM Driver");
MODULE_LICENSE("GPL");
