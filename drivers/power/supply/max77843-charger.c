// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Battery charger driver for the Maxim MAX77843 companion PMIC
 *
 * Copyright (C) 2026 Jiang Tianyou <jiangtianyou189@gmail.com>
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/container_of.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/devm-helpers.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/mfd/max77693-common.h>
#include <linux/mfd/max77843-private.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define MAX77843_CHARGER_NAME			"max77843-charger"

/* CHG_DTLS_00 (0xB3) */
#define MAX77843_CHG_CHGIN_DTLS_MASK		GENMASK(6, 5)
#define MAX77843_CHG_CHGIN_DTLS_UVLO		0x00
#define MAX77843_CHG_CHGIN_DTLS_WEAK		0x01
#define MAX77843_CHG_CHGIN_DTLS_OVP		0x02
#define MAX77843_CHG_CHGIN_DTLS_VALID		0x03

/* CHG_DTLS_01 (0xB4) */
#define MAX77843_CHG_OVER_TEMP_MODE		0x0a
#define MAX77843_CHG_WDT_EXPIRED_MODE		0x0b
#define MAX77843_CHG_BAT_STATE_MASK		GENMASK(6, 4)

/* CHG_CNFG_09 (0xC0) */
#define MAX77843_CHG_CHGIN_ILIM_MASK		GENMASK(6, 0)
#define MAX77843_CHG_CHGIN_ILIM_MAX_CODE	0x78

static const char max77843_charger_model[] = "MAX77843";
static const char max77843_charger_manufacturer[] = "Maxim Integrated";

struct max77843_chg_state {
	u8 status[3];
	u8 otg;
	u8 fast_current;
	u8 input_limit;
};

struct max77843_charger {
	struct delayed_work poll;
	struct max77843_chg_state state;
	struct regmap *regmap;
	struct power_supply *psy;
};

static int max77843_chg_get_otg(struct max77843_charger *chg, u8 *otg)
{
	unsigned int mode;
	unsigned int mask = MAX77843_CHG_OTG_MASK | MAX77843_CHG_BOOST_MASK;
	int ret;

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_CNFG_00, &mode);
	if (ret)
		return ret;

	*otg = (mode & mask) == mask;
	return 0;
}

static int max77843_chg_get_online(struct max77843_charger *chg, int *val)
{
	unsigned int reg;
	u8 otg;
	int ret;

	/* In host mode the PMIC itself supplies VBUS. */
	ret = max77843_chg_get_otg(chg, &otg);
	if (ret)
		return ret;
	if (otg) {
		*val = 0;
		return 0;
	}

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_DTLS_00, &reg);
	if (ret)
		return ret;

	*val = FIELD_GET(MAX77843_CHG_CHGIN_DTLS_MASK, reg) ==
	       MAX77843_CHG_CHGIN_DTLS_VALID;

	return 0;
}

static int max77843_chg_get_present(struct max77843_charger *chg, int *val)
{
	unsigned int int_ok, dtls;
	int ret;

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_INT_OK, &int_ok);
	if (ret)
		return ret;

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_DTLS_00, &dtls);
	if (ret)
		return ret;

	*val = (int_ok & MAX77843_CHG_BATP_OK) ||
	       !(dtls & MAX77843_CHG_BAT_DTLS);

	return 0;
}

static int max77843_chg_get_status(struct max77843_charger *chg, int *val)
{
	unsigned int reg;
	int ret, online;

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_DTLS_01, &reg);
	if (ret)
		return ret;

	switch (reg & MAX77843_CHG_DTLS_MASK) {
	case MAX77843_CHG_PQ_MODE:
	case MAX77843_CHG_CC_MODE:
	case MAX77843_CHG_CV_MODE:
	case MAX77843_CHG_TO_MODE:
	/* Top-off and high-temperature foldback still charge. */
	case MAX77843_CHG_HT_MODE:
		*val = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case MAX77843_CHG_DO_MODE:
		*val = POWER_SUPPLY_STATUS_FULL;
		break;
	case MAX77843_CHG_TF_MODE:
	case MAX77843_CHG_TS_MODE:
		*val = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case MAX77843_CHG_OFF_MODE:
	case MAX77843_CHG_OVER_TEMP_MODE:
	case MAX77843_CHG_WDT_EXPIRED_MODE:
		*val = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	default:
		*val = POWER_SUPPLY_STATUS_UNKNOWN;
		break;
	}

	if (*val == POWER_SUPPLY_STATUS_NOT_CHARGING) {
		ret = max77843_chg_get_online(chg, &online);
		if (ret)
			return ret;
		if (!online)
			*val = POWER_SUPPLY_STATUS_DISCHARGING;
	}

	return 0;
}

