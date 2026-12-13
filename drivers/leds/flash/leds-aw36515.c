// SPDX-License-Identifier: GPL-2.0-only
/*
 * Awinic AW36515 dual flash LED controller
 *
 * Register programming is based on the downstream AW36515 driver,
 * Copyright (c) 2021 Oplus.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/led-class-flash.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <media/v4l2-flash-led-class.h>

#define AW36515_NUM_LEDS			2
#define AW36515_REG_ENABLE		0x01
#define AW36515_REG_FLASH_CURRENT	0x03
#define AW36515_REG_TORCH_CURRENT	0x05
#define AW36515_REG_TIMEOUT		0x08
#define AW36515_REG_FLAGS		0x0a

#define AW36515_MODE_TORCH		0x08
#define AW36515_MODE_FLASH		0x0c
#define AW36515_MODE_MASK		GENMASK(3, 2)
#define AW36515_OUTPUT_MASK		GENMASK(1, 0)
#define AW36515_TIMEOUT_MASK		GENMASK(4, 0)

#define AW36515_FLAG_TIMEOUT		BIT(0)
#define AW36515_FLAG_OVER_TEMP		BIT(2)
#define AW36515_FLAG_SHORT		GENMASK(5, 4)

#define AW36515_TORCH_MIN_UA		980U
#define AW36515_TORCH_STEP_UA		1960U
#define AW36515_TORCH_MAX_CODE		127U
#define AW36515_FLASH_MIN_UA		3910U
#define AW36515_FLASH_STEP_UA		7830U
#define AW36515_FLASH_MAX_CODE		255U
#define AW36515_TIMEOUT_STEP_US		200000U
#define AW36515_TIMEOUT_MAX_US		1600000U

struct aw36515;

struct aw36515_led {
	struct led_classdev_flash flash;
	struct aw36515 *chip;
	unsigned int index;
};

struct aw36515 {
	struct regmap *regmap;
	struct gpio_desc *enable_gpio;
	struct mutex lock;	/* serializes the register updates of both LEDs */
	struct aw36515_led leds[AW36515_NUM_LEDS];
};

static int aw36515_torch_set(struct led_classdev *cdev, enum led_brightness brightness)
{
	struct aw36515_led *led = container_of(cdev, struct aw36515_led, flash.led_cdev);
	struct aw36515 *chip = led->chip;
	unsigned int channel = BIT(led->index);
	unsigned int enabled, mask;
	int ret;

	guard(mutex)(&chip->lock);

	ret = regmap_read(chip->regmap, AW36515_REG_ENABLE, &enabled);
	if (ret)
		return ret;
	if ((enabled & AW36515_MODE_MASK) == AW36515_MODE_FLASH)
		return brightness ? -EBUSY : 0;

	mask = 0;
	if ((enabled & AW36515_MODE_MASK) == AW36515_MODE_TORCH)
		mask = enabled & AW36515_OUTPUT_MASK & ~channel;
	if (brightness) {
		ret = regmap_write(chip->regmap, AW36515_REG_TORCH_CURRENT + led->index,
				   brightness - 1);
		if (ret)
			return ret;
		mask |= channel;
	}

	return regmap_write(chip->regmap, AW36515_REG_ENABLE,
			    mask ? AW36515_MODE_TORCH | mask : 0);
}

static enum led_brightness aw36515_torch_get(struct led_classdev *cdev)
{
	struct aw36515_led *led = container_of(cdev, struct aw36515_led, flash.led_cdev);
	struct aw36515 *chip = led->chip;
	unsigned int enabled, code;
	int ret;

	guard(mutex)(&chip->lock);

	ret = regmap_read(chip->regmap, AW36515_REG_ENABLE, &enabled);
	if (ret)
		return ret;
	if ((enabled & AW36515_MODE_MASK) != AW36515_MODE_TORCH ||
	    !(enabled & BIT(led->index)))
		return LED_OFF;

	ret = regmap_read(chip->regmap, AW36515_REG_TORCH_CURRENT + led->index, &code);
	return ret ? ret : (int)(code & AW36515_TORCH_MAX_CODE) + 1;
}

