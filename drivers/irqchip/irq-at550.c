// SPDX-License-Identifier: GPL-2.0-only
/*
 * SiRF AT550 interrupt controller
 *
 * 64 level-sensitive sources in two banks of 32. A set bit in a MASK
 * register enables a source, a clear bit in a LEVEL register routes it to
 * the IRQ instead of the FIQ output. IRQ_ID holds the number of a pending
 * source, or AT550_IRQ_ID_NONE if no enabled source is pending.
 */

#define pr_fmt(fmt) "at550-intc: " fmt

#include <linux/bits.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/of_address.h>
#include <linux/printk.h>

#include <asm/exception.h>

#define AT550_IRQ_COUNT		64
#define AT550_IRQS_PER_BANK	32

#define AT550_MASK(bank)	(0x18 + (bank) * 4)
#define AT550_LEVEL(bank)	(0x20 + (bank) * 4)
#define AT550_CHIP_ID		0x34
#define AT550_IRQ_ID		0x38

#define AT550_CHIP_ID_MASK	GENMASK(15, 0)
#define AT550_CHIP_ID_AT550	0x1230

#define AT550_IRQ_ID_MASK	GENMASK(7, 0)
#define AT550_IRQ_ID_NONE	0xff

static void __iomem *at550_intc;
static struct irq_domain *at550_domain;

static void __iomem *at550_mask_reg(irq_hw_number_t hwirq)
{
	return at550_intc + AT550_MASK(hwirq / AT550_IRQS_PER_BANK);
}

static void at550_irq_mask(struct irq_data *d)
{
	void __iomem *reg = at550_mask_reg(d->hwirq);

	writel(readl(reg) & ~BIT(d->hwirq % AT550_IRQS_PER_BANK), reg);
}

static void at550_irq_unmask(struct irq_data *d)
{
	void __iomem *reg = at550_mask_reg(d->hwirq);

	writel(readl(reg) | BIT(d->hwirq % AT550_IRQS_PER_BANK), reg);
}

static const struct irq_chip at550_chip = {
	.name		= "at550-intc",
	.irq_mask	= at550_irq_mask,
	.irq_unmask	= at550_irq_unmask,
};

static int at550_irq_map(struct irq_domain *d, unsigned int virq,
			 irq_hw_number_t hwirq)
{
	if (hwirq >= AT550_IRQ_COUNT)
		return -EINVAL;

	irq_set_status_flags(virq, IRQ_LEVEL);
	irq_set_chip_and_handler(virq, &at550_chip, handle_level_irq);
	irq_set_noprobe(virq);

	return 0;
}

static const struct irq_domain_ops at550_domain_ops = {
	.map	= at550_irq_map,
	.xlate	= irq_domain_xlate_onecell,
};

static void __exception_irq_entry at550_handle_irq(struct pt_regs *regs)
{
	/* Bounded, so that a source which does not deassert cannot hang the CPU */
	for (unsigned int i = 0; i < AT550_IRQ_COUNT; i++) {
		unsigned int hwirq = readl(at550_intc + AT550_IRQ_ID) & AT550_IRQ_ID_MASK;

		if (hwirq == AT550_IRQ_ID_NONE)
			return;

		if (hwirq >= AT550_IRQ_COUNT) {
			pr_err_ratelimited("Invalid source %u\n", hwirq);
			return;
		}

		if (generic_handle_domain_irq(at550_domain, hwirq))
			return;
	}
}

static int __init at550_irq_init(struct device_node *node,
				 struct device_node *parent)
{
	u32 chip_id;
	int ret;

	if (parent || at550_intc)
		return -EINVAL;

	at550_intc = of_iomap(node, 0);
	if (!at550_intc)
		return -ENOMEM;

	chip_id = readl(at550_intc + AT550_CHIP_ID) & AT550_CHIP_ID_MASK;
	if (chip_id != AT550_CHIP_ID_AT550) {
		pr_err("Unexpected chip ID %#x\n", chip_id);
		ret = -ENODEV;
		goto err_unmap;
	}

	/* Disable all sources, then route them to IRQ. FIQ is not used. */
	writel(0, at550_intc + AT550_MASK(0));
	writel(0, at550_intc + AT550_MASK(1));
	writel(0, at550_intc + AT550_LEVEL(0));
	writel(0, at550_intc + AT550_LEVEL(1));

	at550_domain = irq_domain_create_linear(of_fwnode_handle(node),
						AT550_IRQ_COUNT,
						&at550_domain_ops, NULL);
	if (!at550_domain) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	ret = set_handle_irq(at550_handle_irq);
	if (ret)
		goto err_remove_domain;

	irq_set_default_domain(at550_domain);

	return 0;

err_remove_domain:
	irq_domain_remove(at550_domain);
	at550_domain = NULL;
err_unmap:
	iounmap(at550_intc);
	at550_intc = NULL;

	return ret;
}
IRQCHIP_DECLARE(at550, "sirf,at550-intc", at550_irq_init);
