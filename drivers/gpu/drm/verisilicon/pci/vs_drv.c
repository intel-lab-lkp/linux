// SPDX-License-Identifier: GPL-2.0-only
/*
 * DRM driver for the Verisilicon DC8000 display controller of StarFive BMC
 * SoCs, attached to the host over PCIe.
 *
 * Copyright (C) 2020 VeriSilicon Holdings Co., Ltd.
 * Copyright (C) 2026 StarFive Technology Co., Ltd.
 */
#include <linux/aperture.h>
#include <linux/module.h>
#include <linux/pci.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_ttm.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_ttm_helper.h>
#include <drm/drm_gem_vram_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_module.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#include "vs_dc.h"
#include "vs_drv.h"
#include "vs_virtual.h"

#define DRV_NAME	"verisilicon-dc8000"
#define DRV_DESC	"VeriSilicon DC8000 PCIe DRM driver"
#define DRV_MAJOR	1
#define DRV_MINOR	0

#define PCI_VENDOR_ID_STARFIVE		0x20b5
#define PCI_DEVICE_ID_STARFIVE_DC8000	0xb101
/* FPGA prototype of the BMC on a Synopsys HAPS board */
#define PCI_DEVICE_ID_SYNOPSYS_HAPS_DC8000	0xabcc

static const u64 vs_scr_addr[] = { VS_MEMORY_ADDR0, VS_MEMORY_ADDR1 };

DEFINE_DRM_GEM_FOPS(vs_drm_fops);

static int vs_vram_dumb_create(struct drm_file *file,
			       struct drm_device *dev,
			       struct drm_mode_create_dumb *args)
{
	struct vs_drm_private *priv = to_vs_priv(dev);

	return drm_gem_vram_fill_create_dumb(file, dev, 0,
					     priv->pitch_alignment, args);
}

static const struct drm_driver vs_drm_driver = {
	.driver_features	= DRIVER_MODESET | DRIVER_ATOMIC | DRIVER_GEM,
	.fops			= &vs_drm_fops,
	.name			= DRV_NAME,
	.desc			= DRV_DESC,
	.major			= DRV_MAJOR,
	.minor			= DRV_MINOR,

	.debugfs_init		= drm_vram_mm_debugfs_init,
	.dumb_create		= vs_vram_dumb_create,
	.dumb_map_offset	= drm_gem_ttm_dumb_map_offset,
	DRM_FBDEV_TTM_DRIVER_OPS,
};

static const struct drm_mode_config_funcs vs_mode_config_funcs = {
	.fb_create		= drm_gem_fb_create_with_dirty,
	.atomic_check		= drm_atomic_helper_check,
	.atomic_commit		= drm_atomic_helper_commit,
	.mode_valid		= vs_vd_mode_valid,
};

static const struct drm_mode_config_helper_funcs vs_mode_config_helpers = {
	.atomic_commit_tail = drm_atomic_helper_commit_tail_rpm,
};

static void vs_mode_config_init(struct drm_device *dev)
{
	if (dev->mode_config.max_width == 0 ||
	    dev->mode_config.max_height == 0) {
		dev->mode_config.min_width = 0;
		dev->mode_config.min_height = 0;
		dev->mode_config.max_width = 4096;
		dev->mode_config.max_height = 4096;
	}
	dev->mode_config.funcs = &vs_mode_config_funcs;
	dev->mode_config.helper_private = &vs_mode_config_helpers;
}

static const struct pci_device_id vs_pci_table[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_STARFIVE, PCI_DEVICE_ID_STARFIVE_DC8000) },
	{ PCI_DEVICE(PCI_VENDOR_ID_SYNOPSYS, PCI_DEVICE_ID_SYNOPSYS_HAPS_DC8000) },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(pci, vs_pci_table);

static int vs_drm_device_init(struct drm_device *dev)
{
	int ret;

	ret = vs_dc_pci_init(dev);
	if (ret) {
		drm_err(dev, "fail to init vs dc: %d\n", ret);
		return ret;
	}

	ret = vs_vd_pci_init(dev);
	if (ret) {
		drm_err(dev, "fail to init vs virtual display: %d\n", ret);
		vs_dc_pci_deinit(dev);
		return ret;
	}

	return 0;
}

static void vs_drm_device_deinit(struct drm_device *dev)
{
	vs_vd_pci_deinit(dev);
	vs_dc_pci_deinit(dev);
}

