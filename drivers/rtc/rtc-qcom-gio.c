// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/rtc.h>
#include <linux/soc/qcom/pmic_gio.h>
#include <linux/soc/qcom/pmic_gio_regs.h>

struct tad_rt {
	u32 ymd;
#define RT_YMD_DAY		GENMASK(31, 24)
#define RT_YMD_MONTH		GENMASK(23, 16)
#define RT_YMD_YEAR		GENMASK(15, 0)

	u32 hms;
#define RT_HMS_VALID		GENMASK(31, 24)
#define RT_HMS_SEC		GENMASK(23, 16)
#define RT_HMS_MINUTE		GENMASK(15, 8)
#define RT_HMS_HOUR		GENMASK(7, 0)

	u32 ms_tz;
	u32 daylight;
} __packed;

static_assert(sizeof(struct tad_rt) == GIO_SVC_TAD_RT_SIZE);

struct rtc_qcom_gio {
	struct regmap *regmap;
	struct rtc_device *rtc;
};

static int rtc_qcom_gio_read_time(struct device *dev, struct rtc_time *tm)
{
	struct rtc_qcom_gio *rtc = dev_get_drvdata(dev);
	struct tad_rt rt;
	int ret;

	ret = regmap_bulk_read(rtc->regmap, GIO_SVC_TAD_RT_ADDR, &rt,
			       sizeof(rt) / PMIC_GIO_REG_GRANULARITY);
	if (ret)
		return ret;

	/*
	 * The firmware may return valid RTC values even when VALID is not set.
	 * Only print out register values for potential debug if it's needed.
	 */
	if (!FIELD_GET(RT_HMS_VALID, rt.hms))
		dev_dbg(dev, "RTC registers: ymd=%#010x hms=%#010x\n", rt.ymd, rt.hms);

	tm->tm_year = FIELD_GET(RT_YMD_YEAR, rt.ymd) - 1900;
	tm->tm_mon = FIELD_GET(RT_YMD_MONTH, rt.ymd) - 1;
	tm->tm_mday = FIELD_GET(RT_YMD_DAY, rt.ymd);
	tm->tm_hour = FIELD_GET(RT_HMS_HOUR, rt.hms);
	tm->tm_min = FIELD_GET(RT_HMS_MINUTE, rt.hms);
	tm->tm_sec = FIELD_GET(RT_HMS_SEC, rt.hms);

	return 0;
}

static int rtc_qcom_gio_set_time(struct device *dev, struct rtc_time *tm)
{
	struct rtc_qcom_gio *rtc = dev_get_drvdata(dev);
	struct tad_rt rt;
	int ret;

	/*
	 * The firmware requires the whole TAD_RT block to be written in a
	 * single transaction, so ms_tz/daylight (which this driver never
	 * changes) have to be read back and carried through unmodified
	 * rather than writing just the ymd/hms words we care about. This
	 * leaves a small window where a concurrent firmware-side update to
	 * ms_tz/daylight between the read and the write below is clobbered
	 * with a stale value; accepted given the firmware doesn't support
	 * partial-block writes.
	 */
	ret = regmap_bulk_read(rtc->regmap, GIO_SVC_TAD_RT_ADDR, &rt,
			       sizeof(rt) / PMIC_GIO_REG_GRANULARITY);
	if (ret)
		return ret;

	rt.ymd = FIELD_PREP(RT_YMD_DAY, tm->tm_mday) |
		 FIELD_PREP(RT_YMD_MONTH, tm->tm_mon + 1) |
		 FIELD_PREP(RT_YMD_YEAR, tm->tm_year + 1900);

	rt.hms = FIELD_PREP(RT_HMS_VALID, 1) |
		 FIELD_PREP(RT_HMS_SEC, tm->tm_sec) |
		 FIELD_PREP(RT_HMS_MINUTE, tm->tm_min) |
		 FIELD_PREP(RT_HMS_HOUR, tm->tm_hour);

	return regmap_bulk_write(rtc->regmap, GIO_SVC_TAD_RT_ADDR, &rt,
				 sizeof(rt) / PMIC_GIO_REG_GRANULARITY);
}

static const struct rtc_class_ops rtc_qcom_gio_ops = {
	.read_time = rtc_qcom_gio_read_time,
	.set_time = rtc_qcom_gio_set_time,
};

static int rtc_qcom_gio_probe(struct auxiliary_device *adev,
			      const struct auxiliary_device_id *id)
{
	struct device *dev = &adev->dev;
	struct rtc_qcom_gio *rtc;
	int ret;

	rtc = devm_kzalloc(dev, sizeof(*rtc), GFP_KERNEL);
	if (!rtc)
		return -ENOMEM;

	rtc->regmap = dev_get_regmap(dev->parent, NULL);
	if (!rtc->regmap)
		return -ENODEV;

	dev_set_drvdata(dev, rtc);

	rtc->rtc = devm_rtc_allocate_device(dev);
	if (IS_ERR(rtc->rtc))
		return PTR_ERR(rtc->rtc);

	rtc->rtc->ops = &rtc_qcom_gio_ops;
	rtc->rtc->range_min = RTC_TIMESTAMP_BEGIN_2000;
	rtc->rtc->range_max = RTC_TIMESTAMP_END_2099;

	ret = devm_rtc_register_device(rtc->rtc);
	if (ret)
		return ret;

	return 0;
}

static const struct auxiliary_device_id rtc_qcom_gio_id_table[] = {
	{ .name = "pmic_gio.rtc", },
	{},
};
MODULE_DEVICE_TABLE(auxiliary, rtc_qcom_gio_id_table);

static struct auxiliary_driver rtc_qcom_gio_driver = {
	.name = "rtc_qcom_gio",
	.probe = rtc_qcom_gio_probe,
	.id_table = rtc_qcom_gio_id_table,
};

module_auxiliary_driver(rtc_qcom_gio_driver);

MODULE_DESCRIPTION("Qualcomm GIO RTC driver");
MODULE_LICENSE("GPL");
