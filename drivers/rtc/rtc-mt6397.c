// SPDX-License-Identifier: GPL-2.0-only
/*
* Copyright (c) 2014-2015 MediaTek Inc.
* Author: Tianping.Fang <tianping.fang@mediatek.com>
*/

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/rtc.h>
#include <linux/mfd/mt6397/rtc.h>

/* MT6685 top registers */
#define MT6685_TOP_DIG_WPK		0x3a8
#define MT6685_TOP_DIG_WPK_H		0x3a9
#define MT6685_SCK_TOP_CKPDN_CON0_CLR	0x516
#define MT6685_RTC_MCLK_PDN		BIT(4)

static int mtk_rtc_write_trigger(struct mt6397_rtc *rtc)
{
	int ret;
	u32 data;

	ret = regmap_write(rtc->regmap, rtc->addr_base + rtc->data->wrtgr, 1);
	if (ret < 0)
		return ret;

	ret = regmap_read_poll_timeout(rtc->regmap,
					rtc->addr_base + RTC_BBPU, data,
					!(data & RTC_BBPU_CBUSY),
					MTK_RTC_POLL_DELAY_US,
					MTK_RTC_POLL_TIMEOUT);
	if (ret < 0)
		dev_err(rtc->rtc_dev->dev.parent,
			"failed to write WRTGR: %d\n", ret);

	return ret;
}

static int mtk_rtc_reset_alarm_status(struct mt6397_rtc *rtc)
{
	int ret;

	if (!rtc->data->reset_alarm_status)
		return 0;

	ret = regmap_write(rtc->regmap, rtc->addr_base + RTC_BBPU,
			   RTC_BBPU_KEY | RTC_BBPU_PWREN | RTC_BBPU_RESET_AL);
	if (ret)
		return ret;

	return mtk_rtc_write_trigger(rtc);
}

static irqreturn_t mtk_rtc_irq_handler_thread(int irq, void *data)
{
	struct mt6397_rtc *rtc = data;
	u32 irqsta, irqen;
	int ret;

	ret = regmap_read(rtc->regmap, rtc->addr_base + RTC_IRQ_STA, &irqsta);
	if ((ret >= 0) && (irqsta & RTC_IRQ_STA_AL)) {
		rtc_update_irq(rtc->rtc_dev, 1, RTC_IRQF | RTC_AF);
		irqen = irqsta & ~RTC_IRQ_EN_AL;
		mutex_lock(&rtc->lock);
		if (regmap_write(rtc->regmap, rtc->addr_base + RTC_IRQ_EN,
				 irqen) == 0)
			mtk_rtc_write_trigger(rtc);
		mtk_rtc_reset_alarm_status(rtc);
		mutex_unlock(&rtc->lock);

		return IRQ_HANDLED;
	}

	return IRQ_NONE;
}

static int __mtk_rtc_read_time(struct mt6397_rtc *rtc,
			       struct rtc_time *tm, int *sec)
{
	int ret;
	u16 data[RTC_OFFSET_COUNT];

	mutex_lock(&rtc->lock);
	ret = regmap_bulk_read(rtc->regmap, rtc->addr_base + RTC_TC_SEC,
			       data, RTC_OFFSET_COUNT);
	if (ret < 0)
		goto exit;

	tm->tm_sec = data[RTC_OFFSET_SEC];
	tm->tm_min = data[RTC_OFFSET_MIN];
	tm->tm_hour = data[RTC_OFFSET_HOUR];
	tm->tm_mday = data[RTC_OFFSET_DOM];
	tm->tm_wday = data[RTC_OFFSET_DOW];
	tm->tm_mon = data[RTC_OFFSET_MTH] & RTC_TC_MTH_MASK;
	tm->tm_year = data[RTC_OFFSET_YEAR] + rtc->data->year_offset;

	ret = regmap_read(rtc->regmap, rtc->addr_base + RTC_TC_SEC, sec);
exit:
	mutex_unlock(&rtc->lock);
	return ret;
}

