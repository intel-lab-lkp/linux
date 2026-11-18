// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * This file is part of STM32 MDF driver
 *
 * Copyright (C) 2023-2026, STMicroelectronics - All Rights Reserved
 */

#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/clk/clk-conf.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/list.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include "stm32-mdf.h"

enum {
	STM32_MDF_SCKSRC_CCK0,
	STM32_MDF_SCKSRC_CCK1,
	STM32_MDF_SCKSRC_CLK,
	STM32_MDF_SCKSRC_NONE,
};

static const char * const stm32_mdf_sitf_modes[] = {
	[STM32_MDF_MODE_SPI] = "spi",
	[STM32_MDF_MODE_LF_SPI] = "lf_spi",
	[STM32_MDF_MODE_MANCHESTER_R] = "manchester_r",
	[STM32_MDF_MODE_MANCHESTER_F] = "manchester_f",
};

static const struct regmap_config stm32_sitf_regmap_cfg = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = sizeof(u32),
	.max_register = MDF_SITFCR_REG,
	.fast_io = true,
	/* Do not use regcache as it does not support single register map */
};

/**
 * stm32_mdf_sitf_start() - Enable an MDF serial interface
 * @sitf: Serial interface to enable
 *
 * Enable the serial interface and increment its active-user count on success.
 * Each successful call must be balanced by stm32_mdf_sitf_stop().
 *
 * Return: 0 on success, or a negative error code on failure.
 */
int stm32_mdf_sitf_start(struct stm32_mdf_sitf *sitf)
{
	int ret;

	guard(spinlock)(&sitf->lock);

	ret = regmap_set_bits(sitf->regmap, MDF_SITFCR_REG, MDF_SITFCR_SITFEN);
	if (!ret)
		sitf->refcnt++;

	return ret;
}
EXPORT_SYMBOL_GPL(stm32_mdf_sitf_start);

/**
 * stm32_mdf_sitf_stop() - Release an MDF serial interface user
 * @sitf: Serial interface to release
 *
 * Decrement the active-user count and disable the serial interface when the
 * last user releases it.
 *
 * Return: 0 on success, -EPERM if there are no active users, or a negative
 * error code if disabling the interface fails.
 */
int stm32_mdf_sitf_stop(struct stm32_mdf_sitf *sitf)
{
	int ret = 0;

	guard(spinlock)(&sitf->lock);

	if (!sitf->refcnt) {
		dev_err(sitf->dev, "Unbalanced serial interface stop ?\n");
		return -EPERM;
	}

	sitf->refcnt--;

	if (!sitf->refcnt)
		ret = regmap_clear_bits(sitf->regmap, MDF_SITFCR_REG, MDF_SITFCR_SITFEN);

	return ret;
}
EXPORT_SYMBOL_GPL(stm32_mdf_sitf_stop);

static int stm32_mdf_sitf_get_clk(struct device *dev, struct device_node *np,
				  struct stm32_mdf_sitf *sitf)
{
	struct clk *sck;
	int ret;

	/* SITF nodes have no device to apply their assigned clock configuration. */
	ret = of_clk_set_defaults(np, false);
	if (ret)
		return dev_err_probe(dev, ret, "Can't configure serial clock for %pOF\n", np);

	sitf->scksrc = STM32_MDF_SCKSRC_NONE;
	/* Optional clock. Clock not needed in Manchester mode. */
	if (!of_property_present(np, "clocks"))
		return 0;

	sck = devm_get_clk_from_child(dev, np, NULL);
	if (IS_ERR(sck))
		return dev_err_probe(dev, PTR_ERR(sck), "Can't get serial clock for %pOF\n", np);

