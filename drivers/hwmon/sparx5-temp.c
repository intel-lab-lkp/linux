// SPDX-License-Identifier: GPL-2.0-or-later
/* Sparx5 SoC temperature sensor driver
 *
 * Copyright (C) 2020 Lars Povlsen <lars.povlsen@microchip.com>
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/hwmon.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/thermal.h>

#include <dt-bindings/pwm/pwm.h>

#define TEMP_CTRL		0
#define TEMP_CFG		4
#define  TEMP_CFG_CYCLES	GENMASK(24, 15)
#define  TEMP_CFG_ENA		BIT(0)
#define TEMP_STAT		8
#define  TEMP_STAT_VALID	BIT(12)
#define  TEMP_STAT_TEMP		GENMASK(11, 0)

#define FAN_CFG			0
#define  FAN_CFG_DUTY_CYCLE	GENMASK(23, 16)
#define  FAN_CFG_INV_POL	BIT(3)
#define  FAN_CFG_GATE_ENA	BIT(2)
#define  FAN_CFG_STAT_MODE	BIT(0)
#define FAN_PWM_FREQ		4
#define  FAN_PWM_FREQ_CYCLES	GENMASK(27, 16)
#define  FAN_PWM_FREQ_DIV	GENMASK(15, 0)
#define FAN_CNT			8
#define  FAN_CNT_DATA		GENMASK(15, 0)

#define FAN_TACH_INTERVAL_HZ	100000
#define FAN_PWM_FREQ_SCALE	256

struct s5_match_data {
	bool is_fan;
};

struct s5_hwmon {
	void __iomem *base;
	void __iomem *fan;
	struct clk *clk;
	struct device *hwmon_dev;
	unsigned long clk_rate;
	u32 pulses_per_revolution;
	u32 pwm_period;
	bool pwm_inverted;
	u32 *cooling_levels;
	unsigned long cooling_state;
	unsigned long max_cooling_state;
};

static void s5_temp_enable(struct s5_hwmon *hwmon)
{
	u32 val = readl(hwmon->base + TEMP_CFG);
	u32 clk = clk_get_rate(hwmon->clk) / USEC_PER_SEC;

	val &= ~TEMP_CFG_CYCLES;
	val |= FIELD_PREP(TEMP_CFG_CYCLES, clk);
	val |= TEMP_CFG_ENA;

	writel(val, hwmon->base + TEMP_CFG);
}

static void s5_fan_enable(struct s5_hwmon *hwmon)
{
	u32 cycles, val;

	cycles = DIV_ROUND_CLOSEST(hwmon->clk_rate, FAN_TACH_INTERVAL_HZ);
	cycles = clamp_val(cycles, 1, FIELD_MAX(FAN_PWM_FREQ_CYCLES));

	val = readl(hwmon->fan + FAN_PWM_FREQ);
	val &= ~FAN_PWM_FREQ_CYCLES;
	val |= FIELD_PREP(FAN_PWM_FREQ_CYCLES, cycles);
	writel(val, hwmon->fan + FAN_PWM_FREQ);

	/* Count all tachometer pulses over one-second intervals. */
	val = readl(hwmon->fan + FAN_CFG);
	val &= ~(FAN_CFG_STAT_MODE | FAN_CFG_GATE_ENA);
	if (hwmon->pwm_period) {
		val &= ~FAN_CFG_INV_POL;
		if (hwmon->pwm_inverted)
			val |= FAN_CFG_INV_POL;
	}
	writel(val, hwmon->fan + FAN_CFG);
}

static int s5_read_temp(struct s5_hwmon *hwmon, long *temp)
{
	int value;
	u32 stat;

	stat = readl_relaxed(hwmon->base + TEMP_STAT);
	if (!(stat & TEMP_STAT_VALID))
		return -EAGAIN;
	value = stat & TEMP_STAT_TEMP;
	/*
	 * From register documentation:
	 * Temp(C) = TEMP_SENSOR_STAT.TEMP / 4096 * 352.2 - 109.4
	 */
	value = DIV_ROUND_CLOSEST(value * 3522, 4096) - 1094;
	/*
	 * Scale down by 10 from above and multiply by 1000 to
	 * have millidegrees as specified by the hwmon sysfs
	 * interface.
	 */
	value *= 100;
	*temp = value;

	return 0;
}

static int s5_read_fan(struct s5_hwmon *hwmon, long *val)
{
	u32 count;

	count = readl_relaxed(hwmon->fan + FAN_CNT);
	count = FIELD_GET(FAN_CNT_DATA, count);
	*val = count * 60 / hwmon->pulses_per_revolution;

	return 0;
}

