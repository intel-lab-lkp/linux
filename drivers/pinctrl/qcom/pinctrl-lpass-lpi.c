// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2019, The Linux Foundation. All rights reserved.
 * Copyright (c) 2020 Linaro Ltd.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/gpio/driver.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/seq_file.h>
#include <linux/cleanup.h>

#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pinctrl/pinconf.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/pm_clock.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/remoteproc/qcom_rproc.h>

#include "../pinctrl-utils.h"

#include "pinctrl-lpass-lpi.h"

#define MAX_NR_GPIO		32
#define GPIO_FUNC		0

struct lpi_pinctrl {
	struct device *dev;
	struct pinctrl_dev *ctrl;
	struct gpio_chip chip;
	struct pinctrl_desc desc;
	char __iomem *tlmm_base;
	char __iomem *slew_base;
	/* Protects from concurrent register updates */
	struct mutex lock;
	DECLARE_BITMAP(ever_gpio, MAX_NR_GPIO);
	/* Pins in gpio-reserved-ranges, possibly protected by the firmware */
	DECLARE_BITMAP(reserved, MAX_NR_GPIO);
	/*
	 * Values programmed into the pin and slew registers. The LPASS loses
	 * its register contents when it is power collapsed, e.g. across an
	 * ADSP restart, so these, and not the registers, are what updates are
	 * based on. Protected by the lock.
	 */
	u32 cfg_shadow[MAX_NR_GPIO];
	u32 value_shadow[MAX_NR_GPIO];
	DECLARE_BITMAP(cfg_valid, MAX_NR_GPIO);
	DECLARE_BITMAP(value_valid, MAX_NR_GPIO);
	/* The slew registers are shared, only restore the fields set here */
	u32 slew_shadow;
	u32 spare_1_shadow;
	u32 slew_mask;
	u32 spare_1_mask;
	/* The clocks are on, so the registers can be accessed, under the lock */
	bool clocks_on;
	/* Restores the pins after an audio DSP restart */
	struct notifier_block ssr_nb;
	void *ssr_cookie;
	/* A pin was configured, see lpi_pinctrl_hold() */
	bool pins_in_use;
	const struct lpi_pinctrl_variant_data *data;
};

static void __iomem *lpi_gpio_reg(struct lpi_pinctrl *state,
				  unsigned int pin, unsigned int addr)
{
	u32 pin_offset;

	if (state->data->flags & LPI_FLAG_USE_PREDEFINED_PIN_OFFSET)
		pin_offset = state->data->groups[pin].pin_offset;
	else
		pin_offset = LPI_TLMM_REG_OFFSET * pin;

	return state->tlmm_base + pin_offset + addr;
}

static void lpi_gpio_read_reg(struct lpi_pinctrl *state,
			      unsigned int pin, unsigned int addr, u32 *val)
{
	*val = ioread32(lpi_gpio_reg(state, pin, addr));
}

static void lpi_gpio_write_reg(struct lpi_pinctrl *state,
			       unsigned int pin, unsigned int addr,
			       unsigned int val)
{
	iowrite32(val, lpi_gpio_reg(state, pin, addr));

	if (addr == LPI_GPIO_CFG_REG) {
		state->cfg_shadow[pin] = val;
		__set_bit(pin, state->cfg_valid);
	} else if (addr == LPI_GPIO_VALUE_REG) {
		state->value_shadow[pin] = val;
		__set_bit(pin, state->value_valid);
	}
}

/*
 * The configuration to update for a pin: what was programmed, as the register
 * may have been reset since. Called with the lock held.
 */
static u32 lpi_gpio_get_cfg(struct lpi_pinctrl *state, unsigned int pin)
{
	u32 val;

	if (test_bit(pin, state->cfg_valid))
		return state->cfg_shadow[pin];

	lpi_gpio_read_reg(state, pin, LPI_GPIO_CFG_REG, &val);

	return val;
}

static int lpi_gpio_read(struct lpi_pinctrl *state, unsigned int pin,
			 unsigned int addr, u32 *val)
{
	int ret;

	ret = pm_runtime_resume_and_get(state->dev);
	if (ret < 0)
		return ret;

	lpi_gpio_read_reg(state, pin, addr, val);

	pm_runtime_put_autosuspend(state->dev);

	return 0;
}

