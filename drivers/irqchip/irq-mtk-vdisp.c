// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek VideoDisplay Controller Interrupt Crossbar
 *
 * Copyright (C) 2026 Collabora Ltd.
 * Author: AngeloGioacchino Del Regno <angelogioacchino.delregno@collabora.com>
 */

#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/syscore_ops.h>
#include <dt-bindings/interrupt-controller/arm-gic.h>

#define REG_VDISP_AO_INT_EN		0x0
#  define VDISP_AO_CPU_INT_EN		BIT(0)
#define REG_VDISP_AO_INT_SEL_G0		0x20

#define REG_SLOT_MASK			GENMASK(7, 0)
#define SLOTS_PER_REG			4
#define BITS_PER_SLOT			8

/**
 * struct irq_mtk_vdisp_slot - Interrupt crossbar slot
 * @hw_src_id: Identifier of the routed Hardware Interrupt
 * @in_use:    Tracks whether this slot is used
 */
struct irq_mtk_vdisp_slot {
	u8	hw_src_id;
	bool	in_use;
};

/**
 * struct irq_mtk_vdisp_pdata - SoC specific data
 * @num_regs:        Number of registers available for this crossbar
 * @num_irqs:        Total number of programmable interrupts in crossbar
 * @gic_hwirq_start: First GIC interrupt of the crossbar
 */
struct irq_mtk_vdisp_pdata {
	u8	num_regs;
	u8	num_irqs;
	u16	gic_hwirq_start;
};

/**
 * struct irq_mtk_vdisp - Main driver structure
 * @dev:         Pointer to struct device
 * @base:        MMIO for this controller
 * @hwdata:      SoC specific data
 * @syscore:     Syscore structure for suspend/resume hooks
 * @num_slots:   Number of total interrupt crossbar slots
 * @slots:       Linear array of interrupt crossbar slots
 */
struct irq_mtk_vdisp {
	struct device			 *dev;
	void __iomem			 *base;
	const struct irq_mtk_vdisp_pdata *hwdata;
	struct syscore			 syscore;

	size_t				 num_slots;
	struct irq_mtk_vdisp_slot	 slots[] __counted_by(num_slots);
};

/**
 * irq_mtk_vdisp_find_free_slot() - Find a free crossbar slot in controller
 * @vdisp: Main driver structure
 *
 * Return: Index of a free crossbar slot, or -ENOENT if not found
 */
static int irq_mtk_vdisp_find_free_slot(struct irq_mtk_vdisp *vdisp)
{
	for (int i = 0; i < vdisp->num_slots; i++) {
		if (!vdisp->slots[i].in_use)
			return i;
	}

	return -ENOENT;
}

/**
 * irq_mtk_vdisp_program_hw_slot() - Set interrupt routing for slot
 * @vdisp:    Main driver structure
 * @irq_slot: Interrupt slot to program
 * @src_id:   Hardware interrupt to set in slot
 */
static void irq_mtk_vdisp_program_hw_slot(struct irq_mtk_vdisp *vdisp,
					  int irq_slot, u32 src_id)
{
	unsigned int bit = (irq_slot % SLOTS_PER_REG) * BITS_PER_SLOT;
	unsigned int reg = irq_slot / SLOTS_PER_REG;
	unsigned int offset = reg * SLOTS_PER_REG;
	u32 val;

	val = readl(vdisp->base + REG_VDISP_AO_INT_SEL_G0 + offset);
	val &= ~(REG_SLOT_MASK << bit);
	val |= (src_id << bit);
	writel(val, vdisp->base + REG_VDISP_AO_INT_SEL_G0 + offset);
}

