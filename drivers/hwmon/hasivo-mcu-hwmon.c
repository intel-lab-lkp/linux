// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hardware monitoring driver for the Hasivo switch management MCU
 *
 * The MCU reads two board temperatures and drives the fan by itself. The
 * host can read the temperatures and pick one of three fan modes: auto,
 * on or off. There is no tachometer. The fan status register only shows
 * what the MCU drives, not whether the fan really turns.
 *
 * The registers come from the stock switch firmware:
 *
 *   0x01/0x02  CPU temperature: sign (non-zero = negative), degrees C
 *   0x03/0x04  system temperature: sign, degrees C
 *   0xfa       fan control: 0x4f = auto, 0x5f = on, 0x40 = off
 *   0xfb       fan status, what the MCU drives: 0x4f = on in auto mode,
 *              0x5f = forced on, 0x40 = off
 *   0xfd       firmware revision, differs between boards
 *   0xfe       capabilities: bit 6 = fan present, bits 5:0 = sensors
 *
 * Other values of 0xfa and 0xfb are not known, so the driver reports them
 * as an error instead of guessing.
 *
 * Copyright (C) 2026 Carlo Szelinsky <github@szelinsky.de>
 */

#include <linux/array_size.h>
#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/dev_printk.h>
#include <linux/device/devres.h>
#include <linux/device-id/platform.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/hwmon.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/types.h>

#define HASIVO_MCU_REG_CPU_TEMP_SIGN	0x01
#define HASIVO_MCU_REG_CPU_TEMP		0x02
#define HASIVO_MCU_REG_SYS_TEMP_SIGN	0x03
#define HASIVO_MCU_REG_SYS_TEMP		0x04
#define HASIVO_MCU_REG_FAN_CTRL		0xfa
#define HASIVO_MCU_REG_FAN_STATUS	0xfb
#define HASIVO_MCU_REG_REVISION		0xfd
#define HASIVO_MCU_REG_CAPS		0xfe

#define HASIVO_MCU_CAPS_FAN		BIT(6)
#define HASIVO_MCU_CAPS_TEMP		GENMASK(5, 0)
#define HASIVO_MCU_CAPS_TEMP_NONE	1
#define HASIVO_MCU_CAPS_TEMP_SYS_ONLY	2

#define HASIVO_MCU_FAN_AUTO		0x4f
#define HASIVO_MCU_FAN_ON		0x5f
#define HASIVO_MCU_FAN_OFF		0x40

enum {
	HASIVO_MCU_TEMP_CPU,
	HASIVO_MCU_TEMP_SYS,
};

struct hasivo_mcu_hwmon {
	struct device *dev;
	struct regmap *regmap;
	struct device *hwmon;
	bool shutting_down;
	bool has_fan;
	bool has_cpu_temp;
	bool has_sys_temp;
};

static int hasivo_mcu_read_temp(struct hasivo_mcu_hwmon *hw, int channel,
				long *val)
{
	unsigned int sign_reg, temp_reg, sign, new_sign, temp;
	int ret;

	if (channel == HASIVO_MCU_TEMP_CPU) {
		sign_reg = HASIVO_MCU_REG_CPU_TEMP_SIGN;
		temp_reg = HASIVO_MCU_REG_CPU_TEMP;
	} else {
		sign_reg = HASIVO_MCU_REG_SYS_TEMP_SIGN;
		temp_reg = HASIVO_MCU_REG_SYS_TEMP;
	}

	ret = regmap_read(hw->regmap, sign_reg, &sign);
	if (ret)
		return ret;
	ret = regmap_read(hw->regmap, temp_reg, &temp);
	if (ret)
		return ret;

	/*
	 * Sign and value are two registers, and the MCU may update them
	 * between the reads. So read the sign again. If it changed, read
	 * the value again as well, like lm90 does.
	 */
	ret = regmap_read(hw->regmap, sign_reg, &new_sign);
	if (ret)
		return ret;
	if (new_sign != sign) {
		ret = regmap_read(hw->regmap, temp_reg, &temp);
		if (ret)
			return ret;
	}

	*val = (new_sign ? -(long)temp : (long)temp) * 1000;
	return 0;
}

