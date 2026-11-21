// SPDX-License-Identifier: GPL-2.0-only
/* SiRF AT550 interrupt controller. */
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/of_address.h>
#include <asm/exception.h>

#define AT550_IRQ_COUNT	64
#define AT550_MASK	0x18
#define AT550_LEVEL	0x20
#define AT550_CHIP_ID	0x34
#define AT550_IRQ_ID	0x38

static void __iomem *at550_intc;
static struct irq_domain *at550_domain;

static void at550_irq_mask(struct irq_data *data)
{
	void __iomem *reg = at550_intc + AT550_MASK + (data->hwirq / 32) * 4;

	writel(readl(reg) & ~BIT(data->hwirq % 32), reg);
}

static void at550_irq_unmask(struct irq_data *data)
{
	void __iomem *reg = at550_intc + AT550_MASK + (data->hwirq / 32) * 4;

	writel(readl(reg) | BIT(data->hwirq % 32), reg);
}

static struct irq_chip at550_chip = {
	.name = "at550-intc",
	.irq_mask = at550_irq_mask,
	.irq_unmask = at550_irq_unmask,
};

static int at550_irq_map(struct irq_domain *domain, unsigned int irq,
			irq_hw_number_t hwirq)
{
	if (hwirq >= AT550_IRQ_COUNT)
		return -EINVAL;
	irq_set_status_flags(irq, IRQ_LEVEL);
	irq_set_chip_and_handler(irq, &at550_chip, handle_level_irq);
	irq_set_noprobe(irq);
	return 0;
}

static const struct irq_domain_ops at550_domain_ops = {
	.map = at550_irq_map,
	.xlate = irq_domain_xlate_onecell,
};

static void __exception_irq_entry at550_handle_irq(struct pt_regs *regs)
{
	unsigned int count, hwirq;

	for (count = 0; count < AT550_IRQ_COUNT; count++) {
		hwirq = readl(at550_intc + AT550_IRQ_ID) & 0xff;
		if (hwirq == 0xff)
			return;
		if (hwirq >= AT550_IRQ_COUNT) {
			pr_err_ratelimited("at550-intc: invalid source %u\n", hwirq);
			return;
		}
		if (generic_handle_domain_irq(at550_domain, hwirq))
			return;
	}
}

static int __init at550_irq_init(struct device_node *node,
				struct device_node *parent)
{
	int ret;

	if (parent || at550_intc)
		return -EINVAL;
	at550_intc = of_iomap(node, 0);
	if (!at550_intc)
		return -ENOMEM;
	if ((readl(at550_intc + AT550_CHIP_ID) & 0xffff) != 0x1230) {
		ret = -ENODEV;
		goto unmap;
	}
	/* A set mask bit enables a source; clear level bits route it to IRQ. */
	writel(0, at550_intc + AT550_MASK);
	writel(0, at550_intc + AT550_MASK + 4);
	writel(0, at550_intc + AT550_LEVEL);
	writel(0, at550_intc + AT550_LEVEL + 4);
	at550_domain = irq_domain_create_linear(of_fwnode_handle(node), AT550_IRQ_COUNT,
					   &at550_domain_ops, NULL);
	if (!at550_domain) {
		ret = -ENOMEM;
		goto unmap;
	}
	ret = set_handle_irq(at550_handle_irq);
	if (ret)
		goto remove_domain;
	irq_set_default_domain(at550_domain);
	return 0;

remove_domain:
	irq_domain_remove(at550_domain);
	at550_domain = NULL;
unmap:
	iounmap(at550_intc);
	at550_intc = NULL;
	return ret;
}
IRQCHIP_DECLARE(at550, "sirf,at550-intc", at550_irq_init);
