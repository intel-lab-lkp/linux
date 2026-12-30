// SPDX-License-Identifier: GPL-2.0-only
/*
 * gpio-amdptpci.c - AMD Promontory PCI GPIO Controller Driver
 *
 * INT_* and WAKE_* are independent paths. INT is configured by
 * irq_set_type() and disabled across suspend; WAKE is configured only
 * by irq_set_wake() and reports events in WAKE_STAT during sleep.
 *
 * Copyright (C) 2026 ASMedia Technology Inc.
 * Author:	Chloe Chen <chloe_chen@asmedia.com.tw>
 *		YD Tseng <yd_tseng@asmedia.com.tw>
 */

#include <linux/bits.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/generic.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/pm_wakeup.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/bitops.h>
#include <linux/atomic.h>

#define PT27_NUM_GPIOS          24
#define PT27_WAKE_GPIOS         12
#define PT27_GPIO_MASK          GENMASK(PT27_NUM_GPIOS - 1, 0)
#define PT27_WAKE_MASK          GENMASK(PT27_WAKE_GPIOS - 1, 0)

#define PT27_REG_DIR            0x0000
#define PT27_REG_IN             0x0004
#define PT27_REG_OUT            0x0008
#define PT27_REG_INT_EN         0x000C
#define PT27_REG_INT_LVL        0x0010
#define PT27_REG_INT_MODE0      0x0014
#define PT27_REG_INT_MODE1      0x0018
#define PT27_REG_INT_STAT       0x001C
#define PT27_REG_INT_MASK       0x0020
#define PT27_REG_INT_CTL        0x0024

#define PT27_REG_WAKE_EN        0x0034
#define PT27_REG_WAKE_LVL       0x0036
#define PT27_REG_WAKE_MODE      0x0038
#define PT27_REG_WAKE_STAT      0x003A

#define PT27_INT_MODE_MASK      0x3U
#define PT27_MODE_LEVEL         0x0U
#define PT27_MODE_RISING        0x1U
#define PT27_MODE_FALLING       0x2U
#define PT27_MODE_BOTH          0x3U

#define PT27_INT_CTL_MODE       BIT(0)
#define PT27_INT_CTL_PAD_EN     BIT(2)

#define PT27_AUTOSUSPEND_DELAY_MS   2000

struct pt27_saved_regs {
	u32 dir;
	u32 out;
	u32 int_en;
	u32 int_lvl;
	u32 int_mode0;
	u16 int_mode1;
	u32 int_mask;
	u8  int_ctl;
	u16 wake_en;
	u16 wake_lvl;
	u16 wake_mode;
};

struct pt27_gpio {
	struct device			*dev;
	struct gpio_generic_chip	gen;
	void __iomem			*base;

	int (*orig_dir_in)(struct gpio_chip *gc, unsigned int gpio);
	int (*orig_get_dir)(struct gpio_chip *gc, unsigned int gpio);

	struct pt27_saved_regs		saved;
	atomic_t			pm_refs;
	u16				resume_wake_status;
	int				irq;
};

static void pt27_save_regs(struct pt27_gpio *chip)
{
	chip->saved.dir       = ioread32(chip->base + PT27_REG_DIR);
	chip->saved.out       = ioread32(chip->base + PT27_REG_OUT);

	chip->saved.int_en    = ioread32(chip->base + PT27_REG_INT_EN);
	chip->saved.int_lvl   = ioread32(chip->base + PT27_REG_INT_LVL);
	chip->saved.int_mode0 = ioread32(chip->base + PT27_REG_INT_MODE0);
	chip->saved.int_mode1 = ioread16(chip->base + PT27_REG_INT_MODE1);
	chip->saved.int_mask  = ioread32(chip->base + PT27_REG_INT_MASK);
	chip->saved.int_ctl   = ioread8(chip->base + PT27_REG_INT_CTL);

	chip->saved.wake_en   = ioread16(chip->base + PT27_REG_WAKE_EN);
	chip->saved.wake_lvl  = ioread16(chip->base + PT27_REG_WAKE_LVL);
	chip->saved.wake_mode = ioread16(chip->base + PT27_REG_WAKE_MODE);
}

