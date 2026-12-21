// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * This driver implements the ACPI TUXI device found on some TUXEDO notebooks.
 *
 * For the most part, the driver simply maps HWMON to the TUXI ACPI interface.
 * However, there are three caveats:
 * 1. pwmN_enable can only be set to 1 (manual) or 2 (auto).
 * 2. pwmN_enable is only writable for pwm1 and changes the value for all
 *    devices. This is because TUXI only allows dis-/enabling of fan modes
 *    globally.
 * 3. A background worker that makes sure that userspace cannot damage hardware
 *    by writing low pwm duty cycles at high temperatures. This periodic
 *    safeguard makes sure that a minimal pwm duty cycle is applied for high
 *    temperatures.
 *
 * Copyright (C) 2024-2025 Werner Sembach <wse@tuxedocomputers.com>
 * Copyright (C) 2026 Aaron Erhardt <aer@tuxedocomputers.com>
 */

#include <linux/acpi.h>
#include <linux/array_size.h>
#include <linux/cleanup.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/device/devres.h>
#include <linux/devm-helpers.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/types.h>
#include <linux/units.h>
#include <linux/workqueue.h>

#define TUXI_SAFEGUARD_PERIOD		1000	/* 1s */
#define TUXI_PWM_FAN_ON_MIN_SPEED	0x40	/* ~25% */

/* If this is increased, new lines must be added to tuxi_hwmcinfo below. */
#define TUXI_MAX_FAN_COUNT		8

#define TUXI_ACPI_RESOURCE_ID		"TUXI0000"
#define TUXI_TFAN_HANDLE_PATH		"TFAN"

static const struct acpi_device_id tuxi_acpi_device_ids[] = {
	{ TUXI_ACPI_RESOURCE_ID, 0 },
	{ },
};
MODULE_DEVICE_TABLE(acpi, tuxi_acpi_device_ids);

enum tuxi_tfan_fan_type {
	TUXI_TFAN_FAN_TYPE_GENERAL	= 0,
	TUXI_TFAN_FAN_TYPE_CPU		= 1,
	TUXI_TFAN_FAN_TYPE_GPU		= 2,
};

#define TUXI_TFAN_FAN_MODE_AUTO		0
#define TUXI_TFAN_FAN_MODE_MANUAL	1

/*
 * Set fan speed target
 *
 * Set a specific fan speed (needs manual mode)
 *
 * Arg0: Fan index
 * Arg1: Fan speed as a fraction of maximum speed (0-255)
 */
#define TUXI_TFAN_METHOD_SET_FAN_SPEED	"SSPD"

/*
 * Get fan speed target
 *
 * Arg0: Fan index
 * Returns: Current fan speed target a fraction of maximum speed (0-255)
 */
#define TUXI_TFAN_METHOD_GET_FAN_SPEED	"GSPD"

/*
 * Get fans count
 *
 * Returns: Number of individually controllable fans
 */
#define TUXI_TFAN_METHOD_GET_FAN_COUNT	"GCNT"

/*
 * Set fans mode
 *
 * Arg0: 0 = auto, 1 = manual
 */
#define TUXI_TFAN_METHOD_SET_FAN_MODE	"SMOD"

/*
 * Get fans mode
 *
 * Returns: 0 = auto, 1 = manual
 */
#define TUXI_TFAN_METHOD_GET_FAN_MODE	"GMOD"

/*
 * Get fan type/what the fan is pointed at
 *
 * Arg0: Fan index
 * Returns: 0 = general, 1 = CPU, 2 = GPU
 */
#define TUXI_TFAN_METHOD_GET_FAN_TYPE	"GTYP"

static const char *const tuxi_fan_type_labels[] = {
	"general",
	"cpu",
	"gpu"
};

/*
 * Get fan temperature/temperature of what the fan is pointed at
 *
 * Arg0: Fan index
 * Returns: Temperature sensor value in decikelvin (offset to celsius is 273°C)
 */
#define TUXI_TFAN_METHOD_GET_FAN_TEMP	"GTMP"

/*
 * Get actual fan speed in RPM
 *
 * Arg0: Fan index
 * Returns: Speed sensor value in revolutions per minute
 */
