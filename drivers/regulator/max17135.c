// SPDX-License-Identifier: GPL-2.0-only
//
// Maxim MAX17135 power management IC for E-paper displays
//
// Copyright (C) 2026 Michiel van Beers
//
// Datasheet:
// https://www.analog.com/media/en/technical-documentation/data-sheets/MAX17135.pdf

#include <linux/array_size.h>
#include <linux/auxiliary_bus.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/max17135.h>
#include <linux/types.h>

#define MAX17135_REG_TEMP_EXT		0x00	/* 16 bit, word read only */
#define MAX17135_REG_CONFIG		0x01
#define MAX17135_REG_TEMP_INT		0x04	/* 16 bit, word read only */
#define MAX17135_REG_STATUS		0x05
#define MAX17135_REG_ID			0x07
#define MAX17135_REG_DVR		0x08
#define MAX17135_REG_ENABLE		0x09
#define MAX17135_REG_FAULT		0x0a
#define MAX17135_REG_HVINP		0x0b
#define MAX17135_REG_CONV_RATE		0x0f
#define MAX17135_REG_T1			0x10
#define MAX17135_REG_T5			0x14
#define MAX17135_REG_T8			0x17

#define MAX17135_CONFIG_SHUTDOWN	BIT(0)
#define MAX17135_ENABLE_EN		BIT(0)
#define MAX17135_ENABLE_CEN		BIT(1)
#define MAX17135_FAULT_MASK		GENMASK(6, 0)

#define MAX17135_ID			0x4d
/* What DVR holds until a VCOM is set: the register reset value, the NVM preset */
#define MAX17135_DVR_POR		0xff
#define MAX17135_DVR_FACTORY		0x7f

#define MAX17135_NUM_DELAYS		4
#define MAX17135_STARTUP_MS		10
/*
 * Typical worst case: two 5 ms converter soft starts, t1-t4 of up to 255 ms
 * and a 10 ms rail soft start.
 */
#define MAX17135_POK_TIMEOUT_MS		400
#define MAX17135_OFF_MARGIN_MS		5

struct max17135 {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *pok_gpio;
	struct gpio_desc *en_gpio;
	struct gpio_desc *cen_gpio;
	struct completion pok_done;
	int pok_irq;
	u32 up_delays[MAX17135_NUM_DELAYS];
	u32 down_delays[MAX17135_NUM_DELAYS];
	bool has_up_delays;
	bool has_down_delays;
	unsigned int off_delay_ms;
	/* What was on when the system went to sleep */
	bool suspend_en;
	bool suspend_cen;
};

/*
 * 0x0b (HVINP) sets the level of the display rails and 0x0c (PCR) burns the
 * non-volatile memory, which survives only a few writes. Neither is ever
 * written.
 */
static const struct regmap_range max17135_wr_ranges[] = {
	regmap_reg_range(MAX17135_REG_CONFIG, MAX17135_REG_CONFIG),
	regmap_reg_range(MAX17135_REG_DVR, MAX17135_REG_ENABLE),
	regmap_reg_range(MAX17135_REG_T1, MAX17135_REG_T8),
};

static const struct regmap_access_table max17135_wr_table = {
	.yes_ranges = max17135_wr_ranges,
	.n_yes_ranges = ARRAY_SIZE(max17135_wr_ranges),
};

/*
 * The temperature registers 0x00 and 0x04 are 16 bits wide. A byte read of
 * them can leave the chip holding SDA low, so they are kept out of the regmap
 * and are only read by max17135_read_temp(). 0x0c is write only.
 */
static const struct regmap_range max17135_rd_ranges[] = {
	regmap_reg_range(MAX17135_REG_CONFIG, MAX17135_REG_CONFIG),
	regmap_reg_range(MAX17135_REG_STATUS, MAX17135_REG_HVINP),
	regmap_reg_range(MAX17135_REG_CONV_RATE, MAX17135_REG_T8),
};

static const struct regmap_access_table max17135_rd_table = {
	.yes_ranges = max17135_rd_ranges,
	.n_yes_ranges = ARRAY_SIZE(max17135_rd_ranges),
};

/*
 * The chip clears the Enable register on a fault and the shutdown bit in
 * the Configuration register at power-up, so both are read from the chip.
 */
