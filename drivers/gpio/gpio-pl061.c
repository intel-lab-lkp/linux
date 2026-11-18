// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2008, 2009 Provigent Ltd.
 *
 * Author: Baruch Siach <baruch@tkos.co.il>
 *
 * Driver for the ARM PrimeCell(tm) General Purpose Input/Output (PL061)
 *
 * Data sheet: ARM DDI 0190B, September 2000
 */
#include <linux/amba/bus.h>
#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/regmap.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irq.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/irqdomain.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string_choices.h>

#define GPIODIR 0x400
#define GPIOIS  0x404
#define GPIOIBE 0x408
#define GPIOIEV 0x40C
#define GPIOIE  0x410
#define GPIORIS 0x414
#define GPIOMIS 0x418
#define GPIOIC  0x41C

#define PL061_GPIO_NR	8
#define PL061_DATA_OFFSET	2

#define AMBARELLA_GPIO_NR	32
#define AMBARELLA_DAT		0x00
#define AMBARELLA_DIR		0x04
#define AMBARELLA_IS		0x08
#define AMBARELLA_IBE		0x0c
#define AMBARELLA_IEV		0x10
#define AMBARELLA_IE		0x14
#define AMBARELLA_MIS		0x20
#define AMBARELLA_IC		0x24
#define AMBARELLA_MASK		0x28
#define AMBARELLA_ENABLE	0x2c

struct pl061_regs {
	unsigned int dat;
	unsigned int dir;
	unsigned int is;
	unsigned int ibe;
	unsigned int iev;
	unsigned int ie;
	unsigned int mis;
	unsigned int ic;
	unsigned int mask;
	unsigned int enable;
};

struct pl061_drvdata {
	const struct regmap_config *regmap_config;
	const struct pl061_regs *regs;
	unsigned int ngpio;
	bool clear_irq_on_type;
	bool pm;
	unsigned long quirks;
	int (*reg_mask_xlate)(struct gpio_regmap *gpio,
			      unsigned int base, unsigned int offset,
			      unsigned int *reg, unsigned int *mask);
};

struct pl061 {
	raw_spinlock_t		lock;

	struct regmap		*regmap;
	const struct pl061_drvdata *data;
	struct irq_domain	*irq_domain;
	struct gpio_chip	*gc;
	int			parent_irq;

	unsigned int		saved_dat;
};

static bool pl061_arm_is_data_reg(unsigned int reg)
{
	return reg >= BIT(PL061_DATA_OFFSET) &&
	       reg <= BIT(PL061_DATA_OFFSET + PL061_GPIO_NR - 1) &&
	       is_power_of_2(reg);
}

static bool pl061_arm_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case GPIOMIS:
	case GPIOIC:
		return true;
	default:
		return pl061_arm_is_data_reg(reg);
	}
}

static bool pl061_ambarella_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case AMBARELLA_MIS:
	case AMBARELLA_IC:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config pl061_arm_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.reg_stride = 4,
	.max_register = GPIOIC,
	.volatile_reg = pl061_arm_volatile_reg,
	.cache_type = REGCACHE_FLAT_S,
	.use_raw_spinlock = true,
};

static const struct regmap_config pl061_ambarella_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = AMBARELLA_ENABLE,
	.volatile_reg = pl061_ambarella_volatile_reg,
	.cache_type = REGCACHE_FLAT_S,
	.use_raw_spinlock = true,
};

static unsigned int pl061_line_mask(struct pl061 *pl061, irq_hw_number_t hwirq)
{
	return BIT(hwirq % pl061->data->ngpio);
}

static int pl061_arm_reg_mask_xlate(struct gpio_regmap *gpio,
				    unsigned int base, unsigned int offset,
				    unsigned int *reg, unsigned int *mask)
{
	if (base == 0)
		*reg = BIT(offset + PL061_DATA_OFFSET);
	else
		*reg = base;
	*mask = BIT(offset);

	return 0;
}