#define TUXI_TFAN_METHOD_GET_FAN_RPM	"GRPM"

struct tuxi_drv_data {
	struct device *dev;
	acpi_handle tfan_handle;
	struct device *hwm_dev;			/* Serialize safeguard calls using hwmon_lock */
	bool teardown_active;			/* Prevent races during teardown */
	struct delayed_work sg_work;		/* Safeguard work */
	u8 fan_count;
	const char *fan_types[TUXI_MAX_FAN_COUNT];
	bool fan_mode_is_manual;		/* Global TUXI fan state: Auto = 0, Manual = 1 */
	u8 req_duty[TUXI_MAX_FAN_COUNT];	/* Requested by user */
	u8 curr_duty[TUXI_MAX_FAN_COUNT];	/* Applied by driver */
	u8 min_duty[TUXI_MAX_FAN_COUNT];	/* PWM duty limit based on temperature reading */
};

/* ACPI abstractions */

static int tuxi_eval_int(acpi_handle handle, acpi_string pathname, u64 *params,
			 u32 param_count, long long *retval)
{
	struct acpi_object_list arguments;
	union acpi_object obj[2];
	long long data = 0;
	acpi_status status;
	int i;

	if (param_count > 2)
		return -EINVAL;

	for (i = 0; i < param_count; i++) {
		obj[i].type = ACPI_TYPE_INTEGER;
		obj[i].integer.value = params[i];
	}

	arguments.count = param_count;
	arguments.pointer = obj;
	status = acpi_evaluate_integer(handle, pathname, &arguments, (unsigned long long *)&data);

	if (ACPI_FAILURE(status))
		return -EIO;

	/* TUXI uses Ones as error code */
	if ((s32)data == (s32)-1)
		return -EIO;

	if (retval)
		*retval = data;

	return 0;
}

static int tuxi_eval_get(struct tuxi_drv_data *data, acpi_string method, long long *retval)
{
	return tuxi_eval_int(data->tfan_handle, method, NULL, 0, retval);
}

static int tuxi_eval_get_1(struct tuxi_drv_data *data, acpi_string method, u64 arg,
			   long long *retval)
{
	u64 args[1] = { arg };

	return tuxi_eval_int(data->tfan_handle, method, args, ARRAY_SIZE(args), retval);
}

static int tuxi_eval_set_1(struct tuxi_drv_data *data, acpi_string method, u64 arg)
{
	return tuxi_eval_get_1(data, method, arg, NULL);
}

static int tuxi_eval_set_2(struct tuxi_drv_data *data, acpi_string method, u64 arg1, u64 arg2)
{
	u64 args[2] = { arg1, arg2 };

	return tuxi_eval_int(data->tfan_handle, method, args, ARRAY_SIZE(args), NULL);
}

/* Hardware safeguard */

struct tuxi_temp_limit {
	long temp;	/* Temperature in Millicelsius */
	u8 min_duty;	/* Duty cycle [0-255] */
};

/*
 * The thermal limit of any TUXI device is around 100°C,
 * so ramp up the fan to max when passing 90°C.
 * This policy is somewhat arbitrary, but necessary to
 * protect the hardware of existing TUXI devices.
 */
static const struct tuxi_temp_limit temp_limits[] = {
	{ 70000, 0x4d }, /* ~30% */
	{ 80000, 0x80 }, /* ~50% */
	{ 90000, 0xff }, /* 100% */
};

/* This function requires a lock on hwmon_lock. */
static int tuxi_sg_write_duty(struct tuxi_drv_data *data, int channel, u8 duty, bool force)
{
	u8 min_duty, new_duty;
	int ret;

	/*
	 * The heat pipe across the VRMs is shared between both fans and
	 * the VRMs are the most likely to go up in smoke. So it's better
	 * to apply the minimum fan speed to all fans if either CPU or
	 * GPU is working hard.
	 */
	min_duty = max_array(data->min_duty, data->fan_count);
	if (min_duty)
		new_duty = max(min_duty, duty);
	else if (duty < TUXI_PWM_FAN_ON_MIN_SPEED / 2)
		new_duty = 0;
	else if (duty < TUXI_PWM_FAN_ON_MIN_SPEED)
		new_duty = TUXI_PWM_FAN_ON_MIN_SPEED;
	else
		new_duty = duty;

	if (force || new_duty != data->curr_duty[channel]) {
		ret = tuxi_eval_set_2(data, TUXI_TFAN_METHOD_SET_FAN_SPEED,
				      channel, new_duty);
		if (ret)
			return ret;
	}

	data->curr_duty[channel] = new_duty;
	return 0;
}