static int aw36515_strobe_set(struct led_classdev_flash *flash, bool enable)
{
	struct aw36515_led *led = container_of(flash, struct aw36515_led, flash);
	struct aw36515 *chip = led->chip;
	unsigned int enabled, mode, timeout_us, timeout_code, current_code;
	int ret;

	guard(mutex)(&chip->lock);

	ret = regmap_read(chip->regmap, AW36515_REG_ENABLE, &enabled);
	if (ret)
		return ret;
	mode = enabled & AW36515_MODE_MASK;
	if (enable && mode)
		return -EBUSY;
	if (!enable && (mode != AW36515_MODE_FLASH || !(enabled & BIT(led->index))))
		return 0;

	/* Timeout clears the mode bits and leaves the channel selection latched. */
	ret = regmap_write(chip->regmap, AW36515_REG_ENABLE, 0);
	if (ret || !enable)
		return ret;

	timeout_us = flash->timeout.val;
	timeout_code = 0x07 + timeout_us / AW36515_TIMEOUT_STEP_US;
	if (timeout_us == AW36515_TIMEOUT_STEP_US)
		timeout_code = 0x04;
	ret = regmap_update_bits(chip->regmap, AW36515_REG_TIMEOUT,
				 AW36515_TIMEOUT_MASK, timeout_code);
	if (ret)
		return ret;

	current_code = (flash->brightness.val - AW36515_FLASH_MIN_UA) /
		       AW36515_FLASH_STEP_UA;
	ret = regmap_write(chip->regmap, AW36515_REG_FLASH_CURRENT + led->index, current_code);
	if (ret)
		return ret;

	return regmap_write(chip->regmap, AW36515_REG_ENABLE,
			    AW36515_MODE_FLASH | BIT(led->index));
}

static int aw36515_strobe_get(struct led_classdev_flash *flash, bool *state)
{
	struct aw36515_led *led = container_of(flash, struct aw36515_led, flash);
	struct aw36515 *chip = led->chip;
	unsigned int enabled;
	int ret;

	guard(mutex)(&chip->lock);

	ret = regmap_read(chip->regmap, AW36515_REG_ENABLE, &enabled);
	if (ret)
		return ret;
	*state = (enabled & AW36515_MODE_MASK) == AW36515_MODE_FLASH &&
		 enabled & BIT(led->index);
	return 0;
}

static int aw36515_fault_get(struct led_classdev_flash *flash, u32 *fault)
{
	struct aw36515_led *led = container_of(flash, struct aw36515_led, flash);
	struct aw36515 *chip = led->chip;
	unsigned int flags;
	int ret;

	guard(mutex)(&chip->lock);

	ret = regmap_read(chip->regmap, AW36515_REG_FLAGS, &flags);
	if (ret)
		return ret;

	*fault = 0;
	if (flags & AW36515_FLAG_TIMEOUT)
		*fault |= LED_FAULT_TIMEOUT;
	if (flags & AW36515_FLAG_OVER_TEMP)
		*fault |= LED_FAULT_OVER_TEMPERATURE;
	if (flags & AW36515_FLAG_SHORT)
		*fault |= LED_FAULT_SHORT_CIRCUIT;

	return 0;
}

/* The LED class stores the requested settings. Apply them when firing. */
static int aw36515_pulse_setting(struct led_classdev_flash *flash, u32 value)
{
	return 0;
}

static const struct led_flash_ops aw36515_flash_ops = {
	.flash_brightness_set = aw36515_pulse_setting,
	.timeout_set = aw36515_pulse_setting,
	.strobe_set = aw36515_strobe_set,
	.strobe_get = aw36515_strobe_get,
	.fault_get = aw36515_fault_get,
};

static const struct v4l2_flash_ops aw36515_v4l2_ops;

static void aw36515_release_v4l2(void *flash)
{
	v4l2_flash_release(flash);
}

static int aw36515_register_led(struct device *dev, struct aw36515_led *led,
				struct fwnode_handle *child)
{
	struct led_init_data init_data = { .fwnode = child };
	struct v4l2_flash_config config = {};
	struct led_classdev_flash *flash = &led->flash;
	struct led_classdev *cdev = &flash->led_cdev;
	struct v4l2_flash *v4l2_flash;
	u32 torch_ua, flash_ua, timeout_us;
	unsigned int torch_code, flash_code;
	int ret;

	if (fwnode_property_read_u32(child, "led-max-microamp", &torch_ua) ||
	    fwnode_property_read_u32(child, "flash-max-microamp", &flash_ua) ||
	    fwnode_property_read_u32(child, "flash-max-timeout-us", &timeout_us) ||
	    torch_ua < AW36515_TORCH_MIN_UA || flash_ua < AW36515_FLASH_MIN_UA ||
	    timeout_us < AW36515_TIMEOUT_STEP_US)
		return dev_err_probe(dev, -EINVAL, "invalid limits for LED %u\n", led->index);

	torch_code = min((torch_ua - AW36515_TORCH_MIN_UA) / AW36515_TORCH_STEP_UA,
			 AW36515_TORCH_MAX_CODE);
	flash_code = min((flash_ua - AW36515_FLASH_MIN_UA) / AW36515_FLASH_STEP_UA,
			 AW36515_FLASH_MAX_CODE);
	flash_ua = AW36515_FLASH_MIN_UA + flash_code * AW36515_FLASH_STEP_UA;
	timeout_us = rounddown(min(timeout_us, AW36515_TIMEOUT_MAX_US),
			       AW36515_TIMEOUT_STEP_US);

