// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * Firmware handling through TZ PAS.
 *
 * When Linux runs at EL2 it owns the SMMU, and the carveout has to be mapped
 * for the firmware stream (DT "video-firmware" child, its own SID) before TZ
 * releases the core from reset, as qcom_q6v5_pas does for remoteprocs.
 */

#include <linux/dma-mapping.h>
#include <linux/firmware/qcom/qcom_pas.h>
#include <linux/iommu.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>

#include "av1e_core.h"
#include "av1e_firmware.h"

/* Glymur TZ PAS ID */
#define AV1E_PAS_ID				42

/*
 * Register the "video-firmware" child and give the firmware SID a paging
 * domain of its own. The default one may be an identity domain.
 */
static int av1e_fw_dev_init(struct av1e_core *core)
{
	struct platform_device_info info = {};
	struct iommu_domain *domain;
	struct platform_device *pdev;
	struct device_node *np;
	int ret;

	np = of_get_child_by_name(core->dev->of_node, "video-firmware");
	if (!np)
		return 0;

	info.fwnode = of_fwnode_handle(np);
	info.parent = core->dev;
	info.name = np->name;
	info.dma_mask = DMA_BIT_MASK(32);

	pdev = platform_device_register_full(&info);
	of_node_put(np);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);

	ret = of_dma_configure(&pdev->dev, pdev->dev.of_node, true);
	if (ret)
		goto err_unregister;

	domain = iommu_paging_domain_alloc(&pdev->dev);
	if (IS_ERR(domain)) {
		ret = PTR_ERR(domain);
		goto err_unregister;
	}

	ret = iommu_attach_device(domain, &pdev->dev);
	if (ret)
		goto err_domain_free;

	core->fw_dev = &pdev->dev;
	core->fw_iommu_domain = domain;

	return 0;

err_domain_free:
	iommu_domain_free(domain);
err_unregister:
	platform_device_unregister(pdev);

	return ret;
}

/* Called from probe once TZ PAS is available: firmware child and PAS context */
int av1e_fw_init(struct av1e_core *core)
{
	struct resource res;
	int ret;

	ret = of_reserved_mem_region_to_resource(core->dev->of_node, 0, &res);
	if (ret)
		return ret;

	ret = av1e_fw_dev_init(core);
	if (ret)
		return ret;

	core->pas_ctx = devm_qcom_pas_context_alloc(core->dev, AV1E_PAS_ID,
						    res.start, resource_size(&res));
	if (IS_ERR(core->pas_ctx)) {
		ret = PTR_ERR(core->pas_ctx);
		core->pas_ctx = NULL;
		av1e_fw_deinit(core);
		return ret;
	}

	core->pas_ctx->use_tzmem = !!core->fw_dev;

	return 0;
}

void av1e_fw_deinit(struct av1e_core *core)
{
	if (!core->fw_dev)
		return;

	iommu_detach_device(core->fw_iommu_domain, core->fw_dev);
	iommu_domain_free(core->fw_iommu_domain);
	platform_device_unregister(to_platform_device(core->fw_dev));
	core->fw_dev = NULL;
	core->fw_iommu_domain = NULL;
}
