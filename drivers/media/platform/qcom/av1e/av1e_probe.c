// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include "av1e_core.h"

/*
 * Glymur DT splits the wrapper around the AV1ECC block at 0x20000:
 * "top-noc", "ubwc-rd" and "ps".
 */
static int av1e_map_registers(struct platform_device *pdev, struct av1e_core *core)
{
	core->reg_base = devm_platform_ioremap_resource_byname(pdev, "top-noc");
	if (IS_ERR(core->reg_base))
		return PTR_ERR(core->reg_base);

	core->ubwc_base = devm_platform_ioremap_resource_byname(pdev, "ubwc-rd");
	if (IS_ERR(core->ubwc_base))
		return PTR_ERR(core->ubwc_base);

	core->ps_base = devm_platform_ioremap_resource_byname(pdev, "ps");

	return PTR_ERR_OR_ZERO(core->ps_base);
}

static int av1e_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct av1e_core *core;
	int ret;

	core = devm_kzalloc(dev, sizeof(*core), GFP_KERNEL);
	if (!core)
		return -ENOMEM;
	core->dev = dev;

	ret = av1e_map_registers(pdev, core);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, core);

	return 0;
}

static const struct of_device_id av1e_dt_match[] = {
	{
		.compatible = "qcom,glymur-av1e",
	},
	{ },
};
MODULE_DEVICE_TABLE(of, av1e_dt_match);

static struct platform_driver qcom_av1e_driver = {
	.probe = av1e_probe,
	.driver = {
		.name = "qcom-av1e",
		.of_match_table = av1e_dt_match,
	},
};

module_platform_driver(qcom_av1e_driver);
MODULE_DESCRIPTION("Qualcomm AV1 encoder driver");
MODULE_LICENSE("GPL");