static const struct pinctrl_ops lpi_gpio_pinctrl_ops = {
	.get_groups_count	= pinctrl_generic_get_group_count,
	.get_group_name		= pinctrl_generic_get_group_name,
	.get_group_pins		= pinctrl_generic_get_group_pins,
	.dt_node_to_map		= pinconf_generic_dt_node_to_map_group,
	.dt_free_map		= pinctrl_utils_free_map,
};

static int lpi_gpio_get_functions_count(struct pinctrl_dev *pctldev)
{
	struct lpi_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);

	return pctrl->data->nfunctions;
}

static const char *lpi_gpio_get_function_name(struct pinctrl_dev *pctldev,
					      unsigned int function)
{
	struct lpi_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);

	return pctrl->data->functions[function].name;
}

/*
 * The group of a pin, or NULL if it has none. Pin numbers and group indices
 * differ on variants that have no group for some pins, e.g. SM4250.
 */
static const struct lpi_pingroup *lpi_pin_group(struct lpi_pinctrl *pctrl,
						unsigned int pin)
{
	const struct lpi_pinctrl_variant_data *data = pctrl->data;
	unsigned int i;

	if (pin < data->ngroups && data->groups[pin].pin == pin)
		return &data->groups[pin];

	for (i = 0; i < data->ngroups; i++)
		if (data->groups[i].pin == pin)
			return &data->groups[i];

	return NULL;
}

static int lpi_gpio_get_function_groups(struct pinctrl_dev *pctldev,
					unsigned int function,
					const char *const **groups,
					unsigned *const num_qgroups)
{
	struct lpi_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);

	*groups = pctrl->data->functions[function].groups;
	*num_qgroups = pctrl->data->functions[function].ngroups;

	return 0;
}

/*
 * The pins need the LPASS clock votes even while all the consumers are idle:
 * an idle SoundWire controller stops its bus clock, but expects the
 * peripherals on the bus to keep their state. Keep the votes once a pin has
 * been configured, by holding a runtime PM reference. Called with the
 * device runtime active.
 */
static void lpi_pinctrl_hold(struct lpi_pinctrl *pctrl)
{
	if (pctrl->pins_in_use)
		return;

	pm_runtime_get_noresume(pctrl->dev);
	pctrl->pins_in_use = true;
}

static void lpi_pinctrl_release(void *data)
{
	struct lpi_pinctrl *pctrl = data;

	if (pctrl->pins_in_use)
		pm_runtime_put_noidle(pctrl->dev);
}

static int lpi_gpio_set_mux(struct pinctrl_dev *pctldev, unsigned int function,
			    unsigned int group)
{
	struct lpi_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
	const struct lpi_pingroup *g = &pctrl->data->groups[group];
	u32 io_val, out_val, val;
	int i, pin = g->pin, ret;

	for (i = 0; i < g->nfuncs; i++) {
		if (g->funcs[i] == function)
			break;
	}

	if (WARN_ON(i == g->nfuncs))
		return -EINVAL;

	ret = pm_runtime_resume_and_get(pctrl->dev);
	if (ret < 0)
		return ret;

	guard(mutex)(&pctrl->lock);
	val = lpi_gpio_get_cfg(pctrl, pin);

	/*
	 * If this is the first time muxing to GPIO and the direction is
	 * output, make sure that we're not going to be glitching the pin
	 * by reading the current state of the pin and setting it as the
	 * output.
	 */
	if (i == GPIO_FUNC && (val & LPI_GPIO_OE_MASK) &&
	    !test_and_set_bit(group, pctrl->ever_gpio)) {
		lpi_gpio_read_reg(pctrl, pin, LPI_GPIO_VALUE_REG, &io_val);

		if (io_val & LPI_GPIO_VALUE_IN_MASK)
			out_val = io_val | LPI_GPIO_VALUE_OUT_MASK;
		else
			out_val = io_val & ~LPI_GPIO_VALUE_OUT_MASK;

		if (out_val != io_val) {
			lpi_gpio_write_reg(pctrl, pin, LPI_GPIO_VALUE_REG,
					   out_val);
		} else {
			/* Not written, but needed to restore the pin */
			pctrl->value_shadow[pin] = out_val;
			__set_bit(pin, pctrl->value_valid);
		}
	}

	u32p_replace_bits(&val, i, LPI_GPIO_FUNCTION_MASK);
	lpi_gpio_write_reg(pctrl, pin, LPI_GPIO_CFG_REG, val);
	lpi_pinctrl_hold(pctrl);

	pm_runtime_put_autosuspend(pctrl->dev);

	return 0;
}

