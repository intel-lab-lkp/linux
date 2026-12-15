// SPDX-License-Identifier: GPL-2.0
/*
 * Marvell Berlin SoC pinctrl core driver
 *
 * Copyright (C) 2014 Marvell Technology Group Ltd.
 *
 * Antoine Ténart <antoine.tenart@free-electrons.com>
 */

#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pinctrl/pinconf.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>

#include "berlin.h"

/*
 * DS: Driving Selector
 * IE: Input Enable
 * PD: Pull Down enable
 * PE: Pull Enable
 * PS: Pull Selector
 * PU: Pull Up enable
 * SL: Slew-rate-control enable
 * SPU: Strong Pull Up enable
 * ST: Schmitt Trigger enable
 */
#define PINCFG_DS_10BIT		GENMASK(3, 0)
#define PINCFG_IE_10BIT		BIT(4)
#define PINCFG_PE_10BIT		BIT(5)
#define PINCFG_PS_10BIT		BIT(6)
#define PINCFG_SL_10BIT		BIT(7)
#define PINCFG_SPU_10BIT	BIT(8)
#define PINCFG_ST_10BIT		BIT(9)
#define PINCFG_IE_TO_SL_10BIT	GENMASK(7, 4)
#define PINCFG_DS_8BIT		GENMASK(2, 0)
#define PINCFG_IE_8BIT		BIT(3)
#define PINCFG_PD_8BIT		BIT(4)
#define PINCFG_PU_8BIT		BIT(5)
#define PINCFG_SL_8BIT		BIT(6)
#define PINCFG_ST_8BIT		BIT(7)

struct berlin_pinctrl {
	struct regmap *regmap;
	struct device *dev;
	const struct berlin_pinctrl_desc *desc;
	struct pinfunction *functions;
	unsigned nfunctions;
	struct pinctrl_dev *pctrl_dev;
	struct pinctrl_desc pinctrl_desc;
};

static int berlin_pinctrl_get_group_count(struct pinctrl_dev *pctrl_dev)
{
	struct berlin_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctrl_dev);

	return pctrl->desc->ngroups;
}

static const char *berlin_pinctrl_get_group_name(struct pinctrl_dev *pctrl_dev,
						 unsigned group)
{
	struct berlin_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctrl_dev);

	return pctrl->desc->groups[group].name;
}

static const struct pinctrl_ops berlin_pinctrl_ops = {
	.get_groups_count	= berlin_pinctrl_get_group_count,
	.get_group_name		= berlin_pinctrl_get_group_name,
	.dt_node_to_map		= pinconf_generic_dt_node_to_map_group,
	.dt_free_map		= pinconf_generic_dt_free_map,
};

static int berlin_pinmux_get_functions_count(struct pinctrl_dev *pctrl_dev)
{
	struct berlin_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctrl_dev);

	return pctrl->nfunctions;
}

static const char *berlin_pinmux_get_function_name(struct pinctrl_dev *pctrl_dev,
						   unsigned function)
{
	struct berlin_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctrl_dev);

	return pctrl->functions[function].name;
}

static int berlin_pinmux_get_function_groups(struct pinctrl_dev *pctrl_dev,
					     unsigned function,
					     const char * const **groups,
					     unsigned * const ngroups)
{
	struct berlin_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctrl_dev);

	*groups = pctrl->functions[function].groups;
	*ngroups = pctrl->functions[function].ngroups;

	return 0;
}

static struct berlin_desc_function *
berlin_pinctrl_find_function_by_name(struct berlin_pinctrl *pctrl,
				     const struct berlin_desc_group *group,
				     const char *fname)
{
	struct berlin_desc_function *function = group->functions;

	while (function->name) {
		if (!strcmp(function->name, fname))
			return function;

		function++;
	}

	return NULL;
}

static int berlin_pinmux_set(struct pinctrl_dev *pctrl_dev,
			     unsigned function,
			     unsigned group)
{
	struct berlin_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctrl_dev);
	const struct berlin_desc_group *group_desc = pctrl->desc->groups + group;
	struct pinfunction *func = pctrl->functions + function;
	struct berlin_desc_function *function_desc =
		berlin_pinctrl_find_function_by_name(pctrl, group_desc,
						     func->name);
	u32 mask, val;

	if (!function_desc)
		return -EINVAL;

	mask = GENMASK(group_desc->lsb + group_desc->bit_width - 1,
		       group_desc->lsb);
	val = function_desc->muxval << group_desc->lsb;
	regmap_update_bits(pctrl->regmap, group_desc->offset, mask, val);

	return 0;
}

