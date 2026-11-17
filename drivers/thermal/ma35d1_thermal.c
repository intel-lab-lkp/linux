// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Nuvoton Technology Corp.
 *
 * Author: Zi-Yu Chen <zychennvt@gmail.com>
 */

#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/mfd/syscon.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/thermal.h>

#include "thermal_hwmon.h"

#define MA35_SYS_TSENSRFCR		0x104
#define MA35_TSEN_DATA_VALID	BIT(31)
#define MA35_TSEN_POWER_DOWN	BIT(28)
#define MA35_TSEN_DATA			GENMASK(27, 16)

/*
 * Conversion from the 12-bit sensor data to millidegrees Celsius:
 *   temp (mC) = data * MA35_TS_CAL_A / 4096 - MA35_TS_CAL_B
 * A and B come from a linear fit of the S40LLV33_TEMPSENSOR temperature table.
 */
#define MA35_TS_CAL_A			274350
#define MA35_TS_CAL_B			93330

struct ma35d1_thermal {
	struct device *dev;
	struct regmap *regmap;
};

static int ma35d1_thermal_get_temp(struct thermal_zone_device *tzd, int *temp)
{
	struct ma35d1_thermal *sensor = thermal_zone_device_priv(tzd);
	unsigned int reg;
	int data, ret;

	ret = regmap_read(sensor->regmap, MA35_SYS_TSENSRFCR, &reg);
	if (ret)
		return ret;

	if (!(reg & MA35_TSEN_DATA_VALID))
		return -EAGAIN;

	data = FIELD_GET(MA35_TSEN_DATA, reg);
	*temp = data * MA35_TS_CAL_A / 4096 - MA35_TS_CAL_B;

	return 0;
}

static int ma35d1_thermal_power_on(struct ma35d1_thermal *sensor)
{
	return regmap_clear_bits(sensor->regmap, MA35_SYS_TSENSRFCR,
				 MA35_TSEN_POWER_DOWN);
}

static int ma35d1_thermal_power_off(struct ma35d1_thermal *sensor)
{
	return regmap_set_bits(sensor->regmap, MA35_SYS_TSENSRFCR,
			       MA35_TSEN_POWER_DOWN);
}

static int ma35d1_thermal_change_mode(struct thermal_zone_device *tzd,
				      enum thermal_device_mode mode)
{
	struct ma35d1_thermal *sensor = thermal_zone_device_priv(tzd);

	if (mode == THERMAL_DEVICE_ENABLED)
		return ma35d1_thermal_power_on(sensor);

	return ma35d1_thermal_power_off(sensor);
}

static void ma35d1_thermal_power_off_action(void *data)
{
	struct ma35d1_thermal *sensor = data;

	if (ma35d1_thermal_power_off(sensor))
		dev_warn(sensor->dev, "failed to power off sensor\n");
}

static const struct thermal_zone_device_ops ma35d1_tz_ops = {
	.get_temp = ma35d1_thermal_get_temp,
	.change_mode = ma35d1_thermal_change_mode,
};

static int ma35d1_thermal_probe(struct auxiliary_device *adev,
				const struct auxiliary_device_id *id)
{
	struct device *dev = &adev->dev;
	struct thermal_zone_device *tzd;
	struct ma35d1_thermal *sensor;
	int ret;

	sensor = devm_kzalloc_obj(dev, *sensor);
	if (!sensor)
		return -ENOMEM;

	sensor->dev = dev;

	sensor->regmap = syscon_node_to_regmap(dev->parent->of_node);
	if (IS_ERR(sensor->regmap))
		return dev_err_probe(dev, PTR_ERR(sensor->regmap),
				     "failed to get SYS regmap\n");

	/*
	 * Registered before the thermal zone so that the sensor is powered
	 * off only after the zone has been unregistered.
	 */
	ret = devm_add_action_or_reset(dev, ma35d1_thermal_power_off_action,
				       sensor);
	if (ret)
		return ret;

	tzd = devm_thermal_of_zone_register(dev, 0, sensor, &ma35d1_tz_ops);
	if (IS_ERR(tzd))
		return dev_err_probe(dev, PTR_ERR(tzd),
				     "failed to register thermal zone\n");

	/* thermal_of disables hwmon by default */
	ret = devm_thermal_add_hwmon_sysfs(dev, tzd);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add hwmon sysfs\n");

	return 0;
}

static const struct auxiliary_device_id ma35d1_thermal_id_table[] = {
	{ .name = "reset_ma35d1.thermal" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(auxiliary, ma35d1_thermal_id_table);

static struct auxiliary_driver ma35d1_thermal_driver = {
	.probe		= ma35d1_thermal_probe,
	.id_table	= ma35d1_thermal_id_table,
};
module_auxiliary_driver(ma35d1_thermal_driver);

MODULE_AUTHOR("Zi-Yu Chen <zychennvt@gmail.com>");
MODULE_DESCRIPTION("Nuvoton MA35D1 Temperature Sensor Driver");
MODULE_LICENSE("GPL");