/* Match temperature with limits. */
static u8 tuxi_sg_temp_to_duty(long temp)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(temp_limits); i++)
		if (temp_limits[i].temp > temp)
			break;

	if (i)
		return temp_limits[i - 1].min_duty;

	return 0;
}

/* This function requires a lock on hwmon_lock. */
static void tuxi_sg_calc_min_duty(struct tuxi_drv_data *data)
{
	u8 new_duty, hold_duty;
	int i, ret;
	long temp;
	long long retval;

	for (i = 0; i < data->fan_count; i++) {
		ret = tuxi_eval_get_1(data, TUXI_TFAN_METHOD_GET_FAN_TEMP, i, &retval);
		/*
		 * If reading the temperature fails, or an invalid value is reported
		 * (273K > retval || retval > 393K), default to a high value (100°C)
		 * to be on the safe side.
		 */
		if (ret || !in_range(retval, 2730, 1200))
			temp = 100000;
		else
			temp = deci_kelvin_to_millicelsius_with_offset(retval, 273000);

		/* Apply a hysteresis of 2°C. */
		new_duty = tuxi_sg_temp_to_duty(temp);
		hold_duty = tuxi_sg_temp_to_duty(temp + 2000);
		data->min_duty[i] = clamp(data->min_duty[i], new_duty, hold_duty);
	}
}

/*
 * In the unlikely case, IO with the ACPI interface fails, try to fall back to
 * auto mode so the EC can protect the hardware. Ever reaching this fallback
 * already is highly unlikely and failing here has never been recorded so far.
 *
 * This function requires a lock on hwmon_lock.
 */
static void tuxi_sg_bail_to_auto_mode(struct tuxi_drv_data *data)
{
	int ret, i;

	dev_warn(data->dev,
		 "TUXI safeguard is trying to fallback to auto mode\n");

	for (i = 0; i < 3; i++) {
		ret = tuxi_eval_set_1(data, TUXI_TFAN_METHOD_SET_FAN_MODE,
				      TUXI_TFAN_FAN_MODE_AUTO);
		if (!ret) {
			data->fan_mode_is_manual = TUXI_TFAN_FAN_MODE_AUTO;
			break;
		}

		msleep(20);
	}

	if (ret)
		dev_alert(data->dev,
			  "TUXI safeguard fallback to auto mode failed\n");
}

/*
 * Make sure the device doesn't overheat due to too low pwm duty cycles.
 * Periodically query the temperature and apply minimal pwm duty cycles.
 */
static void tuxi_sg_periodic_work(struct work_struct *work)
{
	struct tuxi_drv_data *data = container_of(work, struct tuxi_drv_data, sg_work.work);
	unsigned int i, k;
	int ret;

	guard(hwmon_lock)(data->hwm_dev);

	if (data->teardown_active)
		return;

	/* Stop background work if not in manual mode. */
	if (!data->fan_mode_is_manual)
		return;

	tuxi_sg_calc_min_duty(data);

	for (i = 0; i < data->fan_count; i++) {
		for (k = 0; k < 3; k++) {
			/* Reapply requested duty cycle with the new min_duty. */
			ret = tuxi_sg_write_duty(data, i, data->req_duty[i], false);

			if (!ret)
				break;

			dev_warn_ratelimited(data->dev,
					     "Failed to write pwm duty cycle from safeguard\n");
			msleep(20);
		}

		/* Writing the new pwm duty failed. Let the EC take over for safety. */
		if (ret) {
			dev_crit(data->dev,
				 "Failed to write pwm duty cycle, falling back to auto mode\n");

			/*
			 * Don't return here. If bailing worked, the next iteration
			 * will cancel the work. If not, keep the safeguard alive in
			 * the hope it will be able to write to the device eventually.
			 */
			tuxi_sg_bail_to_auto_mode(data);
		}
	}

	schedule_delayed_work(&data->sg_work, msecs_to_jiffies(TUXI_SAFEGUARD_PERIOD));
}

