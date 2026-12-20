// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek DHC SoCs interrupt controller driver
 *
 * Copyright (c) 2023-2026 Realtek Semiconductor Corporation
 */

#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irqdomain.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/module.h>
#include <linux/atomic.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>

#include "irq-realtek-intc-common.h"

static void realtek_intc_irq_clear(struct realtek_intc_data *data,
				   unsigned int bank_idx, unsigned int irq_bit)
{
	const struct realtek_intc_info *bank_info = &data->desc->banks[bank_idx];

	regmap_write(data->base, bank_info->isr_offset, BIT(irq_bit));
}

static void realtek_intc_irq_clear_data(struct irq_data *d)
{
	realtek_intc_irq_clear(irq_data_get_irq_chip_data(d), d->hwirq / 32, d->hwirq % 32);
}

static u32 realtek_intc_enable_mask(const struct realtek_intc_info *bank_info)
{
	unsigned int i;
	u32 mask = 0;

	for (i = 0; i < 32; i++) {
		u32 enable = bank_info->isr_to_scpu_int_en_mask[i];

		if (enable && enable != IRQ_ALWAYS_ENABLED)
			mask |= enable;
	}

	return mask;
}

static int realtek_intc_update_enable(struct realtek_intc_data *data,
				      const struct realtek_intc_info *bank_info,
				      u32 mask, u32 value)
{
	u32 we = 0;

	if (bank_info->scpu_int_en_we)
		we = mask << 1;

	return regmap_update_bits(data->base, bank_info->scpu_int_en_offset,
				  mask | we, (value & mask) | we);
}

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

		if (!generic_handle_demux_domain_irq(data->domain, hwirq))
			realtek_intc_irq_clear(data, subset_data->bank_idx, irq);

		handled = true;
	}

	return handled;
}

static void realtek_intc_handler(struct irq_desc *desc)
{
	struct realtek_intc_subset_data *subset_data = irq_desc_get_handler_data(desc);
	struct irq_chip *chip = irq_desc_get_chip(desc);

	guard_chained_irq(chip, desc);
	realtek_intc_dispatch(subset_data);
}

static irqreturn_t realtek_intc_shared_handler(int irq, void *dev_id)
{
	struct realtek_intc_subset_data *subset_data = dev_id;

	if (realtek_intc_dispatch(subset_data))
		return IRQ_HANDLED;

	return IRQ_NONE;
}

static void realtek_intc_irq_set_enable(struct irq_data *data, bool enable)
{
	struct realtek_intc_data *intc_data = irq_data_get_irq_chip_data(data);
	const struct realtek_intc_info *bank_info;
	unsigned int bank_idx, bit_idx;
	u32 mask;

	bank_idx = data->hwirq / 32;
	bit_idx  = data->hwirq % 32;

	bank_info = &intc_data->desc->banks[bank_idx];

	mask = bank_info->isr_to_scpu_int_en_mask[bit_idx];
	if (!mask || mask == IRQ_ALWAYS_ENABLED)
		return;

	realtek_intc_update_enable(intc_data, bank_info, mask, enable ? mask : 0);
}

static void realtek_intc_mask_irq(struct irq_data *data)
{
	realtek_intc_irq_set_enable(data, false);
}

static void realtek_intc_unmask_irq(struct irq_data *data)
{
	realtek_intc_irq_set_enable(data, true);
}

static int realtek_intc_set_wake(struct irq_data *data, unsigned int on)
{
	struct realtek_intc_data *intc_data = irq_data_get_irq_chip_data(data);
	const struct realtek_intc_info *bank_info;
	unsigned int bank_idx, bit_idx;
	u32 mask;

	bank_idx = data->hwirq / 32;
	bit_idx  = data->hwirq % 32;
	bank_info = &intc_data->desc->banks[bank_idx];

	mask = bank_info->isr_to_scpu_int_en_mask[bit_idx];
	if (!mask)
		return -EINVAL;

	if (mask == IRQ_ALWAYS_ENABLED)
		return 0;

	if (on)
		atomic_or(mask, &intc_data->wake_active[bank_idx]);
	else
		atomic_andnot(mask, &intc_data->wake_active[bank_idx]);

	return 0;
}

static const struct irq_chip realtek_intc_chip = {
	.name			= "realtek-intc",
	.irq_ack		= realtek_intc_irq_clear_data,
#ifdef CONFIG_SMP
	.irq_pre_redirect	= realtek_intc_mask_irq,
	.irq_set_affinity	= irq_chip_redirect_set_affinity,
#endif
	.irq_mask		= realtek_intc_mask_irq,
	.irq_unmask		= realtek_intc_unmask_irq,
	.irq_set_wake		= realtek_intc_set_wake,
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
		if (ret) {
			dev_err(dev, "Failed to suspend bank %u (ret = %d)\n", i, ret);
			return ret;
		}
	}

	for (i = 0; i < desc->bank_num; i++) {
		const struct realtek_intc_info *info = &desc->banks[i];
		u32 mask = realtek_intc_enable_mask(info);
		u32 wake = atomic_read(&data->wake_active[i]);

		ret = realtek_intc_update_enable(data, info, mask,
						 data->saved_en[i] & wake);
		if (ret)
			dev_warn(dev, "Failed to gate bank %u (ret = %d)\n", i, ret);
	}

	return 0;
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
		u32 mask = realtek_intc_enable_mask(info);

		ret = realtek_intc_update_enable(data, info, mask, data->saved_en[i]);
		if (ret) {
			dev_err(dev, "Failed to resume bank %u (ret = %d)\n", i, ret);
			return ret;
		}
	}

	return 0;
}
EXPORT_SYMBOL_GPL(realtek_intc_resume);

static const struct regmap_config realtek_intc_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.fast_io = true,
	.use_raw_spinlock = true,
};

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
	void __iomem *regs;
	struct resource *res;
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

	data->wake_active = devm_kcalloc(dev, desc->bank_num, sizeof(*data->wake_active),
					 GFP_KERNEL);
	if (!data->wake_active)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		dev_err(dev, "Failed to get memory resource\n");
		return -EINVAL;
	}

	regs = devm_ioremap(dev, res->start, resource_size(res));
	if (!regs) {
		dev_err(dev, "Failed to ioremap shared memory\n");
		return -ENOMEM;
	}

	data->base = devm_regmap_init_mmio(dev, regs, &realtek_intc_regmap_config);
	if (IS_ERR(data->base)) {
		dev_err(dev, "Failed to init regmap\n");
		return PTR_ERR(data->base);
	}

	data->desc = desc;

	data->domain = devm_irq_domain_create_linear(dev, of_fwnode_handle(node),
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
}
EXPORT_SYMBOL_GPL(realtek_intc_remove);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Realtek DHC SoC Interrupt Controller Driver");
