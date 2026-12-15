// SPDX-License-Identifier: GPL-2.0-only
/*
 * STM32 MDF serial interface configuration and control
 *
 * Copyright (C) 2023-2026, STMicroelectronics - All Rights Reserved
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/clk-provider.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/types.h>

#include "stm32-mdf.h"

static const char * const stm32_mdf_sitf_modes[] = {
	[STM32_MDF_MODE_SPI] = "spi",
	[STM32_MDF_MODE_LF_SPI] = "lf_spi",
	[STM32_MDF_MODE_MANCHESTER_R] = "manchester_r",
	[STM32_MDF_MODE_MANCHESTER_F] = "manchester_f",
};

/**
 * stm32_mdf_sitf_start() - Enable an MDF serial interface
 * @sitf: Serial interface to enable
 *
 * Enable the serial interface and increment its active-user count on success. Each successful call
 * must be balanced by stm32_mdf_sitf_stop().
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
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_sitf_start, "stm32-mdf-adc");

/**
 * stm32_mdf_sitf_stop() - Release an MDF serial interface user
 * @sitf: Serial interface to release
 *
 * Decrement the active-user count and disable the serial interface when the last user releases it.
 *
 * Return: 0 on success, -EPERM if there are no active users, or a negative error code if disabling
 * the interface fails.
 */
int stm32_mdf_sitf_stop(struct stm32_mdf_sitf *sitf)
{
	guard(spinlock)(&sitf->lock);

	if (!sitf->refcnt) {
		dev_err(sitf->dev, "Unbalanced serial interface stop ?\n");
		return -EPERM;
	}

	sitf->refcnt--;

	if (sitf->refcnt)
		return 0;

	return regmap_clear_bits(sitf->regmap, MDF_SITFCR_REG, MDF_SITFCR_SITFEN);
}
EXPORT_SYMBOL_FOR_MODULES(stm32_mdf_sitf_stop, "stm32-mdf-adc");

static u8 stm32_mdf_sitf_clk_get_parent(struct clk_hw *hw)
{
	struct stm32_mdf_sitf *sitf = container_of(hw, struct stm32_mdf_sitf, mux);
	unsigned int val;

	if (regmap_read(sitf->regmap, MDF_SITFCR_REG, &val))
		return U8_MAX;

	return FIELD_GET(MDF_SITFCR_SCKSRC_MASK, val);
}

/* Parent indices match the SCKSRC register encoding. */
static int stm32_mdf_sitf_clk_set_parent(struct clk_hw *hw, u8 index)
{
	struct stm32_mdf_sitf *sitf = container_of(hw, struct stm32_mdf_sitf, mux);

	return regmap_update_bits(sitf->regmap, MDF_SITFCR_REG, MDF_SITFCR_SCKSRC_MASK,
				  FIELD_PREP(MDF_SITFCR_SCKSRC_MASK, index));
}

static const struct clk_ops stm32_mdf_sitf_clk_ops = {
	.get_parent = stm32_mdf_sitf_clk_get_parent,
	.set_parent = stm32_mdf_sitf_clk_set_parent,
	.determine_rate = clk_hw_determine_rate_no_reparent,
};

static int stm32_mdf_sitf_register_clk(struct device *dev, struct stm32_mdf_sitf *sitf)
{
	static const char *const parents[] = { STM32_MDF_CCK0, STM32_MDF_CCK1 };

	char *name __free(kfree) = NULL;
	int ret;

	name = kasprintf(GFP_KERNEL, "%s-sitf%u", dev_name(dev), sitf->id);
	if (!name)
		return -ENOMEM;

	sitf->mux.init =
		CLK_HW_INIT_PARENTS(name, parents, &stm32_mdf_sitf_clk_ops, CLK_SET_PARENT_GATE);
	ret = devm_clk_hw_register(dev, &sitf->mux);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register %s\n", name);

	sitf->sck = devm_clk_hw_get_clk(dev, &sitf->mux, NULL);

	return PTR_ERR_OR_ZERO(sitf->sck);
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

	if (!idx || idx % 0x80) {
		dev_err(dev, "Unexpected reg property value [%x]\n", idx);
		return -EINVAL;
	}

	idx = idx / 0x80 - 1;
	if (idx >= sitf->mdf->nbf) {
		dev_err(dev, "Interface index %u out of range (%u interfaces)\n", idx,
			sitf->mdf->nbf);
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

	sitf->id = idx;
	sitf->node = of_fwnode_handle(np);
	spin_lock_init(&sitf->lock);

	return regmap_update_bits(sitf->regmap, MDF_SITFCR_REG, MDF_SITFCR_SITFMOD_MASK, sitfcr);
}

static struct regmap *stm32_mdf_sitf_regmap_init(struct device *dev, struct clk *kclk,
						 void __iomem *base, const char *name)
{
	const struct regmap_config config = {
		.name = name,
		.reg_bits = 32,
		.val_bits = 32,
		.reg_stride = sizeof(u32),
		.max_register = MDF_SITFCR_REG,
		.max_register_is_0 = true,
		.fast_io = true,
		/* SITFACTIVE is never read: cache SITFCR for system sleep. */
		.num_reg_defaults_raw = 1,
		.cache_type = REGCACHE_FLAT,
	};

	return stm32_mdf_regmap_init(dev, kclk, base, &config);
}

int stm32_mdf_sitf_init(struct device *dev, struct stm32_mdf *mdf)
{
	struct stm32_mdf_sitf *sitf;
	void __iomem *base;
	int ret;

	for_each_available_child_of_node_scoped(dev_of_node(dev), child) {
		char *name __free(kfree) = NULL;

		if (!of_node_name_eq(child, "sitf"))
			continue;

		name = kasprintf(GFP_KERNEL, "%pOFP", child);
		if (!name)
			return -ENOMEM;

		sitf = devm_kzalloc(dev, sizeof(*sitf), GFP_KERNEL);
		if (!sitf)
			return -ENOMEM;
		sitf->dev = dev;
		sitf->mdf = mdf;

		base = devm_of_iomap(dev, child, 0, NULL);
		if (IS_ERR(base))
			return PTR_ERR(base);

		sitf->regmap = stm32_mdf_sitf_regmap_init(dev, mdf->kclk, base, name);
		if (IS_ERR(sitf->regmap))
			return dev_err_probe(dev, PTR_ERR(sitf->regmap),
					     "Failed to init SITF regmap\n");

		ret = stm32_mdf_sitf_parse(dev, child, sitf);
		if (ret)
			return ret;

		ret = stm32_mdf_sitf_register_clk(dev, sitf);
		if (ret)
			return ret;

		list_add(&sitf->entry, &mdf->sitf_list);
	}

	return 0;
}