/* HWMON interface */

static umode_t tuxi_hwm_is_visible(const void *data, enum hwmon_sensor_types type,
				   u32 attr, int channel)
{
	struct tuxi_drv_data const *drv_data = data;

	/* Hide unused channels from sysfs. */
	if (channel >= drv_data->fan_count)
		return 0;

	switch (type) {
	case hwmon_fan:
		return 0444;
	case hwmon_pwm:
		/*
		 * TUXI only allows setting the fan modes globally.
		 * Make every channel except the first one read-only.
		 */
		if (attr == hwmon_pwm_enable && channel)
			return 0444;

		return 0644;
	case hwmon_temp:
		return 0444;
	default:
		break;
	}

	return 0;
}

static int tuxi_hwm_read(struct device *dev, enum hwmon_sensor_types type,
			 u32 attr, int channel, long *val)
{
	int ret = 0;
	long long retval = 0;
	struct tuxi_drv_data *data = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_fan:
		if (attr != hwmon_fan_input)
			return -EOPNOTSUPP;

		ret = tuxi_eval_get_1(data, TUXI_TFAN_METHOD_GET_FAN_RPM,
				      channel, &retval);
		break;
	case hwmon_temp:
		if (attr != hwmon_temp_input)
			return -EOPNOTSUPP;

		ret = tuxi_eval_get_1(data, TUXI_TFAN_METHOD_GET_FAN_TEMP,
				      channel, &retval);

		/* TUXI uses 273°C as constant for temperature conversions. */
		retval = deci_kelvin_to_millicelsius_with_offset(retval, 273000);
		break;
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_enable:
			retval = data->fan_mode_is_manual ? 1 : 2;
			break;
		case hwmon_pwm_input:
			/*
			 * Report the requested value. There's no benefit in making
			 * the safeguard visible to userspace.
			 */
			if (data->fan_mode_is_manual)
				retval = data->req_duty[channel];
			else
				ret = tuxi_eval_get_1(data,
						      TUXI_TFAN_METHOD_GET_FAN_SPEED,
						      channel, &retval);
			break;
		default:
			return -EOPNOTSUPP;
		}
		break;
	default:
		return -EOPNOTSUPP;
	}

	if (!ret)
		*val = clamp(retval, 0, LONG_MAX);

	return ret;
}

static int tuxi_hwm_read_string(struct device *dev, enum hwmon_sensor_types type,
				u32 attr, int channel, const char **str)
{
	const struct tuxi_drv_data *data = dev_get_drvdata(dev);

	if ((type == hwmon_fan && attr == hwmon_fan_label) ||
	    (type == hwmon_temp && attr == hwmon_temp_label)) {
		*str = data->fan_types[channel];
		return 0;
	}

	return -EOPNOTSUPP;
}

static int tuxi_hwm_write(struct device *dev, enum hwmon_sensor_types type,
			  u32 attr, int channel, long val)
{
	struct tuxi_drv_data *data = dev_get_drvdata(dev);
	u64 param;
	int ret = 0, i;

	if (type != hwmon_pwm)
		return -EOPNOTSUPP;

	if (data->teardown_active)
		return -EBUSY;

	switch (attr) {
	case hwmon_pwm_input:
		if (!in_range(val, 0, U8_MAX + 1))
			return -EINVAL;

		if (data->fan_mode_is_manual)
			ret = tuxi_sg_write_duty(data, channel, val, false);

		if (!ret)
			data->req_duty[channel] = val;

		return ret;
	case hwmon_pwm_enable:
		switch (val) {
		case 1:
			param = TUXI_TFAN_FAN_MODE_MANUAL;
			break;
		case 2:
			param = TUXI_TFAN_FAN_MODE_AUTO;
			break;
		default:
			return -EINVAL;
		}

		/* Don't do anything if the value hasn't changed. */
		if (data->fan_mode_is_manual == param)
			return 0;

		ret = tuxi_eval_set_1(data, TUXI_TFAN_METHOD_SET_FAN_MODE, param);
		if (ret)
			return ret;

		data->fan_mode_is_manual = param;

		if (param == TUXI_TFAN_FAN_MODE_MANUAL) {
			tuxi_sg_calc_min_duty(data);

			/* Write last requested duty cycle. */
			for (i = 0; i < data->fan_count; ++i) {
				ret = tuxi_sg_write_duty(data, i, data->req_duty[i], true);
				if (ret) {
					/* Try to reset fan mode. */
					if (!tuxi_eval_set_1(data, TUXI_TFAN_METHOD_SET_FAN_MODE,
							     TUXI_TFAN_FAN_MODE_AUTO))
						data->fan_mode_is_manual = false;

					break;
				}
			}

			/* The safeguard disables itself automatically in auto mode. */
			schedule_delayed_work(&data->sg_work,
					      msecs_to_jiffies(TUXI_SAFEGUARD_PERIOD));
		}

		return ret;
	}

	return -EOPNOTSUPP;
}