static int lpi_gpio_request(struct pinctrl_dev *pctldev, unsigned int offset)
{
	struct lpi_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);

	return test_bit(offset, pctrl->reserved) ? -EINVAL : 0;
}

static const struct pinmux_ops lpi_gpio_pinmux_ops = {
	.request		= lpi_gpio_request,
	.get_functions_count	= lpi_gpio_get_functions_count,
	.get_function_name	= lpi_gpio_get_function_name,
	.get_function_groups	= lpi_gpio_get_function_groups,
	.set_mux		= lpi_gpio_set_mux,
};

static int lpi_config_get(struct pinctrl_dev *pctldev,
			  unsigned int pin, unsigned long *config)
{
	unsigned int param = pinconf_to_config_param(*config);
	struct lpi_pinctrl *state = dev_get_drvdata(pctldev->dev);
	unsigned int arg = 0;
	u32 ctl_reg;
	int is_out;
	int pull;
	int ret;

	/* Reserved pins may be protected, reading them can hang the bus */
	if (test_bit(pin, state->reserved))
		return -EINVAL;

	ret = lpi_gpio_read(state, pin, LPI_GPIO_CFG_REG, &ctl_reg);
	if (ret)
		return ret;

	is_out = ctl_reg & LPI_GPIO_OE_MASK;
	pull = FIELD_GET(LPI_GPIO_PULL_MASK, ctl_reg);

	switch (param) {
	case PIN_CONFIG_BIAS_DISABLE:
		if (pull == LPI_GPIO_BIAS_DISABLE)
			arg = 1;
		break;
	case PIN_CONFIG_BIAS_PULL_DOWN:
		if (pull == LPI_GPIO_PULL_DOWN)
			arg = 1;
		break;
	case PIN_CONFIG_BIAS_BUS_HOLD:
		if (pull == LPI_GPIO_KEEPER)
			arg = 1;
		break;
	case PIN_CONFIG_BIAS_PULL_UP:
		if (pull == LPI_GPIO_PULL_UP)
			arg = 1;
		break;
	case PIN_CONFIG_INPUT_ENABLE:
	case PIN_CONFIG_LEVEL:
		if (is_out)
			arg = 1;
		break;
	default:
		return -EINVAL;
	}

	*config = pinconf_to_config_packed(param, arg);

	return 0;
}

static int lpi_config_set_slew_rate(struct lpi_pinctrl *pctrl,
				    const struct lpi_pingroup *g,
				    unsigned int group, unsigned int slew)
{
	void __iomem *reg;
	int slew_offset, ret;
	u32 sval, field;

	if (slew > LPI_SLEW_RATE_MAX) {
		dev_err(pctrl->dev, "invalid slew rate %u for pin: %d\n",
			slew, group);
		return -EINVAL;
	}

	/* A pin without a group has no slew rate control either */
	if (!g || g->slew_offset == LPI_NO_SLEW)
		return 0;
	slew_offset = g->slew_offset;

	if (pctrl->data->flags & LPI_FLAG_SLEW_RATE_SAME_REG)
		reg = pctrl->tlmm_base + LPI_TLMM_REG_OFFSET * group + LPI_GPIO_CFG_REG;
	else if (g->slew_base_spare_1)
		reg = pctrl->slew_base + LPI_SPARE_1_REG;
	else
		reg = pctrl->slew_base + LPI_SLEW_RATE_CTL_REG;

	ret = pm_runtime_resume_and_get(pctrl->dev);
	if (ret < 0)
		return ret;

	field = LPI_SLEW_RATE_MASK << slew_offset;

	mutex_lock(&pctrl->lock);

	if (pctrl->data->flags & LPI_FLAG_SLEW_RATE_SAME_REG) {
		if (reg == lpi_gpio_reg(pctrl, group, LPI_GPIO_CFG_REG)) {
			sval = lpi_gpio_get_cfg(pctrl, group);
			sval = (sval & ~field) | (slew << slew_offset);
			iowrite32(sval, reg);
			pctrl->cfg_shadow[group] = sval;
			__set_bit(group, pctrl->cfg_valid);
		} else {
			sval = ioread32(reg);
			sval = (sval & ~field) | (slew << slew_offset);
			iowrite32(sval, reg);
		}
	} else {
		u32 *shadow = g->slew_base_spare_1 ? &pctrl->spare_1_shadow :
						     &pctrl->slew_shadow;
		u32 *mask = g->slew_base_spare_1 ? &pctrl->spare_1_mask :
						   &pctrl->slew_mask;

		/* Keep the fields set here even if the register was reset */
		sval = ioread32(reg);
		sval = (sval & ~*mask) | (*shadow & *mask);
		sval = (sval & ~field) | (slew << slew_offset);
		iowrite32(sval, reg);

		/* Only this pin's field, the others may not be set here */
		*shadow = (*shadow & ~field) | (slew << slew_offset);
		*mask |= field;
	}

	mutex_unlock(&pctrl->lock);

	pm_runtime_put_autosuspend(pctrl->dev);

	return 0;
}

