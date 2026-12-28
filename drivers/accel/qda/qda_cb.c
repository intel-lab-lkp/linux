// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/dma-mapping.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/slab.h>
#include <drm/drm_print.h>
#include "qda_cb.h"
#include "qda_drv.h"
#include "qda_memory_manager.h"
#include "qda_soc.h"

/*
 * Sessions the shared ADSP context bank may serve at once. This is the value
 * the "qcom,nsessions" devicetree property carried for the legacy driver,
 * which is now deprecated because the count is a property of the DSP rather
 * than of the board.
 */
#define QDA_ADSP_SHARED_CB_SESSIONS	5

static int qda_cb_setup_device(struct qda_dev *qdev, struct device *cb_dev, u32 sid)
{
	struct qda_iommu_device *iommu_dev;
	int ret;

	iommu_dev = kzalloc_obj(*iommu_dev);
	if (!iommu_dev)
		return -ENOMEM;

	/*
	 * The context bank platform device is destroyed when the rpmsg channel
	 * goes away, but buffers allocated from it can be freed later still,
	 * for example when a DMA-BUF fd is closed after the device node. Hold
	 * a reference so the device outlives every buffer that names it.
	 */
	iommu_dev->dev = get_device(cb_dev);
	iommu_dev->qdev = qdev;
	iommu_dev->soc_data = qdev->soc_data;
	iommu_dev->sid = sid;

	ret = qda_memory_manager_register_device(qdev->iommu_mgr, iommu_dev);
	if (ret) {
		drm_err(&qdev->drm_dev, "Failed to register context bank: %d\n", ret);
		put_device(iommu_dev->dev);
		kfree(iommu_dev);
		return ret;
	}

	dev_set_drvdata(cb_dev, iommu_dev);

	return 0;
}

static void qda_cb_teardown_device(struct device *cb_dev)
{
	struct qda_iommu_device *iommu_dev = dev_get_drvdata(cb_dev);

	if (!iommu_dev)
		return;

	qda_memory_manager_unregister_device(iommu_dev->qdev->iommu_mgr, iommu_dev);
	dev_set_drvdata(cb_dev, NULL);
}

static int qda_create_cb_device(struct qda_dev *qdev, struct device_node *cb_node)
{
	struct qda_cb_dev *entry;
	struct platform_device *pdev;
	u32 dma_bits;
	u32 sid = 0;
	int ret;

	/*
	 * The stream ID identifies the context bank to the DSP. A node without
	 * one is accepted so that buffers can still be allocated from it, but
	 * the DSP will then see every such bank as stream ID 0.
	 */
	if (of_property_read_u32(cb_node, "reg", &sid))
		drm_info(&qdev->drm_dev, "No stream ID in %pOFn, using 0\n", cb_node);

	pdev = of_platform_device_create(cb_node, NULL, qdev->dev);
	if (!pdev) {
		drm_err(&qdev->drm_dev, "Failed to create CB device for %pOFn\n", cb_node);
		return -ENODEV;
	}

	/*
	 * No driver binds to a context bank device, so nothing retries its DMA
	 * setup: the IOMMU core does run dma_configure() for the device from
	 * the platform bus notifier when it is added, but it discards a
	 * deferral, which is what happens when the SMMU has not probed yet.
	 * Run it here, where -EPROBE_DEFER can be reported to the caller, so
	 * that dma-coherent, dma-ranges and the IOMMU link are in place before
	 * any buffer is allocated from the bank. A bank that claims an IOMMU
	 * but did not get a group would otherwise allocate from an address
	 * space the DSP cannot resolve.
	 */
	ret = of_dma_configure(&pdev->dev, cb_node, true);
	if (!ret && of_property_present(cb_node, "iommus") &&
	    !device_iommu_mapped(&pdev->dev))
		ret = -ENODEV;
	if (ret) {
		if (ret != -EPROBE_DEFER)
			drm_err(&qdev->drm_dev, "DMA/IOMMU setup failed for %pOFn: %d\n",
				cb_node, ret);
		goto err_destroy;
	}

	dma_bits = qda_soc_dma_addr_bits(qdev);
	ret = dma_set_mask(&pdev->dev, DMA_BIT_MASK(dma_bits));
	if (ret) {
		drm_err(&qdev->drm_dev, "%u-bit DMA enable failed for %pOFn: %d\n",
			dma_bits, cb_node, ret);
		goto err_destroy;
	}

	ret = qda_cb_setup_device(qdev, &pdev->dev, sid);
	if (ret)
		goto err_destroy;

	entry = kzalloc_obj(*entry);
	if (!entry) {
		ret = -ENOMEM;
		goto err_teardown;
	}

	entry->pdev = pdev;
	list_add_tail(&entry->node, &qdev->cb_devs);

	return 0;

err_teardown:
	qda_cb_teardown_device(&pdev->dev);
err_destroy:
	of_platform_device_destroy(&pdev->dev, NULL);
	return ret;
}

/*
 * The ADSP has too few context banks to give every process one, and the
 * FastRPC daemons hold a session each, so an application that starts
 * afterwards would find none left. Let its last bank serve several sessions
 * instead of refusing them; every other bank, and every other DSP, stays
 * exclusive to one session. Runs before the accel device is registered, so
 * no session can be holding the bank yet.
 */
static void qda_cb_share_adsp_sessions(struct qda_dev *qdev)
{
	struct qda_iommu_device *iommu_dev;
	struct qda_cb_dev *entry;

	if (qdev->domain != QDA_DOMAIN_ADSP || list_empty(&qdev->cb_devs))
		return;

	entry = list_last_entry(&qdev->cb_devs, struct qda_cb_dev, node);
	iommu_dev = dev_get_drvdata(&entry->pdev->dev);
	if (!iommu_dev)
		return;

	qda_memory_manager_set_max_sessions(iommu_dev, QDA_ADSP_SHARED_CB_SESSIONS);
}

int qda_cb_populate(struct qda_dev *qdev, struct device_node *parent_node)
{
	struct device_node *child;
	int ret;

	for_each_available_child_of_node(parent_node, child) {
		if (!of_device_is_compatible(child, "qcom,fastrpc-compute-cb"))
			continue;

		ret = qda_create_cb_device(qdev, child);
		/*
		 * A bank that is only waiting for its SMMU is worth retrying
		 * the whole probe for. Any other failure is confined to that
		 * one bank: the channel comes up with the banks that did
		 * work, because failing the probe only makes the DSP reopen
		 * the channel again.
		 */
		if (ret == -EPROBE_DEFER) {
			of_node_put(child);
			qda_cb_unpopulate(qdev);
			return ret;
		}
		if (ret)
			drm_warn(&qdev->drm_dev, "Skipping context bank %pOFn: %d\n",
				 child, ret);
	}

	qda_cb_share_adsp_sessions(qdev);

	return 0;
}

void qda_cb_unpopulate(struct qda_dev *qdev)
{
	struct qda_cb_dev *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, &qdev->cb_devs, node) {
		list_del(&entry->node);
		qda_cb_teardown_device(&entry->pdev->dev);
		of_platform_device_destroy(&entry->pdev->dev, NULL);
		kfree(entry);
	}
}
