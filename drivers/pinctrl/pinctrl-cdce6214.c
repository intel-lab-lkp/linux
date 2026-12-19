// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pin configuration driver for the TI CDCE6214 clock generator
 *
 * datasheet available at https://www.ti.com/lit/gpn/cdce6214
 *
 * Copyright (c) 2023 Alvin Šipraga <alsi@bang-olufsen.dk>
 * Copyright (c) 2025 Sascha Hauer <s.hauer@pengutronix.de>
 * Copyright (c) 2026 Sen Wang <sen@ti.com>
 */

#include <linux/of.h>
#include <linux/mfd/cdce6214.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/bitfield.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinconf.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <dt-bindings/clock/ti,cdce6214.h>

struct cdce6214 {
	struct device *dev;
	struct regmap *regmap;
	struct pinctrl_desc pdesc;
};

enum cdce6214_pin_name {
	NONE,
	PRIREF,
	SECREF,
	OUT0,
	OUT1,
	OUT2,
	OUT3,
	OUT4,
};

static const struct pinctrl_pin_desc cdce6214_pinctrl_pins[] = {
	PINCTRL_PIN(PRIREF, "priref"),
	PINCTRL_PIN(SECREF, "secref"),
	PINCTRL_PIN(OUT0, "out0"),
	PINCTRL_PIN(OUT1, "out1"),
	PINCTRL_PIN(OUT2, "out2"),
	PINCTRL_PIN(OUT3, "out3"),
	PINCTRL_PIN(OUT4, "out4"),
};

enum cdce6214_io_standards {
	cdce6214_iostd_min,
	cdce6214_iostd_cmos,
	cdce6214_iostd_lvds,
	cdce6214_iostd_lp_hcsl,
	cdce6214_iostd_xtal,
	cdce6214_iostd_diff,
	cdce6214_iostd_max
};

#define PIN_CONFIG_IOSTANDARD		(PIN_CONFIG_END + 1)
#define PIN_CONFIG_CMOSN_MODE		(PIN_CONFIG_END + 2)
#define PIN_CONFIG_CMOSP_MODE		(PIN_CONFIG_END + 3)
#define PIN_CONFIG_XO_CLOAD		(PIN_CONFIG_END + 4)
#define PIN_CONFIG_XO_BIAS		(PIN_CONFIG_END + 5)

static const struct pinconf_generic_params cdce6214_dt_params[] = {
	{"ti,io-standard", PIN_CONFIG_IOSTANDARD, cdce6214_iostd_min},
	{"ti,cmosn-mode", PIN_CONFIG_CMOSN_MODE, CDCE6214_CMOS_MODE_LOW},
	{"ti,cmosp-mode", PIN_CONFIG_CMOSP_MODE, CDCE6214_CMOS_MODE_HIGH},
	{"ti,xo-cload-femtofarads", PIN_CONFIG_XO_CLOAD, 0},
	{"ti,xo-bias-microamp", PIN_CONFIG_XO_BIAS, 0},
};

static const struct pin_config_item cdce6214_conf_items[] = {
	PCONFDUMP(PIN_CONFIG_IOSTANDARD, "IO-standard", NULL, true),
	PCONFDUMP(PIN_CONFIG_CMOSN_MODE, "CMOS-N mode", NULL, true),
	PCONFDUMP(PIN_CONFIG_CMOSP_MODE, "CMOS-P mode", NULL, true),
	PCONFDUMP(PIN_CONFIG_XO_CLOAD, "XO cload", "fF", true),
	PCONFDUMP(PIN_CONFIG_XO_BIAS, "XO bias", "uA", true),
};