/*
 * The BMC tells the host which of its two host slots the device is plugged
 * into through the last 8 bytes of the memory BAR. The slot decides the
 * address under which the DC sees the memory BAR.
 */
static int vs_set_host_type(struct pci_dev *pdev, struct vs_drm_private *priv)
{
	resource_size_t start = pci_resource_end(pdev, VS_MEM_BAR) - 7;
	void __iomem *vaddr;
	u32 type;

	vaddr = devm_ioremap(&pdev->dev, start, 8);
	if (!vaddr)
		return -ENOMEM;

	type = readl(vaddr);
	devm_iounmap(&pdev->dev, vaddr);

	priv->flags = type ? VS_DC_FLAG_IS_HOST1 : VS_DC_FLAG_IS_HOST0;
	priv->scr_addr = vs_scr_addr[priv->flags];

	dev_info(&pdev->dev, "DC type: %u, host slot: %u\n", type, priv->flags);

	return 0;
}

static int vs_pci_probe(struct pci_dev *pdev, const struct pci_device_id *ent)
{
	struct vs_drm_private *priv;
	struct drm_device *drm;
	int ret;

	ret = aperture_remove_conflicting_pci_devices(pdev, vs_drm_driver.name);
	if (ret) {
		dev_err(&pdev->dev,
			"Failed to remove existing framebuffers: %d\n", ret);
		return ret;
	}

	ret = pcim_enable_device(pdev);
	if (ret) {
		dev_err(&pdev->dev, "fail to enable PCI device: %d\n", ret);
		return ret;
	}

	ret = pcim_request_all_regions(pdev, DRV_NAME);
	if (ret)
		return ret;

	pci_set_master(pdev);

	priv = devm_drm_dev_alloc(&pdev->dev, &vs_drm_driver,
				  struct vs_drm_private, base);
	if (IS_ERR(priv))
		return PTR_ERR(priv);
	drm = &priv->base;
	pci_set_drvdata(pdev, priv);

	spin_lock_init(&priv->irq_lock);
	mutex_init(&priv->bmc_lock);
	INIT_WORK(&priv->single_node_work, vs_single_node_work);
	priv->pitch_alignment = 64;

	ret = vs_set_host_type(pdev, priv);
	if (ret)
		return ret;

	ret = drmm_vram_helper_init(drm, pci_resource_start(pdev, VS_MEM_BAR),
				    pci_resource_len(pdev, VS_MEM_BAR));
	if (ret)
		return ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;

	ret = vs_drm_device_init(drm);
	if (ret)
		return ret;

	vs_mode_config_init(drm);

	ret = drm_vblank_init(drm, drm->mode_config.num_crtc);
	if (ret) {
		drm_err(drm, "fail to init drm vblank: %d\n", ret);
		goto err_deinit;
	}

	drm_mode_config_reset(drm);
	drm_kms_helper_poll_init(drm);

	ret = drm_dev_register(drm, 0);
	if (ret) {
		drm_err(drm, "fail to register drm device: %d\n", ret);
		goto err_poll_fini;
	}

	drm_client_setup(drm, NULL);

	return 0;

err_poll_fini:
	drm_kms_helper_poll_fini(drm);
err_deinit:
	vs_drm_device_deinit(drm);
	return ret;
}

static void vs_pci_remove(struct pci_dev *pdev)
{
	struct vs_drm_private *priv = pci_get_drvdata(pdev);
	struct drm_device *drm = &priv->base;

	drm_dev_unregister(drm);
	drm_kms_helper_poll_fini(drm);
	drm_atomic_helper_shutdown(drm);
	vs_drm_device_deinit(drm);
}

static void vs_pci_shutdown(struct pci_dev *pdev)
{
	struct vs_drm_private *priv = pci_get_drvdata(pdev);
	struct drm_device *drm = &priv->base;

	drm_atomic_helper_shutdown(drm);
	vs_dc_pci_deinit(drm);
}

static struct pci_driver vs_drm_pci_driver = {
	.name = DRV_NAME,
	.id_table = vs_pci_table,
	.probe = vs_pci_probe,
	.remove = vs_pci_remove,
	.shutdown = vs_pci_shutdown,
};

drm_module_pci_driver(vs_drm_pci_driver);

MODULE_DESCRIPTION("VeriSilicon DC8000 PCIe DRM Driver");
MODULE_LICENSE("GPL");
