// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6375 fuel gauge: GM30 current sense and coulomb counter
 *
 * The bootloader turns the GM30 fuel gauge on and programs its gain for
 * the board's sense resistor; this driver only reads it:
 *  - current: FGADC_CUR (16 bit, signed, positive while charging)
 *  - charge:  FGADC_CAR coulomb counter (32 bit, signed)
 * Both are scaled from the resistor the gain is set for (FGADC_ANA_ELR4) to
 * the board's resistor (shunt-resistor-micro-ohms, by default the same), and
 * by the board's calibration.
 *
 * Capacity: an initial estimate from the open circuit voltage (battery voltage
 * minus I*R) at probe, then coulomb counting, resynced to 100% when the
 * charger reports the end of charge. A periodic update keeps the capacity,
 * its copy in battery backed memory and the end of charge resync current.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/iio/consumer.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#define MT6375_REG_CHG_STAT	0x134
#define MT6375_IC_STAT_MASK	GENMASK(3, 0)
#define MT6375_REG_CHG_STAT0	0x1e0
#define MT6375_PWR_RDY_MASK	BIT(0)

/* GM30 fuel gauge (BM bank) */
#define MT6375_REG_FGADC_ANA_ELR4	0x263
#define MT6375_FG_GAINERR_SEL		GENMASK(1, 0)
#define MT6375_REG_FGADC_CON2	0x26f
#define MT6375_FG_LATCHDATA_ST	BIT(7)
#define MT6375_REG_FGADC_CON3	0x270
#define MT6375_FG_SW_CLEAR	BIT(3)
#define MT6375_FG_SW_READ_PRE	BIT(0)
#define MT6375_REG_FGADC_CAR0	0x278
#define MT6375_REG_FGADC_CUR0	0x2e7

/* Units at the resistor the gain is set for */
#define MT6375_FG_CUR_NA_PER_LSB	610352
#define MT6375_FG_CAR_NAH_PER_LSB	85
/* Battery + path resistance for the OCV estimate if the battery has none */
#define MT6375_DEFAULT_RBAT_UOHM	110000
/* Largest gap between the stored capacity and the OCV estimate to trust it */
#define MT6375_STORED_CAP_MAX_DIFF	15
#define MT6375_UPDATE_PERIOD		(60 * HZ)
/* The charger takes a moment to start or stop after its input changes */
#define MT6375_SUPPLY_SETTLE		(2 * HZ)
#define MT6375_SHUNT_MAX_UOHM		100000
#define MT6375_CAL_MIN_PERMILLE		500
#define MT6375_CAL_MAX_PERMILLE		1500

/* Sense resistor the gain error selection is calibrated for */
static const u32 mt6375_fg_gain_uohm[] = { 5000, 2000, 1000, 500 };

enum {
	CHG_STAT_SLEEP,
	CHG_STAT_VBUS_RDY,
	CHG_STAT_TRICKLE,
	CHG_STAT_PRE,
	CHG_STAT_FAST,
	CHG_STAT_EOC,
	CHG_STAT_BKGND,
	CHG_STAT_DONE,
	CHG_STAT_FAULT,
	CHG_STAT_OTG = 15,
};

struct mt6375_ntc_point {
	s32 temp;
	u32 ohms;
};

struct mt6375_gauge {
	struct device *dev;
	struct regmap *regmap;
	struct iio_channel *vbat;
	struct iio_channel *baton;
	struct iio_channel *bif_vref;
	struct power_supply *psy;
	struct power_supply_desc desc;
	struct power_supply_battery_info *info;
	struct delayed_work work;
	struct mutex lock;	/* gauge latch + capacity state */
	u32 gain_uohm;		/* resistor the GM30 gain is set for */
	u32 shunt_uohm;		/* board sense resistor */
	u32 cal_permille;	/* board calibration of current and charge */
	struct mt6375_ntc_point *ntc_table;
	unsigned int ntc_points;
	u32 pullup_ohms;
	u32 parallel_ohms;
	u32 thermistor_ground_uohms;
	struct nvmem_cell *soc_cell;	/* battery backed capacity, optional */
	int saved_capacity;	/* last capacity (%) written to it */
	u32 ref_car;		/* raw coulomb counter at the reference point */
	int ref_capacity_uah;	/* capacity at the reference point */
	int last_capacity;	/* last capacity (%) reported by the update */
	int last_status;	/* last status reported by the update */
};