static void pt27_restore_regs(struct pt27_gpio *chip)
{

	iowrite32(0,              chip->base + PT27_REG_INT_EN);
	iowrite32(PT27_GPIO_MASK, chip->base + PT27_REG_INT_MASK);

	iowrite32(chip->saved.out,       chip->base + PT27_REG_OUT);
	iowrite32(chip->saved.dir,       chip->base + PT27_REG_DIR);

	iowrite32(chip->saved.int_lvl,   chip->base + PT27_REG_INT_LVL);
	iowrite32(chip->saved.int_mode0, chip->base + PT27_REG_INT_MODE0);
	iowrite16(chip->saved.int_mode1, chip->base + PT27_REG_INT_MODE1);
	iowrite8(chip->saved.int_ctl,    chip->base + PT27_REG_INT_CTL);

	iowrite16(chip->saved.wake_lvl,  chip->base + PT27_REG_WAKE_LVL);
	iowrite16(chip->saved.wake_mode, chip->base + PT27_REG_WAKE_MODE);
	iowrite16(chip->saved.wake_en,   chip->base + PT27_REG_WAKE_EN);

	iowrite32(PT27_GPIO_MASK,  chip->base + PT27_REG_INT_STAT);

	iowrite32(chip->saved.int_mask, chip->base + PT27_REG_INT_MASK);
	iowrite32(chip->saved.int_en,   chip->base + PT27_REG_INT_EN);
	ioread32(chip->base + PT27_REG_INT_EN);
}

static int pt27_gpio_request(struct gpio_chip *gc, unsigned int offset)
{
	struct pt27_gpio *chip = gpiochip_get_data(gc);
	int   ret;

	ret = pm_runtime_resume_and_get(chip->dev);
	if (ret < 0) {
		dev_err(gc->parent, "%s: cannot resume for GPIO%u: %d\n",  __func__, offset, ret);
		return ret;
	}

	atomic_inc(&chip->pm_refs);
	return 0;
}

static void pt27_gpio_free(struct gpio_chip *gc, unsigned int offset)
{
	struct pt27_gpio *chip = gpiochip_get_data(gc);

	atomic_dec(&chip->pm_refs);
	pm_runtime_put_autosuspend(chip->dev);
}

static int pt27_irq_reqres(struct irq_data *d)
{
	struct gpio_chip *gc   = irq_data_get_irq_chip_data(d);
	struct pt27_gpio *chip = gpiochip_get_data(gc);
	int   ret;

	ret = pm_runtime_resume_and_get(chip->dev);
	if (ret < 0) {
		dev_err(gc->parent, "%s: Fail to resume controller for IRQ: %d\n",  __func__, ret);
		return ret;
	}

	ret = gpiochip_reqres_irq(gc, irqd_to_hwirq(d));
	if (ret) {
		pm_runtime_put_autosuspend(chip->dev);
		return ret;
	}

	atomic_inc(&chip->pm_refs);
	return 0;
}

static void pt27_irq_relres(struct irq_data *d)
{
	struct gpio_chip *gc   = irq_data_get_irq_chip_data(d);
	struct pt27_gpio *chip = gpiochip_get_data(gc);

	gpiochip_relres_irq(gc, irqd_to_hwirq(d));
	atomic_dec(&chip->pm_refs);
	pm_runtime_put_autosuspend(chip->dev);
}

static void pt27_irq_lock(struct irq_data *d)
{
	struct gpio_chip *gc   = irq_data_get_irq_chip_data(d);
	struct pt27_gpio *chip = gpiochip_get_data(gc);
	int   ret;

	ret = pm_runtime_resume_and_get(chip->dev);
	if (ret < 0) {
		dev_err(gc->parent, "irq_bus_lock: resume failed: %d\n", ret);
		pm_runtime_get_noresume(chip->dev);
	}
}

static void pt27_irq_unlock(struct irq_data *d)
{
	struct gpio_chip *gc   = irq_data_get_irq_chip_data(d);
	struct pt27_gpio *chip = gpiochip_get_data(gc);

	pm_runtime_put_autosuspend(chip->dev);
}

