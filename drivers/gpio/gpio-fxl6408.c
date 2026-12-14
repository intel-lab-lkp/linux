// SPDX-License-Identifier: GPL-2.0-only
/*
 * FXL6408 GPIO driver
 *
 * Copyright 2023 Toradex
 *
 * Author: Emanuele Ghidoli <emanuele.ghidoli@toradex.com>
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/err.h>
#include <linux/find.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/regmap.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel.h>
#include <linux/lockdep.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/seq_file.h>
#include <linux/types.h>

#define FXL6408_REG_DEVICE_ID		0x01
#define FXL6408_MF_FAIRCHILD		0b101
#define FXL6408_MF_SHIFT		5
#define FXL6408_RST_INT			BIT(1)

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

struct fxl6408_chip {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_regmap *gpio;
	struct irq_domain *irq_domain;
	/* Serializes IRQ configuration updates and clear-on-read INT_STS access */
	struct mutex irq_lock;
	int irq;
	int wake_count;
	u8 irq_mask;
	u8 irq_mask_cur;
	u8 irq_default_state;
	u8 irq_default_state_cur;
	u8 irq_wake;
	u8 irq_pending;
};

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
};

static struct lock_class_key fxl6408_irq_lock_class;
static struct lock_class_key fxl6408_irq_request_class;

static void fxl6408_irq_bus_lock(struct irq_data *d)
{
	struct fxl6408_chip *chip = irq_data_get_irq_chip_data(d);

	mutex_lock(&chip->irq_lock);
}

static void fxl6408_irq_bus_sync_unlock(struct irq_data *d)
{
	struct fxl6408_chip *chip = irq_data_get_irq_chip_data(d);
	u8 newly_unmasked = chip->irq_mask_cur & ~chip->irq_mask;
	u8 type_changed = chip->irq_default_state_cur ^ chip->irq_default_state;
	u8 rearm = (newly_unmasked | type_changed) & ~chip->irq_mask;
	int wake_count = chip->wake_count;
	bool wake_thread;
	unsigned int status;
	int ret;

	chip->wake_count = 0;

	/*
	 * Keep any line changing trigger polarity or being newly unmasked
	 * masked while updating INPUT_DEFAULT_STATE, then read INT_STS to
	 * clear any initial input != default_state mismatch on those lines
	 * before unmasking them. Any status bits latched on already-active
	 * unchanged lines are saved in irq_pending so they are not lost.
	 */
	if (type_changed) {
		u8 temp_mask = chip->irq_mask_cur | type_changed;

		if (temp_mask != chip->irq_mask_cur) {
			ret = regmap_write(chip->regmap, FXL6408_REG_INT_MASK,
					   temp_mask);
			if (ret)
				dev_err(chip->dev,
					"failed to mask IRQs for reconfigure: %d\n",
					ret);
			else
				chip->irq_mask_cur = temp_mask;
		}

		ret = regmap_write(chip->regmap,
				   FXL6408_REG_INPUT_DEFAULT_STATE,
				   chip->irq_default_state);
		if (ret)
			dev_err(chip->dev,
				"failed to write INPUT_DEFAULT_STATE: %d\n",
				ret);
		else
			chip->irq_default_state_cur = chip->irq_default_state;
	}

	if (rearm) {
		u8 preserve_mask = ~chip->irq_mask_cur & ~rearm;

		ret = regmap_read(chip->regmap, FXL6408_REG_INT_STS, &status);
		if (ret)
			dev_err(chip->dev, "failed to clear INT_STS: %d\n", ret);
		else
			chip->irq_pending |= status & preserve_mask;
	}

	chip->irq_pending &= ~chip->irq_mask;
	wake_thread = !!chip->irq_pending;

	if (chip->irq_mask != chip->irq_mask_cur) {
		ret = regmap_write(chip->regmap, FXL6408_REG_INT_MASK,
				   chip->irq_mask);
		if (ret)
			dev_err(chip->dev, "failed to write INT_MASK: %d\n", ret);
		else
			chip->irq_mask_cur = chip->irq_mask;
	}

	mutex_unlock(&chip->irq_lock);

	for (; wake_count < 0; wake_count++)
		disable_irq_wake(chip->irq);
	for (; wake_count > 0; wake_count--)
		enable_irq_wake(chip->irq);

	if (wake_thread)
		irq_wake_thread(chip->irq, chip);
}

