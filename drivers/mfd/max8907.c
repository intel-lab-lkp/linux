// SPDX-License-Identifier: GPL-2.0-only
/*
 * max8907.c - mfd driver for MAX8907
 *
 * Copyright (C) 2010 Gyungoh Yoo <jack.yoo@maxim-ic.com>
 * Copyright (C) 2010-2012, NVIDIA CORPORATION. All rights reserved.
 */

#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/mfd/core.h>
#include <linux/mfd/max8907.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/slab.h>

static const struct mfd_cell max8907_cells[] = {
	{ .name = "max8907-adc", },
	{ .name = "max8907-leds", },
	{ .name = "max8907-regulator", },
	{ .name = "max8907-rtc", },
};

static bool max8907_gen_is_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MAX8907_REG_ON_OFF_IRQ1:
	case MAX8907_REG_ON_OFF_STAT:
	case MAX8907_REG_ON_OFF_IRQ2:
	case MAX8907_REG_CHG_IRQ1:
	case MAX8907_REG_CHG_IRQ2:
	case MAX8907_REG_CHG_STAT:
		return true;
	default:
		return false;
	}
}

static bool max8907_gen_is_precious_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MAX8907_REG_ON_OFF_IRQ1:
	case MAX8907_REG_ON_OFF_IRQ2:
	case MAX8907_REG_CHG_IRQ1:
	case MAX8907_REG_CHG_IRQ2:
		return true;
	default:
		return false;
	}
}

static bool max8907_gen_is_writeable_reg(struct device *dev, unsigned int reg)
{
	return !max8907_gen_is_volatile_reg(dev, reg);
}

static const struct regmap_config max8907_regmap_gen_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.volatile_reg = max8907_gen_is_volatile_reg,
	.precious_reg = max8907_gen_is_precious_reg,
	.writeable_reg = max8907_gen_is_writeable_reg,
	.max_register = MAX8907_REG_LDO20VOUT,
	.cache_type = REGCACHE_MAPLE,
};

static bool max8907_rtc_is_volatile_reg(struct device *dev, unsigned int reg)
{
	if (reg <= MAX8907_REG_RTC_YEAR2)
		return true;

	switch (reg) {
	case MAX8907_REG_RTC_STATUS:
	case MAX8907_REG_RTC_IRQ:
		return true;
	default:
		return false;
	}
}

static bool max8907_rtc_is_precious_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MAX8907_REG_RTC_IRQ:
		return true;
	default:
		return false;
	}
}

static bool max8907_rtc_is_writeable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MAX8907_REG_RTC_STATUS:
	case MAX8907_REG_RTC_IRQ:
		return false;
	default:
		return true;
	}
}

static const struct regmap_config max8907_regmap_rtc_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.volatile_reg = max8907_rtc_is_volatile_reg,
	.precious_reg = max8907_rtc_is_precious_reg,
	.writeable_reg = max8907_rtc_is_writeable_reg,
	.max_register = MAX8907_REG_MPL_CNTL,
	.cache_type = REGCACHE_MAPLE,
};

static bool max8907_adc_is_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MAX8907_REG_TSC_STA_INT:
	case MAX8907_REG_AUX1_MSB ... MAX8907_REG_TDIE_LSB:
		return true;
	default:
		return false;
	}
}

static bool max8907_adc_is_precious_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MAX8907_REG_TSC_STA_INT:
		return true;
	default:
		return false;
	}
}

static bool max8907_adc_is_writeable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MAX8907_REG_TSC_STA_INT:
	case MAX8907_REG_AUX1_MSB ... MAX8907_REG_TDIE_LSB:
		return false;
	default:
		return true;
	}
}

static const struct regmap_config max8907_regmap_adc_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.volatile_reg = max8907_adc_is_volatile_reg,
	.precious_reg = max8907_adc_is_precious_reg,
	.writeable_reg = max8907_adc_is_writeable_reg,
	.max_register = MAX8907_REG_TDIE_MEASURE,
	.cache_type = REGCACHE_MAPLE,
};

static const struct regmap_irq max8907_chg_irqs[] = {
	{ .reg_offset = 0, .mask = 1 << 0, },
	{ .reg_offset = 0, .mask = 1 << 1, },
	{ .reg_offset = 0, .mask = 1 << 2, },
	{ .reg_offset = 1, .mask = 1 << 0, },
	{ .reg_offset = 1, .mask = 1 << 1, },
	{ .reg_offset = 1, .mask = 1 << 2, },
	{ .reg_offset = 1, .mask = 1 << 3, },
	{ .reg_offset = 1, .mask = 1 << 4, },
	{ .reg_offset = 1, .mask = 1 << 5, },
	{ .reg_offset = 1, .mask = 1 << 6, },
	{ .reg_offset = 1, .mask = 1 << 7, },
};