static int lpi_config_set(struct pinctrl_dev *pctldev, unsigned int group,
			  unsigned long *configs, unsigned int nconfs)
{
	struct lpi_pinctrl *pctrl = dev_get_drvdata(pctldev->dev);
	unsigned int param, arg, pullup = LPI_GPIO_BIAS_DISABLE, strength = 2;
	bool value, output_enabled = false;
	const struct lpi_pingroup *g;
	u32 val;
	int i, ret;

	/* The pin configuration groups are the pins */
	g = lpi_pin_group(pctrl, group);
	for (i = 0; i < nconfs; i++) {
		param = pinconf_to_config_param(configs[i]);
		arg = pinconf_to_config_argument(configs[i]);

		switch (param) {
		case PIN_CONFIG_BIAS_DISABLE:
			pullup = LPI_GPIO_BIAS_DISABLE;
			break;
		case PIN_CONFIG_BIAS_PULL_DOWN:
			pullup = LPI_GPIO_PULL_DOWN;
			break;
		case PIN_CONFIG_BIAS_BUS_HOLD:
			pullup = LPI_GPIO_KEEPER;
			break;
		case PIN_CONFIG_BIAS_PULL_UP:
			pullup = LPI_GPIO_PULL_UP;
			break;
		case PIN_CONFIG_INPUT_ENABLE:
			output_enabled = false;
			break;
		case PIN_CONFIG_LEVEL:
			output_enabled = true;
			value = arg;
			break;
		case PIN_CONFIG_DRIVE_STRENGTH:
			strength = arg;
			break;
		case PIN_CONFIG_SLEW_RATE:
			ret = lpi_config_set_slew_rate(pctrl, g, group, arg);
			if (ret)
				return ret;
			break;
		default:
			return -EINVAL;
		}
	}

	/*
	 * As per Hardware Programming Guide, when configuring pin as output,
	 * set the pin value before setting output-enable (OE).
	 */
	ret = pm_runtime_resume_and_get(pctrl->dev);
	if (ret < 0)
		return ret;

	guard(mutex)(&pctrl->lock);
	if (output_enabled) {
		val = u32_encode_bits(value ? 1 : 0, LPI_GPIO_VALUE_OUT_MASK);
		lpi_gpio_write_reg(pctrl, group, LPI_GPIO_VALUE_REG, val);
	}

	val = lpi_gpio_get_cfg(pctrl, group);

	u32p_replace_bits(&val, pullup, LPI_GPIO_PULL_MASK);
	u32p_replace_bits(&val, LPI_GPIO_DS_TO_VAL(strength),
			  LPI_GPIO_OUT_STRENGTH_MASK);
	u32p_replace_bits(&val, output_enabled, LPI_GPIO_OE_MASK);

	lpi_gpio_write_reg(pctrl, group, LPI_GPIO_CFG_REG, val);
	lpi_pinctrl_hold(pctrl);

	pm_runtime_put_autosuspend(pctrl->dev);

	return 0;
}

static const struct pinconf_ops lpi_gpio_pinconf_ops = {
	.is_generic			= true,
	.pin_config_group_get		= lpi_config_get,
	.pin_config_group_set		= lpi_config_set,
};