static int pt27_dir_in(struct gpio_chip *gc, unsigned int gpio)
{
	struct pt27_gpio *chip = gpiochip_get_data(gc);
	int ret;

	ret = pm_runtime_resume_and_get(chip->dev);
	if (ret)
		return ret;

	ret = chip->orig_dir_in(gc, gpio);

	pm_runtime_put_autosuspend(chip->dev);
	return ret;
}

static int pt27_get_dir(struct gpio_chip *gc, unsigned int gpio)
{
	struct pt27_gpio *chip = gpiochip_get_data(gc);
	int ret;

	ret = pm_runtime_resume_and_get(chip->dev);
	if (ret)
		return ret;

	ret = chip->orig_get_dir(gc, gpio);

	pm_runtime_put_autosuspend(chip->dev);
	return ret;
}

static void pt27_irq_mask(struct irq_data *d)
{
	struct gpio_chip *gc   = irq_data_get_irq_chip_data(d);
	struct pt27_gpio *chip = gpiochip_get_data(gc);
	irq_hw_number_t   hwirq = irqd_to_hwirq(d);

	guard(gpio_generic_lock_irqsave)(&chip->gen);

	chip->saved.int_mask |= BIT(hwirq);
	if (!pm_runtime_status_suspended(chip->dev))
		iowrite32(chip->saved.int_mask, chip->base + PT27_REG_INT_MASK);

	gpiochip_disable_irq(gc, hwirq);
}

static void pt27_irq_unmask(struct irq_data *d)
{
	struct gpio_chip *gc   = irq_data_get_irq_chip_data(d);
	struct pt27_gpio *chip = gpiochip_get_data(gc);
	irq_hw_number_t   hwirq = irqd_to_hwirq(d);

	gpiochip_enable_irq(gc, hwirq);

	guard(gpio_generic_lock_irqsave)(&chip->gen);
	chip->saved.int_mask &= ~BIT(hwirq);

	if (!pm_runtime_status_suspended(chip->dev))
		iowrite32(chip->saved.int_mask, chip->base + PT27_REG_INT_MASK);
}

static void pt27_irq_ack(struct irq_data *d)
{
	struct gpio_chip *gc   = irq_data_get_irq_chip_data(d);
	struct pt27_gpio *chip = gpiochip_get_data(gc);

	guard(gpio_generic_lock_irqsave)(&chip->gen);

	if (!pm_runtime_status_suspended(chip->dev))
		iowrite32(BIT(irqd_to_hwirq(d)), chip->base + PT27_REG_INT_STAT);
}