static const struct regmap_irq_chip max8907_chg_irq_chip = {
	.name = "max8907 chg",
	.status_base = MAX8907_REG_CHG_IRQ1,
	.mask_base = MAX8907_REG_CHG_IRQ1_MASK,
	.wake_base = MAX8907_REG_CHG_IRQ1_MASK,
	.irq_reg_stride = MAX8907_REG_CHG_IRQ2 - MAX8907_REG_CHG_IRQ1,
	.num_regs = 2,
	.irqs = max8907_chg_irqs,
	.num_irqs = ARRAY_SIZE(max8907_chg_irqs),
};

static const struct regmap_irq max8907_on_off_irqs[] = {
	{ .reg_offset = 0, .mask = 1 << 0, },
	{ .reg_offset = 0, .mask = 1 << 1, },
	{ .reg_offset = 0, .mask = 1 << 2, },
	{ .reg_offset = 0, .mask = 1 << 3, },
	{ .reg_offset = 0, .mask = 1 << 4, },
	{ .reg_offset = 0, .mask = 1 << 5, },
	{ .reg_offset = 0, .mask = 1 << 6, },
	{ .reg_offset = 0, .mask = 1 << 7, },
	{ .reg_offset = 1, .mask = 1 << 0, },
	{ .reg_offset = 1, .mask = 1 << 1, },
};

static const struct regmap_irq_chip max8907_on_off_irq_chip = {
	.name = "max8907 on_off",
	.status_base = MAX8907_REG_ON_OFF_IRQ1,
	.mask_base = MAX8907_REG_ON_OFF_IRQ1_MASK,
	.irq_reg_stride = MAX8907_REG_ON_OFF_IRQ2 - MAX8907_REG_ON_OFF_IRQ1,
	.num_regs = 2,
	.irqs = max8907_on_off_irqs,
	.num_irqs = ARRAY_SIZE(max8907_on_off_irqs),
};

static const struct regmap_irq max8907_rtc_irqs[] = {
	{ .reg_offset = 0, .mask = 1 << 2, },
	{ .reg_offset = 0, .mask = 1 << 3, },
};

static const struct regmap_irq_chip max8907_rtc_irq_chip = {
	.name = "max8907 rtc",
	.status_base = MAX8907_REG_RTC_IRQ,
	.mask_base = MAX8907_REG_RTC_IRQ_MASK,
	.num_regs = 1,
	.irqs = max8907_rtc_irqs,
	.num_irqs = ARRAY_SIZE(max8907_rtc_irqs),
};

static const struct regmap_irq max8907_adc_irqs[] = {
	{ .reg_offset = 0, .mask = BIT(0), },
	{ .reg_offset = 0, .mask = BIT(1), },
};

static const struct regmap_irq_chip max8907_adc_irq_chip = {
	.name = "max8907 adc",
	.status_base = MAX8907_REG_TSC_STA_INT,
	.mask_base = MAX8907_REG_TSC_INT_MASK,
	.num_regs = 1,
	.irqs = max8907_adc_irqs,
	.num_irqs = ARRAY_SIZE(max8907_adc_irqs),
};

static int max8907_power_off(struct sys_off_data *data)
{
	struct max8907 *max8907 = data->cb_data;

	regmap_update_bits(max8907->regmap_gen, MAX8907_REG_RESET_CNFG,
			   MAX8907_MASK_POWER_OFF, MAX8907_MASK_POWER_OFF);

	return NOTIFY_DONE;
}

static int max8907_restart(struct sys_off_data *data)
{
	struct max8907 *max8907 = data->cb_data;

	regmap_update_bits(max8907->regmap_gen, MAX8907_REG_RESET_CNFG,
			   MAX8907_MASK_SOFT_RESET, MAX8907_MASK_SOFT_RESET);

	return NOTIFY_DONE;
}

