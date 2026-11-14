// SPDX-License-Identifier: GPL-2.0-only
/*
 *  Atheros AR71xx/AR724x/AR913x MISC interrupt controller
 *
 *  Copyright (C) 2015 Alban Bedel <albeu@free.fr>
 *  Copyright (C) 2010-2011 Jaiganesh Narayanan <jnarayanan@atheros.com>
 *  Copyright (C) 2008-2011 Gabor Juhos <juhosg@openwrt.org>
 *  Copyright (C) 2008 Imre Kaloz <kaloz@openwrt.org>
 *
 *  Parts of this file are based on Atheros' 2.6.15/2.6.31 BSP
 */

#include <linux/irqchip.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#ifdef CONFIG_ATH79
#include <asm/time.h>
#endif

#define AR71XX_RESET_REG_MISC_INT_STATUS	0
#define AR71XX_RESET_REG_MISC_INT_ENABLE	4

#define ATH79_MISC_IRQ_COUNT			32
#define ATH79_MISC_PERF_IRQ			5
#define ATH79_MISC_SI_TIMERINT			BIT(28)

#ifdef CONFIG_ATH79
static struct irq_domain *ath79_misc_domain;

static void ath79_misc_set_perf_domain(struct irq_domain *domain)
{
	ath79_misc_domain = domain;
}

/* Called by the MIPS perf code when the first event is created. */
int get_c0_perfcount_int(void)
{
	unsigned int irq;

	if (!ath79_misc_domain)
		return -1;

	irq = irq_create_mapping(ath79_misc_domain, ATH79_MISC_PERF_IRQ);

	return irq ? irq : -1;
}
EXPORT_SYMBOL_GPL(get_c0_perfcount_int);
#else
static void ath79_misc_set_perf_domain(struct irq_domain *domain) { }
#endif

static void ath79_misc_irq_handler(struct irq_desc *desc)
{
	struct irq_domain *domain = irq_desc_get_handler_data(desc);
	struct irq_chip *chip = irq_desc_get_chip(desc);
	void __iomem *base = domain->host_data;
	u32 pending;

	chained_irq_enter(chip, desc);

	pending = __raw_readl(base + AR71XX_RESET_REG_MISC_INT_STATUS) &
		  __raw_readl(base + AR71XX_RESET_REG_MISC_INT_ENABLE);

	while (pending) {
		int bit = __ffs(pending);

		generic_handle_domain_irq(domain, bit);
		pending &= ~BIT(bit);
	}

	chained_irq_exit(chip, desc);
}

static void ar71xx_misc_irq_unmask(struct irq_data *d)
{
	void __iomem *base = irq_data_get_irq_chip_data(d);
	unsigned int irq = d->hwirq;
	u32 t;

	t = __raw_readl(base + AR71XX_RESET_REG_MISC_INT_ENABLE);
	__raw_writel(t | BIT(irq), base + AR71XX_RESET_REG_MISC_INT_ENABLE);

	/* flush write */
	__raw_readl(base + AR71XX_RESET_REG_MISC_INT_ENABLE);
}

static void ar71xx_misc_irq_mask(struct irq_data *d)
{
	void __iomem *base = irq_data_get_irq_chip_data(d);
	unsigned int irq = d->hwirq;
	u32 t;

	t = __raw_readl(base + AR71XX_RESET_REG_MISC_INT_ENABLE);
	__raw_writel(t & ~BIT(irq), base + AR71XX_RESET_REG_MISC_INT_ENABLE);

	/* flush write */
	__raw_readl(base + AR71XX_RESET_REG_MISC_INT_ENABLE);
}

static void ar724x_misc_irq_ack(struct irq_data *d)
{
	void __iomem *base = irq_data_get_irq_chip_data(d);
	unsigned int irq = d->hwirq;
	u32 t;

	t = __raw_readl(base + AR71XX_RESET_REG_MISC_INT_STATUS);
	__raw_writel(t & ~BIT(irq), base + AR71XX_RESET_REG_MISC_INT_STATUS);

	/* flush write */
	__raw_readl(base + AR71XX_RESET_REG_MISC_INT_STATUS);
}

static struct irq_chip ath79_misc_irq_chip = {
	.name		= "MISC",
	.irq_unmask	= ar71xx_misc_irq_unmask,
	.irq_mask	= ar71xx_misc_irq_mask,
};

static int misc_map(struct irq_domain *d, unsigned int irq, irq_hw_number_t hw)
{
	irq_set_chip_and_handler(irq, &ath79_misc_irq_chip, handle_level_irq);
	irq_set_chip_data(irq, d->host_data);
	return 0;
}

static const struct irq_domain_ops misc_irq_domain_ops = {
	.xlate = irq_domain_xlate_onecell,
	.map = misc_map,
};

static int ath79_misc_intc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct irq_domain *domain;
	void __iomem *base;
	u32 enable;
	int irq;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	domain = devm_irq_domain_create_linear(dev, dev_fwnode(dev),
					       ATH79_MISC_IRQ_COUNT,
					       &misc_irq_domain_ops, base);
	if (!domain)
		return dev_err_probe(dev, -ENOMEM, "failed to add the irq domain\n");

	/*
	 * Disable and clear all interrupts, except the MIPS timer interrupt:
	 * plat_time_init() enables it on QCA956x and TP9343, which have no
	 * jiffies without it, and that runs before this driver probes.
	 */
	enable = __raw_readl(base + AR71XX_RESET_REG_MISC_INT_ENABLE);
	__raw_writel(enable & ATH79_MISC_SI_TIMERINT,
		     base + AR71XX_RESET_REG_MISC_INT_ENABLE);
	__raw_writel(0, base + AR71XX_RESET_REG_MISC_INT_STATUS);

	irq_set_chained_handler_and_data(irq, ath79_misc_irq_handler, domain);
	ath79_misc_set_perf_domain(domain);

	return 0;
}

static int ar7100_misc_intc_probe(struct platform_device *pdev,
				  struct device_node *parent)
{
	ath79_misc_irq_chip.irq_mask_ack = ar71xx_misc_irq_mask;
	return ath79_misc_intc_probe(pdev);
}

static int ar7240_misc_intc_probe(struct platform_device *pdev,
				  struct device_node *parent)
{
	ath79_misc_irq_chip.irq_ack = ar724x_misc_irq_ack;
	return ath79_misc_intc_probe(pdev);
}

IRQCHIP_PLATFORM_DRIVER_BEGIN(ath79_misc_intc)
IRQCHIP_MATCH("qca,ar7100-misc-intc", ar7100_misc_intc_probe)
IRQCHIP_MATCH("qca,ar7240-misc-intc", ar7240_misc_intc_probe)
IRQCHIP_PLATFORM_DRIVER_END(ath79_misc_intc)
MODULE_DESCRIPTION("Atheros AR71xx/AR724x/AR913x MISC interrupt controller");
MODULE_LICENSE("GPL");