static int pt27_irq_set_type(struct irq_data *d, unsigned int type)
{
	struct gpio_chip *gc   = irq_data_get_irq_chip_data(d);
	struct pt27_gpio *chip = gpiochip_get_data(gc);
	irq_hw_number_t   hwirq = irqd_to_hwirq(d);
	bool wake_enabled = irqd_is_wakeup_set(d);
	u16 wake_lvl, wake_mode;
	u8  lvl_bit, mode_val;
	unsigned int shift;

	switch (type) {
	case IRQ_TYPE_LEVEL_HIGH:
		lvl_bit = 1;
		mode_val = PT27_MODE_LEVEL;
		break;

	case IRQ_TYPE_LEVEL_LOW:
		lvl_bit = 0;
		mode_val = PT27_MODE_LEVEL;
		break;

	case IRQ_TYPE_EDGE_RISING:
		lvl_bit = 1;
		mode_val = PT27_MODE_RISING;
		break;

	case IRQ_TYPE_EDGE_FALLING:
		lvl_bit = 0;
		mode_val = PT27_MODE_FALLING;
		break;

	case IRQ_TYPE_EDGE_BOTH:
		if (wake_enabled)
			return -EOPNOTSUPP;
		lvl_bit = 0;
		mode_val = PT27_MODE_BOTH;
		break;

	default:
		return -EINVAL;

	}

	scoped_guard(gpio_generic_lock_irqsave, &chip->gen) {
		if (wake_enabled && pm_runtime_status_suspended(chip->dev))
			return -EIO;

		if (lvl_bit)
			chip->saved.int_lvl |= BIT(hwirq);
		else
			chip->saved.int_lvl &= ~BIT(hwirq);

		if (hwirq < 16) {
			shift = hwirq * 2;
			chip->saved.int_mode0 &= ~(PT27_INT_MODE_MASK << shift);
			chip->saved.int_mode0 |= (u32)mode_val << shift;
		} else {
			shift = (hwirq - 16) * 2;
			chip->saved.int_mode1 &= (u16)~(PT27_INT_MODE_MASK << shift);
			chip->saved.int_mode1 |= (u16)((u16)mode_val << shift);
		}

		if (!pm_runtime_status_suspended(chip->dev)) {

			iowrite32(chip->saved.int_lvl,   chip->base + PT27_REG_INT_LVL);
			iowrite32(chip->saved.int_mode0, chip->base + PT27_REG_INT_MODE0);
			iowrite16(chip->saved.int_mode1, chip->base + PT27_REG_INT_MODE1);
			iowrite32(BIT(hwirq), chip->base + PT27_REG_INT_STAT);

			if (wake_enabled) {
				wake_lvl = ioread16(chip->base + PT27_REG_WAKE_LVL);
				wake_mode = ioread16(chip->base + PT27_REG_WAKE_MODE);
				if (type & IRQ_TYPE_LEVEL_MASK)
					wake_mode |= BIT(hwirq);
				else
					wake_mode &= ~BIT(hwirq);
				if (type == IRQ_TYPE_LEVEL_HIGH || type == IRQ_TYPE_EDGE_RISING)
					wake_lvl |= BIT(hwirq);
				else
					wake_lvl &= ~BIT(hwirq);

				iowrite16(wake_lvl, chip->base + PT27_REG_WAKE_LVL);
				iowrite16(wake_mode, chip->base + PT27_REG_WAKE_MODE);
			}
		}
	}

	if (type & IRQ_TYPE_LEVEL_MASK)
		irq_set_handler_locked(d, handle_level_irq);
	else
		irq_set_handler_locked(d, handle_edge_irq);

	return 0;
}

static int pt27_irq_set_wake(struct irq_data *d, unsigned int on)
{
	struct gpio_chip *gc   = irq_data_get_irq_chip_data(d);
	struct pt27_gpio *chip = gpiochip_get_data(gc);
	irq_hw_number_t   hwirq = irqd_to_hwirq(d);
	unsigned int trig = irqd_get_trigger_type(d);
	u16     wake_en, wake_lvl, wake_mode;

	if (hwirq >= PT27_WAKE_GPIOS) {
		dev_dbg(chip->dev, "%s: GPIO%lu does not support wake (max GPIO%u)\n", __func__, hwirq, PT27_WAKE_GPIOS - 1);
		return -EINVAL;
	}

	if (on && trig == IRQ_TYPE_NONE)
		return -EINVAL;

	if (on && trig == IRQ_TYPE_EDGE_BOTH)
		return -EOPNOTSUPP;

	if (pm_runtime_status_suspended(chip->dev))
		return -EIO;

	guard(gpio_generic_lock_irqsave)(&chip->gen);

	wake_en   = ioread16(chip->base + PT27_REG_WAKE_EN);
	wake_lvl  = ioread16(chip->base + PT27_REG_WAKE_LVL);
	wake_mode = ioread16(chip->base + PT27_REG_WAKE_MODE);

	if (on) {
		wake_en |= BIT(hwirq);
		if (trig & IRQ_TYPE_LEVEL_MASK) {
			wake_mode |= BIT(hwirq);
			if (trig == IRQ_TYPE_LEVEL_HIGH)
				wake_lvl |= BIT(hwirq);
			else
				wake_lvl &= ~BIT(hwirq);
		} else {
			wake_mode &= ~BIT(hwirq);
			if (trig == IRQ_TYPE_EDGE_RISING)
				wake_lvl |= BIT(hwirq);
			else
				wake_lvl &= ~BIT(hwirq);
		}
	} else {
		wake_en &= ~BIT(hwirq);
	}

	iowrite16(wake_lvl,  chip->base + PT27_REG_WAKE_LVL);
	iowrite16(wake_mode, chip->base + PT27_REG_WAKE_MODE);
	if (on)
		iowrite16(BIT(hwirq), chip->base + PT27_REG_WAKE_STAT);
	iowrite16(wake_en,   chip->base + PT27_REG_WAKE_EN);
	return 0;
}