static bool max17135_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MAX17135_REG_CONFIG:
	case MAX17135_REG_STATUS:
	case MAX17135_REG_ENABLE:
	case MAX17135_REG_FAULT:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config max17135_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = MAX17135_REG_T8,
	.wr_table = &max17135_wr_table,
	.rd_table = &max17135_rd_table,
	/* The datasheet only describes transfers of one register. */
	.use_single_read = true,
	.use_single_write = true,
	.volatile_reg = max17135_volatile_reg,
	.cache_type = REGCACHE_MAPLE,
};

/**
 * max17135_read_temp() - read one of the temperature channels
 * @dev: the I2C device of the MAX17135
 * @channel: internal sensor or external diode
 * @millicelsius: result
 *
 * Return: 0 on success, a negative errno otherwise.
 */
int max17135_read_temp(struct device *dev,
		       enum max17135_temp_channel channel,
		       long *millicelsius)
{
	struct i2c_client *client = to_i2c_client(dev);
	u8 reg = channel == MAX17135_TEMP_EXTERNAL ?
		 MAX17135_REG_TEMP_EXT : MAX17135_REG_TEMP_INT;
	int ret;

	ret = i2c_smbus_read_word_swapped(client, reg);
	if (ret < 0)
		return ret;

	/* 9 bits, two's complement, in D15..D7; 0.5 degrees per step */
	*millicelsius = sign_extend32(ret >> 7, 8) * 500;

	return 0;
}
EXPORT_SYMBOL_NS_GPL(max17135_read_temp, "MAX17135");

/*
 * The chip ORs each pin with its bit in the Enable register, so off means
 * both off. The pins are requested as found and may still be inputs.
 */
static int max17135_set_en(struct max17135 *ddata, bool on)
{
	int ret;

	if (ddata->en_gpio) {
		ret = gpiod_direction_output(ddata->en_gpio, on);
		if (ret || on)
			return ret;
	}

	return regmap_update_bits(ddata->regmap, MAX17135_REG_ENABLE,
				  MAX17135_ENABLE_EN,
				  on ? MAX17135_ENABLE_EN : 0);
}

static int max17135_set_cen(struct max17135 *ddata, bool on)
{
	int ret;

	if (ddata->cen_gpio) {
		ret = gpiod_direction_output(ddata->cen_gpio, on);
		if (ret || on)
			return ret;
	}

	return regmap_update_bits(ddata->regmap, MAX17135_REG_ENABLE,
				  MAX17135_ENABLE_CEN,
				  on ? MAX17135_ENABLE_CEN : 0);
}

static int max17135_get_cen(struct max17135 *ddata)
{
	unsigned int val;
	int ret;

	if (ddata->cen_gpio) {
		ret = gpiod_get_value_cansleep(ddata->cen_gpio);
		if (ret)
			return ret;
	}

	ret = regmap_read(ddata->regmap, MAX17135_REG_ENABLE, &val);
	if (ret)
		return ret;

	return !!(val & MAX17135_ENABLE_CEN);
}

/* Switch everything off and wait for the power-down sequence to end. */
static void max17135_power_off(struct max17135 *ddata)
{
	max17135_set_cen(ddata, false);
	max17135_set_en(ddata, false);
	msleep(ddata->off_delay_ms);
}

static irqreturn_t max17135_pok_handler(int irq, void *dev_id)
{
	struct max17135 *ddata = dev_id;

	complete(&ddata->pok_done);

	return IRQ_HANDLED;
}

/* An edge on POK only ends the sleep; the level of POK decides. */
static int max17135_wait_pok(struct max17135 *ddata)
{
	unsigned long end = jiffies + msecs_to_jiffies(MAX17135_POK_TIMEOUT_MS);
	unsigned long now;
	int ret;

	for (;;) {
		ret = gpiod_get_value_cansleep(ddata->pok_gpio);
		if (ret < 0)
			return ret;
		if (ret)
			return 0;

		now = jiffies;
		if (time_after_eq(now, end))
			return -ETIMEDOUT;

		wait_for_completion_timeout(&ddata->pok_done, end - now);
	}
}