/* Whether the fan runs: in auto mode only the status register knows */
static int hasivo_mcu_read_pwm(struct hasivo_mcu_hwmon *hw, long *val)
{
	unsigned int state;
	int ret;

	ret = regmap_read(hw->regmap, HASIVO_MCU_REG_FAN_CTRL, &state);
	if (ret)
		return ret;
	if (state == HASIVO_MCU_FAN_AUTO) {
		ret = regmap_read(hw->regmap, HASIVO_MCU_REG_FAN_STATUS,
				  &state);
		if (ret)
			return ret;
	}

	switch (state) {
	case HASIVO_MCU_FAN_AUTO:	/* status: on, driven by the MCU */
	case HASIVO_MCU_FAN_ON:
		*val = 255;
		return 0;
	case HASIVO_MCU_FAN_OFF:
		*val = 0;
		return 0;
	default:
		return -EIO;
	}
}

static umode_t hasivo_mcu_is_visible(const void *data,
				     enum hwmon_sensor_types type, u32 attr,
				     int channel)
{
	const struct hasivo_mcu_hwmon *hw = data;

	switch (type) {
	case hwmon_temp:
		if (channel == HASIVO_MCU_TEMP_CPU && !hw->has_cpu_temp)
			return 0;
		if (channel == HASIVO_MCU_TEMP_SYS && !hw->has_sys_temp)
			return 0;
		return 0444;
	case hwmon_pwm:
		return hw->has_fan ? 0644 : 0;
	default:
		return 0;
	}
}

static int hasivo_mcu_read(struct device *dev, enum hwmon_sensor_types type,
			   u32 attr, int channel, long *val)
{
	struct hasivo_mcu_hwmon *hw = dev_get_drvdata(dev);
	unsigned int ctrl;
	int ret;

	switch (type) {
	case hwmon_temp:
		return hasivo_mcu_read_temp(hw, channel, val);
	case hwmon_pwm:
		if (attr == hwmon_pwm_input)
			return hasivo_mcu_read_pwm(hw, val);

		ret = regmap_read(hw->regmap, HASIVO_MCU_REG_FAN_CTRL, &ctrl);
		if (ret)
			return ret;
		switch (ctrl) {
		case HASIVO_MCU_FAN_AUTO:
			*val = 2;
			return 0;
		case HASIVO_MCU_FAN_ON:
		case HASIVO_MCU_FAN_OFF:
			*val = 1;
			return 0;
		default:
			return -EIO;
		}
	default:
		return -EOPNOTSUPP;
	}
}

static int hasivo_mcu_read_string(struct device *dev,
				  enum hwmon_sensor_types type, u32 attr,
				  int channel, const char **str)
{
	*str = channel == HASIVO_MCU_TEMP_CPU ? "CPU" : "System";
	return 0;
}

static int hasivo_mcu_write(struct device *dev, enum hwmon_sensor_types type,
			    u32 attr, int channel, long val)
{
	struct hasivo_mcu_hwmon *hw = dev_get_drvdata(dev);
	unsigned int ctrl;
	bool known;
	long pwm;
	int ret;

	/* Shutdown gave the fan back to the MCU, keep it that way */
	if (hw->shutting_down)
		return -ENODEV;

	ret = regmap_read(hw->regmap, HASIVO_MCU_REG_FAN_CTRL, &ctrl);
	if (ret)
		return ret;
	/* An unknown mode can only be left by going back to automatic */
	known = ctrl == HASIVO_MCU_FAN_AUTO || ctrl == HASIVO_MCU_FAN_ON ||
		ctrl == HASIVO_MCU_FAN_OFF;

	if (attr == hwmon_pwm_enable) {
		switch (val) {
		case 1:
			if (!known)
				return -EIO;
			if (ctrl != HASIVO_MCU_FAN_AUTO)
				return 0;
			/* Keep the fan as the MCU drives it right now */
			ret = hasivo_mcu_read_pwm(hw, &pwm);
			if (ret)
				return ret;
			ctrl = pwm ? HASIVO_MCU_FAN_ON : HASIVO_MCU_FAN_OFF;
			break;
		case 2:
			ctrl = HASIVO_MCU_FAN_AUTO;
			break;
		default:
			return -EINVAL;
		}
	} else {
		if (val < 0 || val > 255)
			return -EINVAL;
		if (!known)
			return -EIO;
		/* In auto mode the MCU decides */
		if (ctrl == HASIVO_MCU_FAN_AUTO)
			return -EBUSY;
		/* The fan is either on or off */
		ctrl = val >= 128 ? HASIVO_MCU_FAN_ON : HASIVO_MCU_FAN_OFF;
	}

	return regmap_write(hw->regmap, HASIVO_MCU_REG_FAN_CTRL, ctrl);
}

static const struct hwmon_channel_info * const hasivo_mcu_info[] = {
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	NULL
};

static const struct hwmon_ops hasivo_mcu_hwmon_ops = {
	.is_visible = hasivo_mcu_is_visible,
	.read = hasivo_mcu_read,
	.read_string = hasivo_mcu_read_string,
	.write = hasivo_mcu_write,
};