static int mtk_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	struct mt6397_rtc *rtc = dev_get_drvdata(dev);
	int sec, ret;

	do {
		ret = __mtk_rtc_read_time(rtc, tm, &sec);
		if (ret < 0)
			goto exit;
	} while (sec < tm->tm_sec);

	/* HW register start mon/wday from one, but tm_mon/tm_wday start from zero. */
	tm->tm_mon--;
	tm->tm_wday--;

exit:
	return ret;
}

static int mtk_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct mt6397_rtc *rtc = dev_get_drvdata(dev);
	int ret;
	u16 data[RTC_OFFSET_COUNT];

	tm->tm_mon++;
	tm->tm_wday++;

	data[RTC_OFFSET_SEC] = tm->tm_sec;
	data[RTC_OFFSET_MIN] = tm->tm_min;
	data[RTC_OFFSET_HOUR] = tm->tm_hour;
	data[RTC_OFFSET_DOM] = tm->tm_mday;
	data[RTC_OFFSET_DOW] = tm->tm_wday;
	data[RTC_OFFSET_MTH] = tm->tm_mon;
	data[RTC_OFFSET_YEAR] = tm->tm_year - rtc->data->year_offset;

	mutex_lock(&rtc->lock);
	ret = regmap_bulk_write(rtc->regmap, rtc->addr_base + RTC_TC_SEC,
				data, RTC_OFFSET_COUNT);
	if (ret < 0)
		goto exit;

	/* Time register write to hardware after call trigger function */
	ret = mtk_rtc_write_trigger(rtc);

exit:
	mutex_unlock(&rtc->lock);
	return ret;
}

static int mtk_rtc_read_alarm(struct device *dev, struct rtc_wkalrm *alm)
{
	struct rtc_time *tm = &alm->time;
	struct mt6397_rtc *rtc = dev_get_drvdata(dev);
	u32 irqen, pdn2;
	int ret;
	u16 data[RTC_OFFSET_COUNT];

	mutex_lock(&rtc->lock);
	ret = regmap_read(rtc->regmap, rtc->addr_base + RTC_IRQ_EN, &irqen);
	if (ret < 0)
		goto err_exit;
	ret = regmap_read(rtc->regmap, rtc->addr_base + RTC_PDN2, &pdn2);
	if (ret < 0)
		goto err_exit;

	ret = regmap_bulk_read(rtc->regmap, rtc->addr_base + RTC_AL_SEC,
			       data, RTC_OFFSET_COUNT);
	if (ret < 0)
		goto err_exit;

	alm->enabled = !!(irqen & RTC_IRQ_EN_AL);
	alm->pending = !!(pdn2 & RTC_PDN2_PWRON_ALARM);
	mutex_unlock(&rtc->lock);

	tm->tm_sec = data[RTC_OFFSET_SEC] & RTC_AL_SEC_MASK;
	tm->tm_min = data[RTC_OFFSET_MIN] & RTC_AL_MIN_MASK;
	tm->tm_hour = data[RTC_OFFSET_HOUR] & RTC_AL_HOU_MASK;
	tm->tm_mday = data[RTC_OFFSET_DOM] & RTC_AL_DOM_MASK;
	tm->tm_mon = data[RTC_OFFSET_MTH] & RTC_AL_MTH_MASK;
	tm->tm_year = (data[RTC_OFFSET_YEAR] & RTC_AL_YEA_MASK) +
		      rtc->data->year_offset;

	tm->tm_mon--;

	return 0;
err_exit:
	mutex_unlock(&rtc->lock);
	return ret;
}