static struct irq_chip mtk_vdisp_irqchip = {
	.name		= "mediatek-vdisp",
	.irq_startup	= irq_chip_startup_parent,
	.irq_mask	= irq_chip_mask_parent,
	.irq_unmask	= irq_chip_unmask_parent,
	.irq_eoi	= irq_chip_eoi_parent,
	.irq_retrigger	= irq_chip_retrigger_hierarchy,
	.irq_set_type	= irq_chip_set_type_parent,
	.irq_set_affinity = IS_ENABLED(CONFIG_SMP) ? irq_chip_set_affinity_parent : NULL,
};

static int irq_mtk_vdisp_domain_translate(struct irq_domain *d, struct irq_fwspec *fwspec,
					  unsigned long *out_hwirq, unsigned int *out_type)
{
	/* Only SPI supported, PPIs cannot be routed by crossbar */
	if (fwspec->param_count == 3 && fwspec->param[0] != GIC_SPI)
		return -EINVAL;

	return irq_domain_translate_twothreecell(d, fwspec, out_hwirq, out_type);
}

static int irq_mtk_vdisp_domain_alloc(struct irq_domain *domain, unsigned int virq,
				      unsigned int nr_irqs, void *arg)
{
	struct irq_mtk_vdisp *vdisp = domain->host_data;
	struct device *dev = vdisp->dev;
	struct irq_fwspec *fwspec = arg;
	struct irq_fwspec parent_fwspec;
	unsigned long hw_src_id;
	unsigned int hw_irq;
	unsigned int type;
	int slot_idx, ret;

	if (WARN_ON_ONCE(nr_irqs != 1))
		return -EINVAL;

	ret = irq_mtk_vdisp_domain_translate(domain, fwspec, &hw_src_id, &type);
	if (ret) {
		dev_err(dev, "IRQ Translate failed\n");
		return ret;
	}

	if (hw_src_id == 0 || hw_src_id > REG_SLOT_MASK) {
		dev_err(dev, "Invalid source ID %lu.\n", hw_src_id);
		return -EINVAL;
	}

	/* Find a free slot in the crossbar */
	slot_idx = irq_mtk_vdisp_find_free_slot(vdisp);
	if (slot_idx < 0) {
		dev_err(dev, "All IRQ slots are full!\n");
		return slot_idx;
	}

	/* Calculate the irq number to allocate on the parent */
	hw_irq = vdisp->hwdata->gic_hwirq_start + slot_idx;

	/* Crossbar successfully set to route the interrupt, wire it up! */
	parent_fwspec.fwnode = domain->parent->fwnode;
	parent_fwspec.param_count = 3;
	parent_fwspec.param[0] = GIC_SPI;
	parent_fwspec.param[1] = hw_irq;
	parent_fwspec.param[2] = type;

	ret = irq_domain_alloc_irqs_parent(domain, virq, nr_irqs, &parent_fwspec);
	if (ret)
		return ret;

	ret = irq_domain_set_hwirq_and_chip(domain, virq, slot_idx,
					    &mtk_vdisp_irqchip, vdisp);
	if (ret) {
		irq_domain_free_irqs_parent(domain, virq, nr_irqs);
		return ret;
	}

	/* Set the crossbar registers to route the HW interrupt to GIC */
	irq_mtk_vdisp_program_hw_slot(vdisp, slot_idx, (u32)hw_src_id);

	vdisp->slots[slot_idx].hw_src_id = hw_src_id;
	vdisp->slots[slot_idx].in_use = true;

	return 0;
}

static void irq_mtk_vdisp_domain_free(struct irq_domain *domain,
				      unsigned int virq, unsigned int nr_irqs)
{
	struct irq_mtk_vdisp *vdisp = domain->host_data;
	struct irq_data *data = irq_domain_get_irq_data(domain, virq);
	unsigned int slot_idx = data->hwirq;

	if (WARN_ON_ONCE(nr_irqs != 1))
		return;

	irq_mtk_vdisp_program_hw_slot(vdisp, slot_idx, 0);

	vdisp->slots[slot_idx].in_use = false;
	vdisp->slots[slot_idx].hw_src_id = 0;

	irq_domain_free_irqs_common(domain, virq, nr_irqs);
}

