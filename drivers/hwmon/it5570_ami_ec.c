// SPDX-License-Identifier: GPL-2.0
/*
 * IT5570 AMI EC hwmon driver
 *
 * Supports fan control and temperature sensors.
 *
 * Supported boards:
 * - Bosgame BeyondMax Series
 * - CORSAIR AI WORKSTATION 300
 * - FEVM FAEX9
 * - GMKTec EVO-X2S
 * - GMKTec M6 Ultra
 * - GMKTec NucBox EVO-T1
 * - GMKTec NucBox EVO-X2
 * - GMKTec NucBox K12
 * - GMKTec NucBox K15
 * - GMKTec NucBox K4
 * - GMKTec NucBox K5
 * - GMKTec NucBox K6
 * - GMKTec NucBox K8
 * - GMKTec NucBox K9
 * - GMKTec NucBox M6
 * - Six United AXB35-02
 *
 * Copyright (C) 2026 Stefan Kerkmann <s.kerkmann@pengutronix.de>.
 */

#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/kernel.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/units.h>

#define DRV_NAME "it5570_ami_ec"

#define IT5570_AMI_FAN_DUTY_MAX 100
#define IT5570_AMI_PWM_MAX 255
/* Setting bit 7 selects manual duty, 0 hands control back to the EC */
#define IT5570_AMI_DUTY_MANUAL_MODE BIT(7)

/**
 * struct it5570_ami_temp_regs - Temperature input channel
 * @label: hwmon label string
 * @reg: EC register holding the temperature in degrees Celsius
 */
struct it5570_ami_temp_regs {
	const char *label;
	u8 reg;
};

enum it5570_ami_curve_field_id {
	IT5570_AMI_CURVE_ENABLE,
	IT5570_AMI_CURVE_OFF_TEMP,
	IT5570_AMI_CURVE_START_TEMP,
	IT5570_AMI_CURVE_FULL_TEMP,
	IT5570_AMI_CURVE_START_DUTY,
	IT5570_AMI_CURVE_SLOPE,
	IT5570_AMI_CURVE_NUM_FIELDS,
};

/**
 * struct it5570_ami_fan_curve_regs - Manual fan curve registers
 * @reg: EC register offsets, indexed by enum it5570_ami_curve_field_id
 *
 * These registers are not described in the ACPI tables; the offsets were
 * determined by inspecting the EC memory and are board specific.
 */
struct it5570_ami_fan_curve_regs {
	u8 reg[IT5570_AMI_CURVE_NUM_FIELDS];
};

/**
 * struct it5570_ami_pwm_regs - PWM output channel
 * @duty_ctrl: EC duty control register
 * @curve: optional fan curve, NULL if the channel has none
 */
struct it5570_ami_pwm_regs {
	u8 duty_ctrl;
	const struct it5570_ami_fan_curve_regs *curve;
};

/**
 * struct it5570_ami_tachometer_regs - Tachometer input channel
 * @label: hwmon label string
 * @rpm_high: EC register holding the high byte of the RPM
 * @rpm_low: EC register holding the low byte of the RPM
 */
struct it5570_ami_tachometer_regs {
	const char *label;
	u8 rpm_high;
	u8 rpm_low;
};

/**
 * struct it5570_ami_board_data - Board register maps
 * @pwm: PWM channel registers, indexed by hwmon channel
 * @num_pwm: number of entries in @pwm
 * @tach: tachometer channel registers, indexed by hwmon channel
 * @num_tach: number of entries in @tach
 * @temp: temperature channel registers, indexed by hwmon channel
 * @num_temp: number of entries in @temp
 *
 * The chip provides at most 8 PWM channels, 3 tachometers and 8 ADC inputs.
 */
struct it5570_ami_board_data {
	const struct it5570_ami_pwm_regs *pwm;
	size_t num_pwm;
	const struct it5570_ami_tachometer_regs *tach;
	size_t num_tach;
	const struct it5570_ami_temp_regs *temp;
	size_t num_temp;
};

/* Board-specific register maps */

