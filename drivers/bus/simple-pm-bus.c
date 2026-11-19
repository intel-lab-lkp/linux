// SPDX-License-Identifier: GPL-2.0
/*
 * Simple Power-Managed Bus Driver
 *
 * Copyright (C) 2014-2015 Glider bvba
 *
 * This file is subject to the terms and conditions of the GNU General Public
 * License.  See the file "COPYING" in the main directory of this archive
 * for more details.
 */

#include <linux/clk.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

struct simple_pm_bus {
	struct clk_bulk_data *clks;
	int num_clks;
};

static void simple_pm_bus_depopulate(void *data)
{
	struct device *dev = data;

	if (!pm_runtime_enabled(dev)) {
		/* No PM runtime, we can directly depopulate */
		of_platform_depopulate(dev);
		return;
	}

	/*
	 * Bus stays on for children
	 * This ensure that the bus will not be put in idle asynchronously when
	 * all its children are removed.
	 */
	pm_runtime_get_sync(dev);

	/* Let remove children */
	of_platform_depopulate(dev);

	/*
	 * Lets runtime_suspend() calls simple_pm_bus_runtime_suspend() in a
	 * synchronous way before disabling runtime pm.
	 *
	 * This guarantee that clocks are disabled and unprepared before the
	 * bus is removed in all cases.
	 */
	pm_runtime_put_sync(dev);
}

static int simple_pm_bus_populate(struct device *dev, bool default_populate,
				  const struct of_dev_auxdata *lookup)
{
	struct device_node *np = dev->of_node;
	int ret;

	if (!np)
		return 0;

	ret = default_populate ?
		of_platform_default_populate(np, lookup, dev) :
		of_platform_populate(np, NULL, lookup, dev);
	if (ret)
		return ret;

	return devm_add_action_or_reset(dev, simple_pm_bus_depopulate, dev);
}

static int simple_pm_bus_probe(struct platform_device *pdev)
{
	const struct device *dev = &pdev->dev;
	const struct of_dev_auxdata *lookup = dev_get_platdata(dev);
	struct device_node *np = dev->of_node;
	const struct of_device_id *match;
	struct simple_pm_bus *bus;
	int ret;

	/*
	 * Allow user to use driver_override to bind this driver to a
	 * transparent bus device which has a different compatible string
	 * that's not listed in simple_pm_bus_of_match. We don't want to do any
	 * of the simple-pm-bus tasks for these devices, so return early.
	 */
	if (device_has_driver_override(&pdev->dev))
		return 0;

	match = of_match_device(dev->driver->of_match_table, dev);
	/*
	 * These are transparent bus devices (not simple-pm-bus matches) that
	 * need to have their child nodes populated. So, don't need to do
	 * anything more except populate child nodes during this probe(). We
	 * only match with the device if this driver is the most specific match
	 * because we don't want to incorrectly bind to a device that has a more
	 * specific driver.
	 */
	if (match && match->data) {
		if (of_property_match_string(np, "compatible", match->compatible))
			return -ENODEV;

		dev_dbg(&pdev->dev, "%s: populate only\n", __func__);

		ret = simple_pm_bus_populate(&pdev->dev, true, lookup);
		if (ret)
			return dev_err_probe(&pdev->dev, ret, "failed to populate\n");

		return 0;
	}

	bus = devm_kzalloc(&pdev->dev, sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return -ENOMEM;

	bus->num_clks = devm_clk_bulk_get_all(&pdev->dev, &bus->clks);
	if (bus->num_clks < 0)
		return dev_err_probe(&pdev->dev, bus->num_clks, "failed to get clocks\n");

	dev_set_drvdata(&pdev->dev, bus);

	dev_dbg(&pdev->dev, "%s\n", __func__);

	ret = devm_pm_runtime_enable(&pdev->dev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "failed enable pm_runtime\n");

	ret = simple_pm_bus_populate(&pdev->dev, false, lookup);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "failed to populate\n");

	return 0;
}

static int simple_pm_bus_runtime_suspend(struct device *dev)
{
	struct simple_pm_bus *bus = dev_get_drvdata(dev);

	clk_bulk_disable_unprepare(bus->num_clks, bus->clks);

	return 0;
}

static int simple_pm_bus_runtime_resume(struct device *dev)
{
	struct simple_pm_bus *bus = dev_get_drvdata(dev);
	int ret;

	ret = clk_bulk_prepare_enable(bus->num_clks, bus->clks);
	if (ret) {
		dev_err(dev, "failed to enable clocks: %d\n", ret);
		return ret;
	}

	return 0;
}

static int simple_pm_bus_suspend(struct device *dev)
{
	struct simple_pm_bus *bus = dev_get_drvdata(dev);

	if (!bus)
		return 0;

	return pm_runtime_force_suspend(dev);
}

static int simple_pm_bus_resume(struct device *dev)
{
	struct simple_pm_bus *bus = dev_get_drvdata(dev);

	if (!bus)
		return 0;

	return pm_runtime_force_resume(dev);
}

static const struct dev_pm_ops simple_pm_bus_pm_ops = {
	RUNTIME_PM_OPS(simple_pm_bus_runtime_suspend, simple_pm_bus_runtime_resume, NULL)
	NOIRQ_SYSTEM_SLEEP_PM_OPS(simple_pm_bus_suspend, simple_pm_bus_resume)
};

#define ONLY_BUS	((void *) 1) /* Match if the device is only a bus. */

static const struct of_device_id simple_pm_bus_of_match[] = {
	{ .compatible = "simple-pm-bus", },
	{ .compatible = "simple-bus",	.data = ONLY_BUS },
	{ .compatible = "simple-mfd",	.data = ONLY_BUS },
	{ .compatible = "isa",		.data = ONLY_BUS },
	{ .compatible = "arm,amba-bus",	.data = ONLY_BUS },
	{ .compatible = "fsl,ls1021a-scfg", },
	{ .compatible = "fsl,ls1043a-scfg", },
	{ .compatible = "fsl,ls1046a-scfg", },
	{ .compatible = "fsl,ls1088a-isc", },
	{ .compatible = "fsl,ls2080a-isc", },
	{ .compatible = "fsl,lx2160a-isc", },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, simple_pm_bus_of_match);

static struct platform_driver simple_pm_bus_driver = {
	.probe = simple_pm_bus_probe,
	.driver = {
		.name = "simple-pm-bus",
		.of_match_table = simple_pm_bus_of_match,
		.pm = pm_ptr(&simple_pm_bus_pm_ops),
	},
};

module_platform_driver(simple_pm_bus_driver);

MODULE_DESCRIPTION("Simple Power-Managed Bus Driver");
MODULE_AUTHOR("Geert Uytterhoeven <geert+renesas@glider.be>");