static const struct hwmon_ops tuxi_hwmops = {
	.is_visible = tuxi_hwm_is_visible,
	.read = tuxi_hwm_read,
	.read_string = tuxi_hwm_read_string,
	.write = tuxi_hwm_write
};

static const struct hwmon_channel_info *const tuxi_hwmcinfo[] = {
	HWMON_CHANNEL_INFO(fan,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL),
	HWMON_CHANNEL_INFO(pwm,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL),
	NULL
};

static const struct hwmon_chip_info tuxi_hwminfo = {
	.ops = &tuxi_hwmops,
	.info = tuxi_hwmcinfo
};

static void tuxi_start_teardown(void *arg)
{
	struct tuxi_drv_data *data = arg;
	int ret;

	scoped_guard(hwmon_lock, data->hwm_dev) {
		data->teardown_active = true;

		ret = tuxi_eval_set_1(data, TUXI_TFAN_METHOD_SET_FAN_MODE, TUXI_TFAN_FAN_MODE_AUTO);
		if (ret)
			tuxi_sg_bail_to_auto_mode(data);
		else
			data->fan_mode_is_manual = false;
	}

	cancel_delayed_work_sync(&data->sg_work);
}

static int tuxi_hwmon_init(struct platform_device *pdev)
{
	struct tuxi_drv_data *data;
	int i, ret;
	long long retval;

	data = platform_get_drvdata(pdev);

	/*
	 * The first version of TUXI TFAN didn't have the GTMP method
	 * which is integral to this driver. So probe for existence and
	 * abort otherwise.
	 *
	 * The GSPD method is also missing in that version, but both were
	 * added in the same version so it doesn't have to be probed separately.
	 */
	if (!acpi_has_method(data->tfan_handle, TUXI_TFAN_METHOD_GET_FAN_TEMP))
		return -ENODEV;

	/* Check fan count. Quit if no or too many fans exist. */
	ret = tuxi_eval_get(data, TUXI_TFAN_METHOD_GET_FAN_COUNT, &retval);
	if (ret || retval <= 0 || retval > TUXI_MAX_FAN_COUNT)
		return -ENODEV;

	data->fan_count = retval;

	/* Default to auto */
	ret = tuxi_eval_set_1(data, TUXI_TFAN_METHOD_SET_FAN_MODE, TUXI_TFAN_FAN_MODE_AUTO);
	if (ret)
		return -ENODEV;

	for (i = 0; i < data->fan_count; ++i) {
		ret = tuxi_eval_get_1(data, TUXI_TFAN_METHOD_GET_FAN_TYPE, i, &retval);
		if (ret)
			return ret;
		if (!in_range(retval, 0, ARRAY_SIZE(tuxi_fan_type_labels)))
			return -ENODEV;
		data->fan_types[i] = tuxi_fan_type_labels[retval];
	}

	/*
	 * Take care of serializing the shutdown order. This is particularly
	 * difficult because of the dependencies during init and shutdown.
	 * The shutdown order is:
	 * 1. Set the atomic teardown_active flag and enable auto
	 *    mode. This will prevent the safeguard and hwmon_writes from
	 *    writing to the TUXI interface while the shutdown procedure is
	 *    running.
	 * 2. Set the device to auto mode.
	 * 3. Cancel safeguard.
	 * 4. Remove HWMON device.
	 *
	 * The teardown_active flag is needed so that hwmon doesn't re-enable
	 * manual mode before being removed and for the safeguard to not
	 * access a removed HWMON device.
	 * Be careful adjusting this because it's easy to add rare race conditions.
	 */
	INIT_DELAYED_WORK(&data->sg_work, tuxi_sg_periodic_work);

	data->hwm_dev = devm_hwmon_device_register_with_info(&pdev->dev, "tuxedo_nbxx_acpi_tuxi",
							     data, &tuxi_hwminfo, NULL);

	if (IS_ERR(data->hwm_dev))
		return PTR_ERR(data->hwm_dev);

	return devm_add_action_or_reset(&pdev->dev, tuxi_start_teardown, data);
}