static const struct it5570_ami_fan_curve_regs pwm_fan_curves[] = {
	{
		.reg = {
			[IT5570_AMI_CURVE_ENABLE] = 0xa0,
			[IT5570_AMI_CURVE_OFF_TEMP] = 0xa1,
			[IT5570_AMI_CURVE_START_TEMP] = 0xa2,
			[IT5570_AMI_CURVE_FULL_TEMP] = 0xa3,
			[IT5570_AMI_CURVE_START_DUTY] = 0xa4,
			[IT5570_AMI_CURVE_SLOPE] = 0xa5,
		},
	},
	{
		.reg = {
			[IT5570_AMI_CURVE_ENABLE] = 0xa6,
			[IT5570_AMI_CURVE_OFF_TEMP] = 0xa7,
			[IT5570_AMI_CURVE_START_TEMP] = 0xa8,
			[IT5570_AMI_CURVE_FULL_TEMP] = 0xa9,
			[IT5570_AMI_CURVE_START_DUTY] = 0xaa,
			[IT5570_AMI_CURVE_SLOPE] = 0xab,
		},
	},
};

/*
 * IT5570 register layout used by the AMI BIOS implementation. All supported
 * boards declare the same EC field offsets.
 */
static const struct it5570_ami_pwm_regs pwm_default[] = {
	{ .duty_ctrl = 0x33 },
	{ .duty_ctrl = 0x34 },
};

/* PWM channels with a fan curve, for boards with a verified curve map. */
static const struct it5570_ami_pwm_regs pwm_with_curve[] = {
	{ .duty_ctrl = 0x33, .curve = &pwm_fan_curves[0] },
	{ .duty_ctrl = 0x34, .curve = &pwm_fan_curves[1] },
};

static const struct it5570_ami_tachometer_regs tach_default[] = {
	{ .label = "CPU", .rpm_high = 0x35, .rpm_low = 0x36 },
	{ .label = "SYS", .rpm_high = 0x37, .rpm_low = 0x38 },
};

static const struct it5570_ami_temp_regs temp_default[] = {
	{ .label = "CPU", .reg = 0x70 },
	{ .label = "GPU", .reg = 0x71 },
	{ .label = "CPAD", .reg = 0x72 },
	{ .label = "GPAD", .reg = 0x73 },
};

static const struct it5570_ami_board_data it5570_default = {
	.pwm = pwm_default,
	.num_pwm = ARRAY_SIZE(pwm_default),
	.tach = tach_default,
	.num_tach = ARRAY_SIZE(tach_default),
	.temp = temp_default,
	.num_temp = ARRAY_SIZE(temp_default),
};

static const struct it5570_ami_board_data it5570_with_pwm_curves = {
	.pwm = pwm_with_curve,
	.num_pwm = ARRAY_SIZE(pwm_with_curve),
	.tach = tach_default,
	.num_tach = ARRAY_SIZE(tach_default),
	.temp = temp_default,
	.num_temp = ARRAY_SIZE(temp_default),
};