static const struct irq_chip pt27_gpio_irq_chip = {
	.name				= "pt27_gpio",
	.irq_ack				= pt27_irq_ack,
	.irq_mask			= pt27_irq_mask,
	.irq_unmask			= pt27_irq_unmask,
	.irq_set_type			= pt27_irq_set_type,
	.irq_set_wake			= pt27_irq_set_wake,
	.irq_request_resources		= pt27_irq_reqres,
	.irq_release_resources		= pt27_irq_relres,
	.irq_bus_lock			= pt27_irq_lock,
	.irq_bus_sync_unlock		= pt27_irq_unlock,
	.flags				= IRQCHIP_IMMUTABLE,
};

static irqreturn_t pt27_gpio_isr(int irq, void *data)
{
	struct pt27_gpio *chip = data;
	irqreturn_t ret = IRQ_NONE;
	unsigned long pending;
	unsigned int hwirq;

	do {
		scoped_guard(gpio_generic_lock_irqsave, &chip->gen) {
			pending = ioread32(chip->base + PT27_REG_INT_STAT) &
				  ~ioread32(chip->base + PT27_REG_INT_MASK) &
				  ioread32(chip->base + PT27_REG_INT_EN) &
				  PT27_GPIO_MASK;
		}

		for_each_set_bit(hwirq, &pending, PT27_NUM_GPIOS) {
			ret = IRQ_HANDLED;

			if (generic_handle_domain_irq(chip->gen.gc.irq.domain, hwirq)) {
				dev_warn_ratelimited(chip->dev, "unhandled GPIO%u IRQ, masking\n", hwirq);

				guard(gpio_generic_lock_irqsave)(&chip->gen);
				chip->saved.int_mask |= BIT(hwirq);
				iowrite32(chip->saved.int_mask, chip->base + PT27_REG_INT_MASK);
				iowrite32(BIT(hwirq), chip->base + PT27_REG_INT_STAT);
			}
		}
	} while (pending);

	return ret;
}

static void pt27_hw_clear(void *data)
{
	struct pt27_gpio *chip = data;

	iowrite32(0, chip->base + PT27_REG_INT_EN);
	iowrite32(PT27_GPIO_MASK, chip->base + PT27_REG_INT_MASK);
	iowrite32(PT27_GPIO_MASK, chip->base + PT27_REG_INT_STAT);
	iowrite16(0, chip->base + PT27_REG_WAKE_EN);
	iowrite16(PT27_WAKE_MASK, chip->base + PT27_REG_WAKE_STAT);

	while (atomic_dec_if_positive(&chip->pm_refs) >= 0)
		pm_runtime_put_autosuspend(chip->dev);
}

static void pt27_hw_init(struct pt27_gpio *chip)
{
	u8 int_ctl;

	int_ctl  = ioread8(chip->base + PT27_REG_INT_CTL);
	int_ctl |=  PT27_INT_CTL_MODE;
	int_ctl &= ~PT27_INT_CTL_PAD_EN;
	iowrite8(int_ctl, chip->base + PT27_REG_INT_CTL);

	pt27_hw_clear(chip);
}

