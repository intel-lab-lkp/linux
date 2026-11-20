// SPDX-License-Identifier: GPL-2.0-only
/*
 * Cortina Systems CS75xx peripheral interrupt controller
 *
 * The low speed peripherals on the register bus (timers, GPIO banks, I2C,
 * MDIO, SPI, ...) share a single GIC interrupt. A status register shows
 * the level of the 15 sources and an enable register masks them; there is
 * nothing to acknowledge, the sources are cleared in the peripherals.
 */

#include <linux/bitops.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>

#define CS75XX_INTC_STATUS	0x00
#define CS75XX_INTC_ENABLE	0x04

#define CS75XX_INTC_NR_IRQS	15

static void cs75xx_intc_handler(struct irq_desc *desc)
{
	struct irq_domain *domain = irq_desc_get_handler_data(desc);
	struct irq_chip *chip = irq_desc_get_chip(desc);
	struct irq_chip_generic *gc;
	unsigned long pending;
	unsigned int hwirq;

	gc = irq_get_domain_generic_chip(domain, 0);
	chained_irq_enter(chip, desc);

	pending = readl(gc->reg_base + CS75XX_INTC_STATUS) & gc->mask_cache;
	for_each_set_bit(hwirq, &pending, CS75XX_INTC_NR_IRQS)
		generic_handle_domain_irq(domain, hwirq);

	chained_irq_exit(chip, desc);
}

static int __init cs75xx_intc_init(struct device_node *np, struct device_node *parent)
{
	struct irq_chip_generic *gc;
	struct irq_domain *domain;
	struct resource res;
	void __iomem *base;
	int parent_irq;
	int ret;

	ret = of_address_to_resource(np, 0, &res);
	if (ret)
		return ret;

	base = of_io_request_and_map(np, 0, of_node_full_name(np));
	if (IS_ERR(base)) {
		pr_err("%pOF: unable to map registers\n", np);
		return PTR_ERR(base);
	}

	/* Mask everything before the chained handler is installed */
	writel(0, base + CS75XX_INTC_ENABLE);

	parent_irq = irq_of_parse_and_map(np, 0);
	if (!parent_irq) {
		pr_err("%pOF: unable to map parent interrupt\n", np);
		ret = -EINVAL;
		goto err_unmap;
	}

	domain = irq_domain_create_linear(of_fwnode_handle(np), CS75XX_INTC_NR_IRQS,
					  &irq_generic_chip_ops, NULL);
	if (!domain) {
		ret = -ENOMEM;
		goto err_dispose;
	}

	ret = irq_alloc_domain_generic_chips(domain, CS75XX_INTC_NR_IRQS, 1, "cs75xx-intc",
					     handle_level_irq, IRQ_NOREQUEST,
					     IRQ_LEVEL | IRQ_NOPROBE, IRQ_GC_INIT_MASK_CACHE);
	if (ret)
		goto err_domain;

	gc = irq_get_domain_generic_chip(domain, 0);
	gc->reg_base = base;
	gc->chip_types[0].regs.mask = CS75XX_INTC_ENABLE;
	gc->chip_types[0].chip.irq_mask = irq_gc_mask_clr_bit;
	gc->chip_types[0].chip.irq_unmask = irq_gc_mask_set_bit;

	irq_set_chained_handler_and_data(parent_irq, cs75xx_intc_handler, domain);

	return 0;

err_domain:
	irq_domain_remove(domain);
err_dispose:
	irq_dispose_mapping(parent_irq);
err_unmap:
	iounmap(base);
	release_mem_region(res.start, resource_size(&res));
	return ret;
}

IRQCHIP_DECLARE(cs7542_intc, "cortina,cs7542-intc", cs75xx_intc_init);