static int max77843_chg_get_charge_type(struct max77843_charger *chg, int *val)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_DTLS_01, &reg);
	if (ret)
		return ret;

	switch (reg & MAX77843_CHG_DTLS_MASK) {
	case MAX77843_CHG_PQ_MODE:
	case MAX77843_CHG_TO_MODE:
		*val = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
		break;
	case MAX77843_CHG_CC_MODE:
	case MAX77843_CHG_CV_MODE:
	case MAX77843_CHG_HT_MODE:
		*val = POWER_SUPPLY_CHARGE_TYPE_FAST;
		break;
	case MAX77843_CHG_DO_MODE:
	case MAX77843_CHG_TF_MODE:
	case MAX77843_CHG_TS_MODE:
	case MAX77843_CHG_OFF_MODE:
	case MAX77843_CHG_OVER_TEMP_MODE:
	case MAX77843_CHG_WDT_EXPIRED_MODE:
		*val = POWER_SUPPLY_CHARGE_TYPE_NONE;
		break;
	default:
		*val = POWER_SUPPLY_CHARGE_TYPE_UNKNOWN;
		break;
	}

	return 0;
}

static int max77843_chg_get_health(struct max77843_charger *chg, int *val)
{
	unsigned int dtls00, dtls01;
	int ret;

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_DTLS_00, &dtls00);
	if (ret)
		return ret;

	if (FIELD_GET(MAX77843_CHG_CHGIN_DTLS_MASK, dtls00) ==
	    MAX77843_CHG_CHGIN_DTLS_OVP) {
		*val = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		return 0;
	}

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_DTLS_01, &dtls01);
	if (ret)
		return ret;

	switch (dtls01 & MAX77843_CHG_BAT_STATE_MASK) {
	case MAX77843_CHG_NO_BAT:
		*val = POWER_SUPPLY_HEALTH_NO_BATTERY;
		break;
	case MAX77843_CHG_LOW_VOLT_BAT:
	case MAX77843_CHG_OK_BAT:
	case MAX77843_CHG_OK_LOW_VOLT_BAT:
		*val = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case MAX77843_CHG_LONG_BAT_TIME:
		*val = POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE;
		break;
	case MAX77843_CHG_OVER_VOLT_BAT:
		*val = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		break;
	case MAX77843_CHG_OVER_CURRENT_BAT:
		*val = POWER_SUPPLY_HEALTH_OVERCURRENT;
		break;
	default:
		*val = POWER_SUPPLY_HEALTH_UNKNOWN;
		break;
	}

	return 0;
}

static int max77843_chg_get_fast_chg_current(struct max77843_charger *chg,
					     int *val)
{
	unsigned int reg, code;
	int ret;

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_CNFG_02, &reg);
	if (ret)
		return ret;

	code = reg & MAX77843_CHG_FAST_CHG_CURRENT_MASK;
	if (code <= 2)
		*val = MAX77843_CHG_FAST_CHG_CURRENT_MIN;
	else
		*val = code * MAX77843_CHG_FAST_CHG_CURRENT_STEP;

	return 0;
}

static int max77843_chg_get_input_current_limit(struct max77843_charger *chg,
						int *val)
{
	unsigned int reg, code;
	int ret;

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_CNFG_09, &reg);
	if (ret)
		return ret;

	code = FIELD_GET(MAX77843_CHG_CHGIN_ILIM_MASK, reg);
	if (code <= 3) {
		*val = MAX77843_CHG_INPUT_CURRENT_LIMIT_MIN;
	} else if (code >= MAX77843_CHG_CHGIN_ILIM_MAX_CODE) {
		*val = MAX77843_CHG_INPUT_CURRENT_LIMIT_MAX;
	} else {
		unsigned int quotient = code / 3;
		unsigned int remainder = code % 3;

		*val = quotient * 100000;
		if (remainder == 1)
			*val += 33000;
		else if (remainder == 2)
			*val += 67000;
	}

	return 0;
}

static int max77843_chg_get_property(struct power_supply *psy,
				     enum power_supply_property psp,
				     union power_supply_propval *val)
{
	struct max77843_charger *chg = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		return max77843_chg_get_status(chg, &val->intval);
	case POWER_SUPPLY_PROP_ONLINE:
		return max77843_chg_get_online(chg, &val->intval);
	case POWER_SUPPLY_PROP_PRESENT:
		return max77843_chg_get_present(chg, &val->intval);
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		return max77843_chg_get_charge_type(chg, &val->intval);
	case POWER_SUPPLY_PROP_HEALTH:
		return max77843_chg_get_health(chg, &val->intval);
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		return max77843_chg_get_fast_chg_current(chg, &val->intval);
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		return max77843_chg_get_input_current_limit(chg, &val->intval);
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = max77843_charger_model;
		return 0;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = max77843_charger_manufacturer;
		return 0;
	default:
		return -EINVAL;
	}
}