static int max17135_rails_on(struct max17135 *ddata)
{
	unsigned int fault;
	int ret;

	ret = regmap_read(ddata->regmap, MAX17135_REG_FAULT, &fault);
	if (ret)
		return ret;

	/* A latched fault is only cleared by cycling VDD. */
	if (fault & MAX17135_FAULT_MASK) {
		dev_err(ddata->dev, "fault 0x%02lx latched, rails stay off\n",
			fault & MAX17135_FAULT_MASK);
		return -EIO;
	}

	/* Let the handler of an earlier edge finish before the wait is armed. */
	synchronize_irq(ddata->pok_irq);
	reinit_completion(&ddata->pok_done);

	ret = max17135_set_en(ddata, true);
	if (ret)
		goto err_off;

	ret = max17135_wait_pok(ddata);
	if (ret == -ETIMEDOUT) {
		/* On a fault the chip switches itself off and says why. */
		if (!regmap_read(ddata->regmap, MAX17135_REG_FAULT, &fault))
			dev_err(ddata->dev, "no power good, fault 0x%02lx\n",
				fault & MAX17135_FAULT_MASK);
	}
	if (ret)
		goto err_off;

	return 0;

err_off:
	/* Never leave the high voltage half on. */
	max17135_power_off(ddata);
	return ret;
}

static int max17135_vposneg_enable(struct regulator_dev *rdev)
{
	return max17135_rails_on(rdev_get_drvdata(rdev));
}

static int max17135_vposneg_disable(struct regulator_dev *rdev)
{
	struct max17135 *ddata = rdev_get_drvdata(rdev);
	int ret;

	ret = max17135_set_en(ddata, false);
	if (ret)
		return ret;

	msleep(ddata->off_delay_ms);

	return 0;
}

static int max17135_vposneg_is_enabled(struct regulator_dev *rdev)
{
	struct max17135 *ddata = rdev_get_drvdata(rdev);

	return gpiod_get_value_cansleep(ddata->pok_gpio);
}

static const struct regulator_ops max17135_vposneg_ops = {
	.enable = max17135_vposneg_enable,
	.disable = max17135_vposneg_disable,
	.is_enabled = max17135_vposneg_is_enabled,
};

/*
 * VCOM is enabled with the value that DVR holds: the preset from the NVM,
 * or the voltage that the DT or a consumer has set. It is not checked.
 */
static int max17135_vcom_enable(struct regulator_dev *rdev)
{
	return max17135_set_cen(rdev_get_drvdata(rdev), true);
}

static int max17135_vcom_disable(struct regulator_dev *rdev)
{
	return max17135_set_cen(rdev_get_drvdata(rdev), false);
}

static int max17135_vcom_is_enabled(struct regulator_dev *rdev)
{
	return max17135_get_cen(rdev_get_drvdata(rdev));
}

static const struct regulator_ops max17135_vcom_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.enable = max17135_vcom_enable,
	.disable = max17135_vcom_disable,
	.is_enabled = max17135_vcom_is_enabled,
};

static const struct regulator_desc max17135_vposneg_desc = {
	.name = "vposneg",
	.of_match = "vposneg",
	.regulators_node = "regulators",
	.id = 0,
	.ops = &max17135_vposneg_ops,
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
};

/* VCOM is negative; it is exposed as its magnitude, 0.5 V to 3.05 V. */
static const struct regulator_desc max17135_vcom_desc = {
	.name = "vcom",
	.of_match = "vcom",
	.regulators_node = "regulators",
	.supply_name = "vposneg",
	.id = 1,
	.ops = &max17135_vcom_ops,
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.n_voltages = 256,
	.min_uV = 500000,
	.uV_step = 10000,
	.vsel_reg = MAX17135_REG_DVR,
	.vsel_mask = 0xff,
};

static int max17135_read_delays(struct max17135 *ddata, const char *prop,
				u32 *delays, bool *present)
{
	int ret, i;

	if (!device_property_present(ddata->dev, prop))
		return 0;

	ret = device_property_read_u32_array(ddata->dev, prop, delays,
					     MAX17135_NUM_DELAYS);
	if (ret)
		return ret;

	for (i = 0; i < MAX17135_NUM_DELAYS; i++)
		if (delays[i] > 255)
			return -EINVAL;

	*present = true;

	return 0;
}

/* The timing registers are volatile; the preset in the NVM is not touched. */
static int max17135_write_delays(struct max17135 *ddata)
{
	int ret, i;

	for (i = 0; i < MAX17135_NUM_DELAYS; i++) {
		if (ddata->has_up_delays) {
			ret = regmap_write(ddata->regmap, MAX17135_REG_T1 + i,
					   ddata->up_delays[i]);
			if (ret)
				return ret;
		}

		if (ddata->has_down_delays) {
			ret = regmap_write(ddata->regmap, MAX17135_REG_T5 + i,
					   ddata->down_delays[i]);
			if (ret)
				return ret;
		}
	}

	return 0;
}

