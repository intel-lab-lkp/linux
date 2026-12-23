// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/log2.h>
#include <linux/of.h>
#include <linux/sizes.h>

#include "arm-smmu.h"

#define QSMMU_V1_IMPL_DEF	0x2000
#define QSMMU_V1_CB_OFFSET	SZ_32K
#define QSMMU_V1_IRPTNDX	1

struct qsmmu_v1_bfb {
	u16 offset;
	u32 value;
};

struct qsmmu_v1_data {
	const struct qsmmu_v1_bfb *bfb;
	unsigned int num_bfb;
};

struct qsmmu_v1_device {
	struct arm_smmu_device smmu;
	const struct qsmmu_v1_data *data;
};

static const struct qsmmu_v1_bfb msm8974_gpu_bfb[] = {
	{ 0x04c, 0x00000003 },
	{ 0x050, 0x00000000 },
	{ 0x514, 0x00000004 },
	{ 0x540, 0x00000010 },
	{ 0x56c, 0x00000000 },
	{ 0x0ac, 0x00000000 },
	{ 0x15c, 0x00000000 },
	{ 0x20c, 0x00000020 },
	{ 0x314, 0x00000000 },
	{ 0x394, 0x00000001 },
	{ 0x414, 0x00000081 },
	{ 0x008, 0x00000000 },
};

static const struct qsmmu_v1_data msm8974_gpu_data = {
	.bfb = msm8974_gpu_bfb,
	.num_bfb = ARRAY_SIZE(msm8974_gpu_bfb),
};

static const struct of_device_id qsmmu_v1_of_match[] = {
	{ .compatible = "qcom,msm8974-gpu-smmu", .data = &msm8974_gpu_data },
	{ }
};

static struct qsmmu_v1_device *to_qsmmu_v1(struct arm_smmu_device *smmu)
{
	return container_of(smmu, struct qsmmu_v1_device, smmu);
}

static u32 qsmmu_v1_read_reg(struct arm_smmu_device *smmu, int page,
			     int offset)
{
	u32 val = readl_relaxed(arm_smmu_page(smmu, page) + offset);

	/* ID1 claims a 16K global space, but the context banks start at 32K */
	if (page == ARM_SMMU_GR0 && offset == ARM_SMMU_GR0_ID1)
		val = u32_replace_bits(val, ilog2(QSMMU_V1_CB_OFFSET / SZ_4K) - 1,
				       ARM_SMMU_ID1_NUMPAGENDXB);

	return val;
}

static int qsmmu_v1_cfg_probe(struct arm_smmu_device *smmu)
{
	/* The walker cannot use LPAE tables, see qsmmu_v1_write_sctlr() */
	smmu->features &= ~ARM_SMMU_FEAT_FMT_AARCH32_L;

	return 0;
}

static int qsmmu_v1_reset(struct arm_smmu_device *smmu)
{
	const struct qsmmu_v1_data *data = to_qsmmu_v1(smmu)->data;
	unsigned int i;

	arm_smmu_gr0_write(smmu, ARM_SMMU_GR0_sACR, 0);
	arm_smmu_gr0_write(smmu, ARM_SMMU_GR0_sCR2, 0);

	for (i = 0; i < data->num_bfb; i++)
		arm_smmu_gr0_write(smmu, QSMMU_V1_IMPL_DEF + data->bfb[i].offset,
				   data->bfb[i].value);

	return 0;
}

static int qsmmu_v1_init_context(struct arm_smmu_domain *smmu_domain,
				 struct io_pgtable_cfg *pgtbl_cfg,
				 struct device *dev)
{
	struct arm_smmu_device *smmu = smmu_domain->smmu;

	if (smmu->num_context_irqs <= QSMMU_V1_IRPTNDX)
		return -EINVAL;

	smmu_domain->cfg.irptndx = QSMMU_V1_IRPTNDX;

	return 0;
}

static void qsmmu_v1_write_sctlr(struct arm_smmu_device *smmu, int idx,
				 u32 reg)
{
	/* The walker faults on the access flag even when it is set */
	arm_smmu_cb_write(smmu, idx, ARM_SMMU_CB_SCTLR,
			  reg & ~ARM_SMMU_SCTLR_AFE);
}

static const struct arm_smmu_impl qsmmu_v1_impl = {
	.read_reg = qsmmu_v1_read_reg,
	.cfg_probe = qsmmu_v1_cfg_probe,
	.reset = qsmmu_v1_reset,
	.init_context = qsmmu_v1_init_context,
	.write_sctlr = qsmmu_v1_write_sctlr,
};

struct arm_smmu_device *qcom_smmu_v1_impl_init(struct arm_smmu_device *smmu)
{
	const struct of_device_id *match;
	struct qsmmu_v1_device *qsmmu;

	match = of_match_node(qsmmu_v1_of_match, smmu->dev->of_node);
	if (!match)
		return ERR_PTR(-ENODEV);

	qsmmu = devm_krealloc(smmu->dev, smmu, sizeof(*qsmmu),
			      GFP_KERNEL | __GFP_ZERO);
	if (!qsmmu)
		return ERR_PTR(-ENOMEM);

	qsmmu->smmu.impl = &qsmmu_v1_impl;
	qsmmu->data = match->data;

	return &qsmmu->smmu;
}