static int pt27_gpio_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct gpio_generic_chip_config config = { };
	struct pt27_gpio *chip;
	struct gpio_chip *gc;
	struct gpio_irq_chip *girq;
	int ret;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = dev;
	pci_set_drvdata(pdev, chip);

	ret = pcim_enable_device(pdev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable PCI device\n");

	chip->base = pcim_iomap_region(pdev, 0, "pt27_gpio");
	if (IS_ERR(chip->base))
		return dev_err_probe(dev, PTR_ERR(chip->base), "failed to claim and map BAR0\n");

	pci_set_master(pdev);

	ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_MSIX);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to allocate MSI/MSI-X vector\n");

	chip->irq = pci_irq_vector(pdev, 0);

	pt27_hw_init(chip);
	pt27_save_regs(chip);

	ret = devm_add_action_or_reset(dev, pt27_hw_clear, chip);
	if (ret)
		return ret;

	config.dev    = dev;
	config.sz     = 4;
	config.dat    = chip->base + PT27_REG_IN;
	config.set    = chip->base + PT27_REG_OUT;
	config.dirout = chip->base + PT27_REG_DIR;
	config.flags  = GPIO_GENERIC_READ_OUTPUT_REG_SET;

	ret = gpio_generic_chip_init(&chip->gen, &config);
	if (ret)
		return dev_err_probe(dev, ret, "generic chip init failed\n");

	gc = &chip->gen.gc;
	gc->label     = dev_name(dev);
	gc->parent    = dev;
	gc->owner     = THIS_MODULE;
	gc->base      = -1;
	gc->ngpio     = PT27_NUM_GPIOS;
	gc->can_sleep = true;
	gc->request   = pt27_gpio_request;
	gc->free      = pt27_gpio_free;

	chip->orig_dir_in  = chip->gen.gc.direction_input;
	chip->orig_get_dir = chip->gen.gc.get_direction;
	gc->direction_input  = pt27_dir_in;
	gc->get_direction = pt27_get_dir;

	girq = &gc->irq;
	gpio_irq_chip_set_chip(girq, &pt27_gpio_irq_chip);
	girq->parent_handler = NULL;
	girq->num_parents    = 0;
	girq->parents        = NULL;
	girq->default_type   = IRQ_TYPE_NONE;
	girq->handler        = handle_bad_irq;

	ret = devm_device_init_wakeup(dev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable wake capability\n");

	dev_pm_set_driver_flags(dev, DPM_FLAG_SMART_SUSPEND);

	pm_runtime_set_autosuspend_delay(dev, PT27_AUTOSUSPEND_DELAY_MS);
	pm_runtime_use_autosuspend(dev);

	/* Disable GPIO interrupts. */
	iowrite32(0, chip->base + PT27_REG_INT_EN);

	ret = devm_gpiochip_add_data(dev, gc, chip);
	if (ret) {
		dev_err_probe(dev, ret, "failed to register GPIO chip\n");
		goto err_pm_disable;
	}

	ret = devm_request_irq(dev, chip->irq, pt27_gpio_isr, IRQF_NO_THREAD, dev_name(dev), chip);
	if (ret) {
		dev_err_probe(dev, ret, "failed to request IRQ %d\n", chip->irq);
		goto err_pm_disable;
	}

	/* Enable GPIO interrupts. */
	iowrite32(PT27_GPIO_MASK, chip->base + PT27_REG_INT_EN);

	dev_info(dev,
		"PT27 GPIO controller: %u GPIOs (%u wake-capable), IRQ=%d (%s)\n",
		PT27_NUM_GPIOS, PT27_WAKE_GPIOS,
		chip->irq,
		pdev->msix_enabled ? "MSI-X" : "MSI");

	pm_runtime_put_noidle(dev);
	pm_runtime_allow(dev);
	return 0;

err_pm_disable:
	pm_runtime_dont_use_autosuspend(dev);
	return ret;
}