static int lpi_gpio_get_direction(struct gpio_chip *chip, unsigned int pin)
{
	unsigned long config = pinconf_to_config_packed(PIN_CONFIG_LEVEL, 0);
	struct lpi_pinctrl *state = gpiochip_get_data(chip);
	unsigned long arg;
	int ret;

	ret = lpi_config_get(state->ctrl, pin, &config);
	if (ret)
		return ret;

	arg = pinconf_to_config_argument(config);

	return arg ? GPIO_LINE_DIRECTION_OUT : GPIO_LINE_DIRECTION_IN;
}

static int lpi_gpio_direction_input(struct gpio_chip *chip, unsigned int pin)
{
	struct lpi_pinctrl *state = gpiochip_get_data(chip);
	unsigned long config;

	config = pinconf_to_config_packed(PIN_CONFIG_INPUT_ENABLE, 1);

	return lpi_config_set(state->ctrl, pin, &config, 1);
}

static int lpi_gpio_direction_output(struct gpio_chip *chip,
				     unsigned int pin, int val)
{
	struct lpi_pinctrl *state = gpiochip_get_data(chip);
	unsigned long config;

	config = pinconf_to_config_packed(PIN_CONFIG_LEVEL, val);

	return lpi_config_set(state->ctrl, pin, &config, 1);
}

static int lpi_gpio_get(struct gpio_chip *chip, unsigned int pin)
{
	struct lpi_pinctrl *state = gpiochip_get_data(chip);
	u32 val;
	int ret;

	ret = lpi_gpio_read(state, pin, LPI_GPIO_VALUE_REG, &val);
	if (ret)
		return ret;

	return val & LPI_GPIO_VALUE_IN_MASK;
}

static int lpi_gpio_set(struct gpio_chip *chip, unsigned int pin, int value)
{
	struct lpi_pinctrl *state = gpiochip_get_data(chip);
	unsigned long config;

	config = pinconf_to_config_packed(PIN_CONFIG_LEVEL, value);

	return lpi_config_set(state->ctrl, pin, &config, 1);
}

#ifdef CONFIG_DEBUG_FS

static unsigned int lpi_regval_to_drive(u32 val)
{
	return (val + 1) * 2;
}

static void lpi_gpio_dbg_show_one(struct seq_file *s,
				  struct pinctrl_dev *pctldev,
				  struct gpio_chip *chip,
				  unsigned int offset,
				  unsigned int gpio)
{
	struct lpi_pinctrl *state = gpiochip_get_data(chip);
	struct pinctrl_pin_desc pindesc;
	unsigned int func;
	int is_out;
	int value;
	int drive;
	int pull;
	u32 ctl_reg;

	static const char * const pulls[] = {
		"no pull",
		"pull down",
		"keeper",
		"pull up"
	};

	pctldev = pctldev ? : state->ctrl;
	pindesc = pctldev->desc->pins[offset];
	if (lpi_gpio_read(state, offset, LPI_GPIO_CFG_REG, &ctl_reg))
		return;

	is_out = ctl_reg & LPI_GPIO_OE_MASK;

	func = FIELD_GET(LPI_GPIO_FUNCTION_MASK, ctl_reg);
	drive = FIELD_GET(LPI_GPIO_OUT_STRENGTH_MASK, ctl_reg);
	pull = FIELD_GET(LPI_GPIO_PULL_MASK, ctl_reg);

	value = lpi_gpio_get(chip, offset);

	seq_printf(s, " %-8s: %-3s", pindesc.name, is_out ? "out" : "in");
	seq_printf(s, " %-4s func%d", str_high_low(value), func);
	seq_printf(s, " %dmA", lpi_regval_to_drive(drive));
	seq_printf(s, " %s", pulls[pull]);
}

static void lpi_gpio_dbg_show(struct seq_file *s, struct gpio_chip *chip)
{
	struct lpi_pinctrl *pctrl = gpiochip_get_data(chip);
	unsigned int gpio = chip->base;
	unsigned int i;

	for (i = 0; i < chip->ngpio; i++, gpio++) {
		if (test_bit(i, pctrl->reserved))
			continue;

		lpi_gpio_dbg_show_one(s, NULL, chip, i, gpio);
		seq_puts(s, "\n");
	}
}

#else
#define lpi_gpio_dbg_show NULL
#endif