static const struct dmi_system_id it5570_ami_dmi[] = {
	{
		/* GMKTec NucBox EVO-T1, BIOS 2.04 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_EVO-T1"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "2.04"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* GMKTec NucBox EVO-X2, BIOS 1.04 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_EVO-X2"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "EVO-X2 1.04"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* GMKTec NucBox EVO-X2, BIOS 1.05 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_EVO-X2"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "EVO-X2 1.05"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* GMKTec NucBox EVO-X2, BIOS 1.09 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_EVO-X2"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "EVO-X2 1.09"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* GMKTec NucBox EVO-X2, BIOS 1.12 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_EVO-X2"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "EVO-X2 1.12"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* GMKTec NucBox EVO-X2, BIOS 1.13 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_EVO-X2"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "EVO-X2 1.13"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* GMKTec EVO-X2S, BIOS 1.13 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "EVO-X2"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "EVO-X2S 1.13"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* GMKTec NucBox K4, BIOS 1.10 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox K4"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "110"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* GMKTec NucBox K5, BIOS 1.03 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox K5"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "103"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* GMKTec NucBox K6, BIOS 1.03 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox K6"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "103"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* GMKTec NucBox K8, BIOS 1.07 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox K8"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "NucBox K8 1.07"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* GMKTec NucBox K9, BIOS 1.22 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox K9"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "1.22"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* GMKTec NucBox K12, BIOS 2.07 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "K12"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "K12 2.07"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* GMKTec NucBox K15, BIOS 1.04 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_K15"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "1.04"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* GMKTec NucBox M6, BIOS 1.03 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox M6"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "103"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* GMKTec M6 Ultra, BIOS 1.06 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "M6 Ultra"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "M6 Ultra 1.06"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* Bosgame BeyondMax Series, BIOS 1.07 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "Bosgame"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "BeyondMax Series"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "1.07"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* Bosgame BeyondMax Series, BIOS 1.09 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "BOSGAME LIMITED"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "BeyondMax Series"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "1.09"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* Bosgame BeyondMax Series, BIOS 1.10 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "BOSGAME LIMITED"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "BeyondMax Series"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "1.10"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* Bosgame BeyondMax Series, BIOS 3.12 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "BOSGAME LIMITED"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "BeyondMax Series"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "3.12"),
		},
		.driver_data = (void *)&it5570_with_pwm_curves,
	},
	{
		/* FEVM FAEX9, BIOS 3.03 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "FEVM"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "FAEX9"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "3.03"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* Six United AXB35-02, BIOS 1.06 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "Six United Intelligent Tech. CO.,Ltd."),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "AXB35-02"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "1.06"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* Six United AXB35-02, BIOS 3.04 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "Six United Intelligent Tech. CO.,Ltd."),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "AXB35-02"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "3.04"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{
		/* CORSAIR AI WORKSTATION 300, BIOS 3.06 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "CORSAIR"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "CORSAIR AI WORKSTATION 300"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "AXB35-02 3.06"),
		},
		.driver_data = (void *)&it5570_default,
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, it5570_ami_dmi);

static const struct it5570_ami_board_data *it5570_ami_board(void)
{
	const struct dmi_system_id *dmi = dmi_first_match(it5570_ami_dmi);

	return dmi ? dmi->driver_data : NULL;
}

/* hwmon pwmN_enable values */
enum it5570_ami_pwm_mode {
	PWM_MODE_FULL_SPEED = 0,
	PWM_MODE_MANUAL = 1,
	PWM_MODE_AUTO = 2,
	PWM_MODE_CURVE = 3, /* board fan curve */
};

/**
 * struct it5570_ami_data - Driver private data
 * @board: board register map
 * @chip: hwmon chip info, built at probe time
 * @curve_group: fan curve attribute group, built at probe time
 * @curve_groups: NULL-terminated array of extra hwmon attribute groups
 */
struct it5570_ami_data {
	const struct it5570_ami_board_data *board;
	struct hwmon_chip_info chip;
	struct attribute_group curve_group;
	const struct attribute_group *curve_groups[2];
};

static int it5570_ami_read_rpm(const struct it5570_ami_tachometer_regs *tach,
			       long *rpm)
{
	u8 hi_before, hi_after, lo;
	int attempt;
	int ret;

	for (attempt = 0; attempt < 3; attempt++) {
		ret = ec_read(tach->rpm_high, &hi_before);
		if (ret)
			return ret;
		ret = ec_read(tach->rpm_low, &lo);
		if (ret)
			return ret;
		ret = ec_read(tach->rpm_high, &hi_after);
		if (ret)
			return ret;
		if (hi_before != hi_after)
			continue;

		*rpm = (hi_after << 8) | lo;
		return 0;
	}

	return -EIO;
}

static int it5570_ami_read_temp(const struct it5570_ami_temp_regs *temp,
				long *val)
{
	int ret;
	u8 reg;

	ret = ec_read(temp->reg, &reg);
	if (ret)
		return ret;

	*val = reg * MILLIDEGREE_PER_DEGREE;
	return 0;
}

static int it5570_ami_read_pwm(const struct it5570_ami_pwm_regs *pwm, long *val)
{
	int ret;
	u8 reg;

	ret = ec_read(pwm->duty_ctrl, &reg);
	if (ret)
		return ret;

	reg &= ~IT5570_AMI_DUTY_MANUAL_MODE;
	if (reg > IT5570_AMI_FAN_DUTY_MAX)
		reg = IT5570_AMI_FAN_DUTY_MAX;

	*val = DIV_ROUND_CLOSEST(reg * IT5570_AMI_PWM_MAX,
				 IT5570_AMI_FAN_DUTY_MAX);
	return 0;
}

static int it5570_ami_read_pwm_enable(const struct it5570_ami_pwm_regs *pwm,
				      long *val)
{
	const struct it5570_ami_fan_curve_regs *curve = pwm->curve;
	int ret;
	u8 reg;

	ret = ec_read(pwm->duty_ctrl, &reg);
	if (ret)
		return ret;

	if (reg == (IT5570_AMI_DUTY_MANUAL_MODE | IT5570_AMI_FAN_DUTY_MAX)) {
		*val = PWM_MODE_FULL_SPEED;
		return 0;
	}

	if (reg & IT5570_AMI_DUTY_MANUAL_MODE) {
		*val = PWM_MODE_MANUAL;
		return 0;
	}

	*val = PWM_MODE_AUTO;

	if (curve) {
		ret = ec_read(curve->reg[IT5570_AMI_CURVE_ENABLE], &reg);
		if (ret)
			return ret;

		if (reg) {
			*val = PWM_MODE_CURVE;
			return 0;
		}
	}

	return 0;
}

static int it5570_ami_disable_curve(const struct it5570_ami_pwm_regs *pwm)
{
	const struct it5570_ami_fan_curve_regs *curve = pwm->curve;

	if (!curve)
		return 0;

	return ec_write(curve->reg[IT5570_AMI_CURVE_ENABLE], 0);
}

static int it5570_ami_write_duty(const struct it5570_ami_pwm_regs *pwm, u8 duty)
{
	int ret;

	ret = it5570_ami_disable_curve(pwm);
	if (ret)
		return ret;

	return ec_write(pwm->duty_ctrl, IT5570_AMI_DUTY_MANUAL_MODE | duty);
}

static int it5570_ami_write_pwm(const struct it5570_ami_pwm_regs *pwm, long val)
{
	u8 duty;

	duty = DIV_ROUND_CLOSEST(val * IT5570_AMI_FAN_DUTY_MAX,
				 IT5570_AMI_PWM_MAX);
	return it5570_ami_write_duty(pwm, duty);
}

static int it5570_ami_write_pwm_enable(const struct it5570_ami_pwm_regs *pwm,
				       enum it5570_ami_pwm_mode mode)
{
	const struct it5570_ami_fan_curve_regs *curve = pwm->curve;
	int ret;
	u8 reg;

	if (mode == PWM_MODE_FULL_SPEED)
		return it5570_ami_write_duty(pwm, IT5570_AMI_FAN_DUTY_MAX);

	ret = ec_read(pwm->duty_ctrl, &reg);
	if (ret)
		return ret;

	reg &= ~IT5570_AMI_DUTY_MANUAL_MODE;

	if (mode == PWM_MODE_CURVE) {
		/*
		 * The manual duty bit takes precedence over the fan curve, so
		 * clear it before handing control to the curve.
		 */
		ret = ec_write(pwm->duty_ctrl, reg);
		if (ret)
			return ret;

		return ec_write(curve->reg[IT5570_AMI_CURVE_ENABLE], 1);
	}

	ret = it5570_ami_disable_curve(pwm);
	if (ret)
		return ret;

	if (mode == PWM_MODE_MANUAL)
		reg |= IT5570_AMI_DUTY_MANUAL_MODE;

	return ec_write(pwm->duty_ctrl, reg);
}

static int it5570_ami_hwmon_read(struct device *dev,
				 enum hwmon_sensor_types type, u32 attr,
				 int channel, long *val)
{
	struct it5570_ami_data *data = dev_get_drvdata(dev);
	const struct it5570_ami_board_data *board = data->board;
	const struct it5570_ami_pwm_regs *pwm;

	switch (type) {
	case hwmon_temp:
		if (attr != hwmon_temp_input || channel >= board->num_temp)
			return -EOPNOTSUPP;
		return it5570_ami_read_temp(&board->temp[channel], val);
	case hwmon_fan:
		if (attr != hwmon_fan_input || channel >= board->num_tach)
			return -EOPNOTSUPP;
		return it5570_ami_read_rpm(&board->tach[channel], val);
	case hwmon_pwm:
		if (channel >= board->num_pwm)
			return -EOPNOTSUPP;

		pwm = &board->pwm[channel];

		switch (attr) {
		case hwmon_pwm_input:
			return it5570_ami_read_pwm(pwm, val);
		case hwmon_pwm_enable:
			return it5570_ami_read_pwm_enable(pwm, val);
		default:
			return -EOPNOTSUPP;
		}
	default:
		return -EOPNOTSUPP;
	}
}

static int it5570_ami_hwmon_write(struct device *dev,
				  enum hwmon_sensor_types type, u32 attr,
				  int channel, long val)
{
	struct it5570_ami_data *data = dev_get_drvdata(dev);
	const struct it5570_ami_board_data *board = data->board;
	const struct it5570_ami_pwm_regs *pwm;

	if (type != hwmon_pwm || channel >= board->num_pwm)
		return -EOPNOTSUPP;

	pwm = &board->pwm[channel];

	switch (attr) {
	case hwmon_pwm_input:
		if (val < 0 || val > IT5570_AMI_PWM_MAX)
			return -EINVAL;
		return it5570_ami_write_pwm(pwm, val);
	case hwmon_pwm_enable:
		if (val < PWM_MODE_FULL_SPEED || val > PWM_MODE_CURVE)
			return -EINVAL;
		if (val == PWM_MODE_CURVE && !pwm->curve)
			return -EINVAL;
		return it5570_ami_write_pwm_enable(pwm, val);
	default:
		return -EOPNOTSUPP;
	}
}

static int it5570_ami_hwmon_read_string(struct device *dev,
					enum hwmon_sensor_types type, u32 attr,
					int channel, const char **str)
{
	struct it5570_ami_data *data = dev_get_drvdata(dev);
	const struct it5570_ami_board_data *board = data->board;

	switch (type) {
	case hwmon_temp:
		if (channel >= board->num_temp)
			return -EOPNOTSUPP;
		*str = board->temp[channel].label;
		return 0;
	case hwmon_fan:
		if (channel >= board->num_tach)
			return -EOPNOTSUPP;
		*str = board->tach[channel].label;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static umode_t it5570_ami_hwmon_is_visible(const void *drvdata,
					   enum hwmon_sensor_types type,
					   u32 attr, int channel)
{
	if (type == hwmon_temp || type == hwmon_fan)
		return 0444;
	if (type == hwmon_pwm &&
	    (attr == hwmon_pwm_input || attr == hwmon_pwm_enable))
		return 0644;
	return 0;
}

static const struct hwmon_ops it5570_ami_hwmon_ops = {
	.is_visible = it5570_ami_hwmon_is_visible,
	.read = it5570_ami_hwmon_read,
	.read_string = it5570_ami_hwmon_read_string,
	.write = it5570_ami_hwmon_write,
};

/* hwmon channel info */

static int it5570_ami_add_hwmon_type(struct device *dev,
				     const struct hwmon_channel_info **info,
				     unsigned int *idx,
				     enum hwmon_sensor_types type,
				     unsigned int count, u32 config)
{
	struct hwmon_channel_info *channel;
	unsigned int i;
	u32 *cfg;

	channel = devm_kzalloc(dev, sizeof(*channel), GFP_KERNEL);
	cfg = devm_kcalloc(dev, count + 1, sizeof(*cfg), GFP_KERNEL);
	if (!channel || !cfg)
		return -ENOMEM;

	for (i = 0; i < count; i++)
		cfg[i] = config;

	channel->type = type;
	channel->config = cfg;
	info[(*idx)++] = channel;

	return 0;
}

static int it5570_ami_build_hwmon_info(struct device *dev,
				       struct it5570_ami_data *data)
{
	const struct it5570_ami_board_data *board = data->board;
	const struct hwmon_channel_info **info;
	const struct {
		enum hwmon_sensor_types type;
		unsigned int count;
		u32 config;
	} types[] = {
		{ hwmon_temp, board->num_temp, HWMON_T_INPUT | HWMON_T_LABEL },
		{ hwmon_fan, board->num_tach, HWMON_F_INPUT | HWMON_F_LABEL },
		{ hwmon_pwm, board->num_pwm,
		  HWMON_PWM_INPUT | HWMON_PWM_ENABLE },
	};
	unsigned int i, idx = 0;
	int ret;

	info = devm_kcalloc(dev, ARRAY_SIZE(types) + 1, sizeof(*info),
			    GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(types); i++) {
		if (!types[i].count)
			continue;

		ret = it5570_ami_add_hwmon_type(dev, info, &idx, types[i].type,
						types[i].count,
						types[i].config);
		if (ret)
			return ret;
	}

	data->chip.ops = &it5570_ami_hwmon_ops;
	data->chip.info = info;

	return 0;
}

/* Fan curve sysfs attributes */

/**
 * struct it5570_ami_curve_attr_info - Fan curve sysfs attribute descriptor
 * @name: attribute name suffix, e.g. "auto_point1_temp"
 * @field: curve register field, or IT5570_AMI_CURVE_NUM_FIELDS for a
 *	   register-less attribute that always shows @fixed
 * @fixed: display value for attributes without a register
 * @max: maximum accepted value, in display units
 * @mul: register value -> display value scaling numerator
 * @div: register value -> display value scaling denominator
 * @writable: whether the attribute accepts stores
 */
struct it5570_ami_curve_attr_info {
	const char *name;
	enum it5570_ami_curve_field_id field;
	u32 fixed;
	u32 max;
	u32 mul, div;
	bool writable;
};

/*
 * The EC exposes three temperature trip points: fan off, fan start and full
 * speed.  Map them to the standard pwmN_auto_pointN_temp/pwm ABI.  The off
 * and full-speed PWM values are hard-wired to 0 and 255, respectively.
 */
static const struct it5570_ami_curve_attr_info it5570_ami_curve_attrs[] = {
	{
		.name = "auto_point1_temp",
		.field = IT5570_AMI_CURVE_OFF_TEMP,
		.max = 60 * MILLIDEGREE_PER_DEGREE,
		.mul = MILLIDEGREE_PER_DEGREE,
		.div = 1,
		.writable = true,
	},
	{
		.name = "auto_point1_pwm",
		.field = IT5570_AMI_CURVE_NUM_FIELDS,
		.fixed = 0,
	},
	{
		.name = "auto_point2_temp",
		.field = IT5570_AMI_CURVE_START_TEMP,
		.max = 65 * MILLIDEGREE_PER_DEGREE,
		.mul = MILLIDEGREE_PER_DEGREE,
		.div = 1,
		.writable = true,
	},
	{
		.name = "auto_point2_pwm",
		.field = IT5570_AMI_CURVE_START_DUTY,
		.max = IT5570_AMI_PWM_MAX,
		.mul = IT5570_AMI_PWM_MAX,
		.div = IT5570_AMI_FAN_DUTY_MAX,
		.writable = true,
	},
	{
		.name = "auto_point3_temp",
		.field = IT5570_AMI_CURVE_FULL_TEMP,
		.max = 110 * MILLIDEGREE_PER_DEGREE,
		.mul = MILLIDEGREE_PER_DEGREE,
		.div = 1,
		.writable = true,
	},
	{
		.name = "auto_point3_pwm",
		.field = IT5570_AMI_CURVE_NUM_FIELDS,
		.fixed = IT5570_AMI_PWM_MAX,
	},
	{
		.name = "auto_slope",
		.field = IT5570_AMI_CURVE_SLOPE,
		.max = 5,
		.mul = 1,
		.div = 1,
		.writable = true,
	},
};

/**
 * struct it5570_ami_curve_attr - Fan curve sysfs attribute instance
 * @dev_attr: the sysfs device attribute
 * @curve: curve registers the attribute operates on
 * @info: attribute descriptor
 */
struct it5570_ami_curve_attr {
	struct device_attribute dev_attr;
	const struct it5570_ami_fan_curve_regs *curve;
	const struct it5570_ami_curve_attr_info *info;
};

static ssize_t it5570_ami_curve_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct it5570_ami_curve_attr *ca =
		container_of(attr, struct it5570_ami_curve_attr, dev_attr);
	const struct it5570_ami_curve_attr_info *info = ca->info;
	int ret;
	u32 val;
	u8 reg;

	if (info->field == IT5570_AMI_CURVE_NUM_FIELDS)
		return sysfs_emit(buf, "%u\n", info->fixed);

	ret = ec_read(ca->curve->reg[info->field], &reg);
	if (ret)
		return ret;

	val = DIV_ROUND_CLOSEST(reg * info->mul, info->div);
	if (val > info->max)
		val = info->max;

	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t it5570_ami_curve_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct it5570_ami_curve_attr *ca =
		container_of(attr, struct it5570_ami_curve_attr, dev_attr);
	const struct it5570_ami_curve_attr_info *info = ca->info;
	unsigned int val;
	int ret;
	u8 reg;

	if (!info->writable)
		return -EACCES;

	ret = kstrtouint(buf, 10, &val);
	if (ret)
		return ret;

	if (val > info->max)
		return -EINVAL;

	reg = DIV_ROUND_CLOSEST(val * info->div, info->mul);

	ret = ec_write(ca->curve->reg[info->field], reg);
	if (ret)
		return ret;

	return count;
}

static int it5570_ami_build_curve_group(struct device *dev,
					struct it5570_ami_data *data)
{
	const struct it5570_ami_board_data *board = data->board;
	unsigned int pwm, i, idx = 0;
	struct it5570_ami_curve_attr *ca;
	unsigned int num_attrs = 0;
	struct attribute **attrs;

	for (pwm = 0; pwm < board->num_pwm; pwm++)
		if (board->pwm[pwm].curve)
			num_attrs += ARRAY_SIZE(it5570_ami_curve_attrs);

	if (!num_attrs)
		return 0;

	ca = devm_kcalloc(dev, num_attrs, sizeof(*ca), GFP_KERNEL);
	attrs = devm_kcalloc(dev, num_attrs + 1, sizeof(*attrs), GFP_KERNEL);
	if (!ca || !attrs)
		return -ENOMEM;

	for (pwm = 0; pwm < board->num_pwm; pwm++) {
		const struct it5570_ami_fan_curve_regs *curve =
			board->pwm[pwm].curve;

		if (!curve)
			continue;

		for (i = 0; i < ARRAY_SIZE(it5570_ami_curve_attrs); i++) {
			const struct it5570_ami_curve_attr_info *info =
				&it5570_ami_curve_attrs[i];
			struct it5570_ami_curve_attr *cur = &ca[idx];
			const char *name;

			name = devm_kasprintf(dev, GFP_KERNEL, "pwm%u_%s",
					      pwm + 1, info->name);
			if (!name)
				return -ENOMEM;

			cur->curve = curve;
			cur->info = info;
			cur->dev_attr.attr.name = name;
			cur->dev_attr.attr.mode = info->writable ? 0644 : 0444;
			cur->dev_attr.show = it5570_ami_curve_show;
			if (info->writable)
				cur->dev_attr.store = it5570_ami_curve_store;
			sysfs_attr_init(&cur->dev_attr.attr);
			attrs[idx++] = &cur->dev_attr.attr;
		}
	}

	data->curve_group.attrs = attrs;
	data->curve_groups[0] = &data->curve_group;

	return 0;
}

static int it5570_ami_probe(struct platform_device *pdev)
{
	const struct it5570_ami_board_data *board = it5570_ami_board();
	struct device *dev = &pdev->dev;
	struct it5570_ami_data *data;
	struct device *hwmon_dev;
	int ret;

	if (!board)
		return dev_err_probe(dev, -ENODEV, "unsupported board\n");

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->board = board;

	ret = it5570_ami_build_hwmon_info(dev, data);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to build hwmon channel info\n");

	ret = it5570_ami_build_curve_group(dev, data);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to build fan curve attributes\n");

	platform_set_drvdata(pdev, data);

	hwmon_dev = devm_hwmon_device_register_with_info(
		dev, DRV_NAME, data, &data->chip,
		data->curve_group.attrs ? data->curve_groups : NULL);
	if (IS_ERR(hwmon_dev))
		return dev_err_probe(dev, PTR_ERR(hwmon_dev),
				     "failed to register hwmon device\n");

	return 0;
}

static struct platform_driver it5570_ami_driver = {
	.driver = {
		.name = DRV_NAME,
	},
	.probe = it5570_ami_probe,
};

static struct platform_device *it5570_ami_pdev;

static int __init it5570_ami_init(void)
{
	struct platform_device *pdev;
	int ret;

	if (!it5570_ami_board())
		return -ENODEV;

	if (!ec_get_handle())
		return -ENODEV;

	ret = platform_driver_register(&it5570_ami_driver);
	if (ret)
		return ret;

	pdev = platform_device_register_simple(DRV_NAME, PLATFORM_DEVID_NONE,
					       NULL, 0);
	if (IS_ERR(pdev)) {
		platform_driver_unregister(&it5570_ami_driver);
		return PTR_ERR(pdev);
	}
	it5570_ami_pdev = pdev;

	return 0;
}

static void __exit it5570_ami_exit(void)
{
	platform_device_unregister(it5570_ami_pdev);
	platform_driver_unregister(&it5570_ami_driver);
}
module_init(it5570_ami_init);
module_exit(it5570_ami_exit);

MODULE_AUTHOR("Stefan Kerkmann");
MODULE_DESCRIPTION("ITE IT5570 EC hwmon driver");
MODULE_LICENSE("GPL");