	sitf->sck = sck;
	if (!strncmp(__clk_get_name(sck), STM32_MDF_CCK0, sizeof(STM32_MDF_CCK0)))
		sitf->scksrc = STM32_MDF_SCKSRC_CCK0;
	else if (!strncmp(__clk_get_name(sck), STM32_MDF_CCK1, sizeof(STM32_MDF_CCK1)))
		sitf->scksrc = STM32_MDF_SCKSRC_CCK1;
	else
		sitf->scksrc = STM32_MDF_SCKSRC_CLK;

	return 0;
}

static int stm32_mdf_sitf_parse(struct device *dev, struct device_node *np,
				struct stm32_mdf_sitf *sitf)
{
	const char *str;
	int ret, mode;
	u32 idx, sitfcr;

	ret = of_property_read_u32(np, "reg", &idx);
	if (ret)
		return dev_err_probe(dev, ret, "Could not get interface index for %pOF\n", np);

	if (idx % 0x80) {
		dev_err(dev, "Unexpected reg property value [%x]\n", idx);
		return -EINVAL;
	}

	idx = (idx >> 7) - 1;
	if (idx > sitf->mdf->nbf) {
		dev_err(dev, "Interface index [%d] exceeds maximum [%d]\n", idx, sitf->mdf->nbf);
		return -EINVAL;
	}

	ret = of_property_read_string(np, "st,sitf-mode", &str);
	if (ret)
		return dev_err_probe(dev, ret, "Could not get interface mode for %pOF\n", np);

	mode = match_string(stm32_mdf_sitf_modes, ARRAY_SIZE(stm32_mdf_sitf_modes), str);
	if (mode < 0) {
		dev_err(dev, "Unknown serial interface mode [%s]\n", str);
		return mode;
	}

	sitf->mode = mode;
	sitfcr = FIELD_PREP(MDF_SITFCR_SITFMOD_MASK, mode);

	ret = stm32_mdf_sitf_get_clk(dev, np, sitf);
	if (ret)
		return ret;

	if (mode == STM32_MDF_MODE_SPI && sitf->scksrc == STM32_MDF_SCKSRC_NONE) {
		dev_err(dev, "Missing clock for serial interface [%d] in SPI mode\n", idx);
		return -EINVAL;
	}

	if (mode == STM32_MDF_MODE_LF_SPI && (sitf->scksrc != STM32_MDF_SCKSRC_CCK0 &&
					      sitf->scksrc != STM32_MDF_SCKSRC_CCK1)) {
		dev_err(dev, "Missing CCKx clock for serial interface [%d] in LF_SPI mode\n", idx);
		return -EINVAL;
	}

	sitf->id = idx;
	sitf->node = of_fwnode_handle(np);
	spin_lock_init(&sitf->lock);

	sitfcr |= FIELD_PREP(MDF_SITFCR_SCKSRC_MASK, sitf->scksrc);

	return regmap_set_bits(sitf->regmap, MDF_SITFCR_REG, sitfcr);
}

int stm32_mdf_sitf_init(struct device *dev, struct stm32_mdf *mdf)
{
	struct stm32_mdf_sitf *sitf;
	void __iomem *base;
	int ret;

	for_each_available_child_of_node_scoped(dev->of_node, child) {
		if (!of_node_name_eq(child, "sitf"))
			continue;

		sitf = devm_kzalloc(dev, sizeof(*sitf), GFP_KERNEL);
		if (!sitf)
			return -ENOMEM;
		sitf->dev = dev;
		sitf->mdf = mdf;

		base = devm_of_iomap(dev, child, 0, NULL);
		if (IS_ERR(base))
			return PTR_ERR(base);

		sitf->regmap = stm32_mdf_regmap_init(dev, mdf->kclk, base,
						     &stm32_sitf_regmap_cfg);
		if (IS_ERR(sitf->regmap))
			return dev_err_probe(dev, PTR_ERR(sitf->regmap),
					     "Failed to init SITF regmap\n");

		ret = stm32_mdf_sitf_parse(dev, child, sitf);
		if (ret)
			return ret;

		list_add(&sitf->entry, &mdf->sitf_list);
	}

	return 0;
}