static const struct pinmux_ops berlin_pinmux_ops = {
	.get_functions_count	= &berlin_pinmux_get_functions_count,
	.get_function_name	= &berlin_pinmux_get_function_name,
	.get_function_groups	= &berlin_pinmux_get_function_groups,
	.set_mux		= &berlin_pinmux_set,
};

static u32 berlin_pinconf_to_8bit(u32 val)
{
	return ((val & PINCFG_ST_10BIT) >> 2) |
	       ((val & PINCFG_IE_TO_SL_10BIT) >> 1) |
	       (val & PINCFG_DS_8BIT);
}

static inline int berlin_pinconf_to_10bit(u32 val, enum pin_config_param param)
{
	u32 bias = PINCFG_PD_8BIT | PINCFG_PU_8BIT;

	/* Both bits set selects a mode this driver does not expose. */
	if ((val & bias) == bias &&
	    (param == PIN_CONFIG_BIAS_DISABLE ||
	     param == PIN_CONFIG_BIAS_PULL_DOWN ||
	     param == PIN_CONFIG_BIAS_PULL_UP))
		return -EINVAL;

	/* PD shifts to PE and PU to PS. Pull-up also needs PE. */
	val = ((val & PINCFG_ST_8BIT) << 2) |
	      ((val << 1) & PINCFG_IE_TO_SL_10BIT) |
	      (val & PINCFG_DS_8BIT);
	if (val & PINCFG_PS_10BIT)
		val |= PINCFG_PE_10BIT;

	return val;
}

static int berlin_pinconf_group_get(struct pinctrl_dev *pctrl_dev,
				    unsigned int group, unsigned long *configs)
{
	enum pin_config_param param = pinconf_to_config_param(*configs);
	struct berlin_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctrl_dev);
	const struct berlin_desc_group *group_desc = pctrl->desc->groups + group;
	bool enabled;
	u32 val;
	int ret;
	u8 conf_bits = group_desc->conf_bits;

	if (!conf_bits)
		return -ENOTSUPP;

	ret = regmap_read(pctrl->regmap, group_desc->conf_offset, &val);
	if (ret)
		return ret;

	if (conf_bits == 8) {
		ret = berlin_pinconf_to_10bit(val, param);
		if (ret < 0)
			return ret;
		val = ret;
	}

	/*
	 * For 10-bit pads, SPU only selects pull-up strength when PE and PS
	 * are both set; otherwise it has no effect on bias.
	 */
	switch (param) {
	case PIN_CONFIG_BIAS_DISABLE:
		enabled = !(val & PINCFG_PE_10BIT);
		val = 0;
		break;
	case PIN_CONFIG_BIAS_PULL_DOWN:
		enabled = (val & (PINCFG_PE_10BIT | PINCFG_PS_10BIT)) == PINCFG_PE_10BIT;
		val = enabled ? 1 : 0;
		break;
	case PIN_CONFIG_BIAS_PULL_UP:
		enabled = (val & (PINCFG_PE_10BIT | PINCFG_PS_10BIT)) ==
			  (PINCFG_PE_10BIT | PINCFG_PS_10BIT);
		val = enabled ? 1 : 0;
		break;
	case PIN_CONFIG_DRIVE_STRENGTH_UA:
		if (!pctrl->desc->drive_strengths_ua)
			return -ENOTSUPP;
		enabled = true;
		val = FIELD_GET(PINCFG_DS_10BIT, val);
		if (val >= pctrl->desc->num_drive_strengths)
			return -EINVAL;
		val = pctrl->desc->drive_strengths_ua[val];
		break;
	case PIN_CONFIG_INPUT_ENABLE:
		enabled = val & PINCFG_IE_10BIT;
		val = enabled ? 1 : 0;
		break;
	case PIN_CONFIG_INPUT_SCHMITT_ENABLE:
		enabled = val & PINCFG_ST_10BIT;
		val = enabled ? 1 : 0;
		break;
	case PIN_CONFIG_SLEW_RATE:
		enabled = val & PINCFG_SL_10BIT;
		val = enabled ? 1 : 0;
		break;
	default:
		return -ENOTSUPP;
	}

	if (!enabled)
		return -EINVAL;

	*configs = pinconf_to_config_packed(param, val);
	return 0;
}