static const struct gpio_chip lpi_gpio_template = {
	.get_direction		= lpi_gpio_get_direction,
	.direction_input	= lpi_gpio_direction_input,
	.direction_output	= lpi_gpio_direction_output,
	.get			= lpi_gpio_get,
	.set			= lpi_gpio_set,
	.request		= gpiochip_generic_request,
	.free			= gpiochip_generic_free,
	.dbg_show		= lpi_gpio_dbg_show,
};

/*
 * gpiolib applies gpio-reserved-ranges to the GPIO chip's valid mask, but
 * the GPIO chip is added after the pin controller is registered and
 * removed before it is unregistered, so keep a copy for the pin controller.
 */
static int lpi_init_reserved_pins(struct lpi_pinctrl *pctrl)
{
	unsigned int npins = pctrl->data->npins;
	int count, i, ret;

	count = device_property_count_u32(pctrl->dev, "gpio-reserved-ranges");
	if (count <= 0 || count % 2)
		return 0;

	u32 *ranges __free(kfree) = kcalloc(count, sizeof(*ranges), GFP_KERNEL);
	if (!ranges)
		return -ENOMEM;

	ret = device_property_read_u32_array(pctrl->dev, "gpio-reserved-ranges",
					     ranges, count);
	if (ret)
		return ret;

	for (i = 0; i < count; i += 2) {
		u32 start = ranges[i], len = ranges[i + 1];

		if (start >= npins || len > npins - start)
			continue;

		bitmap_set(pctrl->reserved, start, len);
	}

	return 0;
}

static int lpi_build_pin_desc_groups(struct lpi_pinctrl *pctrl)
{
	int i, ret;

	for (i = 0; i < pctrl->data->npins; i++) {
		const struct pinctrl_pin_desc *pin_info = pctrl->desc.pins + i;

		ret = pinctrl_generic_add_group(pctrl->ctrl, pin_info->name,
						  (int *)&pin_info->number, 1, NULL);
		if (ret < 0)
			goto err_pinctrl;
	}

	return 0;

err_pinctrl:
	for (; i > 0; i--)
		pinctrl_generic_remove_group(pctrl->ctrl, i - 1);

	return ret;
}

static int lpi_pinctrl_ssr_notify(struct notifier_block *nb,
				  unsigned long action, void *data);

