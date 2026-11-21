// SPDX-License-Identifier: GPL-2.0-only
/* SiRF AT550 coordinate acquisition. Layout cross-checked with AT551 draft. */
#include <linux/bits.h>
#include <linux/input.h>
#include <linux/input/touchscreen.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#define AT550_CTRL1 0x00
#define AT550_CTRL2 0x04
#define AT550_INTR 0x08
#define AT550_COORD 0x0c
#define AT550_STREAM 0x44
#define AT550_DOWN BIT(31)
#define AT550_VALID (BIT(29) | BIT(30))

struct at550_ts {
	void __iomem *base;
	struct touchscreen_properties prop;
	u32 ctrl1;
	u32 ctrl2;
};

static void at550_ts_poll(struct input_dev *input)
{
	struct at550_ts *ts = input_get_drvdata(input);
	u32 data = readl(ts->base + AT550_COORD);

	if (!(data & AT550_DOWN)) {
		input_report_key(input, BTN_TOUCH, 0);
		input_sync(input);
		return;
	}
	if ((data & AT550_VALID) != AT550_VALID)
		return;
	touchscreen_report_pos(input, &ts->prop, data & GENMASK(11, 0),
			       (data >> 12) & GENMASK(11, 0), false);
	input_report_key(input, BTN_TOUCH, 1);
	input_sync(input);
}

static int at550_ts_open(struct input_dev *input)
{
	struct at550_ts *ts = input_get_drvdata(input);

	/* Polling keeps the interrupt sources disabled. Preserve CE settling. */
	writel(ts->ctrl2 | GENMASK(15, 14), ts->base + AT550_CTRL2);
	writel((ts->ctrl1 & GENMASK(7, 4)) | BIT(11) | BIT(10),
	       ts->base + AT550_CTRL1);
	writel(3, ts->base + AT550_INTR);

	return 0;
}

static void at550_ts_close(struct input_dev *input)
{
	struct at550_ts *ts = input_get_drvdata(input);

	writel(ts->ctrl1 & GENMASK(7, 4), ts->base + AT550_CTRL1);
	writel(ts->ctrl2 & ~GENMASK(15, 14), ts->base + AT550_CTRL2);
	writel(3, ts->base + AT550_INTR);
}

static int at550_ts_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct at550_ts *ts;
	struct input_dev *input;
	int error;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ts->base))
		return PTR_ERR(ts->base);
	ts->ctrl1 = readl(ts->base + AT550_CTRL1);
	ts->ctrl2 = readl(ts->base + AT550_CTRL2);
	if ((ts->ctrl1 & ~0xffffU) || (ts->ctrl2 & ~0xc2ffU) ||
	    readl(ts->base + AT550_STREAM))
		return dev_err_probe(dev, -ENODEV, "unexpected TSC state\n");
	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	input->name = "SiRF AT550 touchscreen";
	input->id.bustype = BUS_HOST;
	input->open = at550_ts_open;
	input->close = at550_ts_close;
	input_set_drvdata(input, ts);
	input_set_capability(input, EV_KEY, BTN_TOUCH);
	input_set_abs_params(input, ABS_X, 0, 4095, 2, 0);
	input_set_abs_params(input, ABS_Y, 0, 4095, 2, 0);
	touchscreen_parse_properties(input, false, &ts->prop);
	error = input_setup_polling(input, at550_ts_poll);
	if (error)
		return error;
	input_set_poll_interval(input, 10);

	error = input_register_device(input);
	if (error)
		return error;

	return 0;
}

static const struct of_device_id at550_ts_of_match[] = {
	{ .compatible = "sirf,at550-ts" },
	{ }
};
MODULE_DEVICE_TABLE(of, at550_ts_of_match);

static struct platform_driver at550_ts_driver = {
	.probe = at550_ts_probe,
	.driver = {
		.name = "at550-ts",
		.of_match_table = at550_ts_of_match,
	},
};
module_platform_driver(at550_ts_driver);

MODULE_DESCRIPTION("SiRF AT550 resistive touchscreen");
MODULE_LICENSE("GPL");