static int max17135_read_off_delay(struct max17135 *ddata)
{
	unsigned int val, longest = 0;
	int ret, i;

	/* All eight are read, so that the cache can restore them on resume. */
	for (i = 0; i < 2 * MAX17135_NUM_DELAYS; i++) {
		ret = regmap_read(ddata->regmap, MAX17135_REG_T1 + i, &val);
		if (ret)
			return ret;

		/* t5 to t8 are the power-down delays */
		if (i >= MAX17135_NUM_DELAYS)
			longest = max(longest, val);
	}

	ddata->off_delay_ms = longest + MAX17135_OFF_MARGIN_MS;

	return 0;
}

static int max17135_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct regulator_config config = { };
	struct auxiliary_device *adev;
	struct regulator_dev *rdev;
	struct max17135 *ddata;
	unsigned long irq_flags;
	unsigned int val;
	int id, irq, ret;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_READ_WORD_DATA))
		return -ENODEV;

	ddata = devm_kzalloc_obj(dev, *ddata);
	if (!ddata)
		return -ENOMEM;

	ddata->dev = dev;
	init_completion(&ddata->pok_done);
	i2c_set_clientdata(client, ddata);

	ddata->regmap = devm_regmap_init_i2c(client, &max17135_regmap_config);
	if (IS_ERR(ddata->regmap))
		return dev_err_probe(dev, PTR_ERR(ddata->regmap),
				     "failed to init regmap\n");

	ddata->pok_gpio = devm_gpiod_get(dev, "pwr-good", GPIOD_IN);
	if (IS_ERR(ddata->pok_gpio))
		return dev_err_probe(dev, PTR_ERR(ddata->pok_gpio),
				     "failed to get pwr-good gpio\n");

	ddata->en_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_ASIS);
	if (IS_ERR(ddata->en_gpio))
		return dev_err_probe(dev, PTR_ERR(ddata->en_gpio),
				     "failed to get enable gpio\n");

	ddata->cen_gpio = devm_gpiod_get_optional(dev, "vcom-ctrl",
						  GPIOD_ASIS);
	if (IS_ERR(ddata->cen_gpio))
		return dev_err_probe(dev, PTR_ERR(ddata->cen_gpio),
				     "failed to get vcom-ctrl gpio\n");

	ret = max17135_read_delays(ddata, "maxim,power-up-delays-ms",
				   ddata->up_delays, &ddata->has_up_delays);
	if (ret)
		return dev_err_probe(dev, ret, "invalid power-up delays\n");

	ret = max17135_read_delays(ddata, "maxim,power-down-delays-ms",
				   ddata->down_delays, &ddata->has_down_delays);
	if (ret)
		return dev_err_probe(dev, ret, "invalid power-down delays\n");

	ret = devm_regulator_get_enable(dev, "vin");
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable vin\n");

	ret = devm_regulator_get_enable(dev, "vinn");
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable vinn\n");

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable vdd\n");

	/* The datasheet gives no start-up time; 10 ms is ample in practice. */
	msleep(MAX17135_STARTUP_MS);

	ret = regmap_read(ddata->regmap, MAX17135_REG_ID, &val);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read the ID\n");
	if (val != MAX17135_ID)
		return dev_err_probe(dev, -ENODEV, "unexpected ID 0x%02x\n",
				     val);

	/* Still set if the system restarted while it was suspended. */
	ret = regmap_clear_bits(ddata->regmap, MAX17135_REG_CONFIG,
				MAX17135_CONFIG_SHUTDOWN);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to start the temperature sensor\n");

	ret = max17135_write_delays(ddata);
	if (ret)
		return dev_err_probe(dev, ret, "failed to write delays\n");

	ret = max17135_read_off_delay(ddata);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read delays\n");

	irq = gpiod_to_irq(ddata->pok_gpio);
	if (irq < 0)
		return dev_err_probe(dev, irq, "failed to get pwr-good irq\n");

	ddata->pok_irq = irq;

	/* Wake up on the edge that means power good. */
	if (gpiod_is_active_low(ddata->pok_gpio))
		irq_flags = IRQF_TRIGGER_FALLING;
	else
		irq_flags = IRQF_TRIGGER_RISING;

	ret = devm_request_threaded_irq(dev, irq, NULL, max17135_pok_handler,
					irq_flags | IRQF_ONESHOT,
					"max17135-pok", ddata);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request irq\n");

	config.dev = dev;
	config.driver_data = ddata;
	config.regmap = ddata->regmap;

	rdev = devm_regulator_register(dev, &max17135_vposneg_desc, &config);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev),
				     "failed to register vposneg\n");

	rdev = devm_regulator_register(dev, &max17135_vcom_desc, &config);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev),
				     "failed to register vcom\n");

	/* After vcom is registered: the core has applied a DT voltage by now. */
	ret = regmap_read(ddata->regmap, MAX17135_REG_DVR, &val);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read VCOM\n");

	if (val == MAX17135_DVR_POR || val == MAX17135_DVR_FACTORY)
		dev_warn(dev, "VCOM is at a chip default\n");

	/* Last, so that it is removed first: the hwmon driver uses our I2C. */
	id = (client->adapter->nr << 10) | client->addr;
	adev = __devm_auxiliary_device_create(dev, KBUILD_MODNAME, "hwmon",
					      NULL, id);
	if (!adev)
		return dev_err_probe(dev, -ENODEV,
				     "failed to create hwmon device\n");

	return 0;
}