static void pt27_gpio_remove(struct pci_dev *pdev)
{
	struct device *dev = &pdev->dev;

	pm_runtime_forbid(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_dont_use_autosuspend(dev);

}

static int __maybe_unused pt27_gpio_suspend__noirq(struct device *dev)
{
	struct pt27_gpio *chip = dev_get_drvdata(dev);

	if (pm_runtime_status_suspended(dev))
		return 0;

	scoped_guard(gpio_generic_lock_irqsave, &chip->gen) {
		pt27_save_regs(chip);

		iowrite32(0, chip->base + PT27_REG_INT_EN);
		iowrite16(0, chip->base + PT27_REG_WAKE_EN);
		iowrite16(PT27_WAKE_MASK, chip->base + PT27_REG_WAKE_STAT);

		if (device_may_wakeup(dev))
			iowrite16(chip->saved.wake_en & PT27_WAKE_MASK, chip->base + PT27_REG_WAKE_EN);

		/* Flush posted PCI writes. */
		ioread16(chip->base + PT27_REG_WAKE_EN);
	}

	synchronize_irq(chip->irq);
	return 0;
}

static int __maybe_unused pt27_gpio_resume__noirq(struct device *dev)
{
	struct pt27_gpio *chip = dev_get_drvdata(dev);
	u16 wake_status;

	if (pm_runtime_status_suspended(dev))
		return 0;

	scoped_guard(gpio_generic_lock_irqsave, &chip->gen) {
		wake_status = ioread16(chip->base + PT27_REG_WAKE_STAT) & PT27_WAKE_MASK;
		if (wake_status)
			iowrite16(wake_status, chip->base + PT27_REG_WAKE_STAT);

		if (device_may_wakeup(dev))
			chip->resume_wake_status = wake_status & chip->saved.wake_en;

		pt27_restore_regs(chip);
	}
	return 0;
}

static int __maybe_unused pt27_gpio_resume(struct device *dev)
{
	struct pt27_gpio *chip = dev_get_drvdata(dev);
	unsigned long replay;
	unsigned int hwirq;

	scoped_guard(gpio_generic_lock_irqsave, &chip->gen) {
		replay = chip->resume_wake_status;
		chip->resume_wake_status = 0;
	}

	if (!replay)
		return 0;

	pm_wakeup_event(dev, 0);

	for_each_set_bit(hwirq, &replay, PT27_WAKE_GPIOS)
		generic_handle_domain_irq_safe(chip->gen.gc.irq.domain, hwirq);

	return 0;
}

static int __maybe_unused pt27_gpio_runtime_suspend(struct device *dev)
{
	struct pt27_gpio *chip = dev_get_drvdata(dev);

	scoped_guard(gpio_generic_lock_irqsave, &chip->gen) {
		pt27_save_regs(chip);
		iowrite32(0, chip->base + PT27_REG_INT_EN);
		ioread32(chip->base + PT27_REG_INT_EN);
	}

	synchronize_irq(chip->irq);
	return 0;
}

static int __maybe_unused pt27_gpio_runtime_resume(struct device *dev)
{
	struct pt27_gpio *chip = dev_get_drvdata(dev);
	u16 wake_status;

	wake_status = ioread16(chip->base + PT27_REG_WAKE_STAT) & PT27_WAKE_MASK;
	if (wake_status)
		iowrite16(wake_status, chip->base + PT27_REG_WAKE_STAT);

	guard(gpio_generic_lock_irqsave)(&chip->gen);
		pt27_restore_regs(chip);

	return 0;
}

static const struct dev_pm_ops pt27_gpio_pm_ops __maybe_unused = {
	NOIRQ_SYSTEM_SLEEP_PM_OPS(pt27_gpio_suspend__noirq, pt27_gpio_resume__noirq)
	SYSTEM_SLEEP_PM_OPS(NULL, pt27_gpio_resume)
	RUNTIME_PM_OPS(pt27_gpio_runtime_suspend, pt27_gpio_runtime_resume, NULL)
};

#define PCI_DEVICE_ID_PT27	0x444b

static const struct pci_device_id pt27_gpio_pci_ids[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_AMD, PCI_DEVICE_ID_PT27) },
	{ }
};
MODULE_DEVICE_TABLE(pci, pt27_gpio_pci_ids);

static struct pci_driver pt27_gpio_pci_driver = {
	.name     = "ptpci-gpio",
	.id_table = pt27_gpio_pci_ids,
	.probe    = pt27_gpio_probe,
	.remove   = pt27_gpio_remove,
	.driver   = {
		.pm = pm_ptr(&pt27_gpio_pm_ops),
	},
};

module_pci_driver(pt27_gpio_pci_driver);

MODULE_AUTHOR("Chloe Chen <chloe_chen@asmedia.com.tw>");
MODULE_AUTHOR("YD Tseng <yd_tseng@asmedia.com.tw>");
MODULE_DESCRIPTION("AMD Promontory PCI GPIO Driver");
MODULE_LICENSE("GPL");