static int cdce6214_pinconf_get_iostd(struct cdce6214 *priv, unsigned int pin)
{
	struct regmap *reg = priv->regmap;
	unsigned int r24, r57, r59, r63, r65, r68, r70, r73, r75;

	switch (pin) {
	case OUT0:
		return cdce6214_iostd_cmos;
	case OUT1:
		regmap_read(reg, R57, &r57);
		regmap_read(reg, R59, &r59);
		if (r59 & R59_CH1_LVDS_EN)
			return cdce6214_iostd_lvds;
		if (r57 & R57_CH1_LPHCSL_EN)
			return cdce6214_iostd_lp_hcsl;
		return cdce6214_iostd_cmos;
	case OUT2:
		regmap_read(reg, R63, &r63);
		regmap_read(reg, R65, &r65);
		if (r65 & R65_CH2_LVDS_EN)
			return cdce6214_iostd_lvds;
		if (r63 & R63_CH2_LPHCSL_EN)
			return cdce6214_iostd_lp_hcsl;
		return -EINVAL;
	case OUT3:
		regmap_read(reg, R68, &r68);
		regmap_read(reg, R70, &r70);
		if (r70 & R70_CH3_LVDS_EN)
			return cdce6214_iostd_lvds;
		if (r68 & R68_CH3_LPHCSL_EN)
			return cdce6214_iostd_lp_hcsl;
		return -EINVAL;
	case OUT4:
		regmap_read(reg, R73, &r73);
		regmap_read(reg, R75, &r75);
		if (r75 & R75_CH4_LVDS_EN)
			return cdce6214_iostd_lvds;
		if (r73 & R73_CH4_LPHCSL_EN)
			return cdce6214_iostd_lp_hcsl;
		return cdce6214_iostd_cmos;
	case PRIREF:
		regmap_read(reg, R24, &r24);
		if (r24 & R24_IP_PRIREF_BUF_SEL)
			return cdce6214_iostd_diff;
		else
			return cdce6214_iostd_cmos;
	case SECREF:
		regmap_read(reg, R24, &r24);
		switch (FIELD_GET(R24_IP_SECREF_BUF_SEL, r24)) {
		case R24_IP_SECREF_BUF_SEL_XTAL:
			return cdce6214_iostd_xtal;
		case R24_IP_SECREF_BUF_SEL_LVCMOS:
			return cdce6214_iostd_cmos;
		default:
			return cdce6214_iostd_diff;
		}
	default:
		return -EINVAL;
	}
}

/*
 * OUT1 and OUT4 have the CMOS enable and polarity bits at the same positions,
 * but with N and P swapped.
 */
static int cdce6214_cmos_fields(unsigned int pin, bool p, unsigned int *reg,
				unsigned int *en, unsigned int *pol)
{
	switch (pin) {
	case OUT0:
	case OUT2:
	case OUT3:
	case PRIREF:
	case SECREF:
		return -ENOTSUPP;
	case OUT1:
		*reg = R59;
		*en = p ? R59_CH1_CMOSP_EN : R59_CH1_CMOSN_EN;
		*pol = p ? R59_CH1_CMOSP_POL : R59_CH1_CMOSN_POL;
		return 0;
	case OUT4:
		*reg = R75;
		*en = p ? R75_CH4_CMOSP_EN : R75_CH4_CMOSN_EN;
		*pol = p ? R75_CH4_CMOSP_POL : R75_CH4_CMOSN_POL;
		return 0;
	default:
		return -EINVAL;
	}
}

static int cdce6214_pinconf_get_cmos_mode(struct cdce6214 *priv, unsigned int pin,
					  bool p)
{
	unsigned int reg, en, pol, val;
	int ret;

	ret = cdce6214_cmos_fields(pin, p, &reg, &en, &pol);
	if (ret)
		return ret;

	ret = regmap_read(priv->regmap, reg, &val);
	if (ret)
		return ret;

	if (!(val & en))
		return CDCE6214_CMOS_MODE_DISABLED;
	if (val & pol)
		return CDCE6214_CMOS_MODE_HIGH;
	else
		return CDCE6214_CMOS_MODE_LOW;
}

static const unsigned short ip_xo_cload[] = {
	/* index is the register value */
	3000, 3200, 3400, 3600, 3800, 4000, 4200, 4400,
	4600, 4800, 5000, 5200, 5400, 5600, 5800, 6000,
	6200, 6400, 6500, 6700, 6900, 7100, 7300, 7500,
	7700, 7900, 8100, 8300, 8500, 8700, 8900, 9000
};

static int cdce6214_pinconf_get_xo_cload(struct cdce6214 *priv, unsigned int pin)
{
	unsigned int val;

	if (pin != SECREF)
		return -ENOTSUPP;

	regmap_read(priv->regmap, R24, &val);

	val = FIELD_GET(R24_IP_XO_CLOAD, val);

	if (val >= ARRAY_SIZE(ip_xo_cload))
		return -EINVAL;

	return ip_xo_cload[val];
}