	cdev->max_brightness = torch_code + 1;
	cdev->brightness_set_blocking = aw36515_torch_set;
	cdev->brightness_get = aw36515_torch_get;
	cdev->flags = LED_DEV_CAP_FLASH | LED_CORE_SUSPENDRESUME;
	flash->brightness = (struct led_flash_setting) {
		.min = AW36515_FLASH_MIN_UA, .max = flash_ua,
		.step = AW36515_FLASH_STEP_UA, .val = flash_ua,
	};
	flash->timeout = (struct led_flash_setting) {
		.min = AW36515_TIMEOUT_STEP_US, .max = timeout_us,
		.step = AW36515_TIMEOUT_STEP_US, .val = AW36515_TIMEOUT_STEP_US,
	};
	flash->ops = &aw36515_flash_ops;

	ret = devm_led_classdev_flash_register_ext(dev, flash, &init_data);
	if (ret)
		return ret;

	strscpy(config.dev_name, dev_name(cdev->dev));
	torch_ua = AW36515_TORCH_MIN_UA + torch_code * AW36515_TORCH_STEP_UA;
	config.intensity = (struct led_flash_setting) {
		.min = AW36515_TORCH_MIN_UA, .max = torch_ua,
		.step = AW36515_TORCH_STEP_UA, .val = torch_ua,
	};
	config.flash_faults = LED_FAULT_TIMEOUT | LED_FAULT_OVER_TEMPERATURE |
			      LED_FAULT_SHORT_CIRCUIT;
	v4l2_flash = v4l2_flash_init(dev, child, flash, &aw36515_v4l2_ops, &config);
	if (IS_ERR(v4l2_flash))
		return PTR_ERR(v4l2_flash);

	return devm_add_action_or_reset(dev, aw36515_release_v4l2, v4l2_flash);
}

static void aw36515_power_off(void *data)
{
	struct aw36515 *chip = data;

	guard(mutex)(&chip->lock);

	gpiod_set_value_cansleep(chip->enable_gpio, 0);
}

static int aw36515_power_on(struct aw36515 *chip)
{
	int ret;

	gpiod_set_value_cansleep(chip->enable_gpio, 1);
	fsleep(1000);
	ret = regmap_write(chip->regmap, AW36515_REG_ENABLE, 0);
	if (ret)
		gpiod_set_value_cansleep(chip->enable_gpio, 0);

	return ret;
}

static const struct regmap_config aw36515_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x0f,
};

static int aw36515_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct aw36515 *chip;
	unsigned int seen = 0;
	int ret;

	chip = devm_kzalloc_obj(dev, *chip);
	if (!chip)
		return -ENOMEM;

	mutex_init(&chip->lock);
	chip->regmap = devm_regmap_init_i2c(client, &aw36515_regmap_config);
	if (IS_ERR(chip->regmap))
		return PTR_ERR(chip->regmap);

	chip->enable_gpio = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(chip->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(chip->enable_gpio), "failed to get HWEN\n");

	ret = aw36515_power_on(chip);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize the flash controller\n");
	ret = devm_add_action_or_reset(dev, aw36515_power_off, chip);
	if (ret)
		return ret;

	device_for_each_child_node_scoped(dev, child) {
		unsigned int index;

		ret = fwnode_property_read_u32(child, "reg", &index);
		if (ret || index >= AW36515_NUM_LEDS || (seen & BIT(index)))
			return dev_err_probe(dev, -EINVAL, "invalid LED index\n");

		chip->leds[index].chip = chip;
		chip->leds[index].index = index;
		ret = aw36515_register_led(dev, &chip->leds[index], child);
		if (ret)
			return ret;
		seen |= BIT(index);
	}

	if (!seen)
		return dev_err_probe(dev, -EINVAL, "no flash LEDs described\n");

	i2c_set_clientdata(client, chip);
	return 0;
}

static int aw36515_suspend(struct device *dev)
{
	aw36515_power_off(dev_get_drvdata(dev));
	return 0;
}

static int aw36515_resume(struct device *dev)
{
	return aw36515_power_on(dev_get_drvdata(dev));
}

static DEFINE_SIMPLE_DEV_PM_OPS(aw36515_pm_ops, aw36515_suspend, aw36515_resume);

static void aw36515_shutdown(struct i2c_client *client)
{
	aw36515_power_off(i2c_get_clientdata(client));
}

static const struct of_device_id aw36515_of_match[] = {
	{ .compatible = "awinic,aw36515" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw36515_of_match);

static struct i2c_driver aw36515_driver = {
	.driver = {
		.name = "aw36515",
		.of_match_table = aw36515_of_match,
		.pm = pm_sleep_ptr(&aw36515_pm_ops),
	},
	.probe = aw36515_probe,
	.shutdown = aw36515_shutdown,
};
module_i2c_driver(aw36515_driver);

MODULE_DESCRIPTION("Awinic AW36515 dual flash LED controller");
MODULE_LICENSE("GPL");