/* Scale a value at the gain resistor to the board, both bounded at probe */
static s64 mt6375_gauge_scale(struct mt6375_gauge *gauge, s64 val)
{
	return div64_s64(val * gauge->gain_uohm * gauge->cal_permille,
			 (s64)gauge->shunt_uohm * 1000);
}

/* Charge (uAh) of a number of coulomb counter steps */
static s64 mt6375_gauge_car_to_uah(struct mt6375_gauge *gauge, s64 car)
{
	return mt6375_gauge_scale(gauge,
				  div_s64(car * MT6375_FG_CAR_NAH_PER_LSB, 1000));
}

static int mt6375_gauge_release_latch(struct mt6375_gauge *gauge)
{
	unsigned int st;
	int ret, ret2;

	ret = regmap_update_bits(gauge->regmap, MT6375_REG_FGADC_CON3,
				 MT6375_FG_SW_READ_PRE | MT6375_FG_SW_CLEAR,
				 MT6375_FG_SW_CLEAR);
	if (!ret)
		ret = regmap_read_poll_timeout(gauge->regmap, MT6375_REG_FGADC_CON2,
					       st, !(st & MT6375_FG_LATCHDATA_ST),
					       50, 1000);
	ret2 = regmap_clear_bits(gauge->regmap, MT6375_REG_FGADC_CON3,
				 MT6375_FG_SW_CLEAR);

	return ret ?: ret2;
}

/* Latch and read the current (uA) and the raw coulomb counter */
static int mt6375_gauge_read(struct mt6375_gauge *gauge, int *ua, u32 *raw_car)
{
	unsigned int st;
	__le32 car;
	__le16 cur;
	int ret, ret2;

	lockdep_assert_held(&gauge->lock);

	/* Data still latched from an earlier failed read would be stale */
	ret = regmap_read(gauge->regmap, MT6375_REG_FGADC_CON2, &st);
	if (!ret && (st & MT6375_FG_LATCHDATA_ST))
		ret = mt6375_gauge_release_latch(gauge);
	if (ret)
		return ret;

	ret = regmap_update_bits(gauge->regmap, MT6375_REG_FGADC_CON3,
				 MT6375_FG_SW_READ_PRE | MT6375_FG_SW_CLEAR,
				 MT6375_FG_SW_READ_PRE);
	if (ret)
		return ret;

	ret = regmap_read_poll_timeout(gauge->regmap, MT6375_REG_FGADC_CON2, st,
				       st & MT6375_FG_LATCHDATA_ST, 50, 1000);
	if (!ret)
		ret = regmap_raw_read(gauge->regmap, MT6375_REG_FGADC_CUR0,
				      &cur, sizeof(cur));
	if (!ret)
		ret = regmap_raw_read(gauge->regmap, MT6375_REG_FGADC_CAR0,
				      &car, sizeof(car));

	ret2 = mt6375_gauge_release_latch(gauge);
	if (ret)
		return ret;

	/* Both positive while charging */
	if (ua) {
		s64 na = (s64)(s16)le16_to_cpu(cur) * MT6375_FG_CUR_NA_PER_LSB;

		*ua = clamp_t(s64, mt6375_gauge_scale(gauge, div_s64(na, 1000)),
			      INT_MIN, INT_MAX);
	}
	if (raw_car)
		*raw_car = le32_to_cpu(car);
	return ret2;
}

static int mt6375_gauge_status(struct mt6375_gauge *gauge, int *status)
{
	unsigned int stat0, stat;
	int ret;

	ret = regmap_read(gauge->regmap, MT6375_REG_CHG_STAT0, &stat0);
	if (ret)
		return ret;
	if (!(stat0 & MT6375_PWR_RDY_MASK)) {
		*status = POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;
	}

	ret = regmap_read(gauge->regmap, MT6375_REG_CHG_STAT, &stat);
	if (ret)
		return ret;

	switch (FIELD_GET(MT6375_IC_STAT_MASK, stat)) {
	case CHG_STAT_TRICKLE:
	case CHG_STAT_PRE:
	case CHG_STAT_FAST:
	case CHG_STAT_EOC:
	case CHG_STAT_BKGND:
		*status = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case CHG_STAT_DONE:
		*status = POWER_SUPPLY_STATUS_FULL;
		break;
	case CHG_STAT_OTG:
		*status = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	default:
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	}

	return 0;
}