static int berlin_pinconf_group_set(struct pinctrl_dev *pctrl_dev,
				    unsigned int group, unsigned long *configs,
				    unsigned int nconfigs)
{
	struct berlin_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctrl_dev);
	const struct berlin_desc_group *group_desc = pctrl->desc->groups + group;
	u8 conf_bits = group_desc->conf_bits;
	u32 mask = 0, val = 0;
	unsigned int i, j;

	if (!conf_bits)
		return -ENOTSUPP;

	for (i = 0; i < nconfigs; i++) {
		enum pin_config_param param = pinconf_to_config_param(configs[i]);
		u32 arg = pinconf_to_config_argument(configs[i]);

		switch (param) {
		case PIN_CONFIG_BIAS_DISABLE:
		case PIN_CONFIG_BIAS_PULL_DOWN:
		case PIN_CONFIG_BIAS_PULL_UP:
			if (param != PIN_CONFIG_BIAS_DISABLE && arg > 1)
				return -EINVAL;

			mask |= PINCFG_PE_10BIT | PINCFG_PS_10BIT |
				PINCFG_SPU_10BIT;
			val &= ~(PINCFG_PE_10BIT | PINCFG_PS_10BIT |
				 PINCFG_SPU_10BIT);
			if (param != PIN_CONFIG_BIAS_DISABLE && arg) {
				val |= PINCFG_PE_10BIT;
				if (param == PIN_CONFIG_BIAS_PULL_UP)
					val |= PINCFG_PS_10BIT;
			}
			break;
		case PIN_CONFIG_DRIVE_STRENGTH_UA:
			if (!pctrl->desc->drive_strengths_ua)
				return -ENOTSUPP;
			for (j = 0; j < pctrl->desc->num_drive_strengths; j++)
				if (pctrl->desc->drive_strengths_ua[j] >= arg)
					break;
			if (j == pctrl->desc->num_drive_strengths ||
			    pctrl->desc->drive_strengths_ua[j] != arg)
				return -EINVAL;

			if (j > FIELD_MAX(PINCFG_DS_10BIT) ||
			    (conf_bits == 8 && j > FIELD_MAX(PINCFG_DS_8BIT)))
				return -EINVAL;

			mask |= PINCFG_DS_10BIT;
			val &= ~PINCFG_DS_10BIT;
			val |= FIELD_PREP(PINCFG_DS_10BIT, j);
			break;
		case PIN_CONFIG_INPUT_ENABLE:
			mask |= PINCFG_IE_10BIT;
			if (arg)
				val |= PINCFG_IE_10BIT;
			break;
		case PIN_CONFIG_INPUT_SCHMITT_ENABLE:
			mask |= PINCFG_ST_10BIT;
			if (arg)
				val |= PINCFG_ST_10BIT;
			break;
		case PIN_CONFIG_SLEW_RATE:
			if (arg > 1)
				return -EINVAL;

			mask |= PINCFG_SL_10BIT;
			if (arg)
				val |= PINCFG_SL_10BIT;
			break;
		default:
			return -ENOTSUPP;
		}
	}

	if (conf_bits == 8) {
		mask = berlin_pinconf_to_8bit(mask);
		val = berlin_pinconf_to_8bit(val);
		/* On 8-bit pads, pull-up does not set PD. */
		if (val & PINCFG_PU_8BIT)
			val &= ~PINCFG_PD_8BIT;
	}

	return regmap_update_bits(pctrl->regmap, group_desc->conf_offset, mask, val);
}

static const struct pinconf_ops berlin_confops = {
	.is_generic = true,
	.pin_config_group_get = berlin_pinconf_group_get,
	.pin_config_group_set = berlin_pinconf_group_set,
};

static int berlin_pinctrl_add_function(struct berlin_pinctrl *pctrl,
				       const char *name)
{
	struct pinfunction *function = pctrl->functions;

	while (function->name) {
		if (!strcmp(function->name, name)) {
			function->ngroups++;
			return -EEXIST;
		}
		function++;
	}

	function->name = name;
	function->ngroups = 1;

	pctrl->nfunctions++;

	return 0;
}