static const unsigned short ip_bias_sel_xo[] = {
	/* index is the register value */
	0, 14, 29, 44,
	59, 148, 295, 443,
	591, 884, 1177, 1468, 1758
};

static int cdce6214_pinconf_get_xo_bias(struct cdce6214 *priv, unsigned int pin)
{
	unsigned int val;

	if (pin != SECREF)
		return -ENOTSUPP;

	regmap_read(priv->regmap, R24, &val);

	val = FIELD_GET(R24_IP_BIAS_SEL_XO, val);

	if (val >= ARRAY_SIZE(ip_bias_sel_xo))
		return -EINVAL;

	return ip_bias_sel_xo[val];
}

static int cdce6214_pinconf_get(struct pinctrl_dev *pctldev, unsigned int pin,
				unsigned long *config)
{
	struct cdce6214 *priv = pinctrl_dev_get_drvdata(pctldev);
	unsigned int param = pinconf_to_config_param(*config);
	int arg = 0;

	switch (param) {
	case PIN_CONFIG_IOSTANDARD:
		arg = cdce6214_pinconf_get_iostd(priv, pin);
		break;
	case PIN_CONFIG_CMOSN_MODE:
		arg = cdce6214_pinconf_get_cmos_mode(priv, pin, false);
		break;
	case PIN_CONFIG_CMOSP_MODE:
		arg = cdce6214_pinconf_get_cmos_mode(priv, pin, true);
		break;
	case PIN_CONFIG_XO_CLOAD:
		arg = cdce6214_pinconf_get_xo_cload(priv, pin);
		break;
	case PIN_CONFIG_XO_BIAS:
		arg = cdce6214_pinconf_get_xo_bias(priv, pin);
		break;
	default:
		return -ENOTSUPP;
	}

	if (arg < 0)
		return arg;

	*config = pinconf_to_config_packed(param, arg);

	return 0;
}

static int cdce6214_pinconf_set_iostd(struct cdce6214 *priv, unsigned int pin,
				      unsigned int param)
{
	struct regmap *reg = priv->regmap;

	switch (pin) {
	case OUT0:
		if (param == CDCE6214_IOSTD_CMOS)
			break;
		goto err_illegal_fmt;
	case OUT1:
		switch (param) {
		case CDCE6214_IOSTD_CMOS:
			regmap_clear_bits(reg, R59, R59_CH1_LVDS_EN);
			regmap_clear_bits(reg, R57, R57_CH1_LPHCSL_EN);
			break;
		case CDCE6214_IOSTD_LVDS:
			regmap_clear_bits(reg, R57, R57_CH1_LPHCSL_EN);
			regmap_clear_bits(reg, R59, R59_CH1_CMOSN_EN | R59_CH1_CMOSP_EN);
			regmap_set_bits(reg, R59, R59_CH1_LVDS_EN);
			break;
		case CDCE6214_IOSTD_LP_HCSL:
			regmap_clear_bits(reg, R59, R59_CH1_LVDS_EN |
					  R59_CH1_CMOSN_EN | R59_CH1_CMOSP_EN);
			regmap_set_bits(reg, R57, R57_CH1_LPHCSL_EN);
			break;
		default:
			goto err_illegal_fmt;
		}
		break;
	case OUT2:
		switch (param) {
		case CDCE6214_IOSTD_LVDS:
			regmap_clear_bits(reg, R63, R63_CH2_LPHCSL_EN);
			regmap_set_bits(reg, R65, R65_CH2_LVDS_EN);
			break;
		case CDCE6214_IOSTD_LP_HCSL:
			regmap_clear_bits(reg, R65, R65_CH2_LVDS_EN);
			regmap_set_bits(reg, R63, R63_CH2_LPHCSL_EN);
			break;
		default:
			goto err_illegal_fmt;
		}
		break;
	case OUT3:
		switch (param) {
		case CDCE6214_IOSTD_LVDS:
			regmap_clear_bits(reg, R68, R68_CH3_LPHCSL_EN);
			regmap_set_bits(reg, R70, R70_CH3_LVDS_EN);
			break;
		case CDCE6214_IOSTD_LP_HCSL:
			regmap_clear_bits(reg, R70, R70_CH3_LVDS_EN);
			regmap_set_bits(reg, R68, R68_CH3_LPHCSL_EN);
			break;
		default:
			goto err_illegal_fmt;
		}
		break;
	case OUT4:
		switch (param) {
		case CDCE6214_IOSTD_CMOS:
			regmap_clear_bits(reg, R75, R75_CH4_LVDS_EN);
			regmap_clear_bits(reg, R73, R73_CH4_LPHCSL_EN);
			break;
		case CDCE6214_IOSTD_LVDS:
			regmap_clear_bits(reg, R73, R73_CH4_LPHCSL_EN);
			regmap_clear_bits(reg, R75, R75_CH4_CMOSP_EN | R75_CH4_CMOSN_EN);
			regmap_set_bits(reg, R75, R75_CH4_LVDS_EN);
			break;
		case CDCE6214_IOSTD_LP_HCSL:
			regmap_clear_bits(reg, R75, R75_CH4_LVDS_EN |
					  R75_CH4_CMOSP_EN | R75_CH4_CMOSN_EN);
			regmap_set_bits(reg, R73, R73_CH4_LPHCSL_EN);
			break;
		default:
			goto err_illegal_fmt;
		}
		break;
	case PRIREF:
		switch (param) {
		case CDCE6214_IOSTD_CMOS:
			regmap_clear_bits(reg, R24, R24_IP_PRIREF_BUF_SEL);
			break;
		case CDCE6214_IOSTD_DIFF:
			regmap_set_bits(reg, R24, R24_IP_PRIREF_BUF_SEL);
			break;
		default:
			goto err_illegal_fmt;
		}
		break;
	case SECREF:
		switch (param) {
		case CDCE6214_IOSTD_CMOS:
			regmap_update_bits(reg, R24, R24_IP_SECREF_BUF_SEL,
					   R24_IP_SECREF_BUF_SEL_LVCMOS);
			break;
		case CDCE6214_IOSTD_XTAL:
			regmap_update_bits(reg, R24, R24_IP_SECREF_BUF_SEL,
					   R24_IP_SECREF_BUF_SEL_XTAL);
			break;
		case CDCE6214_IOSTD_DIFF:
			regmap_update_bits(reg, R24, R24_IP_SECREF_BUF_SEL,
					   R24_IP_SECREF_BUF_SEL_DIFF);
			break;
		default:
			goto err_illegal_fmt;
		}

		break;
	}

	return 0;

err_illegal_fmt:

	return -EINVAL;
}