static void fxl6408_irq_mask(struct irq_data *d)
{
	struct fxl6408_chip *chip = irq_data_get_irq_chip_data(d);
	irq_hw_number_t hwirq = irqd_to_hwirq(d);

	chip->irq_mask |= BIT(hwirq);
	gpio_regmap_disable_irq(chip->gpio, hwirq);
}

static void fxl6408_irq_unmask(struct irq_data *d)
{
	struct fxl6408_chip *chip = irq_data_get_irq_chip_data(d);
	irq_hw_number_t hwirq = irqd_to_hwirq(d);

	gpio_regmap_enable_irq(chip->gpio, hwirq);
	chip->irq_mask &= ~BIT(hwirq);
}

static int fxl6408_irq_set_type(struct irq_data *d, unsigned int type)
{
	struct fxl6408_chip *chip = irq_data_get_irq_chip_data(d);
	u8 mask = BIT(irqd_to_hwirq(d));

	switch (type) {
	case IRQ_TYPE_EDGE_FALLING:
		chip->irq_default_state |= mask;
		break;
	case IRQ_TYPE_EDGE_RISING:
		chip->irq_default_state &= ~mask;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int fxl6408_irq_set_wake(struct irq_data *d, unsigned int on)
{
	struct fxl6408_chip *chip = irq_data_get_irq_chip_data(d);
	u8 mask = BIT(irqd_to_hwirq(d));

	if (on) {
		if (!(chip->irq_wake & mask)) {
			chip->irq_wake |= mask;
			chip->wake_count++;
		}
	} else {
		if (chip->irq_wake & mask) {
			chip->irq_wake &= ~mask;
			chip->wake_count--;
		}
	}

	return 0;
}

static int fxl6408_irq_reqres(struct irq_data *d)
{
	struct fxl6408_chip *chip = irq_data_get_irq_chip_data(d);

	return gpio_regmap_reqres_irq(chip->gpio, irqd_to_hwirq(d));
}

static void fxl6408_irq_relres(struct irq_data *d)
{
	struct fxl6408_chip *chip = irq_data_get_irq_chip_data(d);

	gpio_regmap_relres_irq(chip->gpio, irqd_to_hwirq(d));
}

static void fxl6408_irq_print_chip(struct irq_data *d, struct seq_file *p)
{
	struct fxl6408_chip *chip = irq_data_get_irq_chip_data(d);

	seq_puts(p, dev_name(chip->dev));
}

static const struct irq_chip fxl6408_irq_chip = {
	.irq_bus_lock		= fxl6408_irq_bus_lock,
	.irq_bus_sync_unlock	= fxl6408_irq_bus_sync_unlock,
	.irq_mask		= fxl6408_irq_mask,
	.irq_unmask		= fxl6408_irq_unmask,
	.irq_set_type		= fxl6408_irq_set_type,
	.irq_set_wake		= fxl6408_irq_set_wake,
	.irq_request_resources	= fxl6408_irq_reqres,
	.irq_release_resources	= fxl6408_irq_relres,
	.irq_print_chip		= fxl6408_irq_print_chip,
	.flags			= IRQCHIP_IMMUTABLE,
};

static irqreturn_t fxl6408_irq_thread(int irq, void *data)
{
	struct fxl6408_chip *chip = data;
	bool handled = false;
	unsigned long pending;
	unsigned int status;
	unsigned int bit;
	int ret;

	for (;;) {
		scoped_guard(mutex, &chip->irq_lock) {
			ret = regmap_read(chip->regmap, FXL6408_REG_INT_STS,
					  &status);
			if (ret)
				status = 0;

			pending = (status | chip->irq_pending) &
				  ~chip->irq_mask_cur;
			chip->irq_pending = 0;
		}

		if (!pending)
			break;

		handled = true;
		for_each_set_bit(bit, &pending, FXL6408_NGPIO)
			handle_nested_irq(irq_find_mapping(chip->irq_domain,
							   bit));
	}

	return IRQ_RETVAL(handled);
}

static int fxl6408_irq_map(struct irq_domain *domain, unsigned int virq,
			   irq_hw_number_t hwirq)
{
	struct fxl6408_chip *chip = domain->host_data;

	irq_set_chip_data(virq, chip);
	irq_set_lockdep_class(virq, &fxl6408_irq_lock_class,
			      &fxl6408_irq_request_class);
	irq_set_chip_and_handler(virq, &fxl6408_irq_chip, handle_simple_irq);
	irq_set_nested_thread(virq, true);
	irq_set_parent(virq, chip->irq);
	irq_set_noprobe(virq);

	return 0;
}

static const struct irq_domain_ops fxl6408_irq_domain_ops = {
	.map	= fxl6408_irq_map,
	.xlate	= irq_domain_xlate_twocell,
};

static void fxl6408_irq_domain_exit(struct irq_domain *domain)
{
	for (unsigned int i = 0; i < FXL6408_NGPIO; i++)
		irq_dispose_mapping(irq_find_mapping(domain, i));
}

static int fxl6408_setup_irq(struct fxl6408_chip *chip, int irq)
{
	struct irq_domain_info d_info = {
		.fwnode		= dev_fwnode(chip->dev),
		.size		= FXL6408_NGPIO,
		.hwirq_max	= FXL6408_NGPIO,
		.ops		= &fxl6408_irq_domain_ops,
		.host_data	= chip,
		.exit		= fxl6408_irq_domain_exit,
	};
	unsigned int status;
	int ret;

	ret = devm_mutex_init(chip->dev, &chip->irq_lock);
	if (ret)
		return ret;

	chip->irq = irq;
	chip->irq_mask = GENMASK(FXL6408_NGPIO - 1, 0);
	chip->irq_mask_cur = chip->irq_mask;

	ret = regmap_write(chip->regmap, FXL6408_REG_INT_MASK, chip->irq_mask);
	if (ret)
		return dev_err_probe(chip->dev, ret,
				     "failed to initialize INT_MASK\n");

	ret = regmap_write(chip->regmap, FXL6408_REG_INPUT_DEFAULT_STATE, 0);
	if (ret)
		return dev_err_probe(chip->dev, ret,
				     "failed to initialize INPUT_DEFAULT_STATE\n");

	ret = regmap_read(chip->regmap, FXL6408_REG_INT_STS, &status);
	if (ret)
		return dev_err_probe(chip->dev, ret,
				     "failed to clear initial INT_STS\n");

	chip->irq_domain = devm_irq_domain_instantiate(chip->dev, &d_info);
	if (IS_ERR(chip->irq_domain))
		return dev_err_probe(chip->dev, PTR_ERR(chip->irq_domain),
				     "failed to create IRQ domain\n");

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
	struct fxl6408_chip *chip;
	struct gpio_desc *reset_gpio;
	unsigned int val;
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

	chip = devm_kzalloc_obj(dev, *chip);
	if (!chip)
		return -ENOMEM;

	chip->dev = dev;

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

	chip->regmap = devm_regmap_init_i2c(client, &regmap);
	if (IS_ERR(chip->regmap))
		return dev_err_probe(dev, PTR_ERR(chip->regmap),
				     "failed to allocate register map\n");

	gpio_config.regmap = chip->regmap;
	gpio_config.drvdata = chip->regmap;

	ret = fxl6408_identify(dev, chip->regmap);
	if (ret)
		return ret;

	i2c_set_clientdata(client, chip);

	/* Populate OUTPUT in regcache in case bootloader configured outputs. */
	ret = regmap_read(chip->regmap, FXL6408_REG_OUTPUT, &val);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read output register\n");

	/* Disable High-Z of outputs, so that our OUTPUT updates actually take effect. */
	ret = regmap_write(chip->regmap, FXL6408_REG_OUTPUT_HIGH_Z, 0);
	if (ret)
		return dev_err_probe(dev, ret, "failed to write 'output high Z' register\n");

	if (client->irq > 0) {
		ret = fxl6408_setup_irq(chip, client->irq);
		if (ret)
			return ret;

		gpio_config.irq_domain = chip->irq_domain;
	}

	chip->gpio = devm_gpio_regmap_register(dev, &gpio_config);
	if (IS_ERR(chip->gpio))
		return PTR_ERR(chip->gpio);

	if (chip->irq > 0) {
		ret = devm_request_threaded_irq(dev, chip->irq, NULL,
						fxl6408_irq_thread,
						IRQF_ONESHOT | IRQF_SHARED,
						dev_name(dev), chip);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request IRQ\n");
	}

	return 0;
}

static int fxl6408_suspend(struct device *dev)
{
	struct fxl6408_chip *chip = dev_get_drvdata(dev);
	int ret;

	if (chip->irq > 0) {
		disable_irq(chip->irq);

		scoped_guard(mutex, &chip->irq_lock) {
			u8 wake_mask = chip->irq_mask_cur | ~chip->irq_wake;

			ret = regmap_write(chip->regmap, FXL6408_REG_INT_MASK,
					   wake_mask);
			if (ret) {
				enable_irq(chip->irq);
				return ret;
			}

			if (chip->irq_wake)
				device_set_wakeup_path(dev);
		}
	}

	regcache_cache_only(chip->regmap, true);

	return 0;
}

static int fxl6408_resume(struct device *dev)
{
	struct fxl6408_chip *chip = dev_get_drvdata(dev);
	bool wake_thread = false;
	unsigned int val, status;
	int ret;

	regcache_cache_only(chip->regmap, false);

	/* Clear RST_INT and check whether the device reset during suspend. */
	ret = regmap_read(chip->regmap, FXL6408_REG_DEVICE_ID, &val);
	if (ret)
		goto err_cache_only;

	/*
	 * If the chip reset during suspend, mask all interrupts first in case
	 * INT_MASK reset to 0x00 (POR default) before restoring state.
	 */
	if ((val & FXL6408_RST_INT) && chip->irq > 0) {
		ret = regmap_write(chip->regmap, FXL6408_REG_INT_MASK,
				   GENMASK(FXL6408_NGPIO - 1, 0));
		if (ret)
			goto err_cache_only;
	}

	regcache_mark_dirty(chip->regmap);
	ret = regcache_sync(chip->regmap);
	if (ret)
		goto err_cache_only;

	if (chip->irq > 0) {
		scoped_guard(mutex, &chip->irq_lock) {
			u8 wake_mask = chip->irq_mask_cur | ~chip->irq_wake;

			ret = regmap_read(chip->regmap, FXL6408_REG_INT_STS,
					  &status);
			if (ret)
				goto err_cache_only;

			if (val & FXL6408_RST_INT)
				chip->irq_pending = 0;
			else
				chip->irq_pending |= status & ~wake_mask;

			ret = regmap_write(chip->regmap, FXL6408_REG_INT_MASK,
					   chip->irq_mask_cur);
			if (ret)
				goto err_cache_only;

			wake_thread = !!chip->irq_pending;
		}

		enable_irq(chip->irq);

		if (wake_thread)
			irq_wake_thread(chip->irq, chip);
	}

	return 0;

err_cache_only:
	regcache_cache_only(chip->regmap, true);
	if (chip->irq > 0)
		enable_irq(chip->irq);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(fxl6408_pm_ops, fxl6408_suspend, fxl6408_resume);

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
