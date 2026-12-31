// SPDX-License-Identifier: GPL-2.0-only
#include <linux/auxiliary_bus.h>
#include <linux/idr.h>
#include <linux/ioport.h>
#include <linux/pci.h>

#include <drm/drm_device.h>

#include "msvdx.h"
#include "psb_drv.h"

static_assert(PSB_MSVDX_OFFSET + PSB_MSVDX_SIZE <= PSB_VDC_SIZE);

static DEFINE_IDA(msvdx_ids);

/*
 * Describe only the passive child. No MMIO mapping, platform data,
 * driver, work item, IRQ or submission interface is provided here.
 */
int gma500_msvdx_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	struct auxiliary_device *auxdev;
	int id;

	if (pdev->vendor != PCI_VENDOR_ID_INTEL || pdev->device != 0x8108 ||
	    pdev->revision != 6)
		return 0;

	if (!(pci_resource_flags(pdev, PSB_MMIO_RESOURCE) & IORESOURCE_MEM) ||
	    pci_resource_len(pdev, PSB_MMIO_RESOURCE) <
			PSB_MSVDX_OFFSET + PSB_MSVDX_SIZE || !dev_priv->vdc_reg)
		return -ENODEV;

	id = ida_alloc(&msvdx_ids, GFP_KERNEL);
	if (id < 0)
		return id;

	auxdev = auxiliary_device_create(&pdev->dev, KBUILD_MODNAME, "mtx",
					 NULL, id);
	if (!auxdev) {
		ida_free(&msvdx_ids, id);
		return -ENODEV;
	}

	dev_priv->msvdx_auxdev = auxdev;
	return 0;
}

void gma500_msvdx_fini(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct auxiliary_device *auxdev = dev_priv->msvdx_auxdev;
	int id;

	if (!auxdev)
		return;

	/*
	 * This child cannot issue DMA or acquire a hardware lease. Remove
	 * its identity before parent teardown. A future active driver must
	 * establish a remove/shutdown contract before exposing hardware.
	 */
	id = auxdev->id;
	dev_priv->msvdx_auxdev = NULL;
	auxiliary_device_destroy(auxdev);
	ida_free(&msvdx_ids, id);
}