static int berlin_pinctrl_build_state(struct platform_device *pdev)
{
	struct berlin_pinctrl *pctrl = platform_get_drvdata(pdev);
	const struct berlin_desc_group *desc_group;
	const struct berlin_desc_function *desc_function;
	int i, max_functions = 0;
	struct pinfunction *new_functions;

	pctrl->nfunctions = 0;

	for (i = 0; i < pctrl->desc->ngroups; i++) {
		desc_group = pctrl->desc->groups + i;
		/* compute the maximum number of functions a group can have */
		max_functions += 1 << (desc_group->bit_width + 1);
	}

	/* we will reallocate later */
	pctrl->functions = devm_kcalloc(&pdev->dev, max_functions,
					sizeof(*pctrl->functions), GFP_KERNEL);
	if (!pctrl->functions)
		return -ENOMEM;

	/* register all functions */
	for (i = 0; i < pctrl->desc->ngroups; i++) {
		desc_group = pctrl->desc->groups + i;
		desc_function = desc_group->functions;

		while (desc_function->name) {
			berlin_pinctrl_add_function(pctrl, desc_function->name);
			desc_function++;
		}
	}

	new_functions = devm_krealloc(&pdev->dev, pctrl->functions,
				      pctrl->nfunctions * sizeof(*pctrl->functions),
				      GFP_KERNEL);
	if (!new_functions)
		return -ENOMEM;

	pctrl->functions = new_functions;
	/* map functions to theirs groups */
	for (i = 0; i < pctrl->desc->ngroups; i++) {
		desc_group = pctrl->desc->groups + i;
		desc_function = desc_group->functions;

		while (desc_function->name) {
			struct pinfunction *function = pctrl->functions;
			const char **groups;
			bool found = false;

			while (function->name) {
				if (!strcmp(desc_function->name, function->name)) {
					found = true;
					break;
				}
				function++;
			}

			if (!found)
				return -EINVAL;

			if (!function->groups) {
				function->groups =
					devm_kzalloc_objs(&pdev->dev,
							  *function->groups,
							  function->ngroups);

				if (!function->groups)
					return -ENOMEM;
			}

			groups = (const char **)function->groups;
			while (*groups)
				groups++;

			*groups = desc_group->name;

			desc_function++;
		}
	}

	return 0;
}

static const struct pinctrl_desc berlin_pctrl_desc = {
	.name		= "berlin-pinctrl",
	.pctlops	= &berlin_pinctrl_ops,
	.pmxops		= &berlin_pinmux_ops,
	.confops	= &berlin_confops,
	.owner		= THIS_MODULE,
};

int berlin_pinctrl_probe_regmap(struct platform_device *pdev,
				const struct berlin_pinctrl_desc *desc,
				struct regmap *regmap,
				struct fwnode_handle *fwnode)
{
	struct device *dev = &pdev->dev;
	struct berlin_pinctrl *pctrl;
	int ret;

	pctrl = devm_kzalloc_obj(dev, *pctrl);
	if (!pctrl)
		return -ENOMEM;

	platform_set_drvdata(pdev, pctrl);

	pctrl->regmap = regmap;
	pctrl->dev = &pdev->dev;
	pctrl->desc = desc;

	ret = berlin_pinctrl_build_state(pdev);
	if (ret) {
		dev_err(dev, "cannot build driver state: %d\n", ret);
		return ret;
	}

	pctrl->pinctrl_desc = berlin_pctrl_desc;
	pctrl->pinctrl_desc.fwnode = fwnode;
	pctrl->pctrl_dev = devm_pinctrl_register(dev, &pctrl->pinctrl_desc, pctrl);
	if (IS_ERR(pctrl->pctrl_dev)) {
		dev_err(dev, "failed to register pinctrl driver\n");
		return PTR_ERR(pctrl->pctrl_dev);
	}

	return 0;
}
EXPORT_SYMBOL_GPL(berlin_pinctrl_probe_regmap);

int berlin_pinctrl_probe(struct platform_device *pdev,
			 const struct berlin_pinctrl_desc *desc)
{
	struct device *dev = &pdev->dev;
	struct device_node *parent_np = of_get_parent(dev->of_node);
	struct regmap *regmap = syscon_node_to_regmap(parent_np);

	of_node_put(parent_np);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	return berlin_pinctrl_probe_regmap(pdev, desc, regmap, NULL);
}
EXPORT_SYMBOL_GPL(berlin_pinctrl_probe);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("pinctrl library for Synaptics SoCs");
