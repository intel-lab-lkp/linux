// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/hwmon.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/devm-helpers.h>

struct hwmonconsumer_drvdata {
	struct device *dev;
	struct delayed_work work;
	struct hwmon_device_attribute_ext *hwmon;
};

static void hwmonconsumer_worker(struct work_struct *work)
{
	struct hwmonconsumer_drvdata *drvdata = container_of(work,
							     struct hwmonconsumer_drvdata,
							     work.work);
	long val;
	int err;
	/*
	 * this could be drm_pipe_update handler preparing for an
	 * EPD display update
	 */
	dev_info(drvdata->dev, "scheduling read\n");
	/*
	 * power_on_epd(); some sensors work only if EPD PMIC also enables power
	 * read_temperature();
	 */
	err = hwmon_read_attribute(drvdata->hwmon, &val);
	if (err)
		dev_err(drvdata->dev, "get temperature failed: %d\n", err);

	dev_info(drvdata->dev, "temperature %ld\n", val);
	/*
	 * tune_update_to_temperature(val);
	 * do_update();
	 * power_off_epd();
	 */
	schedule_delayed_work(&drvdata->work, secs_to_jiffies(10));
}

static int hwmonconsumer_probe(struct platform_device *pdev)
{
	struct hwmonconsumer_drvdata *drvdata = devm_kzalloc(&pdev->dev,
							     sizeof(*drvdata),
							     GFP_KERNEL);
	int ret;

	if (!drvdata)
		return -ENOMEM;

	platform_set_drvdata(pdev, drvdata);

	drvdata->dev = &pdev->dev;
	drvdata->hwmon = devm_hwmon_get_attribute(&pdev->dev, 0, hwmon_temp, hwmon_temp_input);
	if (IS_ERR(drvdata->hwmon))
		return dev_err_probe(&pdev->dev, PTR_ERR(drvdata->hwmon),
				     "failed to get hwmon attribute");

	ret = devm_delayed_work_autocancel(&pdev->dev, &drvdata->work, hwmonconsumer_worker);
	if (ret < 0)
		return ret;

	schedule_delayed_work(&drvdata->work, secs_to_jiffies(10));
	return 0;
}

static const struct of_device_id hwmonconsumer_dt_ids[] = {
	{
		.compatible = "hwmondemoconsumer",
	}, {
		/* sentinel */
	}
};
MODULE_DEVICE_TABLE(of, hwmonconsumer_dt_ids);

static struct platform_driver hwmonconsumer_driver = {
	.probe = hwmonconsumer_probe,
	.driver = {
		.of_match_table = hwmonconsumer_dt_ids,
		.name = "hwmonconsumer",
	},
};
module_platform_driver(hwmonconsumer_driver);

MODULE_DESCRIPTION("HWMon Demo consumer");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("HWMON_CONSUMER");

