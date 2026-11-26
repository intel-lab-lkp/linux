// SPDX-License-Identifier: GPL-2.0-only
/*
 * FXL6408 GPIO driver
 *
 * Copyright 2023 Toradex
 *
 * Author: Emanuele Ghidoli <emanuele.ghidoli@toradex.com>
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/regmap.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#define FXL6408_REG_DEVICE_ID		0x01
#define FXL6408_MF_FAIRCHILD		0b101
#define FXL6408_MF_SHIFT		5

/* Bits set here indicate that the GPIO is an output. */
#define FXL6408_REG_IO_DIR		0x03

/*
 * Bits set here, when the corresponding bit of IO_DIR is set, drive
 * the output high instead of low.
 */
#define FXL6408_REG_OUTPUT		0x05

/* Bits here make the output High-Z, instead of the OUTPUT value. */
#define FXL6408_REG_OUTPUT_HIGH_Z	0x07

/*
 * Bits here define the expected input state of the GPIO.
 * INT_STS bits are set when the input transitions away from this value.
 */
#define FXL6408_REG_INPUT_DEFAULT_STATE	0x09

/* Bits here enable either pull-up or pull-down according to FXL6408_REG_PULL_UP. */
#define FXL6408_REG_PULL_ENABLE		0x0b

/* Bits set here (when PULL_ENABLE is set) select pull-up instead of pull-down. */
#define FXL6408_REG_PULL_UP		0x0d

/* Returns the current status (1 = HIGH) of the input pins. */
#define FXL6408_REG_INPUT_STATUS	0x0f

/* Bits set here mask (disable) interrupts from the corresponding input pins. */
#define FXL6408_REG_INT_MASK		0x11

/*
 * Return the current interrupt status
 * This bit is HIGH if input GPIO != default state (register 09h).
 * The flag is cleared after being read (bit returns to 0).
 * The input must go back to default state and change again before this flag is raised again.
 */
#define FXL6408_REG_INT_STS		0x13

#define FXL6408_NGPIO			8

static const struct regmap_range rd_range[] = {
	{ FXL6408_REG_DEVICE_ID, FXL6408_REG_DEVICE_ID },
	{ FXL6408_REG_IO_DIR, FXL6408_REG_IO_DIR },
	{ FXL6408_REG_OUTPUT, FXL6408_REG_OUTPUT },
	{ FXL6408_REG_OUTPUT_HIGH_Z, FXL6408_REG_OUTPUT_HIGH_Z },
	{ FXL6408_REG_INPUT_DEFAULT_STATE, FXL6408_REG_INPUT_DEFAULT_STATE },
	{ FXL6408_REG_PULL_ENABLE, FXL6408_REG_PULL_ENABLE },
	{ FXL6408_REG_PULL_UP, FXL6408_REG_PULL_UP },
	{ FXL6408_REG_INPUT_STATUS, FXL6408_REG_INPUT_STATUS },
	{ FXL6408_REG_INT_MASK, FXL6408_REG_INT_MASK },
	{ FXL6408_REG_INT_STS, FXL6408_REG_INT_STS },
};

static const struct regmap_range wr_range[] = {
	{ FXL6408_REG_DEVICE_ID, FXL6408_REG_DEVICE_ID },
	{ FXL6408_REG_IO_DIR, FXL6408_REG_IO_DIR },
	{ FXL6408_REG_OUTPUT, FXL6408_REG_OUTPUT },
	{ FXL6408_REG_OUTPUT_HIGH_Z, FXL6408_REG_OUTPUT_HIGH_Z },
	{ FXL6408_REG_INPUT_DEFAULT_STATE, FXL6408_REG_INPUT_DEFAULT_STATE },
	{ FXL6408_REG_PULL_ENABLE, FXL6408_REG_PULL_ENABLE },
	{ FXL6408_REG_PULL_UP, FXL6408_REG_PULL_UP },
	{ FXL6408_REG_INT_MASK, FXL6408_REG_INT_MASK },
};

static const struct regmap_range volatile_range[] = {
	{ FXL6408_REG_DEVICE_ID, FXL6408_REG_DEVICE_ID },
	{ FXL6408_REG_INPUT_STATUS, FXL6408_REG_INPUT_STATUS },
	{ FXL6408_REG_INT_STS, FXL6408_REG_INT_STS },
};