static int mtk_rtc_set_alarm(struct device *dev, struct rtc_wkalrm *alm)
{
	struct rtc_time *tm = &alm->time;
	struct mt6397_rtc *rtc = dev_get_drvdata(dev);
	int ret;
	u16 data[RTC_OFFSET_COUNT];

	tm->tm_mon++;

	mutex_lock(&rtc->lock);
	ret = regmap_bulk_read(rtc->regmap, rtc->addr_base + RTC_AL_SEC,
			       data, RTC_OFFSET_COUNT);
	if (ret < 0)
		goto exit;

	data[RTC_OFFSET_SEC] = ((data[RTC_OFFSET_SEC] & ~(RTC_AL_SEC_MASK)) |
				(tm->tm_sec & RTC_AL_SEC_MASK));
	data[RTC_OFFSET_MIN] = ((data[RTC_OFFSET_MIN] & ~(RTC_AL_MIN_MASK)) |
				(tm->tm_min & RTC_AL_MIN_MASK));
	data[RTC_OFFSET_HOUR] = ((data[RTC_OFFSET_HOUR] & ~(RTC_AL_HOU_MASK)) |
				(tm->tm_hour & RTC_AL_HOU_MASK));
	data[RTC_OFFSET_DOM] = ((data[RTC_OFFSET_DOM] & ~(RTC_AL_DOM_MASK)) |
				(tm->tm_mday & RTC_AL_DOM_MASK));
	data[RTC_OFFSET_MTH] = ((data[RTC_OFFSET_MTH] & ~(RTC_AL_MTH_MASK)) |
				(tm->tm_mon & RTC_AL_MTH_MASK));
	data[RTC_OFFSET_YEAR] = ((data[RTC_OFFSET_YEAR] & ~(RTC_AL_YEA_MASK)) |
				((tm->tm_year - rtc->data->year_offset) &
				 RTC_AL_YEA_MASK));

	if (alm->enabled) {
		ret = regmap_bulk_write(rtc->regmap,
					rtc->addr_base + RTC_AL_SEC,
					data, RTC_OFFSET_COUNT);
		if (ret < 0)
			goto exit;
		ret = regmap_write(rtc->regmap, rtc->addr_base + RTC_AL_MASK,
				   RTC_AL_MASK_DOW);
		if (ret < 0)
			goto exit;
		ret = regmap_update_bits(rtc->regmap,
					 rtc->addr_base + RTC_IRQ_EN,
					 RTC_IRQ_EN_ONESHOT_AL,
					 rtc->data->alarm_no_oneshot ?
					 RTC_IRQ_EN_AL : RTC_IRQ_EN_ONESHOT_AL);
		if (ret < 0)
			goto exit;
	} else {
		ret = regmap_update_bits(rtc->regmap,
					 rtc->addr_base + RTC_IRQ_EN,
					 RTC_IRQ_EN_ONESHOT_AL, 0);
		if (ret < 0)
			goto exit;
	}

	/* All alarm time register write to hardware after calling
	 * mtk_rtc_write_trigger. This can avoid race condition if alarm
	 * occur happen during writing alarm time register.
	 */
	ret = mtk_rtc_write_trigger(rtc);
exit:
	mutex_unlock(&rtc->lock);
	return ret;
}

static const struct rtc_class_ops mtk_rtc_ops = {
	.read_time  = mtk_rtc_read_time,
	.set_time   = mtk_rtc_set_time,
	.read_alarm = mtk_rtc_read_alarm,
	.set_alarm  = mtk_rtc_set_alarm,
};

/*
 * The spare byte of each of these registers, in the order a board addresses
 * them as RTC_NEW_SPARE0 to RTC_NEW_SPARE3.
 */
static const struct mtk_rtc_spare mtk_rtc_alarm_spares[] = {
	{ .reg = RTC_AL_HOU, .mask = RTC_SPARE_MASK },
	{ .reg = RTC_AL_DOM, .mask = RTC_SPARE_MASK },
	{ .reg = RTC_AL_DOW, .mask = RTC_SPARE_MASK },
	{ .reg = RTC_AL_MTH, .mask = RTC_SPARE_MASK },
};

/* Fuel gauge bytes of the MT6685, each unlocked by its own key sequence */
static const struct mtk_rtc_spare mt6685_rtc_spares[] = {
	{ .reg = RTC_RG_FG2_MT6685, .mask = GENMASK(7, 0),
	  .key = { 0xaf, 0xaf, 0x5e } },
	{ .reg = RTC_RG_FG3_MT6685, .mask = GENMASK(7, 0),
	  .key = { 0x66, 0x66, 0xf1 } },
};

