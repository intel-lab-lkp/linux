// SPDX-License-Identifier: GPL-2.0-only
/* Espressif ESP32-P4 interrupt matrix */

#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_address.h>

#define CLIC_FIRST_EXT_IRQ	16
#define CLIC_LAST_EXT_IRQ	47
#define INTMTX_NR_MAP_REGS	128
#define INTMTX_MAP_MASK		GENMASK(5, 0)
#define INTMTX_MAP_DISABLED	0
#define INTMTX_V3_FIRST_EXTRA_SOURCE	133
#define INTMTX_V3_LAST_EXTRA_SOURCE	135

static const struct irq_chip esp32p4_intmtx_chip = {
	.name		= "ESP32-P4 interrupt matrix",
	.irq_mask	= irq_chip_mask_parent,
	.irq_unmask	= irq_chip_unmask_parent,
	.irq_set_type	= irq_chip_set_type_parent,
};

static int esp32p4_intmtx_domain_alloc(struct irq_domain *domain,
				       unsigned int virq, unsigned int nr_irqs,
				       void *arg)
{
	struct irq_fwspec *fwspec = arg;
	struct irq_fwspec parent_fwspec = {
		.fwnode = domain->parent->fwnode,
		.param_count = 2,
		.param[1] = IRQ_TYPE_LEVEL_HIGH,
	};
	unsigned int clic_irq;
	int ret;

	if (nr_irqs != 1 || !fwspec || fwspec->param_count != 2)
		return -EINVAL;
	if (fwspec->param[0] >= INTMTX_NR_MAP_REGS ||
	    fwspec->param[1] != IRQ_TYPE_LEVEL_HIGH)
		return -EINVAL;

	/* The IRQ domain core serializes allocation across the hierarchy. */
	for (clic_irq = CLIC_FIRST_EXT_IRQ; clic_irq <= CLIC_LAST_EXT_IRQ;
	     clic_irq++) {
		if (!irq_find_mapping(domain->parent, clic_irq))
			break;
	}
	if (clic_irq > CLIC_LAST_EXT_IRQ)
		return -ENOSPC;

	ret = irq_domain_set_hwirq_and_chip(domain, virq, fwspec->param[0],
					    &esp32p4_intmtx_chip, NULL);
	if (ret)
		return ret;

	parent_fwspec.param[0] = clic_irq;
	return irq_domain_alloc_irqs_parent(domain, virq, nr_irqs, &parent_fwspec);
}

static void esp32p4_intmtx_set_route(void __iomem *base, unsigned int source,
				     unsigned int clic_irq)
{
	void __iomem *reg = base + 4 * source;
	u32 val = readl(reg);

	writel((val & ~INTMTX_MAP_MASK) | clic_irq, reg);
}

static int esp32p4_intmtx_activate(struct irq_domain *domain,
				   struct irq_data *data, bool reserve)
{
	esp32p4_intmtx_set_route(domain->host_data, irqd_to_hwirq(data),
				 irqd_to_hwirq(data->parent_data));
	return 0;
}

static void esp32p4_intmtx_deactivate(struct irq_domain *domain,
				      struct irq_data *data)
{
	esp32p4_intmtx_set_route(domain->host_data, irqd_to_hwirq(data),
				 INTMTX_MAP_DISABLED);
}

static const struct irq_domain_ops esp32p4_intmtx_domain_ops = {
	.alloc		= esp32p4_intmtx_domain_alloc,
	.free		= irq_domain_free_irqs_common,
	.translate	= irq_domain_translate_twocell,
	.activate	= esp32p4_intmtx_activate,
	.deactivate	= esp32p4_intmtx_deactivate,
};

static int __init esp32p4_intmtx_init(struct device_node *node,
				      struct device_node *parent)
{
	struct irq_domain *parent_domain, *domain;
	void __iomem *base;
	unsigned int source;

	if (!parent)
		return -ENODEV;

	parent_domain = irq_find_host(parent);
	if (!parent_domain)
		return -ENODEV;

	base = of_iomap(node, 0);
	if (!base)
		return -ENOMEM;

	/* Disconnect routes left by firmware before allocating IRQs. */
	for (source = 0; source < INTMTX_NR_MAP_REGS; source++)
		esp32p4_intmtx_set_route(base, source, INTMTX_MAP_DISABLED);

	/* Skip the status and clock registers between routing banks. */
	if (of_device_is_compatible(node, "esp,esp32p4-v3-intmtx")) {
		for (source = INTMTX_V3_FIRST_EXTRA_SOURCE;
			 source <= INTMTX_V3_LAST_EXTRA_SOURCE; source++)
			esp32p4_intmtx_set_route(base, source, INTMTX_MAP_DISABLED);
	}

	domain = irq_domain_create_hierarchy(parent_domain, 0, 0,
					     of_fwnode_handle(node),
					     &esp32p4_intmtx_domain_ops, base);
	if (!domain) {
		iounmap(base);
		return -ENOMEM;
	}

	return 0;
}

IRQCHIP_DECLARE(esp32p4_intmtx, "esp,esp32p4-intmtx", esp32p4_intmtx_init);
IRQCHIP_DECLARE(esp32p4_v3_intmtx, "esp,esp32p4-v3-intmtx", esp32p4_intmtx_init);
