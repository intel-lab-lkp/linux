/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_CORE_H__
#define __AV1E_CORE_H__

#include <linux/dma-mapping.h>
#include <linux/reset.h>
#include <media/v4l2-device.h>

struct dev_pm_domain_list;
struct device;
struct icc_bulk_data;
struct iommu_domain;
struct qcom_pas_context;

/* Clocks, named in av1e_clk_names[] */
#define AV1E_NUM_CLKS				10

/* Block resets, named in av1e_reset_names[] */
#define AV1E_NUM_RESETS				5

/* core->icc_tbl[] index */
enum av1e_icc_path {
	AV1E_ICC_CPU_CFG,
	AV1E_ICC_VIDEO_MEM,
	AV1E_NUM_ICC,
};

/*
 * struct av1e_core - AV1E core
 *
 * @reg_base: wrapper TOP + NOC registers (DT "top-noc", wrapper offset 0)
 * @ubwc_base: UBWC_RD block (DT "ubwc-rd", wrapper offset 0x40000)
 * @ps_base: Wave6 PS block (DT "ps", wrapper offset 0x100000). The register
 *	offsets are all relative to the wrapper.
 * @icc_tbl: interconnect paths, indexed by enum av1e_icc_path
 * @clock_tbl/@clk_count: clocks named in av1e_clk_names[]
 * @resets: block resets named in av1e_reset_names[]
 * @pmdomain_tbl/@pd_dev: AV1ECC core GDSC, switched by hand.
 * @fw_dev: "video-firmware" child device on its own SID, used for the TZ
 *	carveout mapping when Linux owns the SMMU (EL2). NULL otherwise.
 * @fw_iommu_domain: @fw_dev IOMMU domain, carveout mapped at IOVA 0
 * @pas_ctx: TZ PAS context for the firmware image
 */
struct av1e_core {
	struct device *dev;
	void __iomem *reg_base;
	void __iomem *ubwc_base;
	void __iomem *ps_base;
	struct v4l2_device v4l2_dev;
	struct video_device *vdev_enc;
	struct icc_bulk_data *icc_tbl;
	struct clk_bulk_data *clock_tbl;
	u32 clk_count;
	struct reset_control_bulk_data *resets;
	struct dev_pm_domain_list *pmdomain_tbl;
	struct device *pd_dev;
	struct device *fw_dev;
	struct iommu_domain *fw_iommu_domain;
	struct qcom_pas_context *pas_ctx;
};

#endif