static int cdce6214_pinconf_set_cmos_mode(struct cdce6214 *priv, unsigned int pin,
					  bool p, unsigned int param)
{
	unsigned int reg, en, pol, val;
	int ret;

	ret = cdce6214_cmos_fields(pin, p, &reg, &en, &pol);
	if (ret)
		return -EINVAL;

	switch (param) {
	case CDCE6214_CMOS_MODE_LOW:
		val = en;
		break;
	case CDCE6214_CMOS_MODE_HIGH:
		val = pol | en;
		break;
	case CDCE6214_CMOS_MODE_DISABLED:
		val = 0;
		break;
	default:
		return -EINVAL;
	}

	return regmap_update_bits(priv->regmap, reg, pol | en, val);
}

static int cdce6214_pinconf_set_xo_cload(struct cdce6214 *priv, unsigned int pin,
					 unsigned int param)
{
	int i;

	if (pin != SECREF)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(ip_xo_cload); i++)
		if (param <= ip_xo_cload[i])
			break;

	if (i >= ARRAY_SIZE(ip_xo_cload))
		i = ARRAY_SIZE(ip_xo_cload) - 1;

	regmap_update_bits(priv->regmap, R24, R24_IP_XO_CLOAD,
			   FIELD_PREP(R24_IP_XO_CLOAD, i));

	return 0;
}

static int cdce6214_pinconf_set_xo_bias(struct cdce6214 *priv, unsigned int pin,
					unsigned int param)
{
	int i;

	if (pin != SECREF)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(ip_bias_sel_xo); i++)
		if (param <= ip_bias_sel_xo[i])
			break;

	if (i >= ARRAY_SIZE(ip_bias_sel_xo))
		i = ARRAY_SIZE(ip_bias_sel_xo) - 1;

	regmap_update_bits(priv->regmap, R24, R24_IP_BIAS_SEL_XO,
			   FIELD_PREP(R24_IP_BIAS_SEL_XO, i));

	return 0;
}

