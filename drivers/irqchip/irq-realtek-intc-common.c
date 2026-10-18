// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek DHC SoCs interrupt controller driver
 *
 * Copyright (c) 2023-2026 Realtek Semiconductor Corporation
 */

#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>

#include "irq-realtek-intc-common.h"

static bool realtek_intc_dispatch(struct realtek_intc_subset_data *subset_data)
{
	const struct realtek_intc_info *bank_info = subset_data->bank_info;
	struct realtek_intc_data *data = subset_data->common;
	u32 ints, inte, mask, val;
	irq_hw_number_t hwirq;
	bool handled = false;
	int irq;

	if (regmap_read(data->base, bank_info->isr_offset, &val))
		return false;

	ints = val & subset_data->subset_mask->ints_mask;

	if (!ints)
		return false;

	if (regmap_read(data->base, bank_info->scpu_int_en_offset, &inte))
		return false;

	while (ints) {
		irq = __ffs(ints);
		ints &= ~BIT(irq);

		mask = bank_info->isr_to_scpu_int_en_mask[irq];
		if (mask != IRQ_ALWAYS_ENABLED && !(inte & mask))
			continue;

		hwirq = (subset_data->bank_idx * 32) + irq;

		if (!generic_handle_domain_irq(data->domain, hwirq))
			handled = true;

		regmap_write(data->base, bank_info->isr_offset, BIT(irq) & CLEAN_INTC_STATUS);
	}

	return handled;
}

static void realtek_intc_handler(struct irq_desc *desc)
{
	struct realtek_intc_subset_data *subset_data = irq_desc_get_handler_data(desc);
	struct irq_chip *chip = irq_desc_get_chip(desc);

	chained_irq_enter(chip, desc);

	realtek_intc_dispatch(subset_data);

	chained_irq_exit(chip, desc);
}

static irqreturn_t realtek_intc_shared_handler(int irq, void *dev_id)
{
	struct realtek_intc_subset_data *subset_data = dev_id;

	if (realtek_intc_dispatch(subset_data))
		return IRQ_HANDLED;

	return IRQ_NONE;
}

static void realtek_intc_mask_irq(struct irq_data *data)
{
	struct realtek_intc_data *intc_data = irq_data_get_irq_chip_data(data);
	const struct realtek_intc_desc *desc = intc_data->desc;
	const struct realtek_intc_info *bank_info;
	int bank_idx, bit_idx;
	u32 mask;

	bank_idx = data->hwirq / 32;
	bit_idx  = data->hwirq % 32;

	bank_info = &desc->banks[bank_idx];

	mask = bank_info->isr_to_scpu_int_en_mask[bit_idx];
	if (!mask || mask == IRQ_ALWAYS_ENABLED)
		return;

	regmap_assign_bits(intc_data->base, bank_info->scpu_int_en_offset, mask, false);
}

static void realtek_intc_unmask_irq(struct irq_data *data)
{
	struct realtek_intc_data *intc_data = irq_data_get_irq_chip_data(data);
	const struct realtek_intc_desc *desc = intc_data->desc;
	const struct realtek_intc_info *bank_info;
	int bank_idx, bit_idx;
	u32 mask;

	bank_idx = data->hwirq / 32;
	bit_idx  = data->hwirq % 32;

	bank_info = &desc->banks[bank_idx];
	mask = bank_info->isr_to_scpu_int_en_mask[bit_idx];
	if (!mask || mask == IRQ_ALWAYS_ENABLED)
		return;

	regmap_set_bits(intc_data->base, bank_info->scpu_int_en_offset, mask);
}

static const struct irq_chip realtek_intc_chip = {
	.name	     = "realtek-intc",
	.irq_mask    = realtek_intc_mask_irq,
	.irq_unmask  = realtek_intc_unmask_irq,
};

static int realtek_intc_domain_map(struct irq_domain *d, unsigned int irq, irq_hw_number_t hw)
{
	struct realtek_intc_data *data = d->host_data;

	irq_set_chip_and_handler(irq, &realtek_intc_chip, handle_level_irq);
	irq_set_chip_data(irq, data);

	return 0;
}

static int realtek_intc_xlate(struct irq_domain *d, struct device_node *ctrlr,
			      const u32 *intspec, unsigned int intsize,
			      unsigned long *out_hwirq, unsigned int *out_type)
{
	if (intsize < 1) {
		return -EINVAL;
	} else if (intsize < 2) {
		*out_hwirq = intspec[0];
	} else {
		if (intspec[1] >= 32)
			return -EINVAL;

		*out_hwirq = (intspec[0] * 32) + intspec[1];
	}

	*out_type = IRQ_TYPE_NONE;

	return 0;
}

static const struct irq_domain_ops realtek_intc_domain_ops = {
	.xlate = realtek_intc_xlate,
	.map   = realtek_intc_domain_map,
};