static int pl061_irq_type(struct irq_data *d, unsigned trigger)
{
	struct pl061 *pl061 = irq_data_get_irq_chip_data(d);
	struct device *parent = regmap_get_device(pl061->regmap);
	const struct pl061_regs *regs = pl061->data->regs;
	int offset = irqd_to_hwirq(d);
	unsigned int bit = BIT(offset);
	unsigned int gpioiev = 0;
	unsigned int gpioibe = 0;
	unsigned int gpiois = 0;

	if (offset < 0 || offset >= pl061->data->ngpio)
		return -EINVAL;

	if ((trigger & IRQ_TYPE_LEVEL_MASK) && (trigger & IRQ_TYPE_EDGE_BOTH)) {
		dev_err(parent,
			"trying to configure line %d for both level and edge detection, choose one!\n",
			offset);
		return -EINVAL;
	}

	guard(raw_spinlock_irqsave)(&pl061->lock);

	regmap_read(pl061->regmap, regs->iev, &gpioiev);
	regmap_read(pl061->regmap, regs->is, &gpiois);
	regmap_read(pl061->regmap, regs->ibe, &gpioibe);

	if (trigger & IRQ_TYPE_LEVEL_MASK) {
		bool polarity = trigger & IRQ_TYPE_LEVEL_HIGH;

		/* Disable edge detection */
		gpioibe &= ~bit;
		/* Enable level detection */
		gpiois |= bit;
		/* Select polarity */
		if (polarity)
			gpioiev |= bit;
		else
			gpioiev &= ~bit;
		irq_set_handler_locked(d, handle_level_irq);
		dev_dbg(parent, "line %d: IRQ on %s level\n",
			offset, str_high_low(polarity));
	} else if ((trigger & IRQ_TYPE_EDGE_BOTH) == IRQ_TYPE_EDGE_BOTH) {
		/* Disable level detection */
		gpiois &= ~bit;
		/* Select both edges, setting this makes GPIOEV be ignored */
		gpioibe |= bit;
		irq_set_handler_locked(d, handle_edge_irq);
		dev_dbg(parent, "line %d: IRQ on both edges\n", offset);
	} else if ((trigger & IRQ_TYPE_EDGE_RISING) ||
		   (trigger & IRQ_TYPE_EDGE_FALLING)) {
		bool rising = trigger & IRQ_TYPE_EDGE_RISING;

		/* Disable level detection */
		gpiois &= ~bit;
		/* Clear detection on both edges */
		gpioibe &= ~bit;
		/* Select edge */
		if (rising)
			gpioiev |= bit;
		else
			gpioiev &= ~bit;
		irq_set_handler_locked(d, handle_edge_irq);
		dev_dbg(parent, "line %d: IRQ on %s edge\n",
			offset, str_rising_falling(rising));
	} else {
		/* No trigger: disable everything */
		gpiois &= ~bit;
		gpioibe &= ~bit;
		gpioiev &= ~bit;
		irq_set_handler_locked(d, handle_bad_irq);
		dev_warn(parent, "no trigger selected for line %d\n", offset);
	}

	regmap_write(pl061->regmap, regs->is, gpiois);
	regmap_write(pl061->regmap, regs->ibe, gpioibe);
	regmap_write(pl061->regmap, regs->iev, gpioiev);
	if (pl061->data->clear_irq_on_type)
		regmap_write(pl061->regmap, regs->ic, bit);

	return 0;
}

static void pl061_irq_handler(struct irq_desc *desc)
{
	struct pl061 *pl061 = irq_desc_get_handler_data(desc);
	struct irq_chip *irqchip = irq_desc_get_chip(desc);
	unsigned long pending;
	unsigned int mis = 0;
	int offset;

	chained_irq_enter(irqchip, desc);

	regmap_read(pl061->regmap, pl061->data->regs->mis, &mis);
	pending = mis;
	for_each_set_bit(offset, &pending, pl061->data->ngpio)
		generic_handle_domain_irq(pl061->irq_domain, offset);

	chained_irq_exit(irqchip, desc);
}

static void pl061_irq_mask(struct irq_data *d)
{
	struct pl061 *pl061 = irq_data_get_irq_chip_data(d);
	unsigned int mask = pl061_line_mask(pl061, irqd_to_hwirq(d));

	regmap_clear_bits(pl061->regmap, pl061->data->regs->ie, mask);
	gpiochip_disable_irq(pl061->gc, irqd_to_hwirq(d));
}