static const struct irq_domain_ops irq_mtk_vdisp_domain_ops = {
	.alloc     = irq_mtk_vdisp_domain_alloc,
	.free      = irq_mtk_vdisp_domain_free,
	.translate = irq_mtk_vdisp_domain_translate,
};

static int irq_mtk_vdisp_suspend(void *data)
{
	struct irq_mtk_vdisp *vdisp = data;

	/* Disable the crossbar to allow power saving */
	writel(0, vdisp->base + REG_VDISP_AO_INT_EN);

	return 0;
}

static void irq_mtk_vdisp_resume(void *data)
{
	struct irq_mtk_vdisp *vdisp = data;

	/*
	 * If power to VDISP was cut, its registers will be reset to defaults:
	 * program the crossbar again based on the interrupts slots state from
	 * before entering suspend.
	 *
	 * Note that it is not always granted that the registers are zeroed at
	 * resume, as that depends both on SoC revision and firmware of the MCUs
	 * integrated into the SoC itself so, for safety, here all registers are
	 * restored to the driver's expected state: it's not a big deal either,
	 * as those are MMIO writes to few registers, with negligible overhead.
	 */
	for (unsigned int i = 0; i < vdisp->hwdata->num_regs; i++) {
		unsigned int base_reg_slot = i * SLOTS_PER_REG;
		unsigned int num_reg_slots;
		u32 val;

		/* The last register may have less than four slots */
		num_reg_slots = min_t(size_t, SLOTS_PER_REG,
				      vdisp->num_slots - base_reg_slot);
		val = 0;
		for (unsigned int j = 0; j < num_reg_slots; j++) {
			struct irq_mtk_vdisp_slot *slot = &vdisp->slots[base_reg_slot + j];

			if (slot->in_use)
				val |= slot->hw_src_id << (j * BITS_PER_SLOT);
		}

		writel(val, vdisp->base + REG_VDISP_AO_INT_SEL_G0 + (i * 4));
	}

	/* Enable dispatching interrupts to the CPU */
	writel(VDISP_AO_CPU_INT_EN, vdisp->base + REG_VDISP_AO_INT_EN);
}

static const struct syscore_ops irq_mtk_vdisp_syscore_ops = {
	.suspend = irq_mtk_vdisp_suspend,
	.resume = irq_mtk_vdisp_resume,
};

static int irq_mtk_vdisp_domain_init(struct irq_domain *d)
{
	struct irq_mtk_vdisp *vdisp = d->host_data;

	/*
	 * Zero out all of the interrupt selection registers to avoid any
	 * potentially unhandled irq to fire as the bootloader may configure
	 * a different set of interrupts for basic functionality.
	 */
	for (int i = 0; i < vdisp->hwdata->num_regs; i++)
		writel(0, vdisp->base + REG_VDISP_AO_INT_SEL_G0 + (i * 4));

	vdisp->syscore.ops = &irq_mtk_vdisp_syscore_ops;
	vdisp->syscore.data = vdisp;
	register_syscore(&vdisp->syscore);

	/* Starting the crossbar is safe now */
	writel(VDISP_AO_CPU_INT_EN, vdisp->base + REG_VDISP_AO_INT_EN);

	return 0;
}

static void irq_mtk_vdisp_domain_exit(struct irq_domain *d)
{
	struct irq_mtk_vdisp *vdisp = d->host_data;

	writel(0, vdisp->base + REG_VDISP_AO_INT_EN);
	unregister_syscore(&vdisp->syscore);
}

