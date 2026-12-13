// SPDX-License-Identifier: GPL-2.0+
/*
 * Driver for the RP1 ADC and temperature sensor
 *
 * Copyright (C) 2023 Raspberry Pi Ltd.
 * Copyright (c) 2025, SUSE.
 */

#include <linux/clk.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/regulator/consumer.h>

#define RP1_ADC_CS			0x00
#define RP1_ADC_RESULT			0x04
#define RP1_ADC_INTE			0x18

#define RP1_ADC_RWTYPE_SET		0x2000
#define RP1_ADC_RWTYPE_CLR		0x3000

#define RP1_ADC_CS_AINSEL_MASK		0x7
#define RP1_ADC_CS_AINSEL_SHIFT		12
#define RP1_ADC_CS_ERR_STICKY		0x400
#define RP1_ADC_CS_ERR			0x200
#define RP1_ADC_CS_READY		0x100
#define RP1_ADC_CS_START_ONCE		0x4
#define RP1_ADC_CS_TS_EN		0x2
#define RP1_ADC_CS_EN			0x1

#define RP1_ADC_TEMP_CHAN		4
#define RP1_ADC_RAW_MAX			0xfff

struct rp1_adc_data {
	void __iomem		*base;
	struct clk		*clk;
	int			vref_mv;
};

static int rp1_adc_read(struct rp1_adc_data *rp1, int channel, int *mv)
{
	u32 regval;
	int ret;

	writel(RP1_ADC_CS_AINSEL_MASK << RP1_ADC_CS_AINSEL_SHIFT,
	       rp1->base + RP1_ADC_RWTYPE_CLR + RP1_ADC_CS);
	writel(channel << RP1_ADC_CS_AINSEL_SHIFT,
	       rp1->base + RP1_ADC_RWTYPE_SET + RP1_ADC_CS);
	writel(RP1_ADC_CS_START_ONCE,
	       rp1->base + RP1_ADC_RWTYPE_SET + RP1_ADC_CS);

	ret = readl_poll_timeout(rp1->base + RP1_ADC_CS, regval,
				 regval & RP1_ADC_CS_READY, 10, 1000);
	if (ret)
		return ret;

	/* Asserted if the completed conversion had a convergence error */
	if (readl(rp1->base + RP1_ADC_CS) & RP1_ADC_CS_ERR)
		return -EIO;

	regval = readl(rp1->base + RP1_ADC_RESULT);
	*mv = rp1->vref_mv * regval / RP1_ADC_RAW_MAX;

	return 0;
}

static int rp1_adc_read_temp(struct rp1_adc_data *rp1, long *val)
{
	int ret, mv;

	writel(RP1_ADC_CS_TS_EN, rp1->base + RP1_ADC_RWTYPE_SET + RP1_ADC_CS);

	ret = rp1_adc_read(rp1, RP1_ADC_TEMP_CHAN, &mv);
	if (ret)
		return ret;

	/* T = 27 - (ADC_voltage - 0.706)/0.001721 */
	*val = 27000 - DIV_S64_ROUND_CLOSEST((s64)(mv - 706) * 1000000, 1721);

	return 0;
}

static int rp1_adc_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			      u32 attr, int channel, long *val)
{
	struct rp1_adc_data *rp1 = dev_get_drvdata(dev);
	int ret, mv;

	switch (type) {
	case hwmon_in:
		ret = rp1_adc_read(rp1, channel, &mv);
		if (ret)
			return ret;
		*val = mv;
		return 0;
	case hwmon_temp:
		return rp1_adc_read_temp(rp1, val);
	default:
		return -EOPNOTSUPP;
	}
}

static const char *const rp1_adc_hwmon_in_labels[] = {
	"ain0", "ain1", "ain2", "ain3",
};