static void pl061_irq_unmask(struct irq_data *d)
{
	struct pl061 *pl061 = irq_data_get_irq_chip_data(d);
	unsigned int mask = pl061_line_mask(pl061, irqd_to_hwirq(d));

	gpiochip_enable_irq(pl061->gc, irqd_to_hwirq(d));
	regmap_set_bits(pl061->regmap, pl061->data->regs->ie, mask);
}

/**
 * pl061_irq_ack() - ACK an edge IRQ
 * @d: IRQ data for this IRQ
 *
 * This gets called from the edge IRQ handler to ACK the edge IRQ
 * in the GPIOIC (interrupt-clear) register. For level IRQs this is
 * not needed: these go away when the level signal goes away.
 */
static void pl061_irq_ack(struct irq_data *d)
{
	struct pl061 *pl061 = irq_data_get_irq_chip_data(d);
	unsigned int mask = pl061_line_mask(pl061, irqd_to_hwirq(d));

	regmap_write(pl061->regmap, pl061->data->regs->ic, mask);
}

static int pl061_irq_set_wake(struct irq_data *d, unsigned int state)
{
	struct pl061 *pl061 = irq_data_get_irq_chip_data(d);

	return irq_set_irq_wake(pl061->parent_irq, state);
}

static void pl061_irq_print_chip(struct irq_data *data, struct seq_file *p)
{
	struct pl061 *pl061 = irq_data_get_irq_chip_data(data);
	struct device *parent = regmap_get_device(pl061->regmap);

	seq_puts(p, dev_name(parent));
}

static int pl061_gc_from_domain(struct gpio_chip *gc, const void *data)
{
	const struct pl061 *pl061 = data;

	return gc->irq.domain == pl061->irq_domain;
}

static struct gpio_chip *pl061_lookup_gc(struct pl061 *pl061)
{
	struct gpio_device *gdev;

	if (pl061->gc)
		return pl061->gc;

	gdev = gpio_device_find(pl061, pl061_gc_from_domain);
	if (!gdev)
		return NULL;

	pl061->gc = gpio_device_get_chip(gdev);
	gpio_device_put(gdev);
	return pl061->gc;
}

static int pl061_irq_request_resources(struct irq_data *d)
{
	struct pl061 *pl061 = irq_data_get_irq_chip_data(d);

	return gpiochip_reqres_irq(pl061->gc, irqd_to_hwirq(d));
}

static void pl061_irq_release_resources(struct irq_data *d)
{
	struct pl061 *pl061 = irq_data_get_irq_chip_data(d);

	gpiochip_relres_irq(pl061->gc, irqd_to_hwirq(d));
}

static const struct irq_chip pl061_irq_chip = {
	.irq_ack		= pl061_irq_ack,
	.irq_mask		= pl061_irq_mask,
	.irq_unmask		= pl061_irq_unmask,
	.irq_set_type		= pl061_irq_type,
	.irq_set_wake		= pl061_irq_set_wake,
	.irq_print_chip		= pl061_irq_print_chip,
	.irq_request_resources	= pl061_irq_request_resources,
	.irq_release_resources	= pl061_irq_release_resources,
	.flags			= IRQCHIP_IMMUTABLE,
};

static struct lock_class_key pl061_irq_lock_class;
static struct lock_class_key pl061_irq_request_class;

static int pl061_irq_domain_map(struct irq_domain *d, unsigned int virq,
				irq_hw_number_t hwirq)
{
	struct pl061 *pl061 = d->host_data;

	if (!pl061_lookup_gc(pl061))
		return -ENODEV;

	irq_set_chip_data(virq, pl061);
	irq_set_lockdep_class(virq, &pl061_irq_lock_class, &pl061_irq_request_class);
	irq_set_chip_and_handler(virq, &pl061_irq_chip, handle_bad_irq);
	irq_set_noprobe(virq);
	irq_set_parent(virq, pl061->parent_irq);

	return 0;
}

static void pl061_irq_domain_unmap(struct irq_domain *d, unsigned int virq)
{
	irq_set_chip_and_handler(virq, NULL, NULL);
	irq_set_chip_data(virq, NULL);
}

static const struct irq_domain_ops pl061_irq_domain_ops = {
	.map	= pl061_irq_domain_map,
	.unmap	= pl061_irq_domain_unmap,
	.xlate	= irq_domain_xlate_twothreecell,
};