static int max17135_suspend(struct device *dev)
{
	struct max17135 *ddata = dev_get_drvdata(dev);
	int ret;

	ret = gpiod_get_value_cansleep(ddata->pok_gpio);
	if (ret < 0)
		return ret;

	ddata->suspend_en = ret;

	ret = max17135_get_cen(ddata);
	if (ret < 0)
		return ret;

	ddata->suspend_cen = ret;

	/*
	 * This only stops the temperature sensor. The chip clears the bit at
	 * power-up, which tells max17135_resume() whether it lost power.
	 */
	return regmap_set_bits(ddata->regmap, MAX17135_REG_CONFIG,
			       MAX17135_CONFIG_SHUTDOWN);
}

/* The chip lost power: restore the registers, then what was switched on. */
static int max17135_restore(struct device *dev)
{
	struct max17135 *ddata = dev_get_drvdata(dev);
	int ret;

	regcache_mark_dirty(ddata->regmap);
	ret = regcache_sync(ddata->regmap);
	if (ret)
		return ret;

	ret = regmap_clear_bits(ddata->regmap, MAX17135_REG_CONFIG,
				MAX17135_CONFIG_SHUTDOWN);
	if (ret)
		return ret;

	if (ddata->suspend_en) {
		/* An EN pin that stayed high gives the chip no rising edge. */
		max17135_power_off(ddata);

		ret = max17135_rails_on(ddata);
		if (ret)
			return ret;
	}

	if (ddata->suspend_cen)
		return max17135_set_cen(ddata, true);

	return 0;
}

static int max17135_resume(struct device *dev)
{
	struct max17135 *ddata = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	ret = regmap_read(ddata->regmap, MAX17135_REG_CONFIG, &val);
	if (ret)
		return ret;

	/* Still set: the chip kept power and with it all of its state. */
	if (val & MAX17135_CONFIG_SHUTDOWN)
		return regmap_clear_bits(ddata->regmap, MAX17135_REG_CONFIG,
					 MAX17135_CONFIG_SHUTDOWN);

	return max17135_restore(dev);
}

/*
 * After hibernation the chip has normally lost power, but the kernel that
 * loaded the image has set the shutdown bit again. So restore does not look
 * at the bit.
 */
static const struct dev_pm_ops max17135_pm_ops = {
	.suspend = max17135_suspend,
	.resume = max17135_resume,
	.freeze = max17135_suspend,
	.thaw = max17135_resume,
	.poweroff = max17135_suspend,
	.restore = max17135_restore,
};

static const struct of_device_id max17135_of_match[] = {
	{ .compatible = "maxim,max17135" },
	{ }
};
MODULE_DEVICE_TABLE(of, max17135_of_match);

static struct i2c_driver max17135_driver = {
	.driver = {
		.name = "max17135",
		.of_match_table = max17135_of_match,
		.pm = pm_sleep_ptr(&max17135_pm_ops),
	},
	.probe = max17135_probe,
};
module_i2c_driver(max17135_driver);

MODULE_AUTHOR("Michiel van Beers <michielvanbeers@gmail.com>");
MODULE_DESCRIPTION("Maxim MAX17135 E-paper display PMIC driver");
MODULE_LICENSE("GPL");
