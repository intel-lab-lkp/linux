// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6375 SubPMIC ADC (charger side: VBUS, VBAT, VSYS, IBUS, IBAT,
 * Type-C pins, die temperature), battery thermistor and reference voltages.
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fwnode.h>
#include <linux/iio/iio.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/types.h>
#include <linux/units.h>

#include <asm/byteorder.h>

#include <dt-bindings/iio/adc/mediatek,mt6375-adc.h>

#define MT6375_REG_ADC_MONRPTH	0x19c
#define MT6375_REG_ADC_CFG1	0x1a4
#define MT6375_REG_ADC_CFG3	0x1a6
#define MT6375_REG_ADC_CHEN	0x1a7
#define MT6375_REG_ADC_CH1RPTH	0x1aa
#define MT6375_REG_AUXADC_BATON	0x408
#define MT6375_REG_AUXADC_VREF	0x40a
#define MT6375_REG_AUXADC_RQST0	0x438

#define MT6375_ADCEN_MASK	BIT(7)
#define MT6375_ZCVEN_MASK	BIT(6)
#define MT6375_VBATMON_EN_MASK	BIT(5)
#define MT6375_ONESHOT_MASK	GENMASK(7, 4)
#define MT6375_BATON_REQUEST	BIT(3)
#define MT6375_VREF_REQUEST	BIT(4)
#define MT6375_AUXADC_READY	BIT(7)
#define MT6375_AUXADC_RAW_MASK	GENMASK(11, 0)

#define MT6375_ADC_CONV_US	4400
#define MT6375_ADC_POLL_US	100
#define MT6375_ADC_TIMEOUT_US	1000

struct mt6375_adc {
	struct regmap *regmap;
	struct mutex lock;	/* one conversion at a time */
};

static int mt6375_adc_read_aux(struct mt6375_adc *adc, unsigned int addr,
			       unsigned int request, int *val)
{
	unsigned int msb;
	__le16 raw;
	int ret;

	ret = regmap_write(adc->regmap, MT6375_REG_AUXADC_RQST0, request);
	if (ret)
		return ret;

	fsleep(1000);
	ret = regmap_read_poll_timeout(adc->regmap, addr + 1,
				       msb, msb & MT6375_AUXADC_READY, 500, 11000);
	if (ret)
		return ret;

	ret = regmap_raw_read(adc->regmap, addr, &raw, sizeof(raw));
	if (ret)
		return ret;

	*val = le16_to_cpu(raw) & MT6375_AUXADC_RAW_MASK;
	return IIO_VAL_INT;
}

static int mt6375_adc_read_channel(struct mt6375_adc *adc, int chan, int *val)
{
	unsigned int addr, regval;
	__be16 be_val;
	int ret, err;

	guard(mutex)(&adc->lock);

	if (chan == MT6375_ADC_BATON)
		return mt6375_adc_read_aux(adc, MT6375_REG_AUXADC_BATON,
					   MT6375_BATON_REQUEST, val);

	if (chan == MT6375_ADC_BIF_VREF)
		return mt6375_adc_read_aux(adc, MT6375_REG_AUXADC_VREF,
					   MT6375_VREF_REQUEST, val);

	if (chan == MT6375_ADC_VBATMON) {
		/* The battery voltage monitor runs on its own, not one-shot */
		ret = regmap_set_bits(adc->regmap, MT6375_REG_ADC_CFG1,
				      MT6375_VBATMON_EN_MASK);
		if (ret)
			return ret;
		fsleep(2 * MT6375_ADC_CONV_US);
		ret = regmap_raw_read(adc->regmap, MT6375_REG_ADC_MONRPTH,
				      &be_val, sizeof(be_val));
		err = regmap_clear_bits(adc->regmap, MT6375_REG_ADC_CFG1,
					MT6375_VBATMON_EN_MASK);
		if (ret || err)
			return ret ?: err;
	} else {
		ret = regmap_update_bits(adc->regmap, MT6375_REG_ADC_CFG3,
					 MT6375_ONESHOT_MASK,
					 FIELD_PREP(MT6375_ONESHOT_MASK, chan));
		if (ret)
			return ret;
		fsleep(MT6375_ADC_CONV_US);

		ret = regmap_read_poll_timeout(adc->regmap, MT6375_REG_ADC_CFG3,
					       regval,
					       !(regval & MT6375_ONESHOT_MASK),
					       MT6375_ADC_POLL_US,
					       MT6375_ADC_TIMEOUT_US);
		if (ret)
			return ret;

		addr = MT6375_REG_ADC_CH1RPTH + (chan - 1) * 2;
		ret = regmap_raw_read(adc->regmap, addr, &be_val, sizeof(be_val));
		if (ret)
			return ret;
	}

	*val = be16_to_cpu(be_val);
	return IIO_VAL_INT;
}

/* LSB size in uV / uA, as the vendor driver reports it */
static int mt6375_adc_scale(int chan)
{
	switch (chan) {
	case MT6375_ADC_VBATMON:
	case MT6375_ADC_VSYS:
	case MT6375_ADC_VBAT:
	case MT6375_ADC_VREFTS:
	case MT6375_ADC_TS:
		return 1250;
	case MT6375_ADC_CHGVIN:
		return 6250;
	case MT6375_ADC_USBDP:
	case MT6375_ADC_IBUS:
	case MT6375_ADC_IBAT:
	case MT6375_ADC_USBDM:
	case MT6375_ADC_CC1:
	case MT6375_ADC_CC2:
	case MT6375_ADC_SBU1:
	case MT6375_ADC_SBU2:
		return 2500;
	case MT6375_ADC_PDVBUS:
		return 25000;
	default:
		return 1;
	}
}