/* Platform driver */

static int tuxi_platform_probe(struct platform_device *pdev)
{
	struct tuxi_drv_data *data;
	struct acpi_device *acpi;
	acpi_status status;

	acpi = ACPI_COMPANION(&pdev->dev);
	if (!acpi)
		return -ENODEV;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->dev = &pdev->dev;

	/* Find subdevices. */
	status = acpi_get_handle(acpi->handle, TUXI_TFAN_HANDLE_PATH,
				 &data->tfan_handle);
	if (ACPI_FAILURE(status))
		return -ENODEV;

	platform_set_drvdata(pdev, data);

	return tuxi_hwmon_init(pdev);
}

static void tuxi_platform_shutdown(struct platform_device *pdev)
{
	struct tuxi_drv_data *data = platform_get_drvdata(pdev);

	tuxi_start_teardown(data);
}

static int tuxi_suspend(struct device *dev)
{
	struct tuxi_drv_data *data = dev_get_drvdata(dev);
	int ret;

	cancel_delayed_work_sync(&data->sg_work);
	guard(hwmon_lock)(data->hwm_dev);

	ret = tuxi_eval_set_1(data, TUXI_TFAN_METHOD_SET_FAN_MODE, TUXI_TFAN_FAN_MODE_AUTO);
	if (ret)
		tuxi_sg_bail_to_auto_mode(data);

	return 0;
}

static int tuxi_resume(struct device *dev)
{
	struct tuxi_drv_data *data;
	int ret, i;

	data = dev_get_drvdata(dev);
	guard(hwmon_lock)(data->hwm_dev);

	/* Restore state. */
	ret = tuxi_eval_set_1(data, TUXI_TFAN_METHOD_SET_FAN_MODE, data->fan_mode_is_manual);

	if (ret)
		tuxi_sg_bail_to_auto_mode(data);

	if (data->fan_mode_is_manual) {
		tuxi_sg_calc_min_duty(data);
		for (i = 0; i < data->fan_count; i++) {
			ret = tuxi_sg_write_duty(data, i, data->req_duty[i], true);
			if (ret) {
				dev_warn(data->dev, "Failed to restore pwm duty cycles\n");
				tuxi_sg_bail_to_auto_mode(data);
				break;
			}
		}

		schedule_delayed_work(&data->sg_work, msecs_to_jiffies(TUXI_SAFEGUARD_PERIOD));
	}

	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(tuxi_pm_ops, tuxi_suspend, tuxi_resume);

static struct platform_driver tuxi_platform_driver = {
	.driver = {
		.name = "tuxedo_nbxx_acpi_tuxi",
		.acpi_match_table = tuxi_acpi_device_ids,
		.pm = pm_sleep_ptr(&tuxi_pm_ops),
	},
	.probe = tuxi_platform_probe,
	.shutdown = tuxi_platform_shutdown,
};

module_platform_driver(tuxi_platform_driver);

MODULE_AUTHOR("Werner Sembach <wse@tuxedocomputers.com>");
MODULE_AUTHOR("Aaron Erhardt <aer@tuxedocomputers.com>");
MODULE_DESCRIPTION("Driver for TUXEDO ACPI interface");
MODULE_LICENSE("GPL");
