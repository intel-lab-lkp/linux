// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Freescale MXS Low Resolution Analog-to-Digital Converter driver
 *
 * Copyright (c) 2012 DENX Software Engineering, GmbH.
 * Copyright (c) 2017 Ksenija Stanojevic <ksenija.stanojevic@gmail.com>
 *
 * Authors:
 *  Marek Vasut <marex@denx.de>
 *  Ksenija Stanojevic <ksenija.stanojevic@gmail.com>
 */

#include <linux/clk.h>
#include <linux/device.h>
#include <linux/mfd/core.h>
#include <linux/mfd/mxs-lradc.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/sizes.h>
#include <linux/slab.h>

enum mx23_lradc_irqs {
	MX23_LRADC_TS_IRQ = 0,
	MX23_LRADC_CH0_IRQ,
	MX23_LRADC_CH1_IRQ,
	MX23_LRADC_CH2_IRQ,
	MX23_LRADC_CH3_IRQ,
	MX23_LRADC_CH4_IRQ,
	MX23_LRADC_CH5_IRQ,
	MX23_LRADC_CH6_IRQ,
	MX23_LRADC_CH7_IRQ,
};

enum mx28_lradc_irqs {
	MX28_LRADC_TS_IRQ = 0,
	MX28_LRADC_TRESH0_IRQ,
	MX28_LRADC_TRESH1_IRQ,
	MX28_LRADC_CH0_IRQ,
	MX28_LRADC_CH1_IRQ,
	MX28_LRADC_CH2_IRQ,
	MX28_LRADC_CH3_IRQ,
	MX28_LRADC_CH4_IRQ,
	MX28_LRADC_CH5_IRQ,
	MX28_LRADC_CH6_IRQ,
	MX28_LRADC_CH7_IRQ,
	MX28_LRADC_BUTTON0_IRQ,
	MX28_LRADC_BUTTON1_IRQ,
};

struct mxs_lradc_soc_data {
	enum mxs_lradc_id soc;
	unsigned int num_adc_irqs;
	u8 adc_irq[MXS_LRADC_MAX_ADC_IRQS];
	u8 ts_irq[MXS_LRADC_NUM_TS_IRQS];
};

static const struct mxs_lradc_soc_data mx23_lradc_data = {
	.soc = IMX23_LRADC,
	.num_adc_irqs = 6,
	.adc_irq = {
		MX23_LRADC_CH0_IRQ,
		MX23_LRADC_CH1_IRQ,
		MX23_LRADC_CH2_IRQ,
		MX23_LRADC_CH3_IRQ,
		MX23_LRADC_CH4_IRQ,
		MX23_LRADC_CH5_IRQ,
	},
	.ts_irq = {
		MX23_LRADC_TS_IRQ,
		MX23_LRADC_CH6_IRQ,
		MX23_LRADC_CH7_IRQ,
	},
};

static const struct mxs_lradc_soc_data mx28_lradc_data = {
	.soc = IMX28_LRADC,
	.num_adc_irqs = 10,
	.adc_irq = {
		MX28_LRADC_TRESH0_IRQ,
		MX28_LRADC_TRESH1_IRQ,
		MX28_LRADC_CH0_IRQ,
		MX28_LRADC_CH1_IRQ,
		MX28_LRADC_CH2_IRQ,
		MX28_LRADC_CH3_IRQ,
		MX28_LRADC_CH4_IRQ,
		MX28_LRADC_CH5_IRQ,
		MX28_LRADC_BUTTON0_IRQ,
		MX28_LRADC_BUTTON1_IRQ,
	},
	.ts_irq = {
		MX28_LRADC_TS_IRQ,
		MX28_LRADC_CH6_IRQ,
		MX28_LRADC_CH7_IRQ,
	},
};

static const struct resource mxs_lradc_resources[] = {
	DEFINE_RES_MEM(0, SZ_8K),
};

static const struct mfd_cell mxs_lradc_cells[] = {
	{
		.name = "mxs-lradc-adc",
		.resources = mxs_lradc_resources,
		.num_resources = ARRAY_SIZE(mxs_lradc_resources),
	},
	{
		.name = "mxs-lradc-ts",
		.resources = mxs_lradc_resources,
		.num_resources = ARRAY_SIZE(mxs_lradc_resources),
	},
};