/* Open circuit voltage: battery voltage minus I*R (I positive while charging) */
static int mt6375_gauge_ocv(struct mt6375_gauge *gauge, int ua, int *ocv_uv)
{
	int uv, rbat, ret;

	ret = iio_read_channel_processed_scale(gauge->vbat, &uv, 1000);
	if (ret < 0)
		return ret;

	rbat = gauge->info->factory_internal_resistance_uohm;
	if (rbat <= 0)
		rbat = MT6375_DEFAULT_RBAT_UOHM;

	*ocv_uv = uv - div_s64((s64)ua * rbat, 1000000);
	return 0;
}

/* Keep the capacity in the battery backed byte for the next boot */
static void mt6375_gauge_save_capacity(struct mt6375_gauge *gauge, int cap)
{
	u8 val = cap;
	int ret;

	if (!gauge->soc_cell || cap == gauge->saved_capacity)
		return;

	ret = nvmem_cell_write(gauge->soc_cell, &val, sizeof(val));
	if (ret < 0) {
		dev_warn_once(gauge->dev, "Failed to store the capacity: %d\n", ret);
		return;
	}
	gauge->saved_capacity = cap;
}

/* Remaining charge (uAh) from the coulomb counter since the reference */
static int mt6375_gauge_charge_now(struct mt6375_gauge *gauge, int *uah)
{
	int full = gauge->info->charge_full_design_uah;
	int status, ret;
	s64 now;
	u32 car;

	guard(mutex)(&gauge->lock);

	ret = mt6375_gauge_read(gauge, NULL, &car);
	if (ret)
		return ret;

	/* End of charge: resync the reference to full */
	ret = mt6375_gauge_status(gauge, &status);
	if (!ret && status == POWER_SUPPLY_STATUS_FULL) {
		gauge->ref_car = car;
		gauge->ref_capacity_uah = full;
	}

	/* The counter wraps around: count the steps modulo 2^32 */
	now = gauge->ref_capacity_uah +
	      mt6375_gauge_car_to_uah(gauge, (s32)(car - gauge->ref_car));
	/* Clamp, and move the reference so it does not run away */
	if (now > full || now < 0) {
		now = clamp_t(s64, now, 0, full);
		gauge->ref_car = car;
		gauge->ref_capacity_uah = now;
	}

	*uah = now;
	mt6375_gauge_save_capacity(gauge, DIV_ROUND_CLOSEST_ULL((u64)now * 100, full));
	return 0;
}

static int mt6375_gauge_read_temp(struct mt6375_gauge *gauge, int *temp)
{
	const struct mt6375_ntc_point *table = gauge->ntc_table;
	int baton_uv, ref_uv, current_ua = 0, ret;
	s64 sense_uv;
	u64 ohms;
	unsigned int i;

	if (!table)
		return -ENODATA;

	ret = iio_read_channel_processed_scale(gauge->baton, &baton_uv, 1000);
	if (ret < 0)
		return ret;
	ret = iio_read_channel_processed_scale(gauge->bif_vref, &ref_uv, 1000);
	if (ret < 0)
		return ret;

	if (gauge->thermistor_ground_uohms) {
		scoped_guard(mutex, &gauge->lock)
			ret = mt6375_gauge_read(gauge, &current_ua, NULL);
		if (ret)
			return ret;
	}

	/* The ground offset affects BATON and the measured reference equally. */
	sense_uv = baton_uv - div_s64((s64)current_ua * gauge->thermistor_ground_uohms,
				     1000000);
	if (baton_uv <= 0 || baton_uv >= ref_uv ||
	    sense_uv <= 0 || sense_uv > INT_MAX)
		return -ENODATA;

	ohms = div_u64((u64)sense_uv * gauge->pullup_ohms, ref_uv - baton_uv);
	if (gauge->parallel_ohms) {
		if (ohms >= gauge->parallel_ohms)
			return -ENODATA;
		ohms = div_u64(ohms * gauge->parallel_ohms,
			       gauge->parallel_ohms - ohms);
	}

	if (ohms > table[0].ohms || ohms < table[gauge->ntc_points - 1].ohms)
		return -ENODATA;

	for (i = 1; ohms < table[i].ohms; i++)
		;

	*temp = table[i - 1].temp +
		(s64)div_u64(((s64)table[i].temp - table[i - 1].temp) *
			     (table[i - 1].ohms - ohms),
			     table[i - 1].ohms - table[i].ohms);

	return 0;
}

