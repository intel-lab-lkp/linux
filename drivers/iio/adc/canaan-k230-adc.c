// SPDX-License-Identifier: GPL-2.0-only
/*
 * Canaan Kendryte K230 Low-Speed SAR ADC driver
 *
 * Copyright (C) 2026 Albert Wong <nanami@yosoro.hk>
 *
 * Datasheet: K230 Technical Reference Manual V0.3.1
 * https://kendryte-download.canaan-creative.com/developer/k230/HDK/K230%E7%A1%AC%E4%BB%B6%E6%96%87%E6%A1%A3/K230_Technical_Reference_Manual_V0.3.1_20241118.pdf
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/reset.h>
#include <linux/time64.h>
#include <linux/types.h>
#include <linux/units.h>

#include <linux/iio/iio.h>

#define K230_ADC_TRIM_REG		0x00
#define   K230_ADC_TRIM_OSCAL_EN	BIT(20)
#define   K230_ADC_TRIM_INTREFSEL	BIT(4)
#define   K230_ADC_TRIM_ENADC		BIT(0)

#define K230_ADC_CFG_REG		0x04
#define   K230_ADC_CFG_OUTEN		BIT(16)
#define   K230_ADC_CFG_SOC		BIT(4)
#define   K230_ADC_CFG_INSEL		GENMASK(2, 0)

#define K230_ADC_MODE_REG		0x08
#define   K230_ADC_MODE_SEL		GENMASK(1, 0)
#define   K230_ADC_MODE_SINGLE		0

#define K230_ADC_DATA_REG(ch)		(0x14 + (ch) * 4)
#define   K230_ADC_DATA_MASK		GENMASK(11, 0)

#define K230_ADC_RESOLUTION_BITS	12

/*
 * TRM V0.3.1 12.7.7 init timing: >= 1 LSADC cycle (2 us at min 500 kHz) before
 * deasserting reset, >= 100 us before starting offset calibration, and
 * 2048-2064 LSADC cycles for offset calibration.
 */
#define K230_ADC_RESET_DELAY_US		10
#define K230_ADC_CALIB_DELAY_US		100
#define K230_ADC_CALIB_CYCLES		2064UL
#define K230_ADC_CALIB_MARGIN_US	100
#define K230_ADC_CONV_POLL_US		10
#define K230_ADC_CONV_TIMEOUT_US	(10 * USEC_PER_MSEC)

#define K230_ADC_CHANNEL(index)						\
	{								\
		.type = IIO_VOLTAGE,					\
		.indexed = 1,						\
		.channel = (index),					\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),		\
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),	\
		.datasheet_name = "ADCIN" #index,			\
	}

struct k230_adc {
	void __iomem *base;
	/* Serializes single-shot conversions across channels. */
	struct mutex lock;
	int vref_mv;
};

static const struct iio_chan_spec k230_adc_channels[] = {
	K230_ADC_CHANNEL(0),
	K230_ADC_CHANNEL(1),
	K230_ADC_CHANNEL(2),
	K230_ADC_CHANNEL(3),
	K230_ADC_CHANNEL(4),
	K230_ADC_CHANNEL(5),
};

static int k230_adc_read_channel(struct k230_adc *priv, unsigned int channel,
				 int *val)
{
	u32 reg;
	int ret;

	guard(mutex)(&priv->lock);

	/*
	 * CFG_REG status bits (OUTEN, EOC, BUSY) are latched read-to-clear and
	 * are not cleared by writes; flush any stale flags before starting.
	 */
	readl(priv->base + K230_ADC_CFG_REG);

	writel(FIELD_PREP(K230_ADC_CFG_INSEL, channel) | K230_ADC_CFG_SOC,
	       priv->base + K230_ADC_CFG_REG);

	/*
	 * Because BUSY stays latched alongside OUTEN until CFG_REG is read,
	 * poll OUTEN alone so a completed conversion is not discarded.
	 */
	ret = readl_poll_timeout(priv->base + K230_ADC_CFG_REG, reg,
				 reg & K230_ADC_CFG_OUTEN,
				 K230_ADC_CONV_POLL_US,
				 K230_ADC_CONV_TIMEOUT_US);
	if (ret)
		return ret;

	*val = FIELD_GET(K230_ADC_DATA_MASK,
			 readl(priv->base + K230_ADC_DATA_REG(channel)));

	return 0;
}

static int k230_adc_read_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan,
			     int *val, int *val2, long mask)
{
	struct k230_adc *priv = iio_priv(indio_dev);
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		ret = k230_adc_read_channel(priv, chan->channel, val);
		if (ret)
			return ret;

		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		*val = priv->vref_mv;
		*val2 = K230_ADC_RESOLUTION_BITS;
		return IIO_VAL_FRACTIONAL_LOG2;
	default:
		return -EINVAL;
	}
}

static const struct iio_info k230_adc_info = {
	.read_raw = k230_adc_read_raw,
};