static int rp1_adc_hwmon_read_string(struct device *dev,
				     enum hwmon_sensor_types type, u32 attr,
				     int channel, const char **str)
{
	switch (type) {
	case hwmon_in:
		*str = rp1_adc_hwmon_in_labels[channel];
		return 0;
	case hwmon_temp:
		*str = "RP1 die temp";
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct hwmon_ops rp1_adc_hwmon_ops = {
	.visible	= 0444,
	.read		= rp1_adc_hwmon_read,
	.read_string	= rp1_adc_hwmon_read_string,
};

static const struct hwmon_channel_info * const rp1_adc_hwmon_info[] = {
	HWMON_CHANNEL_INFO(in,
			   HWMON_I_INPUT | HWMON_I_LABEL,
			   HWMON_I_INPUT | HWMON_I_LABEL,
			   HWMON_I_INPUT | HWMON_I_LABEL,
			   HWMON_I_INPUT | HWMON_I_LABEL),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL),
	NULL
};

static const struct hwmon_chip_info rp1_adc_chip_info = {
	.ops	= &rp1_adc_hwmon_ops,
	.info	= rp1_adc_hwmon_info,
};

static void rp1_adc_hw_init(struct rp1_adc_data *rp1)
{
	/* Disable interrupts */
	writel(0, rp1->base + RP1_ADC_INTE);

	/* Enable the block, clearing any sticky error */
	writel(RP1_ADC_CS_EN | RP1_ADC_CS_ERR_STICKY, rp1->base + RP1_ADC_CS);
}

static int rp1_adc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rp1_adc_data *rp1;
	struct device *hwmon;
	int ret;

	rp1 = devm_kzalloc(dev, sizeof(*rp1), GFP_KERNEL);
	if (!rp1)
		return -ENOMEM;

	rp1->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(rp1->base))
		return PTR_ERR(rp1->base);

	rp1->clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(rp1->clk))
		return dev_err_probe(dev, PTR_ERR(rp1->clk), "can't get clock\n");

	ret = clk_set_rate(rp1->clk, 50000000);
	if (ret)
		return dev_err_probe(dev, ret, "can't set clock rate\n");

	ret = devm_regulator_get_enable_read_voltage(dev, "vref");
	if (ret < 0)
		return dev_err_probe(dev, ret, "can't get vref voltage\n");

	rp1->vref_mv = DIV_ROUND_CLOSEST(ret, 1000);

	platform_set_drvdata(pdev, rp1);

	rp1_adc_hw_init(rp1);

	hwmon = devm_hwmon_device_register_with_info(dev, "rp1_adc", rp1,
						     &rp1_adc_chip_info, NULL);
	return PTR_ERR_OR_ZERO(hwmon);
}

static int rp1_adc_suspend(struct device *dev)
{
	struct rp1_adc_data *rp1 = dev_get_drvdata(dev);

	clk_disable_unprepare(rp1->clk);

	return 0;
}

static int rp1_adc_resume(struct device *dev)
{
	struct rp1_adc_data *rp1 = dev_get_drvdata(dev);
	int ret;

	ret = clk_prepare_enable(rp1->clk);
	if (ret)
		return ret;

	/* The registers are lost if RP1 was powered off */
	rp1_adc_hw_init(rp1);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(rp1_adc_pm_ops, rp1_adc_suspend, rp1_adc_resume);

static const struct of_device_id rp1_adc_match_table[] = {
	{ .compatible = "raspberrypi,rp1-adc", },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rp1_adc_match_table);

static struct platform_driver rp1_adc_driver = {
	.probe = rp1_adc_probe,
	.driver = {
		.name = "rp1-adc",
		.of_match_table = rp1_adc_match_table,
		.pm = pm_ptr(&rp1_adc_pm_ops),
	},
};
module_platform_driver(rp1_adc_driver);

MODULE_DESCRIPTION("RP1 ADC driver");
MODULE_AUTHOR("Phil Elwell <phil@raspberrypi.com>");
MODULE_AUTHOR("Stanimir Varbanov <svarbanov@suse.de>");
MODULE_AUTHOR("Cheng-Yang Chou <cheng-yang.chou@linux.dev>");
MODULE_LICENSE("GPL");