static int mt6375_gauge_get_property(struct power_supply *psy,
				     enum power_supply_property psp,
				     union power_supply_propval *val)
{
	struct mt6375_gauge *gauge = power_supply_get_drvdata(psy);
	int ret, uv, ua, uah;
	u32 car;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		return mt6375_gauge_status(gauge, &val->intval);
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = iio_read_channel_processed_scale(gauge->vbat, &uv, 1000);
		if (ret < 0)
			return ret;
		val->intval = uv;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		scoped_guard(mutex, &gauge->lock)
			ret = mt6375_gauge_read(gauge, &ua, NULL);
		if (ret)
			return ret;
		return mt6375_gauge_ocv(gauge, ua, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		scoped_guard(mutex, &gauge->lock)
			ret = mt6375_gauge_read(gauge, &val->intval, NULL);
		return ret;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		scoped_guard(mutex, &gauge->lock)
			ret = mt6375_gauge_read(gauge, NULL, &car);
		if (ret)
			return ret;
		val->intval = clamp_t(s64,
				      mt6375_gauge_car_to_uah(gauge, (s32)car),
				      INT_MIN, INT_MAX);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		return mt6375_gauge_charge_now(gauge, &val->intval);
	case POWER_SUPPLY_PROP_CAPACITY:
		ret = mt6375_gauge_charge_now(gauge, &uah);
		if (ret)
			return ret;
		val->intval = DIV_ROUND_CLOSEST_ULL((u64)uah * 100,
						    gauge->info->charge_full_design_uah);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = gauge->info->charge_full_design_uah;
		return 0;
	case POWER_SUPPLY_PROP_TEMP:
		return mt6375_gauge_read_temp(gauge, &val->intval);
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property mt6375_gauge_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CAPACITY,
	/* Last: only with the thermistor data of the board */
	POWER_SUPPLY_PROP_TEMP,
};

/* Initial reference: capacity from the OCV, charge from the counter */
static int mt6375_gauge_init_capacity(struct mt6375_gauge *gauge)
{
	int ua, ocv, cap, ret;
	u32 car;

	guard(mutex)(&gauge->lock);

	ret = mt6375_gauge_read(gauge, &ua, &car);
	if (ret)
		return ret;

	ret = mt6375_gauge_ocv(gauge, ua, &ocv);
	if (ret)
		return ret;

	cap = power_supply_batinfo_ocv2cap(gauge->info, ocv, 25);
	if (cap < 0)
		return cap;

	/* The capacity of the last boot, unless the battery changed meanwhile */
	if (gauge->soc_cell) {
		size_t len;
		u8 *buf = nvmem_cell_read(gauge->soc_cell, &len);

		if (!IS_ERR(buf)) {
			int stored = len ? buf[0] : 0;

			kfree(buf);
			dev_dbg(gauge->dev, "stored capacity %d%%, OCV estimate %d%%\n",
				stored, cap);
			if (stored > 0 && stored <= 100 &&
			    abs(stored - cap) <= MT6375_STORED_CAP_MAX_DIFF)
				cap = stored;
		}
	}

	gauge->ref_car = car;
	gauge->ref_capacity_uah = div_u64((u64)gauge->info->charge_full_design_uah *
					  cap, 100);
	gauge->saved_capacity = -1;
	mt6375_gauge_save_capacity(gauge, cap);
	dev_dbg(gauge->dev, "initial capacity %d%% (OCV %d uV, I %d uA, gain %u uOhm, shunt %u uOhm, cal %u)\n",
		cap, ocv, ua, gauge->gain_uohm, gauge->shunt_uohm,
		gauge->cal_permille);
	return 0;
}

/*
 * Track the end of charge, keep the stored capacity current and tell user
 * space about changes, even when nobody reads the capacity.
 */
static void mt6375_gauge_update(struct work_struct *work)
{
	struct mt6375_gauge *gauge = container_of(to_delayed_work(work),
						  struct mt6375_gauge, work);
	int full = gauge->info->charge_full_design_uah;
	int uah, cap, status;

	if (!mt6375_gauge_charge_now(gauge, &uah) &&
	    !mt6375_gauge_status(gauge, &status)) {
		cap = DIV_ROUND_CLOSEST_ULL((u64)uah * 100, full);
		if (cap != gauge->last_capacity || status != gauge->last_status) {
			gauge->last_capacity = cap;
			gauge->last_status = status;
			power_supply_changed(gauge->psy);
		}
	}

	schedule_delayed_work(&gauge->work, MT6375_UPDATE_PERIOD);
}

/* Report the new charging status soon after the charger input changes */
static void mt6375_gauge_external_power_changed(struct power_supply *psy)
{
	struct mt6375_gauge *gauge = power_supply_get_drvdata(psy);

	mod_delayed_work(system_wq, &gauge->work, MT6375_SUPPLY_SETTLE);
}

static void mt6375_gauge_stop_update(void *data)
{
	struct mt6375_gauge *gauge = data;

	disable_delayed_work_sync(&gauge->work);
}

/* Battery data and initial capacity, before the battery is visible */
static int mt6375_gauge_init(struct power_supply *psy)
{
	struct mt6375_gauge *gauge = power_supply_get_drvdata(psy);
	struct power_supply_battery_info *info = psy->battery_info;
	int ret;

	if (!info)
		return dev_err_probe(gauge->dev, -ENODEV, "No monitored-battery\n");
	if (info->ocv_table_size[0] <= 0 || !info->ocv_table[0])
		return dev_err_probe(gauge->dev, -EINVAL, "Battery has no OCV table\n");
	if (info->charge_full_design_uah <= 0)
		return dev_err_probe(gauge->dev, -EINVAL, "Battery has no design capacity\n");
	gauge->info = info;

	ret = mt6375_gauge_init_capacity(gauge);
	if (ret)
		return dev_err_probe(gauge->dev, ret, "Failed to estimate the capacity\n");

	return 0;
}

static const struct power_supply_desc mt6375_gauge_desc = {
	.name = "mt6375-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = mt6375_gauge_props,
	.num_properties = ARRAY_SIZE(mt6375_gauge_props),
	.get_property = mt6375_gauge_get_property,
	.external_power_changed = mt6375_gauge_external_power_changed,
	.init = mt6375_gauge_init,
};

static int mt6375_gauge_get_thermistor(struct mt6375_gauge *gauge)
{
	const char *table = "mediatek,thermistor-resistance-table";
	struct device *dev = gauge->dev;
	int count, i, ret;

	if (!device_property_present(dev, table))
		return 0;

	count = device_property_count_u32(dev, table);
	if (count < 4 || count % 2)
		return -EINVAL;

	gauge->ntc_points = count / 2;
	gauge->ntc_table = devm_kcalloc(dev, gauge->ntc_points,
					sizeof(*gauge->ntc_table), GFP_KERNEL);
	if (!gauge->ntc_table)
		return -ENOMEM;

	ret = device_property_read_u32_array(dev, table, (u32 *)gauge->ntc_table,
					     count);
	if (ret)
		return ret;

	for (i = 1; i < gauge->ntc_points; i++) {
		if (gauge->ntc_table[i].ohms >= gauge->ntc_table[i - 1].ohms ||
		    gauge->ntc_table[i].temp <= gauge->ntc_table[i - 1].temp)
			return -EINVAL;
	}

	ret = device_property_read_u32(dev, "mediatek,thermistor-pullup-ohms", &gauge->pullup_ohms);
	if (ret || !gauge->pullup_ohms)
		return ret ?: -EINVAL;
	device_property_read_u32(dev, "mediatek,thermistor-parallel-ohms", &gauge->parallel_ohms);
	device_property_read_u32(dev, "mediatek,thermistor-ground-micro-ohms",
				 &gauge->thermistor_ground_uohms);

	gauge->baton = devm_iio_channel_get(dev, "baton");
	if (IS_ERR(gauge->baton))
		return PTR_ERR(gauge->baton);
	gauge->bif_vref = devm_iio_channel_get(dev, "bif-vref");
	return PTR_ERR_OR_ZERO(gauge->bif_vref);
}

static int mt6375_gauge_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct mt6375_gauge *gauge;
	unsigned int sel;
	int ret;

