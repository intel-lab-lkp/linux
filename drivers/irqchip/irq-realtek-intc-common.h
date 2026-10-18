/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2023-2026 Realtek Semiconductor Corporation
 */

#ifndef _IRQ_REALTEK_INTC_COMMON_H
#define _IRQ_REALTEK_INTC_COMMON_H

#include <linux/bits.h>
#include <linux/limits.h>
#include <linux/types.h>

/**
 * struct realtek_intc_mask - The mask of an interrupt subset.
 * @ints_mask: The interrupt mask.
 */
struct realtek_intc_mask {
	u32	ints_mask;
};

/**
 * struct realtek_intc_info - Configuration information for a single interrupt bank.
 * @subset_mask:		The masks of the interrupt subsets.
 * @subset_num:			The number of interrupt subsets.
 * @isr_offset:			The offset of the interrupt status register.
 * @scpu_int_en_offset:		The offset of the interrupt enable register.
 * @isr_to_scpu_int_en_mask:	The array mapping ISR bit indices to the SCPU interrupt
 *				enable masks. Use IRQ_ALWAYS_ENABLED for interrupt
 *				that do not require an enable check.
 */
struct realtek_intc_info {
	const struct realtek_intc_mask	*subset_mask;
	int				subset_num;
	unsigned int			isr_offset;
	unsigned int			scpu_int_en_offset;
	const u32			*isr_to_scpu_int_en_mask;
};

/**
 * struct realtek_intc_subset_data - The data of interrupt subset.
 * @parent_irq:		The upstream interrupt source number.
 * @bank_idx:		The index of the interrupt bank this subset belongs to.
 * @bank_info:		The configuration information of the specific interrupt bank.
 * @subset_mask:	The subset interrupt masks.
 * @common:		The configuration data of the main interrupt controller.
 */
struct realtek_intc_subset_data {
	int				parent_irq;
	unsigned int			bank_idx;
	const struct realtek_intc_info *bank_info;
	const struct realtek_intc_mask	*subset_mask;
	struct realtek_intc_data	*common;
};

/**
 * struct realtek_intc_desc - Hardware description.
 * @banks:		Array of interrupt bank configurations.
 * @bank_num:		The number of interrupt banks.
 * @shared_irq_mask:	Bitmask indicating which parent interrupts are shared.
 *			(e.g., BIT(0) means parent IRQ index 0 is shared)
 */
struct realtek_intc_desc {
	const struct realtek_intc_info	*banks;
	unsigned int			bank_num;
	u32				shared_irq_mask;
};

/**
 * struct realtek_intc_data - The configuration data for interrupt controller driver.
 * @base:		Regmap for the interrupt registers.
 * @desc:		The hardware description of this interrupt controller instance.
 * @domain:		Interrupt domain of the interrupt controller.
 * @saved_en:		Array storing the state of the interrupt enable registers for each bank.
 * @subset_data:	The data for the interrupt subset.
 */
struct realtek_intc_data {
	struct regmap				*base;
	const struct realtek_intc_desc		*desc;
	struct irq_domain			*domain;
	unsigned int				*saved_en;
	struct realtek_intc_subset_data		subset_data[];
};

#define IRQ_ALWAYS_ENABLED	U32_MAX
#define DISABLE_INTC		0
#define CLEAN_INTC_STATUS	GENMASK(31, 1)

int realtek_intc_probe(struct platform_device *pdev, const struct realtek_intc_desc *desc);
void realtek_intc_remove(struct platform_device *pdev);
int realtek_intc_suspend(struct device *dev);
int realtek_intc_resume(struct device *dev);

#endif /* _IRQ_REALTEK_INTC_COMMON_H */