static void s5_update_cooling_state(struct s5_hwmon *hwmon, u32 pwm)
{
	unsigned long state;

	if (!hwmon->cooling_levels)
		return;

	for (state = 0; state < hwmon->max_cooling_state; state++)
		if (pwm < hwmon->cooling_levels[state + 1])
			break;

	hwmon->cooling_state = state;
}

static int s5_read_pwm(struct s5_hwmon *hwmon, long *val)
{
	u32 data;

	data = readl_relaxed(hwmon->fan + FAN_CFG);
	*val = FIELD_GET(FAN_CFG_DUTY_CYCLE, data);

	return 0;
}

static int s5_read_pwm_freq(struct s5_hwmon *hwmon, long *val)
{
	unsigned long rate;
	u32 divider;

	divider = readl_relaxed(hwmon->fan + FAN_PWM_FREQ);
	divider = FIELD_GET(FAN_PWM_FREQ_DIV, divider);
	if (!divider)
		return -ENODATA;

	rate = DIV_ROUND_CLOSEST(hwmon->clk_rate, FAN_PWM_FREQ_SCALE);
	*val = DIV_ROUND_CLOSEST(rate, divider);

	return 0;
}

static int s5_read(struct device *dev, enum hwmon_sensor_types type,
		   u32 attr, int channel, long *val)
{
	struct s5_hwmon *hwmon = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_temp:
		if (attr == hwmon_temp_input)
			return s5_read_temp(hwmon, val);
		break;
	case hwmon_fan:
		if (attr == hwmon_fan_input && hwmon->fan)
			return s5_read_fan(hwmon, val);
		break;
	case hwmon_pwm:
		if (!hwmon->fan)
			break;
		switch (attr) {
		case hwmon_pwm_input:
			return s5_read_pwm(hwmon, val);
		case hwmon_pwm_freq:
			return s5_read_pwm_freq(hwmon, val);
		default:
			break;
		}
		break;
	default:
		break;
	}

	return -EOPNOTSUPP;
}

static void s5_set_pwm(struct s5_hwmon *hwmon, u32 pwm)
{
	u32 data;

	data = readl_relaxed(hwmon->fan + FAN_CFG);
	data &= ~FAN_CFG_DUTY_CYCLE;
	data |= FIELD_PREP(FAN_CFG_DUTY_CYCLE, pwm);
	writel_relaxed(data, hwmon->fan + FAN_CFG);
}

static int s5_write_pwm(struct s5_hwmon *hwmon, long val)
{
	if (val < 0 || val > 255)
		return -EINVAL;

	s5_set_pwm(hwmon, val);
	s5_update_cooling_state(hwmon, val);

	return 0;
}

static void s5_write_pwm_divider(struct s5_hwmon *hwmon, u32 divider)
{
	u32 data;

	data = readl_relaxed(hwmon->fan + FAN_PWM_FREQ);
	data &= ~FAN_PWM_FREQ_DIV;
	data |= FIELD_PREP(FAN_PWM_FREQ_DIV, divider);
	writel_relaxed(data, hwmon->fan + FAN_PWM_FREQ);
}

static int s5_write_pwm_period(struct s5_hwmon *hwmon)
{
	unsigned long rate;
	u64 divider;

	rate = DIV_ROUND_CLOSEST(hwmon->clk_rate, FAN_PWM_FREQ_SCALE);
	divider = DIV_ROUND_CLOSEST_ULL((u64)rate * hwmon->pwm_period,
					NSEC_PER_SEC);
	if (!divider || divider > FIELD_MAX(FAN_PWM_FREQ_DIV))
		return -ERANGE;

	s5_write_pwm_divider(hwmon, divider);

	return 0;
}

static int s5_write_pwm_freq(struct s5_hwmon *hwmon, long val)
{
	unsigned long rate, divider;

	if (val <= 0)
		return -EINVAL;

	rate = DIV_ROUND_CLOSEST(hwmon->clk_rate, FAN_PWM_FREQ_SCALE);
	if (val < DIV_ROUND_CLOSEST(rate, FIELD_MAX(FAN_PWM_FREQ_DIV)) ||
	    val > rate)
		return -ERANGE;

	divider = DIV_ROUND_CLOSEST(rate, val);
	divider = min_t(unsigned long, divider, FIELD_MAX(FAN_PWM_FREQ_DIV));

	s5_write_pwm_divider(hwmon, divider);

	return 0;
}