	gauge = devm_kzalloc(dev, sizeof(*gauge), GFP_KERNEL);
	if (!gauge)
		return -ENOMEM;

	gauge->dev = dev;
	gauge->regmap = dev_get_regmap(dev->parent, NULL);
	if (!gauge->regmap)
		return dev_err_probe(dev, -ENODEV, "No parent regmap\n");

	ret = devm_mutex_init(dev, &gauge->lock);
	if (ret)
		return ret;

	gauge->vbat = devm_iio_channel_get(dev, "vbat");
	if (IS_ERR(gauge->vbat))
		return dev_err_probe(dev, PTR_ERR(gauge->vbat),
				     "Failed to get the VBAT ADC channel\n");

	/* The bootloader sets the gain for the board's sense resistor */
	ret = regmap_read(gauge->regmap, MT6375_REG_FGADC_ANA_ELR4, &sel);
	if (ret)
		return ret;
	gauge->gain_uohm = mt6375_fg_gain_uohm[FIELD_GET(MT6375_FG_GAINERR_SEL, sel)];
	/* By default the board's resistor is the one the gain is set for */
	gauge->shunt_uohm = gauge->gain_uohm;
	device_property_read_u32(dev, "shunt-resistor-micro-ohms",
				 &gauge->shunt_uohm);
	if (!gauge->shunt_uohm || gauge->shunt_uohm > MT6375_SHUNT_MAX_UOHM)
		return dev_err_probe(dev, -EINVAL, "Invalid sense resistor\n");

