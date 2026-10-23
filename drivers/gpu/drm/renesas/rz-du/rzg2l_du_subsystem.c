// SPDX-License-Identifier: GPL-2.0+
/*
 * RZ/G2L Display Unit subsystem DRM driver
 *
 * The DU instances of a display subsystem are bound as components of a single
 * DRM device, owned by the display subsystem driver.
 *
 * Copyright (C) 2026 Renesas Electronics Corporation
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
#include <drm/drm_managed.h>
#include <drm/drm_of.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#include "rzg2l_du_drv.h"
#include "rzg2l_du_kms.h"

/* -----------------------------------------------------------------------------
 * DU instance
 */

struct rzg2l_du_instance {
	struct device *dev;
	const struct rzg2l_du_device_info *info;
	void __iomem *mmio;
};

static int rzg2l_du_instance_bind(struct device *dev, struct device *master,
				  void *data)
{
	struct rzg2l_du_instance *du = dev_get_drvdata(dev);
	struct drm_device *ddev = data;
	struct rzg2l_du_device *rcdu;
	int ret;

	rcdu = drmm_kzalloc(ddev, sizeof(*rcdu), GFP_KERNEL);
	if (!rcdu)
		return -ENOMEM;

	rcdu->dev = du->dev;
	rcdu->info = du->info;
	rcdu->mmio = du->mmio;
	rcdu->ddev = ddev;

	rcdu->index = ddev->mode_config.num_crtc;

	if (!rcdu->index)
		drm_dev_set_dma_dev(ddev, dev);

	ret = rzg2l_du_modeset_init_du(rcdu);
	if (ret < 0)
		return ret;

	if (WARN_ON(drm_crtc_index(&rcdu->crtcs[0].crtc) != rcdu->index))
		return -EINVAL;

	return 0;
}

static const struct component_ops rzg2l_du_instance_ops = {
	.bind = rzg2l_du_instance_bind,
};

int rzg2l_du_instance_probe(struct platform_device *pdev)
{
	struct rzg2l_du_instance *du;
	int ret;

	du = devm_kzalloc(&pdev->dev, sizeof(*du), GFP_KERNEL);
	if (!du)
		return -ENOMEM;

	du->dev = &pdev->dev;
	du->info = of_device_get_match_data(du->dev);

	du->mmio = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(du->mmio))
		return PTR_ERR(du->mmio);

	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	platform_set_drvdata(pdev, du);

	return component_add(&pdev->dev, &rzg2l_du_instance_ops);
}

void rzg2l_du_instance_remove(struct platform_device *pdev)
{
	component_del(&pdev->dev, &rzg2l_du_instance_ops);
}

/* -----------------------------------------------------------------------------
 * Display subsystem
 */

static int rzg2l_du_subsystem_bind(struct device *dev)
{
	struct drm_device *ddev;
	int ret;

	ddev = drm_dev_alloc(&rzg2l_du_drm_driver, dev);
	if (IS_ERR(ddev))
		return PTR_ERR(ddev);

	dev_set_drvdata(dev, ddev);

	ret = rzg2l_du_modeset_init_drm(ddev);
	if (ret < 0)
		goto error;

	ret = component_bind_all(dev, ddev);
	if (ret < 0)
		goto error;

	ret = rzg2l_du_modeset_init_finish(ddev);
	if (ret < 0)
		goto error_unbind;

	ret = drm_dev_register(ddev, 0);
	if (ret)
		goto error_unbind;

	drm_info(ddev, "Device %s probed with %u CRTCs\n",
		 dev_name(dev), ddev->mode_config.num_crtc);

	drm_client_setup(ddev, NULL);

	return 0;

error_unbind:
	drm_kms_helper_poll_fini(ddev);
	component_unbind_all(dev, ddev);
error:
	dev_set_drvdata(dev, NULL);
	drm_dev_put(ddev);
	return ret;
}

static void rzg2l_du_subsystem_unbind(struct device *dev)
{
	struct drm_device *ddev = dev_get_drvdata(dev);

	drm_dev_unregister(ddev);
	drm_atomic_helper_shutdown(ddev);
	drm_kms_helper_poll_fini(ddev);

	component_unbind_all(dev, ddev);

	dev_set_drvdata(dev, NULL);
	drm_dev_put(ddev);
}

static const struct component_master_ops rzg2l_du_subsystem_ops = {
	.bind = rzg2l_du_subsystem_bind,
	.unbind = rzg2l_du_subsystem_unbind,
};

static int rzg2l_du_subsystem_probe(struct platform_device *pdev)
{
	struct component_match *match = NULL;
	struct device *dev = &pdev->dev;
	unsigned int i;

	if (drm_firmware_drivers_only())
		return -ENODEV;

	/* Each ports entry references the ports node of a DU instance. */
	for (i = 0; ; i++) {
		struct device_node *ports;

		ports = of_parse_phandle(dev->of_node, "ports", i);
		if (!ports)
			break;

		if (of_device_is_available(ports->parent))
			drm_of_component_match_add(dev, &match,
						   component_compare_of,
						   ports->parent);

		of_node_put(ports);
	}

	if (IS_ERR(match))
		return dev_err_probe(dev, PTR_ERR(match), "failed to build the component match\n");

	if (!match)
		return dev_err_probe(dev, -ENODEV, "no enabled DU instance in ports\n");

	return component_master_add_with_match(dev, &rzg2l_du_subsystem_ops,
					       match);
}

static void rzg2l_du_subsystem_remove(struct platform_device *pdev)
{
	component_master_del(&pdev->dev, &rzg2l_du_subsystem_ops);
}

static void rzg2l_du_subsystem_shutdown(struct platform_device *pdev)
{
	drm_atomic_helper_shutdown(platform_get_drvdata(pdev));
}

static const struct of_device_id rzg2l_du_subsystem_of_table[] = {
	{ .compatible = "renesas,r9a09g047-display-subsystem" },
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, rzg2l_du_subsystem_of_table);

struct platform_driver rzg2l_du_subsystem_driver = {
	.probe		= rzg2l_du_subsystem_probe,
	.remove		= rzg2l_du_subsystem_remove,
	.shutdown	= rzg2l_du_subsystem_shutdown,
	.driver		= {
		.name	= "rzg2l-du-subsystem",
		.of_match_table = rzg2l_du_subsystem_of_table,
	},
};