static int mt6375_adc_read_raw(struct iio_dev *indio_dev,
			       struct iio_chan_spec const *chan,
			       int *val, int *val2, long mask)
{
	struct mt6375_adc *adc = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		return mt6375_adc_read_channel(adc, chan->channel, val);
	case IIO_CHAN_INFO_SCALE:
		/* IIO wants mV / mA (and milli degrees C) */
		if (chan->type == IIO_TEMP) {
			*val = MILLI;
			return IIO_VAL_INT;
		}
		if (chan->channel == MT6375_ADC_BATON ||
		    chan->channel == MT6375_ADC_BIF_VREF) {
			*val = 2760;
			*val2 = BIT(12);
			return IIO_VAL_FRACTIONAL;
		}
		*val = mt6375_adc_scale(chan->channel);
		*val2 = MILLI;
		return IIO_VAL_FRACTIONAL;
	case IIO_CHAN_INFO_OFFSET:
		*val = -56;	/* die temperature: raw - 56 = degrees C */
		return IIO_VAL_INT;
	}

	return -EINVAL;
}

static int mt6375_adc_xlate(struct iio_dev *indio_dev,
			    const struct fwnode_reference_args *iiospec)
{
	if (!iiospec->nargs)
		return 0;

	for (unsigned int i = 0; i < indio_dev->num_channels; i++)
		if (indio_dev->channels[i].channel == iiospec->args[0])
			return i;

	return -EINVAL;
}

static const struct iio_info mt6375_adc_info = {
	.read_raw = mt6375_adc_read_raw,
	.fwnode_xlate = mt6375_adc_xlate,
};

#define MT6375_ADC_CHAN(_idx, _type, _extra) {			\
	.type = _type,						\
	.channel = MT6375_ADC_##_idx,				\
	.datasheet_name = #_idx,				\
	.indexed = 1,						\
	.info_mask_separate = (_extra) |			\
		BIT(IIO_CHAN_INFO_SCALE) |			\
		BIT(IIO_CHAN_INFO_RAW),				\
}

static const struct iio_chan_spec mt6375_adc_channels[] = {
	MT6375_ADC_CHAN(VBATMON, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(CHGVIN, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(USBDP, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(VSYS, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(VBAT, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(IBUS, IIO_CURRENT, 0),
	MT6375_ADC_CHAN(IBAT, IIO_CURRENT, 0),
	MT6375_ADC_CHAN(USBDM, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(TEMPJC, IIO_TEMP, BIT(IIO_CHAN_INFO_OFFSET)),
	MT6375_ADC_CHAN(VREFTS, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(TS, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(PDVBUS, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(CC1, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(CC2, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(SBU1, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(SBU2, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(BATON, IIO_VOLTAGE, 0),
	MT6375_ADC_CHAN(BIF_VREF, IIO_VOLTAGE, 0),
};

static void mt6375_adc_disable(void *data)
{
	struct mt6375_adc *adc = data;

	regmap_clear_bits(adc->regmap, MT6375_REG_ADC_CFG1, MT6375_ADCEN_MASK);
}

static int mt6375_adc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct iio_dev *indio_dev;
	struct mt6375_adc *adc;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*adc));
	if (!indio_dev)
		return -ENOMEM;

	adc = iio_priv(indio_dev);
	adc->regmap = dev_get_regmap(dev->parent, NULL);
	if (!adc->regmap)
		return dev_err_probe(dev, -ENODEV, "No parent regmap\n");

	ret = devm_mutex_init(dev, &adc->lock);
	if (ret)
		return ret;

	/* Enable the ADC with only one-shot conversions */
	ret = regmap_update_bits(adc->regmap, MT6375_REG_ADC_CFG1,
				 MT6375_ADCEN_MASK | MT6375_ZCVEN_MASK |
				 MT6375_VBATMON_EN_MASK, MT6375_ADCEN_MASK);
	if (ret)
		return ret;

	ret = regmap_raw_write(adc->regmap, MT6375_REG_ADC_CHEN,
			       &(__le16){ 0 }, sizeof(__le16));
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, mt6375_adc_disable, adc);
	if (ret)
		return ret;

	indio_dev->name = "mt6375-adc";
	indio_dev->info = &mt6375_adc_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = mt6375_adc_channels;
	indio_dev->num_channels = ARRAY_SIZE(mt6375_adc_channels);

	return devm_iio_device_register(dev, indio_dev);
}

static const struct of_device_id mt6375_adc_of_match[] = {
	{ .compatible = "mediatek,mt6375-adc" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6375_adc_of_match);

static struct platform_driver mt6375_adc_driver = {
	.driver = {
		.name = "mt6375-adc",
		.of_match_table = mt6375_adc_of_match,
	},
	.probe = mt6375_adc_probe,
};
module_platform_driver(mt6375_adc_driver);

MODULE_DESCRIPTION("MediaTek MT6375 SubPMIC ADC driver");
MODULE_LICENSE("GPL");
