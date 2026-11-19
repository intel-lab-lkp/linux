// SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause)
/*
 * Wave6 series multi-standard codec IP - wave6 thermal cooling interface
 *
 * Copyright (C) 2026 CHIPS&MEDIA INC
 *
 */

#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/units.h>

#include "wave6-vpu-thermal.h"

static int wave6_vpu_thermal_cooling_update(struct vpu_thermal_cooling *thermal,
					    int state)
{
	unsigned int level;
	int ret;

	level = thermal->level_table[state];
	dev_dbg(thermal->dev, "receive cooling state: %d, new perf level %u\n",
		state, level);

	ret = dev_pm_genpd_set_performance_state(thermal->dev, level);
	if (ret) {
		dev_err(thermal->dev, "failed to set perf to %u, ret = %d\n",
			level, ret);
		return ret;
	}

	return 0;
}

static int wave6_vpu_cooling_get_max_state(struct thermal_cooling_device *cdev,
					   unsigned long *state)
{
	struct vpu_thermal_cooling *thermal = cdev->devdata;

	*state = thermal->thermal_max;

	return 0;
}

static int wave6_vpu_cooling_get_cur_state(struct thermal_cooling_device *cdev,
					   unsigned long *state)
{
	struct vpu_thermal_cooling *thermal = cdev->devdata;

	*state = thermal->thermal_event;

	return 0;
}

static int wave6_vpu_cooling_set_cur_state(struct thermal_cooling_device *cdev,
					   unsigned long state)
{
	struct vpu_thermal_cooling *thermal = cdev->devdata;
	int ret;

	ret = wave6_vpu_thermal_cooling_update(thermal, state);
	if (ret)
		return ret;

	thermal->thermal_event = state;

	return 0;
}

static const struct thermal_cooling_device_ops wave6_cooling_ops = {
	.get_max_state = wave6_vpu_cooling_get_max_state,
	.get_cur_state = wave6_vpu_cooling_get_cur_state,
	.set_cur_state = wave6_vpu_cooling_set_cur_state,
};

int wave6_vpu_cooling_init(struct device *dev, struct vpu_thermal_cooling *thermal)
{
	int num_opps;
	unsigned long freq = ULONG_MAX;
	int ret = -EINVAL;

	if (WARN_ON(!thermal || !thermal->dev))
		return -EINVAL;

	num_opps = dev_pm_opp_get_opp_count(thermal->dev);
	if (num_opps < 0) {
		dev_err(thermal->dev, "fail to get pm opp count, ret = %d\n", num_opps);
		return num_opps;
	}
	if (num_opps == 0) {
		dev_err(thermal->dev, "no OPP entries found\n");
		return -ENODEV;
	}

	thermal->level_table = devm_kcalloc(dev, num_opps,
					    sizeof(*thermal->level_table),
					    GFP_KERNEL);
	if (!thermal->level_table) {
		ret = -ENOMEM;
		goto error;
	}

	for (int i = 0; i < num_opps; i++, freq--) {
		struct dev_pm_opp *opp;
		unsigned int level;

		opp = dev_pm_opp_find_freq_floor(thermal->dev, &freq);
		if (IS_ERR(opp))
			break;

		level = dev_pm_opp_get_level(opp);
		dev_pm_opp_put(opp);

		dev_dbg(thermal->dev, "[%d] = %lu, level %u\n", i, freq, level);
		if (freq < 100 * HZ_PER_MHZ)
			break;

		thermal->level_table[i] = level;
		thermal->thermal_max = i;
	}

	if (!thermal->thermal_max)
		goto error;

	thermal->thermal_event = 0;
	thermal->cooling = devm_thermal_of_child_cooling_device_register(dev,
									 dev->of_node,
									 dev_name(thermal->dev),
									 thermal,
									 &wave6_cooling_ops);
	if (IS_ERR(thermal->cooling)) {
		dev_err(thermal->dev, "register cooling device failed\n");
		ret = PTR_ERR(thermal->cooling);
		goto error;
	}

	return 0;

error:
	return ret;
}