static int s5_write(struct device *dev, enum hwmon_sensor_types type,
		    u32 attr, int channel, long val)
{
	struct s5_hwmon *hwmon = dev_get_drvdata(dev);

	if (type != hwmon_pwm || !hwmon->fan)
		return -EOPNOTSUPP;

	switch (attr) {
	case hwmon_pwm_input:
		return s5_write_pwm(hwmon, val);
	case hwmon_pwm_freq:
		return s5_write_pwm_freq(hwmon, val);
	default:
		return -EOPNOTSUPP;
	}
}

static umode_t s5_is_visible(const void *_data, enum hwmon_sensor_types type,
			     u32 attr, int channel)
{
	const struct s5_hwmon *hwmon = _data;

	switch (type) {
	case hwmon_temp:
		return attr == hwmon_temp_input ? 0444 : 0;
	case hwmon_fan:
		if (hwmon->fan && attr == hwmon_fan_input)
			return 0444;
		return 0;
	case hwmon_pwm:
		if (!hwmon->fan)
			return 0;
		if (attr == hwmon_pwm_input || attr == hwmon_pwm_freq)
			return 0644;
		return 0;
	default:
		return 0;
	}
}

static const struct hwmon_channel_info * const s5_temp_info[] = {
	HWMON_CHANNEL_INFO(chip, HWMON_C_REGISTER_TZ),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	NULL
};

static const struct hwmon_channel_info * const s5_fan_info[] = {
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_FREQ),
	NULL
};

static const struct hwmon_ops s5_hwmon_ops = {
	.is_visible = s5_is_visible,
	.read = s5_read,
	.write = s5_write,
};

static const struct hwmon_chip_info s5_temp_chip_info = {
	.ops = &s5_hwmon_ops,
	.info = s5_temp_info,
};

static const struct hwmon_chip_info s5_fan_chip_info = {
	.ops = &s5_hwmon_ops,
	.info = s5_fan_info,
};

static int s5_cooling_get_max_state(struct thermal_cooling_device *cdev,
				    unsigned long *state)
{
	struct s5_hwmon *hwmon = cdev->devdata;

	*state = hwmon->max_cooling_state;

	return 0;
}

static int s5_cooling_get_cur_state(struct thermal_cooling_device *cdev,
				    unsigned long *state)
{
	struct s5_hwmon *hwmon = cdev->devdata;

	hwmon_lock(hwmon->hwmon_dev);
	*state = hwmon->cooling_state;
	hwmon_unlock(hwmon->hwmon_dev);

	return 0;
}

static int s5_cooling_set_cur_state(struct thermal_cooling_device *cdev,
				    unsigned long state)
{
	struct s5_hwmon *hwmon = cdev->devdata;

	if (state > hwmon->max_cooling_state)
		return -EINVAL;

	hwmon_lock(hwmon->hwmon_dev);
	s5_set_pwm(hwmon, hwmon->cooling_levels[state]);
	hwmon->cooling_state = state;
	hwmon_unlock(hwmon->hwmon_dev);

	return 0;
}

static const struct thermal_cooling_device_ops s5_cooling_ops = {
	.get_max_state = s5_cooling_get_max_state,
	.get_cur_state = s5_cooling_get_cur_state,
	.set_cur_state = s5_cooling_set_cur_state,
};

static int s5_get_cooling_data(struct device *dev, struct device_node *fan_np,
			       struct s5_hwmon *hwmon)
{
	u32 *levels;
	int count, i, ret;

	if (!of_property_present(fan_np, "cooling-levels"))
		return 0;

	count = of_property_count_u32_elems(fan_np, "cooling-levels");
	if (count <= 0)
		return dev_err_probe(dev, count ? : -EINVAL,
				     "invalid cooling-levels property\n");

	levels = devm_kcalloc(dev, count, sizeof(*levels), GFP_KERNEL);
	if (!levels)
		return -ENOMEM;
	hwmon->cooling_levels = levels;

	ret = of_property_read_u32_array(fan_np, "cooling-levels",
					 hwmon->cooling_levels, count);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to read cooling-levels\n");

	for (i = 0; i < count; i++) {
		if (hwmon->cooling_levels[i] > 255)
			return dev_err_probe(dev, -EINVAL,
					     "cooling level %d exceeds 255\n", i);
		if (i && hwmon->cooling_levels[i] < hwmon->cooling_levels[i - 1])
			return dev_err_probe(dev, -EINVAL,
					     "cooling levels must be ascending\n");
	}

	hwmon->max_cooling_state = count - 1;

	return 0;
}

static int s5_get_fan_data(struct device *dev, struct device_node *fan_np,
			   struct s5_hwmon *hwmon)
{
	struct of_phandle_args args;
	int ret;