static const struct regmap_range precious_range[] = {
	{ FXL6408_REG_DEVICE_ID, FXL6408_REG_DEVICE_ID },
	{ FXL6408_REG_INT_STS, FXL6408_REG_INT_STS },
};

static const struct regmap_access_table rd_table = {
	.yes_ranges = rd_range,
	.n_yes_ranges = ARRAY_SIZE(rd_range),
};

static const struct regmap_access_table wr_table = {
	.yes_ranges = wr_range,
	.n_yes_ranges = ARRAY_SIZE(wr_range),
};

static const struct regmap_access_table volatile_table = {
	.yes_ranges = volatile_range,
	.n_yes_ranges = ARRAY_SIZE(volatile_range),
};

static const struct regmap_access_table precious_table = {
	.yes_ranges = precious_range,
	.n_yes_ranges = ARRAY_SIZE(precious_range),
};

static const struct regmap_config regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.use_single_read = true,
	.use_single_write = true,

	.max_register = FXL6408_REG_INT_STS,
	.wr_table = &wr_table,
	.rd_table = &rd_table,
	.volatile_table = &volatile_table,
	.precious_table = &precious_table,

	.cache_type = REGCACHE_MAPLE,
	.num_reg_defaults_raw = FXL6408_REG_INT_STS + 1,
};

static const unsigned int fxl6408_irq_config_base[] = {
	FXL6408_REG_INPUT_DEFAULT_STATE,
};

#define FXL6408_REGMAP_IRQ(_n)						\
	[_n] = {							\
		.mask = BIT(_n),					\
		.type = {						\
			.types_supported = IRQ_TYPE_SENSE_MASK,		\
		},							\
	}

static const struct regmap_irq fxl6408_regmap_irqs[FXL6408_NGPIO] = {
	FXL6408_REGMAP_IRQ(0),
	FXL6408_REGMAP_IRQ(1),
	FXL6408_REGMAP_IRQ(2),
	FXL6408_REGMAP_IRQ(3),
	FXL6408_REGMAP_IRQ(4),
	FXL6408_REGMAP_IRQ(5),
	FXL6408_REGMAP_IRQ(6),
	FXL6408_REGMAP_IRQ(7),
};