static void pl061_dispose_irq_mappings(void *data)
{
	struct pl061 *pl061 = data;

	for (unsigned int i = 0; i < pl061->data->ngpio; i++)
		irq_dispose_mapping(irq_find_mapping(pl061->irq_domain, i));
}

static void pl061_remove_chained_handler(void *data)
{
	struct pl061 *pl061 = data;

	irq_set_chained_handler_and_data(pl061->parent_irq, NULL, NULL);
}

static const struct pl061_regs pl061_arm_regs = {
	.dir	= GPIODIR,
	.is	= GPIOIS,
	.ibe	= GPIOIBE,
	.iev	= GPIOIEV,
	.ie	= GPIOIE,
	.mis	= GPIOMIS,
	.ic	= GPIOIC,
};

static const struct pl061_regs pl061_ambarella_regs = {
	.dat	= AMBARELLA_DAT,
	.dir	= AMBARELLA_DIR,
	.is	= AMBARELLA_IS,
	.ibe	= AMBARELLA_IBE,
	.iev	= AMBARELLA_IEV,
	.ie	= AMBARELLA_IE,
	.mis	= AMBARELLA_MIS,
	.ic	= AMBARELLA_IC,
	.mask	= AMBARELLA_MASK,
	.enable	= AMBARELLA_ENABLE,
};

static const struct pl061_drvdata pl061_arm = {
	.regmap_config		= &pl061_arm_regmap_config,
	.regs			= &pl061_arm_regs,
	.ngpio			= PL061_GPIO_NR,
	.quirks			= GPIO_REGMAP_QUIRK_SET_AFTER_DIR,
	.pm			= true,
	.reg_mask_xlate		= pl061_arm_reg_mask_xlate,
};

static const struct pl061_drvdata pl061_ambarella = {
	.regmap_config		= &pl061_ambarella_regmap_config,
	.regs			= &pl061_ambarella_regs,
	.ngpio			= AMBARELLA_GPIO_NR,
	.clear_irq_on_type	= true,
};

static int pl061_probe(struct amba_device *adev, const struct amba_id *id)
{
	struct gpio_regmap_config config = {};
	const struct pl061_drvdata *data;
	struct device *dev = &adev->dev;
	struct gpio_regmap *gpio_regmap;
	const struct pl061_regs *regs;
	struct pl061 *pl061;
	void __iomem *base;
	int ret, irq;

	data = id->data;
	if (!data)
		return -ENODATA;

	regs = data->regs;

	pl061 = devm_kzalloc(dev, sizeof(*pl061), GFP_KERNEL);
	if (pl061 == NULL)
		return -ENOMEM;

	pl061->data = data;

	base = devm_ioremap_resource(dev, &adev->res);
	if (IS_ERR(base))
		return PTR_ERR(base);

	pl061->regmap = devm_regmap_init_mmio(dev, base, data->regmap_config);
	if (IS_ERR(pl061->regmap))
		return PTR_ERR(pl061->regmap);

	raw_spin_lock_init(&pl061->lock);

	if (regs->enable) {
		ret = regmap_write(pl061->regmap, regs->enable, ~0U);
		if (ret)
			return ret;
	}
	if (regs->mask) {
		ret = regmap_write(pl061->regmap, regs->mask, ~0U);
		if (ret)
			return ret;
	}

	/*
	 * irq_chip support
	 */
	regmap_write(pl061->regmap, regs->ie, 0); /* disable irqs */

	irq = adev->irq[0];
	if (!irq)
		dev_warn(dev, "IRQ support disabled\n");
	pl061->parent_irq = irq;

	if (irq) {
		const struct irq_domain_info info = {
			.fwnode		= dev_fwnode(dev),
			.size		= data->ngpio,
			.hwirq_max	= data->ngpio,
			.ops		= &pl061_irq_domain_ops,
			.host_data	= pl061,
		};

		pl061->irq_domain = devm_irq_domain_instantiate(dev, &info);
		if (IS_ERR(pl061->irq_domain))
			return PTR_ERR(pl061->irq_domain);

		/*
		 * Registered before the gpiochip so unbind runs it after
		 * gpiochip_free_remaining_irqs(), while the domain is still
		 * alive. devm removes the domain after this action.
		 */
		ret = devm_add_action_or_reset(dev, pl061_dispose_irq_mappings, pl061);
		if (ret)
			return ret;
	}

	config.parent = dev;
	config.regmap = pl061->regmap;
	config.ngpio = data->ngpio;
	config.reg_dat_base = GPIO_REGMAP_ADDR(regs->dat);
	config.reg_set_base = GPIO_REGMAP_ADDR(regs->dat);
	config.reg_dir_out_base = GPIO_REGMAP_ADDR(regs->dir);
	config.reg_mask_xlate = data->reg_mask_xlate;
	config.quirks = data->quirks;
	config.irq_domain = pl061->irq_domain;
	config.drvdata = pl061;

	gpio_regmap = devm_gpio_regmap_register(dev, &config);
	if (IS_ERR(gpio_regmap))
		return PTR_ERR(gpio_regmap);

	if (irq) {
		irq_set_chained_handler_and_data(irq, pl061_irq_handler, pl061);
		ret = devm_add_action_or_reset(dev, pl061_remove_chained_handler, pl061);
		if (ret)
			return ret;
	}

	amba_set_drvdata(adev, pl061);
	dev_info(dev, "PL061 GPIO chip registered\n");

	return 0;
}