	gauge->cal_permille = 1000;
	device_property_read_u32(dev, "mediatek,current-calibration-permille",
				 &gauge->cal_permille);
	if (gauge->cal_permille < MT6375_CAL_MIN_PERMILLE ||
	    gauge->cal_permille > MT6375_CAL_MAX_PERMILLE)
		return dev_err_probe(dev, -EINVAL, "Invalid calibration\n");

	ret = mt6375_gauge_get_thermistor(gauge);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to configure the battery thermistor\n");

	gauge->soc_cell = devm_nvmem_cell_get(dev, "state-of-charge");
	if (IS_ERR(gauge->soc_cell)) {
		ret = PTR_ERR(gauge->soc_cell);
		/* Optional, and so is NVMEM support */
		if (ret != -ENOENT && ret != -EOPNOTSUPP)
			return dev_err_probe(dev, ret, "Failed to get the capacity storage\n");
		gauge->soc_cell = NULL;
	}

	cfg.drv_data = gauge;
	cfg.fwnode = dev_fwnode(dev);

	gauge->desc = mt6375_gauge_desc;
	/* Temperature is the last property and requires the board's divider data. */
	if (!gauge->ntc_table)
		gauge->desc.num_properties--;

	/* The supply may report changes as soon as it is registered */
	gauge->last_capacity = -1;
	INIT_DELAYED_WORK(&gauge->work, mt6375_gauge_update);

	gauge->psy = devm_power_supply_register(dev, &gauge->desc, &cfg);
	if (IS_ERR(gauge->psy))
		return dev_err_probe(dev, PTR_ERR(gauge->psy),
				     "Failed to register the battery\n");

	/* Stopped before the supply goes away, and kept from being requeued */
	ret = devm_add_action_or_reset(dev, mt6375_gauge_stop_update, gauge);
	if (ret)
		return ret;
	schedule_delayed_work(&gauge->work, MT6375_UPDATE_PERIOD);

	platform_set_drvdata(pdev, gauge);

	return 0;
}

/* Keep the latest capacity for the next boot */
static void mt6375_gauge_shutdown(struct platform_device *pdev)
{
	struct mt6375_gauge *gauge = platform_get_drvdata(pdev);
	int uah;

	if (gauge)
		mt6375_gauge_charge_now(gauge, &uah);
}

static const struct of_device_id mt6375_gauge_of_match[] = {
	{ .compatible = "mediatek,mt6375-gauge" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6375_gauge_of_match);

static struct platform_driver mt6375_gauge_driver = {
	.driver = {
		.name = "mt6375-gauge",
		.of_match_table = mt6375_gauge_of_match,
	},
	.probe = mt6375_gauge_probe,
	.shutdown = mt6375_gauge_shutdown,
};
module_platform_driver(mt6375_gauge_driver);

MODULE_DESCRIPTION("MediaTek MT6375 fuel gauge driver");
MODULE_LICENSE("GPL");