static const struct mtk_rtc_spare *mtk_rtc_spares(struct mt6397_rtc *rtc,
						  unsigned int *num)
{
	if (rtc->data->spares) {
		*num = rtc->data->num_spares;
		return rtc->data->spares;
	}

	*num = ARRAY_SIZE(mtk_rtc_alarm_spares);
	return mtk_rtc_alarm_spares;
}

static int mtk_rtc_nvram_read(void *priv, unsigned int offset, void *val,
			      size_t bytes)
{
	struct mt6397_rtc *rtc = priv;
	const struct mtk_rtc_spare *spares;
	unsigned int num;
	u8 *buf = val;
	u32 data;
	int ret = 0;

	spares = mtk_rtc_spares(rtc, &num);
	if (offset >= num || bytes > num - offset)
		return -EINVAL;

	mutex_lock(&rtc->lock);

	while (bytes--) {
		const struct mtk_rtc_spare *sp = &spares[offset++];

		ret = regmap_read(rtc->regmap, rtc->addr_base + sp->reg, &data);
		if (ret)
			break;

		*buf++ = (data & sp->mask) >> __ffs(sp->mask);
	}

	mutex_unlock(&rtc->lock);

	return ret;
}

static int mtk_rtc_nvram_write(void *priv, unsigned int offset, void *val,
			       size_t bytes)
{
	struct mt6397_rtc *rtc = priv;
	const struct mtk_rtc_spare *spares;
	bool trigger = false;
	unsigned int num, i;
	u8 *buf = val;
	int ret = 0;

	spares = mtk_rtc_spares(rtc, &num);
	if (offset >= num || bytes > num - offset)
		return -EINVAL;

	mutex_lock(&rtc->lock);

	while (bytes--) {
		const struct mtk_rtc_spare *sp = &spares[offset++];

		if (sp->key[0] || sp->key[1] || sp->key[2]) {
			for (i = 0; i < ARRAY_SIZE(sp->key); i++) {
				ret = regmap_write(rtc->regmap,
						   rtc->addr_base + sp->reg,
						   sp->key[i]);
				if (ret)
					goto out;
			}
		} else {
			trigger = true;
		}

		ret = regmap_update_bits(rtc->regmap, rtc->addr_base + sp->reg,
					 sp->mask,
					 (u32)*buf++ << __ffs(sp->mask));
		if (ret)
			goto out;
	}

	/*
	 * The alarm register bytes do not reach the always-on domain until
	 * the write trigger, which commits every pending alarm register at
	 * once -- so this runs under the same lock the alarm paths take,
	 * rather than landing in the middle of one of them.
	 */
	if (trigger)
		ret = mtk_rtc_write_trigger(rtc);
out:
	mutex_unlock(&rtc->lock);

	return ret;
}

/*
 * On PMICs connected over SPMI the RTC registers are 16 bit wide but the
 * bus is 8 bit: access them through a 16 bit regmap on top of the one of
 * the PMIC, covering only the RTC block.
 */
#define MTK_RTC_SPMI_MAX_REG	0x50

struct mtk_rtc_spmi {
	struct regmap *pmic;
	u32 base;
};