static enum power_supply_property max77843_chg_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static const struct power_supply_desc max77843_chg_desc = {
	.name = MAX77843_CHARGER_NAME,
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = max77843_chg_props,
	.num_properties = ARRAY_SIZE(max77843_chg_props),
	.get_property = max77843_chg_get_property,
};

static int max77843_chg_read_state(struct max77843_charger *chg,
				   struct max77843_chg_state *state)
{
	unsigned int reg;
	int ret;

	ret = regmap_bulk_read(chg->regmap, MAX77843_CHG_REG_CHG_INT_OK,
			       state->status, sizeof(state->status));
	if (ret)
		return ret;

	/* Keep only fields used by the power supply properties. */
	state->status[0] &= MAX77843_CHG_BATP_OK;
	state->status[1] &= MAX77843_CHG_BAT_DTLS | MAX77843_CHG_CHGIN_DTLS_MASK;
	state->status[2] &= MAX77843_CHG_DTLS_MASK | MAX77843_CHG_BAT_STATE_MASK;

	ret = max77843_chg_get_otg(chg, &state->otg);
	if (ret)
		return ret;

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_CNFG_02, &reg);
	if (ret)
		return ret;
	state->fast_current = max_t(u8, reg & MAX77843_CHG_FAST_CHG_CURRENT_MASK, 2);

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_CNFG_09, &reg);
	if (ret)
		return ret;
	state->input_limit = clamp_t(u8, FIELD_GET(MAX77843_CHG_CHGIN_ILIM_MASK, reg),
				     3, MAX77843_CHG_CHGIN_ILIM_MAX_CODE);

	return 0;
}

static void max77843_chg_poll(struct work_struct *work)
{
	struct max77843_charger *chg = container_of(to_delayed_work(work),
						    struct max77843_charger, poll);
	struct max77843_chg_state state = {};
	int ret;

	ret = max77843_chg_read_state(chg, &state);
	if (!ret && memcmp(&state, &chg->state, sizeof(state))) {
		chg->state = state;
		power_supply_changed(chg->psy);
	}

	queue_delayed_work(system_freezable_wq, &chg->poll, 5 * HZ);
}

static int max77843_chg_probe(struct platform_device *pdev)
{
	struct max77693_dev *max77843 = dev_get_drvdata(pdev->dev.parent);
	struct power_supply_config psy_cfg = {};
	struct device *dev = &pdev->dev;
	struct max77843_charger *chg;
	int ret;

	if (!max77843 || !max77843->regmap_chg)
		return -ENODEV;

	chg = devm_kzalloc_obj(dev, *chg);
	if (!chg)
		return -ENOMEM;

	chg->regmap = max77843->regmap_chg;
	platform_set_drvdata(pdev, chg);

	ret = max77843_chg_read_state(chg, &chg->state);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to read charger status register\n");

	psy_cfg.fwnode = dev_fwnode(dev->parent);
	psy_cfg.drv_data = chg;

	chg->psy = devm_power_supply_register(dev, &max77843_chg_desc,
					      &psy_cfg);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy),
				     "failed to register power supply\n");

	ret = devm_delayed_work_autocancel(dev, &chg->poll, max77843_chg_poll);
	if (ret)
		return ret;

	queue_delayed_work(system_freezable_wq, &chg->poll, 5 * HZ);
	return 0;
}

static int max77843_chg_resume(struct device *dev)
{
	struct max77843_charger *chg = dev_get_drvdata(dev);

	mod_delayed_work(system_freezable_wq, &chg->poll, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(max77843_chg_pm_ops, NULL,
				max77843_chg_resume);

static struct platform_driver max77843_chg_driver = {
	.driver = {
		.name = MAX77843_CHARGER_NAME,
		.pm = pm_sleep_ptr(&max77843_chg_pm_ops),
	},
	.probe = max77843_chg_probe,
};
module_platform_driver(max77843_chg_driver);

MODULE_ALIAS("platform:" MAX77843_CHARGER_NAME);
MODULE_AUTHOR("Jiang Tianyou <jiangtianyou189@gmail.com>");
MODULE_DESCRIPTION("Maxim MAX77843 battery charger driver");
MODULE_LICENSE("GPL");