static int cdce6214_pinconf_set_one(struct cdce6214 *priv,
				    unsigned int pin, unsigned long config)
{
	unsigned int param;
	u32 param_val;
	int ret;

	param = pinconf_to_config_param(config);
	param_val = pinconf_to_config_argument(config);

	switch (param) {
	case PIN_CONFIG_IOSTANDARD:
		ret = cdce6214_pinconf_set_iostd(priv, pin, param_val);
		break;
	case PIN_CONFIG_CMOSN_MODE:
		ret = cdce6214_pinconf_set_cmos_mode(priv, pin, false, param_val);
		break;
	case PIN_CONFIG_CMOSP_MODE:
		ret = cdce6214_pinconf_set_cmos_mode(priv, pin, true, param_val);
		break;
	case PIN_CONFIG_XO_CLOAD:
		ret = cdce6214_pinconf_set_xo_cload(priv, pin, param_val);
		break;
	case PIN_CONFIG_XO_BIAS:
		ret = cdce6214_pinconf_set_xo_bias(priv, pin, param_val);
		break;
	default:
		dev_err(priv->dev, "Property %u not supported\n", param);
		ret = -EOPNOTSUPP;
	}

	return ret;
}

static int cdce6214_pinconf_set(struct pinctrl_dev *pctldev,
				unsigned int pin, unsigned long *configs,
				unsigned int num_configs)
{
	struct cdce6214 *priv = pinctrl_dev_get_drvdata(pctldev);
	int ret, i;

	for (i = 0; i < num_configs; i++) {
		ret = cdce6214_pinconf_set_one(priv, pin, configs[i]);
		if (ret)
			return ret;
	}

	return 0;
}

static int cdce6214_pinctrl_get_groups_count(struct pinctrl_dev *pctldev)
{
	return 0;
}

static const char *cdce6214_pinctrl_get_group_name(struct pinctrl_dev *pctldev,
						   unsigned int group)
{
	return NULL;
}

static const struct pinctrl_ops cdce6214_pinctrl_ops = {
	.get_groups_count = cdce6214_pinctrl_get_groups_count,
	.get_group_name = cdce6214_pinctrl_get_group_name,
	.dt_node_to_map = pinconf_generic_dt_node_to_map_pin,
	.dt_free_map = pinconf_generic_dt_free_map,
};

static const struct pinconf_ops cdce6214_pinconf_ops = {
	.is_generic = true,
	.pin_config_get = cdce6214_pinconf_get,
	.pin_config_set = cdce6214_pinconf_set,
};

static struct pinctrl_desc cdce6214_pdesc = {
	.name = "cdce6214-pinctrl",
	.pins = cdce6214_pinctrl_pins,
	.npins = ARRAY_SIZE(cdce6214_pinctrl_pins),
	.pctlops = &cdce6214_pinctrl_ops,
	.owner = THIS_MODULE,
	.confops = &cdce6214_pinconf_ops,
	.num_custom_params = ARRAY_SIZE(cdce6214_dt_params),
	.custom_params = cdce6214_dt_params,
	.custom_conf_items = cdce6214_conf_items,
};

static int cdce6214_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cdce6214 *priv;
	struct pinctrl_dev *pctl;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	dev_set_drvdata(dev, priv);

	priv->regmap = dev_get_regmap(dev->parent, NULL);
	if (!priv->regmap)
		return dev_err_probe(dev, -ENODEV, "failed to get regmap\n");

	priv->pdesc = cdce6214_pdesc;
	priv->pdesc.fwnode = dev_fwnode(dev->parent);

	ret = devm_pinctrl_register_and_init(dev, &priv->pdesc, priv, &pctl);
	if (ret)
		return dev_err_probe(dev, ret, "pinctrl register failed");

	ret = pinctrl_enable(pctl);
	if (ret)
		return dev_err_probe(dev, ret, "pinctrl enable failed");

	return 0;
}

static struct platform_driver cdce6214_driver = {
	.driver = {
		.name = "cdce6214-pinctrl",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = cdce6214_probe,
};
module_platform_driver(cdce6214_driver);

MODULE_AUTHOR("Alvin Šipraga <alsi@bang-olufsen.dk>");
MODULE_AUTHOR("Sascha Hauer <s.hauer@pengutronix.de>");
MODULE_AUTHOR("Sen Wang <sen@ti.com>");
MODULE_DESCRIPTION("TI CDCE6214 pin configuration driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:cdce6214-pinctrl");
