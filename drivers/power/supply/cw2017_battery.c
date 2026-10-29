// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only monitoring of an initialized CellWise CW2017 fuel gauge.
 * Register definitions and conversions follow the CW2017-DS V1.1 datasheet
 * and Xiaomi's tiare-o-oss cw2017_fuel_gauge.c driver.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define CW2017_REG_VERSION	0x00
#define CW2017_REG_VCELL		0x02
#define CW2017_REG_SOC		0x04
#define CW2017_REG_TEMP		0x06
#define CW2017_REG_CONFIG		0x08
#define CW2017_REG_SOC_ALERT	0x0b

#define CW2017_VERSION_NOT_READY	0xa0
#define CW2017_CONFIG_NORMAL	0x00
#define CW2017_PROFILE_UPDATED	BIT(7)
#define CW2017_VCELL_MAX		GENMASK(13, 0)
#define CW2017_SOC_MAX		(100 * 256)
#define CW2017_POLL_INTERVAL_MS	30000U
#define CW2017_MAX_POLL_INTERVAL_MS	300000U
#define CW2017_PROBE_ATTEMPTS	3
#define CW2017_PROBE_RETRY_MS	20

struct cw2017_sample {
	int voltage_uv;
	int capacity;
	int temp;
	int error;
};

struct cw2017 {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct power_supply_desc desc;
	struct delayed_work work;
	/* Protects the cached sample shared by polling and property readers. */
	struct mutex lock;
	struct cw2017_sample sample;
	unsigned int poll_interval_ms;
};

/* Require an answer before registering a supply; do not infer battery presence. */
static int cw2017_check_communication(struct cw2017 *cw)
{
	unsigned int version;
	int attempt, ret;

	for (attempt = 0; attempt < CW2017_PROBE_ATTEMPTS; attempt++) {
		ret = regmap_read(cw->regmap, CW2017_REG_VERSION, &version);
		switch (ret) {
		case -EAGAIN:
		case -EIO:
		case -ENXIO:
		case -EREMOTEIO:
		case -ETIMEDOUT:
			break;
		default:
			return ret;
		}

		if (attempt + 1 < CW2017_PROBE_ATTEMPTS)
			msleep(CW2017_PROBE_RETRY_MS);
	}

	return ret;
}

/* Never wake/reset the gauge or change its profile as a side effect of a read. */
static int cw2017_check_ready(struct cw2017 *cw)
{
	unsigned int value;
	int ret;

	ret = regmap_read(cw->regmap, CW2017_REG_CONFIG, &value);
	if (ret)
		return ret;
	if (value != CW2017_CONFIG_NORMAL)
		return -ENODATA;

	ret = regmap_read(cw->regmap, CW2017_REG_VERSION, &value);
	if (ret)
		return ret;
	if (value == CW2017_VERSION_NOT_READY)
		return -ENODATA;

	ret = regmap_read(cw->regmap, CW2017_REG_SOC_ALERT, &value);
	if (ret)
		return ret;

	/* This flag is a host-written marker, not a profile checksum. */
	return value & CW2017_PROFILE_UPDATED ? 0 : -ENODATA;
}

static int cw2017_read_sample(struct cw2017 *cw, struct cw2017_sample *sample)
{
	unsigned int temp;
	u16 voltage, soc;
	u8 raw[2];
	int ret;

	ret = cw2017_check_ready(cw);
	if (ret)
		return ret;

	ret = regmap_bulk_read(cw->regmap, CW2017_REG_VCELL, raw, sizeof(raw));
	if (ret)
		return ret;
	voltage = get_unaligned_be16(raw);

	ret = regmap_bulk_read(cw->regmap, CW2017_REG_SOC, raw, sizeof(raw));
	if (ret)
		return ret;
	soc = get_unaligned_be16(raw);

	ret = regmap_read(cw->regmap, CW2017_REG_TEMP, &temp);
	if (ret)
		return ret;

	if (voltage > CW2017_VCELL_MAX || soc > CW2017_SOC_MAX)
		return -ENODATA;

	/* Reject a sample if a reset became visible during the reads. */
	ret = cw2017_check_ready(cw);
	if (ret)
		return ret;

	/* VCELL: 312.5 uV/LSB; SOC: 1/256 percent; TEMP: 0.5 C/LSB - 40 C. */
	sample->voltage_uv = voltage * 625 / 2;
	sample->capacity = soc / 256;
	sample->temp = (int)temp * 5 - 400;

	return 0;
}

static int cw2017_get_property(struct power_supply *psy,
			       enum power_supply_property property,
			       union power_supply_propval *value)
{
	struct cw2017 *cw = power_supply_get_drvdata(psy);
	int ret;

	switch (property) {
	case POWER_SUPPLY_PROP_MODEL_NAME:
		value->strval = "CW2017";
		return 0;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		value->strval = "CellWise";
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		value->intval = POWER_SUPPLY_STATUS_UNKNOWN;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
	case POWER_SUPPLY_PROP_CAPACITY:
	case POWER_SUPPLY_PROP_TEMP:
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&cw->lock);
	/* Omit unavailable measurements from uevents instead of aborting them. */
	ret = cw->sample.error ? -ENODATA : 0;
	if (!ret) {
		switch (property) {
		case POWER_SUPPLY_PROP_VOLTAGE_NOW:
			value->intval = cw->sample.voltage_uv;
			break;
		case POWER_SUPPLY_PROP_CAPACITY:
			value->intval = cw->sample.capacity;
			break;
		case POWER_SUPPLY_PROP_TEMP:
			value->intval = cw->sample.temp;
			break;
		default:
			break;
		}
	}
	mutex_unlock(&cw->lock);

	return ret;
}