static int mtk_rtc_spmi_reg_read(void *context, unsigned int reg,
				 unsigned int *val)
{
	struct mtk_rtc_spmi *spmi = context;
	u8 buf[2];
	int ret;

	ret = regmap_bulk_read(spmi->pmic, spmi->base + reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = buf[0] | buf[1] << 8;

	return 0;
}

static int mtk_rtc_spmi_reg_write(void *context, unsigned int reg,
				  unsigned int val)
{
	struct mtk_rtc_spmi *spmi = context;
	u8 buf[2] = { val & 0xff, val >> 8 };

	return regmap_bulk_write(spmi->pmic, spmi->base + reg, buf, sizeof(buf));
}

static const struct regmap_config mtk_rtc_spmi_regmap_config = {
	.name = "rtc",
	.reg_bits = 16,
	.val_bits = 16,
	.reg_stride = 2,
	.max_register = MTK_RTC_SPMI_MAX_REG,
	.reg_read = mtk_rtc_spmi_reg_read,
	.reg_write = mtk_rtc_spmi_reg_write,
};

static int mtk_rtc_spmi_init(struct platform_device *pdev,
			     struct mt6397_rtc *rtc)
{
	struct device *dev = &pdev->dev;
	struct mtk_rtc_spmi *spmi;
	struct regmap *pmic;
	int ret;

	spmi = devm_kzalloc(dev, sizeof(*spmi), GFP_KERNEL);
	if (!spmi)
		return -ENOMEM;

	pmic = dev_get_regmap(dev->parent, NULL);
	if (!pmic)
		return -ENODEV;

	ret = of_property_read_u32(dev->of_node, "reg", &spmi->base);
	if (ret)
		return ret;

	spmi->pmic = pmic;
	/* The regmap below is relative to the RTC block */
	rtc->addr_base = 0;

	/* The RTC needs its main clock to be accessed */
	ret = regmap_write(pmic, MT6685_TOP_DIG_WPK, 0x15);
	if (!ret)
		ret = regmap_write(pmic, MT6685_TOP_DIG_WPK_H, 0x63);
	if (!ret)
		ret = regmap_write(pmic, MT6685_SCK_TOP_CKPDN_CON0_CLR,
				   MT6685_RTC_MCLK_PDN);
	if (ret)
		return ret;

	rtc->regmap = devm_regmap_init(dev, NULL, spmi,
				       &mtk_rtc_spmi_regmap_config);
	if (IS_ERR(rtc->regmap))
		return PTR_ERR(rtc->regmap);

	rtc->irq = platform_get_irq_optional(pdev, 0);
	if (rtc->irq < 0 && rtc->irq != -ENXIO)
		return rtc->irq;

	return 0;
}

static int mtk_rtc_probe(struct platform_device *pdev)
{
	struct resource *res;
	struct mt6397_chip *mt6397_chip;
	struct nvmem_config nvmem_cfg = {
		.name = "mt6397_rtc_spare",
		.word_size = 1,
		.stride = 1,
		.type = NVMEM_TYPE_BATTERY_BACKED,
		.reg_read = mtk_rtc_nvram_read,
		.reg_write = mtk_rtc_nvram_write,
	};
	unsigned int num_spares;
	struct mt6397_rtc *rtc;
	int ret;

	rtc = devm_kzalloc_obj(&pdev->dev, struct mt6397_rtc);
	if (!rtc)
		return -ENOMEM;

	rtc->data = of_device_get_match_data(&pdev->dev);

	if (rtc->data->spmi) {
		ret = mtk_rtc_spmi_init(pdev, rtc);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "Failed to set up the SPMI RTC\n");
	} else {
		mt6397_chip = dev_get_drvdata(pdev->dev.parent);

		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
		if (!res)
			return -EINVAL;
		rtc->addr_base = res->start;

		rtc->irq = platform_get_irq(pdev, 0);
		if (rtc->irq < 0)
			return rtc->irq;

		rtc->regmap = mt6397_chip->regmap;
	}

	mutex_init(&rtc->lock);

	ret = mtk_rtc_reset_alarm_status(rtc);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Failed to reset the alarm status\n");

	platform_set_drvdata(pdev, rtc);

	rtc->rtc_dev = devm_rtc_allocate_device(&pdev->dev);
	if (IS_ERR(rtc->rtc_dev))
		return PTR_ERR(rtc->rtc_dev);

	if (rtc->irq > 0) {
		ret = devm_request_threaded_irq(&pdev->dev, rtc->irq, NULL,
						mtk_rtc_irq_handler_thread,
						IRQF_ONESHOT | IRQF_TRIGGER_HIGH,
						"mt6397-rtc", rtc);
		if (ret) {
			dev_err(&pdev->dev, "Failed to request alarm IRQ: %d: %d\n",
				rtc->irq, ret);
			return ret;
		}

		device_init_wakeup(&pdev->dev, true);
	} else {
		clear_bit(RTC_FEATURE_ALARM, rtc->rtc_dev->features);
	}

	rtc->rtc_dev->ops = &mtk_rtc_ops;
	if (rtc->data->year_offset) {
		/* 7 bit year counter starting in 1900 + year_offset */
		rtc->rtc_dev->range_min = mktime64(1900 + rtc->data->year_offset,
						   1, 1, 0, 0, 0);
		rtc->rtc_dev->range_max = mktime64(1900 + rtc->data->year_offset + 127,
						   12, 31, 23, 59, 59);
	} else {
		rtc->rtc_dev->range_min = RTC_TIMESTAMP_BEGIN_1900;
		rtc->rtc_dev->range_max = mktime64(2027, 12, 31, 23, 59, 59);
		rtc->rtc_dev->start_secs = mktime64(1968, 1, 2, 0, 0, 0);
		rtc->rtc_dev->set_start_time = true;
	}

	ret = devm_rtc_register_device(rtc->rtc_dev);
	if (ret)
		return ret;

	nvmem_cfg.priv = rtc;
	mtk_rtc_spares(rtc, &num_spares);
	nvmem_cfg.size = num_spares;

	return devm_rtc_nvmem_register(rtc->rtc_dev, &nvmem_cfg);
}