static int irq_mtk_vdisp_probe(struct platform_device *pdev)
{
	struct irq_domain_info domain_info = {
		.fwnode	= dev_fwnode(&pdev->dev),
		.ops	= &irq_mtk_vdisp_domain_ops,
		.init	= irq_mtk_vdisp_domain_init,
		.exit	= irq_mtk_vdisp_domain_exit,
	};
	const struct irq_mtk_vdisp_pdata *hwdata;
	struct device *dev = &pdev->dev;
	struct device_node *parent_node;
	struct irq_mtk_vdisp *vdisp;
	struct irq_domain *domain;
	int ret;

	/*
	 * Find the parent IRQ domain: this is a crossbar and its working
	 * prerogative is to fire an interrupt on the parent controller.
	 */
	parent_node = of_irq_find_parent(dev_of_node(&pdev->dev));
	if (!parent_node)
		return dev_err_probe(dev, -ENODEV, "Failed to get IRQ parent node\n");

	domain_info.parent = irq_find_host(parent_node);
	of_node_put(parent_node);
	if (!domain_info.parent)
		return dev_err_probe(dev, -ENODEV, "Cannot find IRQ parent domain\n");

	hwdata = device_get_match_data(dev);
	vdisp = devm_kzalloc(dev, struct_size(vdisp, slots, hwdata->num_irqs), GFP_KERNEL);
	if (!vdisp)
		return -ENOMEM;

	vdisp->num_slots = hwdata->num_irqs;
	vdisp->hwdata = hwdata;
	vdisp->dev = dev;

	vdisp->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(vdisp->base))
		return dev_err_probe(dev, PTR_ERR(vdisp->base),
				     "Cannot ioremap registers\n");

	/* Make sure the crossbar registers are accessible */
	ret = devm_pm_runtime_set_active_enabled(dev);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot enable Runtime PM\n");

	/*
	 * The bootloader may have left the crossbar enabled: disable it
	 * before clearing the configuration to ensure a fresh start
	 */
	writel(0, vdisp->base + REG_VDISP_AO_INT_EN);

	domain_info.host_data = vdisp;
	domain_info.hwirq_max = hwdata->num_irqs;
	domain = devm_irq_domain_instantiate(dev, &domain_info);
	if (IS_ERR(domain))
		return dev_err_probe(dev, PTR_ERR(domain), "Cannot instantiate IRQ domain\n");

	return 0;
}

/*
 * The registers are laid out like follows:
 *
 *             [24-31]   [16-23]   [8-15]     [0-7]
 *           ----------.---------.---------.---------.
 *           | HWIRQ-n | HWIRQ-2 | HWIRQ-1 | HWIRQ-0 |
 *           ----------'---------'---------'---------'
 *
 * Each register in the crossbar carries four interrupts, each of which is
 * separately routed to GIC as (gic_irq_start_number + vdisp_hwirq_index).
 *
 * For example, on MT8196, HWIRQ-0 routes the HW IP interrupt to GIC 450,
 * HWIRQ-1 to GIC 451, and so on.
 */
static const struct irq_mtk_vdisp_pdata irq_mtk_vdisp_mt8196 = {
	/* Each register has four interrupt slots, last one has only two */
	.num_regs = 7,
	.num_irqs = (6 * SLOTS_PER_REG) + 2,
	.gic_hwirq_start = 450,
};

static const struct of_device_id irq_mtk_vdisp_of_match[] = {
	{ .compatible = "mediatek,mt8196-vdisp-irq", .data = &irq_mtk_vdisp_mt8196 },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, irq_mtk_vdisp_of_match);

static struct platform_driver irq_mtk_vdisp_driver = {
	.probe = irq_mtk_vdisp_probe,
	.driver = {
		.name = "irq-mtk-vdisp",
		.of_match_table = irq_mtk_vdisp_of_match,
	},
};
module_platform_driver(irq_mtk_vdisp_driver);

MODULE_AUTHOR("AngeloGioacchino Del Regno <angelogioacchino.delregno@collabora.com>");
MODULE_DESCRIPTION("MediaTek VDisp Interrupt Crossbar Driver");
MODULE_LICENSE("GPL");