static void pl061_cache_ctrl_regs(struct pl061 *pl061, unsigned int *dir)
{
	const struct pl061_regs *regs = pl061->data->regs;
	unsigned int val;

	regmap_read(pl061->regmap, regs->dir, dir);
	regmap_read(pl061->regmap, regs->is, &val);
	regmap_read(pl061->regmap, regs->ibe, &val);
	regmap_read(pl061->regmap, regs->iev, &val);
	regmap_read(pl061->regmap, regs->ie, &val);
}

static int pl061_suspend(struct device *dev)
{
	struct pl061 *pl061 = dev_get_drvdata(dev);
	unsigned long dir_mask;
	unsigned int dir = 0;
	unsigned int offset;
	unsigned int val;

	if (!pl061->data->pm)
		return 0;

	pl061_cache_ctrl_regs(pl061, &dir);

	pl061->saved_dat = 0;
	dir_mask = dir;
	for_each_set_bit(offset, &dir_mask, pl061->data->ngpio) {
		val = 0;
		regmap_read_bypassed(pl061->regmap,
				     BIT(offset + PL061_DATA_OFFSET), &val);
		pl061->saved_dat |= val;
	}

	return 0;
}

static int pl061_resume(struct device *dev)
{
	struct pl061 *pl061 = dev_get_drvdata(dev);
	const struct pl061_regs *regs;
	unsigned long dir_mask;
	unsigned int dir = 0;
	unsigned int offset;

	if (!pl061->data->pm)
		return 0;

	regs = pl061->data->regs;

	regmap_read(pl061->regmap, regs->dir, &dir);

	regcache_mark_dirty(pl061->regmap);
	regcache_sync_region(pl061->regmap, regs->dir, regs->dir);

	dir_mask = dir;
	for_each_set_bit(offset, &dir_mask, pl061->data->ngpio)
		regmap_write(pl061->regmap, BIT(offset + PL061_DATA_OFFSET),
			     pl061->saved_dat & BIT(offset));

	return regcache_sync_region(pl061->regmap, regs->is, regs->ie);
}

static DEFINE_SIMPLE_DEV_PM_OPS(pl061_dev_pm_ops, pl061_suspend, pl061_resume);

static const struct amba_id pl061_ids[] = {
	{
		.id	= 0x00041061,
		.mask	= 0x000fffff,
		.data	= (void *)&pl061_arm,
	},
	{
		.id	= (AMBA_VENDOR_AMBARELLA << 12) | 0x061,
		.mask	= 0x000fffff,
		.data	= (void *)&pl061_ambarella,
	},
	{ 0, 0 },
};
MODULE_DEVICE_TABLE(amba, pl061_ids);

static struct amba_driver pl061_gpio_driver = {
	.drv = {
		.name	= "pl061_gpio",
		.pm	= pm_sleep_ptr(&pl061_dev_pm_ops),
	},
	.id_table	= pl061_ids,
	.probe		= pl061_probe,
};
module_amba_driver(pl061_gpio_driver);

MODULE_DESCRIPTION("Driver for the ARM PrimeCell(tm) General Purpose Input/Output (PL061)");
MODULE_LICENSE("GPL v2");