#ifdef CONFIG_PM_SLEEP
static int mt6397_rtc_suspend(struct device *dev)
{
	struct mt6397_rtc *rtc = dev_get_drvdata(dev);

	if (rtc->irq > 0 && device_may_wakeup(dev))
		enable_irq_wake(rtc->irq);

	return 0;
}

static int mt6397_rtc_resume(struct device *dev)
{
	struct mt6397_rtc *rtc = dev_get_drvdata(dev);

	if (rtc->irq > 0 && device_may_wakeup(dev))
		disable_irq_wake(rtc->irq);

	return 0;
}
#endif

static SIMPLE_DEV_PM_OPS(mt6397_pm_ops, mt6397_rtc_suspend,
			mt6397_rtc_resume);

static const struct mtk_rtc_data mt6358_rtc_data = {
	.wrtgr = RTC_WRTGR_MT6358,
};

static const struct mtk_rtc_data mt6685_rtc_data = {
	.wrtgr = RTC_WRTGR_MT6358,
	.spmi = true,
	/* Same year 0 as the vendor kernel, which may share the RTC */
	.year_offset = 68,
	.reset_alarm_status = true,
	.alarm_no_oneshot = true,
	.spares = mt6685_rtc_spares,
	.num_spares = ARRAY_SIZE(mt6685_rtc_spares),
};

static const struct mtk_rtc_data mt6397_rtc_data = {
	.wrtgr = RTC_WRTGR_MT6397,
};

static const struct of_device_id mt6397_rtc_of_match[] = {
	{ .compatible = "mediatek,mt6323-rtc", .data = &mt6397_rtc_data },
	{ .compatible = "mediatek,mt6357-rtc", .data = &mt6358_rtc_data },
	{ .compatible = "mediatek,mt6358-rtc", .data = &mt6358_rtc_data },
	{ .compatible = "mediatek,mt6397-rtc", .data = &mt6397_rtc_data },
	{ .compatible = "mediatek,mt6685-rtc", .data = &mt6685_rtc_data },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6397_rtc_of_match);

static struct platform_driver mtk_rtc_driver = {
	.driver = {
		.name = "mt6397-rtc",
		.of_match_table = mt6397_rtc_of_match,
		.pm = &mt6397_pm_ops,
	},
	.probe	= mtk_rtc_probe,
};

module_platform_driver(mtk_rtc_driver);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Tianping Fang <tianping.fang@mediatek.com>");
MODULE_DESCRIPTION("RTC Driver for MediaTek MT6397 PMIC");