static void k230_adc_power_down(void *data)
{
	struct k230_adc *priv = data;
	u32 val;

	val = readl(priv->base + K230_ADC_TRIM_REG);
	val &= ~K230_ADC_TRIM_ENADC;
	writel(val, priv->base + K230_ADC_TRIM_REG);
}

static void k230_adc_reset_assert(void *data)
{
	struct reset_control *rst = data;

	/* Best-effort reset assert on device detach */
	reset_control_assert(rst);
}

static int k230_adc_init(struct device *dev, struct k230_adc *priv,
			 struct reset_control *adc_rst,
			 unsigned long adc_rate)
{
	unsigned long calib_us;
	u32 val;
	int ret;

	ret = reset_control_assert(adc_rst);
	if (ret)
		return dev_err_probe(dev, ret, "failed to assert adc reset\n");

	/* Power cycle analog block and select external AVDD1P8_ADC reference. */
	val = readl(priv->base + K230_ADC_TRIM_REG);
	val &= ~(K230_ADC_TRIM_ENADC | K230_ADC_TRIM_INTREFSEL);
	writel(val, priv->base + K230_ADC_TRIM_REG);

	val |= K230_ADC_TRIM_ENADC;
	writel(val, priv->base + K230_ADC_TRIM_REG);

	ret = devm_add_action_or_reset(dev, k230_adc_power_down, priv);
	if (ret)
		return ret;

	fsleep(K230_ADC_RESET_DELAY_US);

	ret = reset_control_deassert(adc_rst);
	if (ret)
		return dev_err_probe(dev, ret, "failed to deassert adc reset\n");

	ret = devm_add_action_or_reset(dev, k230_adc_reset_assert, adc_rst);
	if (ret)
		return ret;

	fsleep(K230_ADC_CALIB_DELAY_US);

	val |= K230_ADC_TRIM_OSCAL_EN;
	writel(val, priv->base + K230_ADC_TRIM_REG);

	/*
	 * OSCAL_DONE was not observed to assert on the K230 hardware tested.
	 * Wait for the full calibration duration instead of relying on it.
	 */
	calib_us = DIV_ROUND_UP(K230_ADC_CALIB_CYCLES * USEC_PER_SEC, adc_rate) +
		   K230_ADC_CALIB_MARGIN_US;
	fsleep(calib_us);

	val &= ~K230_ADC_TRIM_OSCAL_EN;
	writel(val, priv->base + K230_ADC_TRIM_REG);

	writel(FIELD_PREP(K230_ADC_MODE_SEL, K230_ADC_MODE_SINGLE),
	       priv->base + K230_ADC_MODE_REG);

	/* Flush any latched read-to-clear status bits in CFG_REG. */
	readl(priv->base + K230_ADC_CFG_REG);

	return 0;
}

static int k230_adc_probe(struct platform_device *pdev)
{
	struct reset_control *apb_rst, *adc_rst;
	struct device *dev = &pdev->dev;
	struct iio_dev *indio_dev;
	unsigned long adc_rate;
	struct k230_adc *priv;
	struct clk *clk;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*priv));
	if (!indio_dev)
		return -ENOMEM;

	priv = iio_priv(indio_dev);

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	clk = devm_clk_get_enabled(dev, "apb");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "failed to get apb clock\n");

	clk = devm_clk_get_enabled(dev, "adc");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "failed to get adc clock\n");

	adc_rate = clk_get_rate(clk);
	if (!adc_rate)
		return dev_err_probe(dev, -EINVAL, "invalid adc clock rate\n");

	ret = devm_regulator_get_enable_read_voltage(dev, "avdd");
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to get avdd voltage\n");

	priv->vref_mv = ret / (MICRO / MILLI);

	apb_rst = devm_reset_control_get_exclusive_deasserted(dev, "apb");
	if (IS_ERR(apb_rst))
		return dev_err_probe(dev, PTR_ERR(apb_rst),
				     "failed to get apb reset\n");

	adc_rst = devm_reset_control_get_exclusive(dev, "adc");
	if (IS_ERR(adc_rst))
		return dev_err_probe(dev, PTR_ERR(adc_rst),
				     "failed to get adc reset\n");

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	ret = k230_adc_init(dev, priv, adc_rst, adc_rate);
	if (ret)
		return ret;

	indio_dev->name = "k230-adc";
	indio_dev->info = &k230_adc_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = k230_adc_channels;
	indio_dev->num_channels = ARRAY_SIZE(k230_adc_channels);

	return devm_iio_device_register(dev, indio_dev);
}

static const struct of_device_id k230_adc_of_match[] = {
	{ .compatible = "canaan,k230-adc", },
	{ }
};
MODULE_DEVICE_TABLE(of, k230_adc_of_match);

static struct platform_driver k230_adc_driver = {
	.probe = k230_adc_probe,
	.driver = {
		.name = "canaan-k230-adc",
		.of_match_table = k230_adc_of_match,
	},
};
module_platform_driver(k230_adc_driver);

MODULE_AUTHOR("Albert Wong <nanami@yosoro.hk>");
MODULE_DESCRIPTION("Canaan Kendryte K230 Low-Speed SAR ADC driver");
MODULE_LICENSE("GPL");