static void cw2017_poll(struct work_struct *work)
{
	struct cw2017 *cw = container_of(to_delayed_work(work), struct cw2017, work);
	struct cw2017_sample sample = { };
	bool changed;

	sample.error = cw2017_read_sample(cw, &sample);
	if (sample.error)
		dev_dbg_ratelimited(cw->dev, "Measurements unavailable (%d)\n",
				    sample.error);

	mutex_lock(&cw->lock);
	changed = !cw->sample.error != !sample.error ||
		  (!sample.error &&
		   (cw->sample.capacity != sample.capacity ||
		    cw->sample.voltage_uv != sample.voltage_uv ||
		    cw->sample.temp != sample.temp));
	cw->sample = sample;
	mutex_unlock(&cw->lock);

	if (changed)
		power_supply_changed(cw->psy);

	if (sample.error)
		cw->poll_interval_ms = min(cw->poll_interval_ms * 2,
					   CW2017_MAX_POLL_INTERVAL_MS);
	else
		cw->poll_interval_ms = CW2017_POLL_INTERVAL_MS;

	queue_delayed_work(system_freezable_wq, &cw->work,
			   round_jiffies_relative(msecs_to_jiffies(cw->poll_interval_ms)));
}

static bool cw2017_readable_reg(struct device *dev, unsigned int reg)
{
	return reg == CW2017_REG_VERSION ||
	       (reg >= CW2017_REG_VCELL && reg <= CW2017_REG_TEMP) ||
	       reg == CW2017_REG_CONFIG || reg == CW2017_REG_SOC_ALERT;
}

static bool cw2017_writeable_reg(struct device *dev, unsigned int reg)
{
	return false;
}

static const struct regmap_config cw2017_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = CW2017_REG_SOC_ALERT,
	.readable_reg = cw2017_readable_reg,
	.writeable_reg = cw2017_writeable_reg,
	.cache_type = REGCACHE_NONE,
};

static const enum power_supply_property cw2017_properties[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static int cw2017_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config config = { };
	struct cw2017 *cw;
	int ret;

	cw = devm_kzalloc(dev, sizeof(*cw), GFP_KERNEL);
	if (!cw)
		return -ENOMEM;

	mutex_init(&cw->lock);
	cw->dev = dev;
	cw->poll_interval_ms = CW2017_POLL_INTERVAL_MS;
	i2c_set_clientdata(client, cw);

	cw->regmap = devm_regmap_init_i2c(client, &cw2017_regmap_config);
	if (IS_ERR(cw->regmap))
		return dev_err_probe(dev, PTR_ERR(cw->regmap), "Failed to create regmap\n");

	ret = cw2017_check_communication(cw);
	if (ret)
		return dev_err_probe(dev, ret, "Gauge did not respond\n");

	cw->sample.error = cw2017_read_sample(cw, &cw->sample);
	if (cw->sample.error == -EPROBE_DEFER)
		return dev_err_probe(dev, cw->sample.error, "Failed to read gauge\n");
	if (cw->sample.error)
		dev_warn(dev, "Measurements unavailable (%d); polling will retry\n",
			 cw->sample.error);

	cw->desc.name = devm_kasprintf(dev, GFP_KERNEL, "cw2017-%s", dev_name(dev));
	if (!cw->desc.name)
		return -ENOMEM;
	cw->desc.type = POWER_SUPPLY_TYPE_BATTERY;
	cw->desc.properties = cw2017_properties;
	cw->desc.num_properties = ARRAY_SIZE(cw2017_properties);
	cw->desc.get_property = cw2017_get_property;
	config.drv_data = cw;
	config.fwnode = dev_fwnode(dev);

	cw->psy = devm_power_supply_register(dev, &cw->desc, &config);
	if (IS_ERR(cw->psy))
		return dev_err_probe(dev, PTR_ERR(cw->psy), "Failed to register battery\n");

	/* Cancel polling before devres releases the power supply and regmap. */
	ret = devm_delayed_work_autocancel(dev, &cw->work, cw2017_poll);
	if (ret)
		return ret;

	queue_delayed_work(system_freezable_wq, &cw->work,
			   round_jiffies_relative(msecs_to_jiffies(cw->poll_interval_ms)));

	return 0;
}

static int cw2017_suspend(struct device *dev)
{
	struct cw2017 *cw = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&cw->work);
	mutex_lock(&cw->lock);
	cw->sample.error = -ENODATA;
	mutex_unlock(&cw->lock);

	return 0;
}

static int cw2017_resume(struct device *dev)
{
	struct cw2017 *cw = dev_get_drvdata(dev);

	cw->poll_interval_ms = CW2017_POLL_INTERVAL_MS;
	queue_delayed_work(system_freezable_wq, &cw->work, 0);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(cw2017_pm_ops, cw2017_suspend, cw2017_resume);

static const struct of_device_id cw2017_of_match[] = {
	{ .compatible = "cellwise,cw2017" },
	{ }
};
MODULE_DEVICE_TABLE(of, cw2017_of_match);

static const struct i2c_device_id cw2017_ids[] = {
	{ "cw2017" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, cw2017_ids);

static struct i2c_driver cw2017_driver = {
	.driver = {
		.name = "cw2017-battery",
		.of_match_table = cw2017_of_match,
		.pm = pm_sleep_ptr(&cw2017_pm_ops),
	},
	.probe = cw2017_probe,
	.id_table = cw2017_ids,
};
module_i2c_driver(cw2017_driver);

MODULE_AUTHOR("Kupreenko Danila <Keckerz@yandex.ru>");
MODULE_DESCRIPTION("CellWise CW2017 battery monitor");
MODULE_LICENSE("GPL");