static int realtek_intc_subset(struct platform_device *dev, struct realtek_intc_data *data,
			       unsigned int bank_idx, unsigned int subset_idx,
			       unsigned int parent_irq_idx)
{
	struct realtek_intc_subset_data *subset_data = &data->subset_data[parent_irq_idx];
	const struct realtek_intc_info *bank_info = &data->desc->banks[bank_idx];
	const struct realtek_intc_mask *mask = &bank_info->subset_mask[subset_idx];
	int irq, ret;
	bool is_shared;

	irq = platform_get_irq(dev, parent_irq_idx);
	if (irq < 0)
		return irq;

	subset_data->common = data;
	subset_data->subset_mask = mask;
	subset_data->bank_info = bank_info;
	subset_data->bank_idx = bank_idx;
	subset_data->parent_irq = irq;

	is_shared = !!(data->desc->shared_irq_mask & BIT(parent_irq_idx));

	if (is_shared) {
		ret = devm_request_irq(&dev->dev, irq, realtek_intc_shared_handler,
				       IRQF_SHARED | IRQF_NO_THREAD, dev_name(&dev->dev),
				       subset_data);
		if (ret)
			dev_err(&dev->dev, "failed to request shared irq %d\n", irq);

		return ret;
	}

	irq_set_chained_handler_and_data(irq, realtek_intc_handler, subset_data);

	return 0;
}

int realtek_intc_suspend(struct device *dev)
{
	struct realtek_intc_data *data = dev_get_drvdata(dev);
	const struct realtek_intc_desc *desc = data->desc;
	unsigned int i = 0;
	int ret;

	for (; i < desc->bank_num; i++) {
		const struct realtek_intc_info *info = &desc->banks[i];

		ret = regmap_read(data->base, info->scpu_int_en_offset, &data->saved_en[i]);
		if (ret)
			goto err;

		ret = regmap_write(data->base, info->scpu_int_en_offset, DISABLE_INTC);
		if (ret)
			goto err;

		ret = regmap_write(data->base, info->isr_offset, CLEAN_INTC_STATUS);
		if (ret)
			goto err;
	}

	return 0;

err:
	dev_err(dev, "Failed to suspend bank %u (ret = %d)\n", i, ret);

	while (i--) {
		const struct realtek_intc_info *info = &desc->banks[i];

		regmap_write(data->base, info->scpu_int_en_offset, data->saved_en[i]);
	}

	return ret;
}
EXPORT_SYMBOL_GPL(realtek_intc_suspend);

int realtek_intc_resume(struct device *dev)
{
	struct realtek_intc_data *data = dev_get_drvdata(dev);
	const struct realtek_intc_desc *desc = data->desc;
	unsigned int i = 0;
	int ret;

	for (; i < desc->bank_num; i++) {
		const struct realtek_intc_info *info = &desc->banks[i];

		ret = regmap_write(data->base, info->isr_offset, CLEAN_INTC_STATUS);
		if (ret)
			goto err;

		ret = regmap_write(data->base, info->scpu_int_en_offset, data->saved_en[i]);
		if (ret)
			goto err;
	}

	return 0;

err:
	dev_err(dev, "Failed to resume bank %u (ret = %d)\n", i, ret);

	return ret;
}
EXPORT_SYMBOL_GPL(realtek_intc_resume);

static void realtek_intc_teardown_irqs(struct realtek_intc_data *data,
				       struct device *dev,
				       unsigned int count)
{
	for (unsigned int i = 0; i < count; i++) {
		if (data->desc->shared_irq_mask & BIT(i)) {
			devm_free_irq(dev, data->subset_data[i].parent_irq,
				      &data->subset_data[i]);
		} else {
			irq_set_chained_handler_and_data(data->subset_data[i].parent_irq,
							 NULL, NULL);
		}
	}
}

int realtek_intc_probe(struct platform_device *pdev, const struct realtek_intc_desc *desc)
{
	struct realtek_intc_data *data;
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;
	unsigned int total_subset_num = 0;
	int ret, parent_irq = 0;

	for (unsigned int i = 0; i < desc->bank_num; i++)
		total_subset_num += desc->banks[i].subset_num;

	data = devm_kzalloc(dev, struct_size(data, subset_data, total_subset_num),
			    GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->saved_en = devm_kcalloc(dev, desc->bank_num, sizeof(*data->saved_en), GFP_KERNEL);
	if (!data->saved_en)
		return -ENOMEM;

	data->base = syscon_node_to_regmap(node->parent);
	if (IS_ERR(data->base))
		return PTR_ERR(data->base);

	data->desc = desc;

	data->domain = irq_domain_create_linear(of_fwnode_handle(node),
						32 * desc->bank_num,
						&realtek_intc_domain_ops, data);
	if (!data->domain)
		return -ENOMEM;

	for (unsigned int i = 0; i < desc->bank_num; i++) {
		const struct realtek_intc_info *info = &desc->banks[i];

		for (unsigned int j = 0; j < info->subset_num; j++) {
			ret = realtek_intc_subset(pdev, data, i, j, parent_irq);
			if (ret < 0) {
				dev_err(dev, "failed to init bank %u subset %u: %d\n",
					i, j, ret);
				goto irq_domain_cleanup;
			}

			parent_irq++;
		}
	}

	platform_set_drvdata(pdev, data);

	return 0;

irq_domain_cleanup:
	realtek_intc_teardown_irqs(data, dev, parent_irq);
	irq_domain_remove(data->domain);

	return ret;
}
EXPORT_SYMBOL_GPL(realtek_intc_probe);

void realtek_intc_remove(struct platform_device *pdev)
{
	struct realtek_intc_data *data = platform_get_drvdata(pdev);
	const struct realtek_intc_desc *desc = data->desc;
	struct device *dev = &pdev->dev;
	unsigned int count = 0;

	for (unsigned int i = 0; i < desc->bank_num; i++)
		count += desc->banks[i].subset_num;

	realtek_intc_teardown_irqs(data, dev, count);
	irq_domain_remove(data->domain);
}
EXPORT_SYMBOL_GPL(realtek_intc_remove);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Realtek DHC SoC Interrupt Controller Driver");
