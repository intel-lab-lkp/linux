// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif ESP32-P4 Core-Local Interrupt Controller
 *
 * Author: Vítor Hugo Silva <vitorhg20080@gmail.com>
 * ESP32-P4 Technical Reference Manual, section 2.9.2 (CLIC)
 * https://documentation.espressif.com/esp32-p4_technical_reference_manual_en.pdf
 */
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/printk.h>

#include <asm/csr.h>
#include <asm/ptrace.h>

#define CLIC_FIRST_EXT_IRQ	16
#define CLIC_NR_IRQS		48
#define CLIC_INTTHRESH		0x0008
#define CLIC_INTIE(id)		(0x1001 + 4 * (id))
#define CLIC_INTATTR(id)	(0x1002 + 4 * (id))
#define CLIC_INTCTL(id)		(0x1003 + 4 * (id))
#define CLIC_INTATTR_MODE_M	GENMASK(7, 6)
#define CLIC_INTCTL_MAX		GENMASK(7, 5)

#define CSR_MINTTHRESH		0x347

static struct irq_domain *esp32p4_clic_domain __ro_after_init;

static void esp32p4_clic_irq_mask(struct irq_data *d)
{
	void __iomem *base = irq_data_get_irq_chip_data(d);

	writeb(0, base + CLIC_INTIE(d->hwirq));
}

static void esp32p4_clic_irq_unmask(struct irq_data *d)
{
	void __iomem *base = irq_data_get_irq_chip_data(d);

	writeb(1, base + CLIC_INTIE(d->hwirq));
}

static int esp32p4_clic_irq_set_type(struct irq_data *d, unsigned int type)
{
	if (type != IRQ_TYPE_LEVEL_HIGH)
		return -EINVAL;

	return IRQ_SET_MASK_OK;
}

static struct irq_chip esp32p4_clic_chip = {
	.name		= "ESP32-P4 CLIC",
	.irq_mask	= esp32p4_clic_irq_mask,
	.irq_unmask	= esp32p4_clic_irq_unmask,
	.irq_set_type	= esp32p4_clic_irq_set_type,
};

static int esp32p4_clic_domain_alloc(struct irq_domain *domain,
				     unsigned int virq, unsigned int nr_irqs,
				     void *arg)
{
	struct irq_fwspec *fwspec = arg;
	irq_flow_handler_t handler;
	irq_hw_number_t hwirq;
	unsigned int type;
	int ret;

	if (nr_irqs != 1 || !fwspec)
		return -EINVAL;

	ret = irq_domain_translate_twocell(domain, fwspec, &hwirq, &type);
	if (ret)
		return ret;

	if (type != IRQ_TYPE_LEVEL_HIGH)
		return -EINVAL;

	if (hwirq == IRQ_M_SOFT || hwirq == IRQ_M_TIMER) {
		ret = irq_set_percpu_devid(virq);
		if (ret)
			return ret;
		handler = handle_percpu_devid_irq;
	} else {
		if (hwirq < CLIC_FIRST_EXT_IRQ || hwirq >= CLIC_NR_IRQS)
			return -EINVAL;
		handler = handle_level_irq;
	}

	irq_domain_set_info(domain, virq, hwirq, &esp32p4_clic_chip,
			    domain->host_data, handler, NULL, NULL);

	return 0;
}

static const struct irq_domain_ops esp32p4_clic_domain_ops = {
	.alloc		= esp32p4_clic_domain_alloc,
	.free		= irq_domain_free_irqs_top,
	.translate	= irq_domain_translate_twocell,
};

static void esp32p4_clic_handle_irq(struct pt_regs *regs)
{
	unsigned long hwirq = regs->cause & ~CAUSE_IRQ_FLAG;

	if (generic_handle_domain_irq(esp32p4_clic_domain, hwirq))
		pr_warn_ratelimited("ESP32-P4 CLIC: unhandled IRQ %lu\n", hwirq);
}

static void __init esp32p4_clic_init_irq(void __iomem *base, unsigned int hwirq)
{
	writeb(0, base + CLIC_INTIE(hwirq));

	/* Use non-vectored, active-high level interrupts in M-mode. */
	writeb(CLIC_INTATTR_MODE_M, base + CLIC_INTATTR(hwirq));

	/* Use one level for all IRQs regardless of the inherited MNLBITS. */
	writeb(CLIC_INTCTL_MAX, base + CLIC_INTCTL(hwirq));
}

static int __init esp32p4_clic_init(struct device_node *node,
				    struct device_node *parent)
{
	struct irq_domain *domain;
	void __iomem *base;
	unsigned int hwirq;
	int ret;

	base = of_iomap(node, 0);
	if (!base)
		return -ENOMEM;

	domain = irq_domain_create_hierarchy(NULL, 0, CLIC_NR_IRQS,
					     of_fwnode_handle(node),
					     &esp32p4_clic_domain_ops, base);
	if (!domain) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	ret = set_handle_irq(esp32p4_clic_handle_irq);
	if (ret)
		goto err_remove_domain;

	esp32p4_clic_init_irq(base, IRQ_M_SOFT);
	esp32p4_clic_init_irq(base, IRQ_M_TIMER);
	for (hwirq = CLIC_FIRST_EXT_IRQ; hwirq < CLIC_NR_IRQS; hwirq++)
		esp32p4_clic_init_irq(base, hwirq);

	/* Clear the threshold inherited from firmware. */
	if (of_device_is_compatible(node, "esp,esp32p4-v3-clic")) {
		csr_write(CSR_MINTTHRESH, 0);
	} else {
		writel(0, base + CLIC_INTTHRESH);
		/* Ensure the new threshold is active before enabling IRQs. */
		readl(base + CLIC_INTTHRESH);
	}

	esp32p4_clic_domain = domain;
	pr_info("%pOF: ESP32-P4 CLIC registered\n", node);

	return 0;

err_remove_domain:
	irq_domain_remove(domain);
err_unmap:
	iounmap(base);
	return ret;
}

IRQCHIP_DECLARE(esp32p4_clic, "esp,esp32p4-clic", esp32p4_clic_init);
IRQCHIP_DECLARE(esp32p4_v3_clic, "esp,esp32p4-v3-clic", esp32p4_clic_init);
