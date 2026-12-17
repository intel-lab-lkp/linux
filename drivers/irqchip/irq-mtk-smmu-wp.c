// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek SMMU wrapper interrupt controller
 *
 * Copyright (C) 2026 BayLibre, SAS
 * Author: Alexandre Mergnat <amergnat@baylibre.com>
 *
 * The wrapper latches each SMMUv3 interrupt source in IRQ_STA and keeps its
 * single output line asserted while a latched source is not acknowledged.
 * An acknowledgment clears every pending occurrence of the source, so each
 * source is handled as an edge, acknowledged before its handler reads the
 * SMMU state. IRQ_DIS masks a source before it is latched, so an occurrence
 * that comes while the source is masked is lost.
 */

#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/irqdomain.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/spinlock.h>

#define MTK_SMMU_WP_IRQ_STA		0x80
#define MTK_SMMU_WP_IRQ_ACK		0x84
#define MTK_SMMU_WP_IRQ_ACK_CNT		0x88
#define MTK_SMMU_WP_IRQ_ACK_CNT_MASK	GENMASK(7, 0)
#define MTK_SMMU_WP_IRQ_DIS		0x8c

#define MTK_SMMU_WP_NR_IRQS		8

struct mtk_smmu_wp {
	struct device		*dev;
	void __iomem		*base;
	struct irq_domain	*domain;
	raw_spinlock_t		lock;
};

static void mtk_smmu_wp_ack_source(struct mtk_smmu_wp *wp, unsigned int src)
{
	writel_relaxed(BIT(src), wp->base + MTK_SMMU_WP_IRQ_ACK);
	/* Flush the posted ACK before the SMMU is read */
	readl(wp->base + MTK_SMMU_WP_IRQ_STA);
}

static void mtk_smmu_wp_irq_ack(struct irq_data *d)
{
	mtk_smmu_wp_ack_source(irq_data_get_irq_chip_data(d), d->hwirq);
}

static void mtk_smmu_wp_irq_mask(struct irq_data *d)
{
	struct mtk_smmu_wp *wp = irq_data_get_irq_chip_data(d);
	u32 val;

	guard(raw_spinlock)(&wp->lock);
	val = readl_relaxed(wp->base + MTK_SMMU_WP_IRQ_DIS);
	writel_relaxed(val | BIT(d->hwirq), wp->base + MTK_SMMU_WP_IRQ_DIS);
}

static void mtk_smmu_wp_irq_unmask(struct irq_data *d)
{
	struct mtk_smmu_wp *wp = irq_data_get_irq_chip_data(d);
	u32 val;

	guard(raw_spinlock)(&wp->lock);
	val = readl_relaxed(wp->base + MTK_SMMU_WP_IRQ_DIS);
	writel_relaxed(val & ~BIT(d->hwirq), wp->base + MTK_SMMU_WP_IRQ_DIS);
}

static const struct irq_chip mtk_smmu_wp_chip = {
	.name		= "mtk-smmu-wp",
	.irq_ack	= mtk_smmu_wp_irq_ack,
	.irq_mask	= mtk_smmu_wp_irq_mask,
	.irq_unmask	= mtk_smmu_wp_irq_unmask,
};

static void mtk_smmu_wp_handler(struct irq_desc *desc)
{
	struct mtk_smmu_wp *wp = irq_desc_get_handler_data(desc);
	struct irq_chip *chip = irq_desc_get_chip(desc);
	unsigned long pending;
	unsigned int src;

	guard_chained_irq(chip, desc);

	pending = readl_relaxed(wp->base + MTK_SMMU_WP_IRQ_STA);
	for_each_set_bit(src, &pending, MTK_SMMU_WP_NR_IRQS) {
		if (generic_handle_domain_irq(wp->domain, src)) {
			/* Release an unused source, which would hold the line */
			mtk_smmu_wp_ack_source(wp, src);
			dev_warn_ratelimited(wp->dev, "unexpected source %u\n", src);
		}
	}
}

static int mtk_smmu_wp_map(struct irq_domain *d, unsigned int virq, irq_hw_number_t hwirq)
{
	irq_set_chip_and_handler(virq, &mtk_smmu_wp_chip, handle_edge_irq);
	irq_set_chip_data(virq, d->host_data);
	return 0;
}

static const struct irq_domain_ops mtk_smmu_wp_domain_ops = {
	.map	= mtk_smmu_wp_map,
	.xlate	= irq_domain_xlate_onecell,
};

static void mtk_smmu_wp_setup(struct mtk_smmu_wp *wp)
{
	u32 val;

	/* Mask every source: they are unmasked at reset */
	writel_relaxed(~0U, wp->base + MTK_SMMU_WP_IRQ_DIS);

	/* Make each IRQ_ACK write clear every pending occurrence */
	val = readl_relaxed(wp->base + MTK_SMMU_WP_IRQ_ACK_CNT);
	val |= MTK_SMMU_WP_IRQ_ACK_CNT_MASK;
	writel_relaxed(val, wp->base + MTK_SMMU_WP_IRQ_ACK_CNT);
}

static int mtk_smmu_wp_probe(struct platform_device *pdev, struct device_node *parent)
{
	struct irq_domain_info info = {
		.fwnode		= dev_fwnode(&pdev->dev),
		.size		= MTK_SMMU_WP_NR_IRQS,
		.hwirq_max	= MTK_SMMU_WP_NR_IRQS,
		.ops		= &mtk_smmu_wp_domain_ops,
	};
	struct device *dev = &pdev->dev;
	struct mtk_smmu_wp *wp;
	unsigned long pending;
	unsigned int src;
	int parent_irq;

	wp = devm_kzalloc_obj(dev, *wp);
	if (!wp)
		return -ENOMEM;

	wp->dev = dev;
	raw_spin_lock_init(&wp->lock);

	wp->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(wp->base))
		return PTR_ERR(wp->base);

	parent_irq = platform_get_irq(pdev, 0);
	if (parent_irq < 0)
		return parent_irq;

	mtk_smmu_wp_setup(wp);

	/* Release the sources that an earlier boot stage left latched */
	pending = readl_relaxed(wp->base + MTK_SMMU_WP_IRQ_STA);
	for_each_set_bit(src, &pending, MTK_SMMU_WP_NR_IRQS)
		mtk_smmu_wp_ack_source(wp, src);

	info.host_data = wp;
	wp->domain = devm_irq_domain_instantiate(dev, &info);
	if (IS_ERR(wp->domain))
		return PTR_ERR(wp->domain);

	irq_set_chained_handler_and_data(parent_irq, mtk_smmu_wp_handler, wp);

	return 0;
}

IRQCHIP_PLATFORM_DRIVER_BEGIN(mtk_smmu_wp)
IRQCHIP_MATCH("mediatek,mt8196-mm-smmu-wp", mtk_smmu_wp_probe)
IRQCHIP_PLATFORM_DRIVER_END(mtk_smmu_wp)