int lpi_pinctrl_probe(struct platform_device *pdev)
{
	const struct lpi_pinctrl_variant_data *data;
	struct device *dev = &pdev->dev;
	struct lpi_pinctrl *pctrl;
	int ret;

	pctrl = devm_kzalloc_obj(dev, *pctrl);
	if (!pctrl)
		return -ENOMEM;

	platform_set_drvdata(pdev, pctrl);

	data = of_device_get_match_data(dev);
	if (!data)
		return -EINVAL;

	if (WARN_ON(data->npins > MAX_NR_GPIO))
		return -EINVAL;

	pctrl->data = data;
	pctrl->dev = &pdev->dev;

	ret = lpi_init_reserved_pins(pctrl);
	if (ret)
		return ret;

	pctrl->tlmm_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(pctrl->tlmm_base))
		return dev_err_probe(dev, PTR_ERR(pctrl->tlmm_base),
				     "TLMM resource not provided\n");

	if (!(data->flags & LPI_FLAG_SLEW_RATE_SAME_REG)) {
		pctrl->slew_base = devm_platform_ioremap_resource(pdev, 1);
		if (IS_ERR(pctrl->slew_base))
			return dev_err_probe(dev, PTR_ERR(pctrl->slew_base),
					     "Slew resource not provided\n");
	}

	/* Attach all the power domains when the LPASS is not handled by the ADSP */
	if (!dev->pm_domain) {
		struct dev_pm_domain_list *pd_list;

		ret = devm_pm_domain_attach_list(dev, NULL, &pd_list);
		if (ret < 0)
			return dev_err_probe(dev, ret, "failed to attach power domains\n");
	}

	ret = devm_pm_clk_create(dev);
	if (ret)
		return ret;

	ret = of_pm_clk_add_clks(dev);
	if (ret < 0 && ret != -ENODEV)
		return ret;

	/*
	 * Taken by the runtime resume callback, so it must stay valid until
	 * devres has disabled runtime PM.
	 */
	ret = devm_mutex_init(dev, &pctrl->lock);
	if (ret)
		return ret;

	pm_runtime_set_autosuspend_delay(dev, 100);
	pm_runtime_use_autosuspend(dev);
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	/*
	 * Registered before the pin controller and GPIO chip, so that it runs
	 * once nothing can configure a pin and take the reference anymore,
	 * also when probing fails after a GPIO hog was configured.
	 */
	ret = devm_add_action_or_reset(dev, lpi_pinctrl_release, pctrl);
	if (ret)
		return ret;

	pctrl->desc.pctlops = &lpi_gpio_pinctrl_ops;
	pctrl->desc.pmxops = &lpi_gpio_pinmux_ops;
	pctrl->desc.confops = &lpi_gpio_pinconf_ops;
	pctrl->desc.owner = THIS_MODULE;
	pctrl->desc.name = dev_name(dev);
	pctrl->desc.pins = data->pins;
	pctrl->desc.npins = data->npins;
	pctrl->chip = lpi_gpio_template;
	pctrl->chip.parent = dev;
	pctrl->chip.base = -1;
	pctrl->chip.ngpio = data->npins;
	pctrl->chip.label = dev_name(dev);
	pctrl->chip.can_sleep = true;

	pctrl->ctrl = devm_pinctrl_register(dev, &pctrl->desc, pctrl);
	if (IS_ERR(pctrl->ctrl)) {
		dev_err(dev, "failed to add pin controller\n");
		return PTR_ERR(pctrl->ctrl);
	}

	ret = lpi_build_pin_desc_groups(pctrl);
	if (ret)
		return ret;

	ret = devm_gpiochip_add_data(dev, &pctrl->chip, pctrl);
	if (ret) {
		dev_err(pctrl->dev, "can't add gpio chip\n");
		return ret;
	}

	pctrl->ssr_nb.notifier_call = lpi_pinctrl_ssr_notify;
	pctrl->ssr_cookie = qcom_register_ssr_notifier("lpass", &pctrl->ssr_nb);
	if (IS_ERR(pctrl->ssr_cookie)) {
		dev_warn(dev, "failed to register for audio DSP restarts: %ld\n",
			 PTR_ERR(pctrl->ssr_cookie));
		pctrl->ssr_cookie = NULL;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(lpi_pinctrl_probe);

void lpi_pinctrl_remove(struct platform_device *pdev)
{
	struct lpi_pinctrl *pctrl = platform_get_drvdata(pdev);
	int i;

	if (pctrl->ssr_cookie)
		qcom_unregister_ssr_notifier(pctrl->ssr_cookie, &pctrl->ssr_nb);

	for (i = 0; i < pctrl->data->npins; i++)
		pinctrl_generic_remove_group(pctrl->ctrl, i);
}
EXPORT_SYMBOL_GPL(lpi_pinctrl_remove);

/* The bits lpi_gpio_set_mux() and lpi_config_set() program */
#define LPI_GPIO_CFG_MASK	(LPI_GPIO_PULL_MASK | LPI_GPIO_FUNCTION_MASK | \
				 LPI_GPIO_OUT_STRENGTH_MASK | LPI_GPIO_OE_MASK)

static u32 lpi_gpio_cfg_mask(struct lpi_pinctrl *pctrl, unsigned int pin)
{
	const struct lpi_pingroup *g;
	u32 mask = LPI_GPIO_CFG_MASK;

	/* Some variants keep the slew rate in the configuration register */
	if (!(pctrl->data->flags & LPI_FLAG_SLEW_RATE_SAME_REG))
		return mask;

	g = lpi_pin_group(pctrl, pin);
	if (g && g->slew_offset != LPI_NO_SLEW)
		mask |= LPI_SLEW_RATE_MASK << g->slew_offset;

	return mask;
}

static bool lpi_slew_lost(struct lpi_pinctrl *pctrl, unsigned int reg,
			  u32 shadow, u32 mask)
{
	return mask && ((ioread32(pctrl->slew_base + reg) ^ shadow) & mask);
}

static void lpi_slew_restore(struct lpi_pinctrl *pctrl, unsigned int reg,
			     u32 shadow, u32 mask)
{
	u32 val;

	if (!mask)
		return;

	val = ioread32(pctrl->slew_base + reg);
	val = (val & ~mask) | (shadow & mask);
	iowrite32(val, pctrl->slew_base + reg);
}