static const struct hwmon_chip_info hasivo_mcu_chip_info = {
	.ops = &hasivo_mcu_hwmon_ops,
	.info = hasivo_mcu_info,
};

static void hasivo_mcu_fan_auto(void *data)
{
	struct hasivo_mcu_hwmon *hw = data;
	int ret;

	/* If this fails, the fan may stay off, so say so */
	ret = regmap_write(hw->regmap, HASIVO_MCU_REG_FAN_CTRL,
			   HASIVO_MCU_FAN_AUTO);
	if (ret)
		dev_warn(hw->dev, "failed to set fan to automatic mode: %d\n",
			 ret);
}

static int hasivo_mcu_hwmon_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hasivo_mcu_hwmon *hw;
	unsigned int rev, caps, temp;
	int ret;

	hw = devm_kzalloc_obj(dev, *hw);
	if (!hw)
		return -ENOMEM;

	hw->dev = dev;
	hw->regmap = dev_get_regmap(dev->parent, NULL);
	if (!hw->regmap)
		return dev_err_probe(dev, -ENODEV, "no parent regmap\n");

	/*
	 * The revision differs between boards, and the stock firmware does
	 * not check it. Only 0x00 and 0xff are rejected, as they mean that
	 * the MCU does not answer.
	 */
	ret = regmap_read(hw->regmap, HASIVO_MCU_REG_REVISION, &rev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read revision\n");
	if (rev == 0x00 || rev == 0xff)
		return dev_err_probe(dev, -ENODEV, "MCU does not answer\n");

	ret = regmap_read(hw->regmap, HASIVO_MCU_REG_CAPS, &caps);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read capabilities\n");

	temp = caps & HASIVO_MCU_CAPS_TEMP;
	hw->has_fan = caps & HASIVO_MCU_CAPS_FAN;
	hw->has_sys_temp = temp != HASIVO_MCU_CAPS_TEMP_NONE;
	hw->has_cpu_temp = hw->has_sys_temp &&
			   temp != HASIVO_MCU_CAPS_TEMP_SYS_ONLY;

	dev_dbg(dev, "revision 0x%02x, capabilities 0x%02x\n", rev, caps);

	/* Nothing to monitor on this board */
	if (!hw->has_fan && !hw->has_sys_temp)
		return -ENODEV;

	/*
	 * A fan mode set by user space stays in effect after the driver is
	 * gone, even across a reboot. So a fan that was turned off would
	 * stay off. Start in automatic mode, as a reboot without shutdown
	 * may have left another mode. Give control back to the MCU when the
	 * driver is unbound or the system shuts down.
	 */
	if (hw->has_fan) {
		ret = regmap_write(hw->regmap, HASIVO_MCU_REG_FAN_CTRL,
				   HASIVO_MCU_FAN_AUTO);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to set fan mode\n");

		ret = devm_add_action_or_reset(dev, hasivo_mcu_fan_auto, hw);
		if (ret)
			return ret;
	}

	platform_set_drvdata(pdev, hw);

	hw->hwmon = devm_hwmon_device_register_with_info(dev, "hasivo_mcu", hw,
							 &hasivo_mcu_chip_info,
							 NULL);
	return PTR_ERR_OR_ZERO(hw->hwmon);
}

static void hasivo_mcu_hwmon_shutdown(struct platform_device *pdev)
{
	struct hasivo_mcu_hwmon *hw = platform_get_drvdata(pdev);

	if (!hw->has_fan)
		return;

	/* Under the hwmon lock, so that no sysfs write can come after this */
	guard(hwmon_lock)(hw->hwmon);
	hw->shutting_down = true;
	hasivo_mcu_fan_auto(hw);
}

static const struct platform_device_id hasivo_mcu_hwmon_id[] = {
	{ .name = "hasivo-mcu-hwmon" },
	{ }
};
MODULE_DEVICE_TABLE(platform, hasivo_mcu_hwmon_id);

static struct platform_driver hasivo_mcu_hwmon_driver = {
	.driver = {
		.name = "hasivo-mcu-hwmon",
	},
	.probe = hasivo_mcu_hwmon_probe,
	.shutdown = hasivo_mcu_hwmon_shutdown,
	.id_table = hasivo_mcu_hwmon_id,
};
module_platform_driver(hasivo_mcu_hwmon_driver);

MODULE_AUTHOR("Carlo Szelinsky <github@szelinsky.de>");
MODULE_DESCRIPTION("Hasivo switch management MCU hwmon driver");
MODULE_LICENSE("GPL");