static const struct of_device_id mxs_lradc_dt_ids[] = {
	{ .compatible = "fsl,imx23-lradc", .data = &mx23_lradc_data, },
	{ .compatible = "fsl,imx28-lradc", .data = &mx28_lradc_data, },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mxs_lradc_dt_ids);

static int mxs_lradc_get_irqs(struct platform_device *pdev,
			      struct mxs_lradc *lradc,
			      const struct mxs_lradc_soc_data *data)
{
	int i, irq;

	for (i = 0; i < data->num_adc_irqs; i++) {
		irq = platform_get_irq(pdev, data->adc_irq[i]);
		if (irq < 0)
			return irq;

		lradc->adc_irq[i] = irq;
	}
	lradc->num_adc_irqs = data->num_adc_irqs;

	for (i = 0; i < ARRAY_SIZE(data->ts_irq); i++) {
		irq = platform_get_irq(pdev, data->ts_irq[i]);
		if (irq < 0)
			return irq;

		lradc->ts_irq[i] = irq;
	}

	return 0;
}

static int mxs_lradc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;
	const struct mxs_lradc_soc_data *data;
	struct mxs_lradc *lradc;
	struct resource *res;
	unsigned int num_cells;
	int ret = 0;
	u32 ts_wires = 0;

	lradc = devm_kzalloc_obj(&pdev->dev, *lradc);
	if (!lradc)
		return -ENOMEM;

	data = device_get_match_data(dev);
	if (!data)
		return -ENODATA;

	lradc->soc = data->soc;

	lradc->clk = devm_clk_get(&pdev->dev, NULL);
	if (IS_ERR(lradc->clk)) {
		dev_err(dev, "Failed to get the delay unit clock\n");
		return PTR_ERR(lradc->clk);
	}

	ret = clk_prepare_enable(lradc->clk);
	if (ret) {
		dev_err(dev, "Failed to enable the delay unit clock\n");
		return ret;
	}

	ret = of_property_read_u32(node, "fsl,lradc-touchscreen-wires",
					 &ts_wires);

	if (!ret) {
		lradc->buffer_vchans = BUFFER_VCHANS_LIMITED;

		switch (ts_wires) {
		case 4:
			lradc->touchscreen_wire = MXS_LRADC_TOUCHSCREEN_4WIRE;
			break;
		case 5:
			if (lradc->soc == IMX28_LRADC) {
				lradc->touchscreen_wire =
					MXS_LRADC_TOUCHSCREEN_5WIRE;
				break;
			}
			fallthrough;	/* to an error message for i.MX23 */
		default:
			dev_err(&pdev->dev,
				"Unsupported number of touchscreen wires (%d)\n"
				, ts_wires);
			ret = -EINVAL;
			goto err_clk;
		}
	} else {
		lradc->buffer_vchans = BUFFER_VCHANS_ALL;
	}

	platform_set_drvdata(pdev, lradc);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		ret = -ENOMEM;
		goto err_clk;
	}

	ret = mxs_lradc_get_irqs(pdev, lradc, data);
	if (ret)
		goto err_clk;

	num_cells = lradc->touchscreen_wire ? ARRAY_SIZE(mxs_lradc_cells) : 1;
	ret = devm_mfd_add_devices(dev, PLATFORM_DEVID_NONE,
				   mxs_lradc_cells, num_cells, res, 0, NULL);
	if (ret) {
		dev_err(dev, "Failed to add subdevices\n");
		goto err_clk;
	}

	return 0;

err_clk:
	clk_disable_unprepare(lradc->clk);

	return ret;
}

static void mxs_lradc_remove(struct platform_device *pdev)
{
	struct mxs_lradc *lradc = platform_get_drvdata(pdev);

	clk_disable_unprepare(lradc->clk);
}

static struct platform_driver mxs_lradc_driver = {
	.driver = {
		.name = "mxs-lradc",
		.of_match_table = mxs_lradc_dt_ids,
	},
	.probe = mxs_lradc_probe,
	.remove = mxs_lradc_remove,
};
module_platform_driver(mxs_lradc_driver);

MODULE_AUTHOR("Ksenija Stanojevic <ksenija.stanojevic@gmail.com>");
MODULE_DESCRIPTION("Freescale i.MX23/i.MX28 LRADC driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:mxs-lradc");