static bool lpi_pinctrl_lost_context(struct lpi_pinctrl *pctrl)
{
	unsigned int pin;
	u32 val;

	for_each_set_bit(pin, pctrl->cfg_valid, pctrl->data->npins) {
		lpi_gpio_read_reg(pctrl, pin, LPI_GPIO_CFG_REG, &val);
		if ((val ^ pctrl->cfg_shadow[pin]) & lpi_gpio_cfg_mask(pctrl, pin))
			return true;
	}

	return lpi_slew_lost(pctrl, LPI_SLEW_RATE_CTL_REG, pctrl->slew_shadow,
			     pctrl->slew_mask) ||
	       lpi_slew_lost(pctrl, LPI_SPARE_1_REG, pctrl->spare_1_shadow,
			     pctrl->spare_1_mask);
}

static void lpi_pinctrl_restore(struct lpi_pinctrl *pctrl)
{
	unsigned int pin;

	/* As in lpi_config_set(), set the output value before enabling OE */
	for_each_set_bit(pin, pctrl->value_valid, pctrl->data->npins)
		iowrite32(pctrl->value_shadow[pin],
			  lpi_gpio_reg(pctrl, pin, LPI_GPIO_VALUE_REG));

	for_each_set_bit(pin, pctrl->cfg_valid, pctrl->data->npins)
		iowrite32(pctrl->cfg_shadow[pin],
			  lpi_gpio_reg(pctrl, pin, LPI_GPIO_CFG_REG));

	lpi_slew_restore(pctrl, LPI_SLEW_RATE_CTL_REG, pctrl->slew_shadow,
			 pctrl->slew_mask);
	lpi_slew_restore(pctrl, LPI_SPARE_1_REG, pctrl->spare_1_shadow,
			 pctrl->spare_1_mask);
}

/* Called with the lock held and the clocks on */
static void lpi_pinctrl_check_restore(struct lpi_pinctrl *pctrl,
				      const char *when)
{
	if (lpi_pinctrl_lost_context(pctrl)) {
		dev_info(pctrl->dev, "lost pin configuration %s, restoring\n",
			 when);
		lpi_pinctrl_restore(pctrl);
	}
}

static int lpi_pinctrl_runtime_suspend(struct device *dev)
{
	struct lpi_pinctrl *pctrl = dev_get_drvdata(dev);
	int ret;

	/* Not while lpi_pinctrl_ssr_notify() accesses the registers */
	guard(mutex)(&pctrl->lock);

	ret = pm_clk_suspend(dev);
	if (!ret)
		pctrl->clocks_on = false;

	return ret;
}

static int lpi_pinctrl_runtime_resume(struct device *dev)
{
	struct lpi_pinctrl *pctrl = dev_get_drvdata(dev);
	int ret;

	ret = pm_clk_resume(dev);
	if (ret)
		return ret;

	guard(mutex)(&pctrl->lock);

	pctrl->clocks_on = true;
	lpi_pinctrl_check_restore(pctrl, "while suspended");

	return 0;
}

/*
 * The LPASS is power collapsed while the audio DSP is down, also when the pin
 * controller stays runtime active and isn't resumed to restore its pins.
 * Restore them right away once the DSP is back, before the other listeners
 * and the consumers run. A pin controller that can't be resumed yet, as its
 * clock votes aren't restored, restores its pins when it next resumes.
 */
static int lpi_pinctrl_ssr_notify(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	struct lpi_pinctrl *pctrl = container_of(nb, struct lpi_pinctrl, ssr_nb);
	struct device *dev = pctrl->dev;

	if (action != QCOM_SSR_AFTER_POWERUP)
		return NOTIFY_OK;

	if (pm_runtime_resume_and_get(dev) < 0)
		return NOTIFY_OK;

	scoped_guard(mutex, &pctrl->lock) {
		/* System sleep may have forced the clocks off meanwhile */
		if (pctrl->clocks_on)
			lpi_pinctrl_check_restore(pctrl, "across audio DSP restart");
	}

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);

	return NOTIFY_OK;
}

EXPORT_GPL_DEV_PM_OPS(lpi_pinctrl_pm_ops) = {
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
	RUNTIME_PM_OPS(lpi_pinctrl_runtime_suspend, lpi_pinctrl_runtime_resume,
		       NULL)
};

MODULE_DESCRIPTION("QTI LPI GPIO pin control driver");
MODULE_LICENSE("GPL");
