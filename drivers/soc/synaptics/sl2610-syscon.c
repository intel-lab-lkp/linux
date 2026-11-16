// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Synaptics Incorporated
 */

#include <linux/mfd/core.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

struct sl2610_syscon_data {
	const struct mfd_cell *cells;
	unsigned int num_cells;
};

static const struct mfd_cell sl2610_soc_cells[] = {
	MFD_CELL_NAME("sl2610-soc-clk"),
	MFD_CELL_NAME("sl2610-soc-reset"),
	MFD_CELL_NAME("sl2610-soc-pinctrl"),
};

static const struct mfd_cell sl2610_mcu_cells[] = {
	MFD_CELL_NAME("sl2610-mcu-clk"),
	MFD_CELL_NAME("sl2610-mcu-reset"),
	MFD_CELL_NAME("sl2610-mcu-pinctrl"),
};

static const struct mfd_cell sl2610_avio_cells[] = {
	MFD_CELL_NAME("sl2610-avio-clk"),
};

static const struct mfd_cell sl2610_cpu_cells[] = {
	MFD_CELL_NAME("sl2610-cpu-clk"),
};

static const struct sl2610_syscon_data sl2610_soc_data = {
	.cells = sl2610_soc_cells,
	.num_cells = ARRAY_SIZE(sl2610_soc_cells),
};

static const struct sl2610_syscon_data sl2610_mcu_data = {
	.cells = sl2610_mcu_cells,
	.num_cells = ARRAY_SIZE(sl2610_mcu_cells),
};

static const struct sl2610_syscon_data sl2610_avio_data = {
	.cells = sl2610_avio_cells,
	.num_cells = ARRAY_SIZE(sl2610_avio_cells),
};

static const struct sl2610_syscon_data sl2610_cpu_data = {
	.cells = sl2610_cpu_cells,
	.num_cells = ARRAY_SIZE(sl2610_cpu_cells),
};

static int sl2610_syscon_probe(struct platform_device *pdev)
{
	const struct sl2610_syscon_data *data = device_get_match_data(&pdev->dev);
	int ret;

	ret = devm_mfd_add_devices(&pdev->dev, PLATFORM_DEVID_AUTO,
				   data->cells, data->num_cells, NULL, 0, NULL);
	if (ret)
		return ret;

	return devm_of_platform_populate(&pdev->dev);
}

static const struct of_device_id sl2610_syscon_of_match[] = {
	{ .compatible = "syna,sl2610-soc-syscon", .data = &sl2610_soc_data },
	{ .compatible = "syna,sl2610-mcu-syscon", .data = &sl2610_mcu_data },
	{ .compatible = "syna,sl2610-avio-syscon", .data = &sl2610_avio_data },
	{ .compatible = "syna,sl2610-cpu-syscon", .data = &sl2610_cpu_data },
	{ }
};
MODULE_DEVICE_TABLE(of, sl2610_syscon_of_match);

static struct platform_driver sl2610_syscon_driver = {
	.probe = sl2610_syscon_probe,
	.driver = {
		.name = "sl2610-syscon",
		.of_match_table = sl2610_syscon_of_match,
	},
};
module_platform_driver(sl2610_syscon_driver);

MODULE_AUTHOR("Jisheng Zhang <jszhang@kernel.org>");
MODULE_DESCRIPTION("Synaptics SL2610 system controller");
MODULE_LICENSE("GPL");
