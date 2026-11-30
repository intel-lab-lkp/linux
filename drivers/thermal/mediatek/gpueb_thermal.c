// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 BayLibre, SAS
 */

#include <linux/auxiliary_bus.h>
#include <linux/err.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/soc/mediatek/mtk-mfg.h>
#include <linux/thermal.h>

static int gpueb_thermal_get_temp(struct thermal_zone_device *tz, int *temp)
{
	/* GPU off: -ENODATA would get the zone disabled by the thermal core */
	if (mtk_mfg_get_temp(thermal_zone_device_priv(tz), temp))
		*temp = THERMAL_TEMP_INVALID;

	return 0;
}

static const struct thermal_zone_device_ops gpueb_thermal_ops = {
	.get_temp = gpueb_thermal_get_temp,
};

static int gpueb_thermal_probe(struct auxiliary_device *adev,
			       const struct auxiliary_device_id *id)
{
	struct thermal_zone_device *tz;

	tz = devm_thermal_of_zone_register(&adev->dev, 0, adev,
					   &gpueb_thermal_ops);

	return PTR_ERR_OR_ZERO(tz);
}

static const struct auxiliary_device_id gpueb_thermal_id_table[] = {
	{ .name = "mtk_mfg_pmdomain.thermal" },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, gpueb_thermal_id_table);

static struct auxiliary_driver gpueb_thermal_driver = {
	.id_table = gpueb_thermal_id_table,
	.probe = gpueb_thermal_probe,
};
module_auxiliary_driver(gpueb_thermal_driver);

MODULE_AUTHOR("Alexandre Mergnat <amergnat@baylibre.com>");
MODULE_DESCRIPTION("MediaTek GPUEB thermal sensor driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("MTK_MFG_PM_DOMAIN");