static int fxl6408_irq_set_type_config(unsigned int **buf, unsigned int type,
				       const struct regmap_irq *irq_data,
				       int idx, void *irq_drv_data)
{
	switch (type) {
	case IRQ_TYPE_EDGE_FALLING:
		buf[0][idx] |= irq_data->mask;
		break;
	case IRQ_TYPE_EDGE_RISING:
		buf[0][idx] &= ~irq_data->mask;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int fxl6408_gpio_set_config(struct gpio_regmap *gpio,
				   struct gpio_chip *chip,
				   unsigned int offset, unsigned long config)
{
	struct regmap *regmap = gpio_regmap_get_drvdata(gpio);
	unsigned int mask = BIT(offset);
	unsigned int enable = 0, pullup = 0;
	int ret;

	switch (pinconf_to_config_param(config)) {
	case PIN_CONFIG_BIAS_DISABLE:
		break;
	case PIN_CONFIG_BIAS_PULL_UP:
		enable = mask;
		pullup = mask;
		break;
	case PIN_CONFIG_BIAS_PULL_DOWN:
		enable = mask;
		break;
	default:
		return -ENOTSUPP;
	}

	if (enable) {
		ret = regmap_update_bits(regmap, FXL6408_REG_PULL_UP, mask, pullup);
		if (ret)
			return ret;
	}

	return regmap_update_bits(regmap, FXL6408_REG_PULL_ENABLE, mask, enable);
}

static int fxl6408_identify(struct device *dev, struct regmap *regmap)
{
	int val, ret;

	ret = regmap_read(regmap, FXL6408_REG_DEVICE_ID, &val);
	if (ret)
		return dev_err_probe(dev, ret, "error reading DEVICE_ID\n");
	if (val >> FXL6408_MF_SHIFT != FXL6408_MF_FAIRCHILD)
		return dev_err_probe(dev, -ENODEV, "invalid device id 0x%02x\n", val);

	return 0;
}

static const char * const fxl6408_supplies[] = {
	"vcc",
	"vddio",
};

static int fxl6408_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gpio_desc *reset_gpio;
	int ret;
	struct gpio_regmap_config gpio_config = {
		.parent = dev,
		.ngpio = FXL6408_NGPIO,
		.reg_dat_base = GPIO_REGMAP_ADDR(FXL6408_REG_INPUT_STATUS),
		.reg_set_base = GPIO_REGMAP_ADDR(FXL6408_REG_OUTPUT),
		.reg_dir_out_base = GPIO_REGMAP_ADDR(FXL6408_REG_IO_DIR),
		.ngpio_per_reg = FXL6408_NGPIO,
		.set_config = fxl6408_gpio_set_config,
	};

	ret = devm_regulator_bulk_get_enable(dev, ARRAY_SIZE(fxl6408_supplies),
					     fxl6408_supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable supplies\n");

	reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(reset_gpio))
		return dev_err_probe(dev, PTR_ERR(reset_gpio),
				     "failed to get reset GPIO\n");
	if (reset_gpio) {
		fsleep(1);
		gpiod_set_value_cansleep(reset_gpio, 0);
		fsleep(1);
	}

	gpio_config.regmap = devm_regmap_init_i2c(client, &regmap);
	if (IS_ERR(gpio_config.regmap))
		return dev_err_probe(dev, PTR_ERR(gpio_config.regmap),
				     "failed to allocate register map\n");

	gpio_config.drvdata = gpio_config.regmap;

	ret = fxl6408_identify(dev, gpio_config.regmap);
	if (ret)
		return ret;

	i2c_set_clientdata(client, gpio_config.regmap);

	/* Disable High-Z of outputs, so that our OUTPUT updates actually take effect. */
	ret = regmap_write(gpio_config.regmap, FXL6408_REG_OUTPUT_HIGH_Z, 0);
	if (ret)
		return dev_err_probe(dev, ret, "failed to write 'output high Z' register\n");

	if (client->irq > 0) {
		struct regmap_irq_chip *irq_chip;

		irq_chip = devm_kzalloc_obj(dev, *irq_chip);
		if (!irq_chip)
			return -ENOMEM;

		irq_chip->name = dev_name(dev);
		irq_chip->status_base = FXL6408_REG_INT_STS;
		irq_chip->mask_base = FXL6408_REG_INT_MASK;
		irq_chip->config_base = fxl6408_irq_config_base;
		irq_chip->num_config_bases = ARRAY_SIZE(fxl6408_irq_config_base);
		irq_chip->num_config_regs = 1;
		irq_chip->num_regs = 1;
		irq_chip->irqs = fxl6408_regmap_irqs;
		irq_chip->num_irqs = ARRAY_SIZE(fxl6408_regmap_irqs);
		irq_chip->init_ack_masked = true;
		irq_chip->clear_on_unmask = true;
		irq_chip->set_type_config = fxl6408_irq_set_type_config;

		gpio_config.regmap_irq_chip = irq_chip;
		gpio_config.regmap_irq_line = client->irq;
		gpio_config.regmap_irq_flags = IRQF_ONESHOT | IRQF_SHARED;
	}

	return PTR_ERR_OR_ZERO(devm_gpio_regmap_register(dev, &gpio_config));
}

static int fxl6408_resume(struct device *dev)
{
	struct regmap *regmap = dev_get_drvdata(dev);
	int val, ret;

	/* Clear RST_INT in case power was lost during suspend. */
	ret = regmap_read(regmap, FXL6408_REG_DEVICE_ID, &val);
	if (ret)
		return ret;

	regcache_mark_dirty(regmap);
	return regcache_sync(regmap);
}

static DEFINE_SIMPLE_DEV_PM_OPS(fxl6408_pm_ops, NULL, fxl6408_resume);

static const struct of_device_id fxl6408_dt_ids[] = {
	{ .compatible = "fcs,fxl6408" },
	{ }
};
MODULE_DEVICE_TABLE(of, fxl6408_dt_ids);

static const struct i2c_device_id fxl6408_id[] = {
	{ .name = "fxl6408" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fxl6408_id);

static struct i2c_driver fxl6408_driver = {
	.driver = {
		.name	= "fxl6408",
		.pm	= pm_sleep_ptr(&fxl6408_pm_ops),
		.of_match_table = fxl6408_dt_ids,
	},
	.probe		= fxl6408_probe,
	.id_table	= fxl6408_id,
};
module_i2c_driver(fxl6408_driver);

MODULE_AUTHOR("Emanuele Ghidoli <emanuele.ghidoli@toradex.com>");
MODULE_DESCRIPTION("FXL6408 GPIO driver");
MODULE_LICENSE("GPL");