	ret = of_parse_phandle_with_args(fan_np, "pwms", "#pwm-cells", 0,
					 &args);
	if (ret)
		return dev_err_probe(dev, ret, "failed to parse fan PWM\n");

	if (args.np != dev->of_node || args.args_count != 2 || !args.args[0] ||
	    args.args[1] & ~PWM_POLARITY_INVERTED) {
		of_node_put(args.np);
		return dev_err_probe(dev, -EINVAL, "invalid fan PWM specifier\n");
	}

	hwmon->pwm_period = args.args[0];
	hwmon->pwm_inverted = args.args[1] & PWM_POLARITY_INVERTED;
	of_node_put(args.np);

	if (of_property_present(fan_np, "pulses-per-revolution")) {
		ret = of_property_read_u32(fan_np, "pulses-per-revolution",
					   &hwmon->pulses_per_revolution);
		if (ret)
			return dev_err_probe(dev, ret,
					     "invalid pulses-per-revolution\n");
	}
	if (!hwmon->pulses_per_revolution ||
	    hwmon->pulses_per_revolution > 4)
		return dev_err_probe(dev, -EINVAL,
				     "invalid pulses-per-revolution\n");

	return s5_get_cooling_data(dev, fan_np, hwmon);
}

static int s5_temp_probe(struct platform_device *pdev)
{
	const struct s5_match_data *match_data;
	struct thermal_cooling_device *cdev;
	struct device *dev = &pdev->dev;
	struct s5_hwmon *hwmon;
	struct device_node *fan_np __free(device_node) = NULL;
	void __iomem *base;
	bool is_fan;
	u32 initial_pwm;
	int ret;

	match_data = device_get_match_data(dev);
	is_fan = match_data && match_data->is_fan;

	hwmon = devm_kzalloc(dev, sizeof(*hwmon), GFP_KERNEL);
	if (!hwmon)
		return -ENOMEM;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	if (is_fan) {
		hwmon->fan = base;
		hwmon->pulses_per_revolution = 2;
		fan_np = of_get_available_child_by_name(dev->of_node, "fan");
		if (fan_np) {
			ret = s5_get_fan_data(dev, fan_np, hwmon);
			if (ret)
				return ret;
		}
	} else {
		hwmon->base = base;
	}

	hwmon->clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(hwmon->clk))
		return PTR_ERR(hwmon->clk);
	hwmon->clk_rate = clk_get_rate(hwmon->clk);

	if (is_fan) {
		if (hwmon->pwm_period) {
			ret = s5_write_pwm_period(hwmon);
			if (ret)
				return dev_err_probe(dev, ret,
						     "invalid fan PWM period\n");
		}
		s5_fan_enable(hwmon);

		if (hwmon->cooling_levels) {
			initial_pwm = hwmon->cooling_levels[hwmon->max_cooling_state];
			ret = s5_write_pwm(hwmon, initial_pwm);
			if (ret)
				return ret;
		}
	} else {
		s5_temp_enable(hwmon);
	}

	hwmon->hwmon_dev = devm_hwmon_device_register_with_info(dev,
					is_fan ? "lan969x_fan" : "s5_temp", hwmon,
					is_fan ? &s5_fan_chip_info :
						 &s5_temp_chip_info, NULL);
	if (IS_ERR(hwmon->hwmon_dev))
		return PTR_ERR(hwmon->hwmon_dev);

	if (IS_ENABLED(CONFIG_THERMAL_OF) && hwmon->cooling_levels) {
		cdev = devm_thermal_of_child_cooling_device_register(dev, fan_np,
								     "lan969x-fan", hwmon,
								     &s5_cooling_ops);
		if (IS_ERR(cdev))
			return dev_err_probe(dev, PTR_ERR(cdev),
					     "failed to register cooling device\n");
	}

	return 0;
}

static const struct s5_match_data lan969x_fan_match_data = {
	.is_fan = true,
};

static const struct of_device_id s5_temp_match[] = {
	{
		.compatible = "microchip,lan9691-fan",
		.data = &lan969x_fan_match_data,
	},
	{ .compatible = "microchip,sparx5-temp" },
	{},
};
MODULE_DEVICE_TABLE(of, s5_temp_match);

static struct platform_driver s5_temp_driver = {
	.probe = s5_temp_probe,
	.driver = {
		.name = "sparx5-temp",
		.of_match_table = s5_temp_match,
	},
};

module_platform_driver(s5_temp_driver);

MODULE_AUTHOR("Lars Povlsen <lars.povlsen@microchip.com>");
MODULE_DESCRIPTION("Sparx5 SoC hardware monitoring driver");
MODULE_LICENSE("GPL");