static int max8907_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct max8907 *max8907;
	int ret;

	max8907 = devm_kzalloc_obj(dev, struct max8907);
	if (!max8907)
		return -ENOMEM;

	max8907->dev = dev;
	max8907->i2c_gen = i2c;
	i2c_set_clientdata(i2c, max8907);

	max8907->regmap_gen = devm_regmap_init_i2c(i2c,
						   &max8907_regmap_gen_config);
	if (IS_ERR(max8907->regmap_gen))
		return dev_err_probe(dev, PTR_ERR(max8907->regmap_gen),
				     "GEN regmap init failed\n");

	max8907->i2c_rtc = devm_i2c_new_dummy_device(dev, i2c->adapter, MAX8907_RTC_I2C_ADDR);
	if (IS_ERR(max8907->i2c_rtc))
		return PTR_ERR(max8907->i2c_rtc);

	i2c_set_clientdata(max8907->i2c_rtc, max8907);

	max8907->regmap_rtc = devm_regmap_init_i2c(max8907->i2c_rtc,
						   &max8907_regmap_rtc_config);
	if (IS_ERR(max8907->regmap_rtc))
		return dev_err_probe(dev, PTR_ERR(max8907->regmap_rtc),
				     "RTC regmap init failed\n");

	max8907->i2c_adc = devm_i2c_new_dummy_device(dev, i2c->adapter, MAX8907_ADC_I2C_ADDR);
	if (IS_ERR(max8907->i2c_adc))
		return PTR_ERR(max8907->i2c_adc);

	i2c_set_clientdata(max8907->i2c_adc, max8907);

	max8907->regmap_adc = devm_regmap_init_i2c(max8907->i2c_adc,
						   &max8907_regmap_adc_config);
	if (IS_ERR(max8907->regmap_adc))
		return dev_err_probe(dev, PTR_ERR(max8907->regmap_adc),
				     "ADC regmap init failed\n");

	ret = devm_regmap_add_irq_chip(dev, max8907->regmap_gen, max8907->i2c_gen->irq,
				       IRQF_ONESHOT | IRQF_SHARED, -1, &max8907_chg_irq_chip,
				       &max8907->irqc_chg);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add chg irq chip\n");

	ret = devm_regmap_add_irq_chip(dev, max8907->regmap_gen, max8907->i2c_gen->irq,
				       IRQF_ONESHOT | IRQF_SHARED, -1, &max8907_on_off_irq_chip,
				       &max8907->irqc_on_off);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add on off irq chip\n");

	ret = devm_regmap_add_irq_chip(dev, max8907->regmap_rtc, max8907->i2c_gen->irq,
				       IRQF_ONESHOT | IRQF_SHARED, -1, &max8907_rtc_irq_chip,
				       &max8907->irqc_rtc);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add rtc irq chip\n");

	ret = devm_regmap_add_irq_chip(dev, max8907->regmap_adc, max8907->i2c_gen->irq,
				       IRQF_ONESHOT | IRQF_SHARED, -1, &max8907_adc_irq_chip,
				       &max8907->irqc_adc);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add adc irq chip\n");

	ret = devm_mfd_add_devices(dev, -1, max8907_cells, ARRAY_SIZE(max8907_cells),
				   NULL, 0, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add MFD devices\n");

	if (of_device_is_system_power_controller(dev->of_node)) {
		ret = devm_register_power_off_handler(dev, max8907_power_off, max8907);
		if (ret)
			return dev_err_probe(dev, ret, "failed to register power-off handler\n");

		ret = devm_register_restart_handler(dev, max8907_restart, max8907);
		if (ret)
			return dev_err_probe(dev, ret, "failed to register restart handler\n");
	}

	return 0;
}

#ifdef CONFIG_OF
static const struct of_device_id max8907_of_match[] = {
	{ .compatible = "maxim,max8907" },
	{ }
};
MODULE_DEVICE_TABLE(of, max8907_of_match);
#endif

static const struct i2c_device_id max8907_i2c_id[] = {
	{ .name = "max8907" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, max8907_i2c_id);

static struct i2c_driver max8907_i2c_driver = {
	.driver = {
		.name = "max8907",
		.of_match_table = of_match_ptr(max8907_of_match),
	},
	.probe = max8907_i2c_probe,
	.id_table = max8907_i2c_id,
};

static int __init max8907_i2c_init(void)
{
	int ret = -ENODEV;

	ret = i2c_add_driver(&max8907_i2c_driver);
	if (ret != 0)
		pr_err("Failed to register I2C driver: %d\n", ret);

	return ret;
}
subsys_initcall(max8907_i2c_init);

static void __exit max8907_i2c_exit(void)
{
	i2c_del_driver(&max8907_i2c_driver);
}
module_exit(max8907_i2c_exit);

MODULE_DESCRIPTION("MAX8907 multi-function core driver");
MODULE_AUTHOR("Gyungoh Yoo <jack.yoo@maxim-ic.com>");
MODULE_LICENSE("GPL v2");
