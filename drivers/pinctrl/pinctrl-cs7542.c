// SPDX-License-Identifier: GPL-2.0-only
/* Cortina Systems CS7542 GPIO/peripheral pin multiplexer */

#include <linux/bits.h>
#include <linux/err.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>

#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinmux.h>

#include "pinctrl-utils.h"

#define CS7542_GPIO_MUX		0x1c
#define CS7542_NUM_PINS		160
#define CS7542_UART_FIRST	72
#define CS7542_UART_LAST	77

enum cs7542_function {
	CS7542_FUNCTION_GPIO,
	CS7542_FUNCTION_UART,
};

struct cs7542_pinctrl {
	struct regmap *map;
	struct pinctrl_desc desc;
	struct pinctrl_pin_desc pins[CS7542_NUM_PINS];
	const char *groups[CS7542_NUM_PINS];
};

static const char * const cs7542_functions[] = { "gpio", "uart" };
static const char * const cs7542_uart_groups[] = {
	"gpio72", "gpio73", "gpio74", "gpio75", "gpio76", "gpio77",
};

static int cs7542_get_groups_count(struct pinctrl_dev *pctldev)
{
	return CS7542_NUM_PINS;
}

static const char *cs7542_get_group_name(struct pinctrl_dev *pctldev,
					 unsigned int group)
{
	struct cs7542_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	return pctl->groups[group];
}

static int cs7542_get_group_pins(struct pinctrl_dev *pctldev,
				 unsigned int group, const unsigned int **pins,
				 unsigned int *num_pins)
{
	struct cs7542_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	*pins = &pctl->pins[group].number;
	*num_pins = 1;
	return 0;
}

static const struct pinctrl_ops cs7542_pinctrl_ops = {
	.get_groups_count = cs7542_get_groups_count,
	.get_group_name = cs7542_get_group_name,
	.get_group_pins = cs7542_get_group_pins,
	.dt_node_to_map = pinconf_generic_dt_node_to_map_pin,
	.dt_free_map = pinctrl_utils_free_map,
};

static int cs7542_get_functions_count(struct pinctrl_dev *pctldev)
{
	return ARRAY_SIZE(cs7542_functions);
}

static const char *cs7542_get_function_name(struct pinctrl_dev *pctldev,
					    unsigned int function)
{
	return cs7542_functions[function];
}

static int cs7542_get_function_groups(struct pinctrl_dev *pctldev,
				      unsigned int function,
				      const char * const **groups,
				      unsigned int *num_groups)
{
	struct cs7542_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	if (function == CS7542_FUNCTION_GPIO) {
		*groups = pctl->groups;
		*num_groups = CS7542_NUM_PINS;
	} else {
		*groups = cs7542_uart_groups;
		*num_groups = ARRAY_SIZE(cs7542_uart_groups);
	}
	return 0;
}

static int cs7542_set_mux(struct pinctrl_dev *pctldev, unsigned int function,
			  unsigned int group)
{
	struct cs7542_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);
	unsigned int mask;

	if (group >= CS7542_NUM_PINS || function >= ARRAY_SIZE(cs7542_functions))
		return -EINVAL;
	if (function == CS7542_FUNCTION_UART &&
	    (group < CS7542_UART_FIRST || group > CS7542_UART_LAST))
		return -EINVAL;

	mask = BIT(group % 32);
	return regmap_update_bits(pctl->map, CS7542_GPIO_MUX + (group / 32) * 4,
				  mask, function == CS7542_FUNCTION_GPIO ? mask : 0);
}

static int cs7542_gpio_request_enable(struct pinctrl_dev *pctldev,
				      struct pinctrl_gpio_range *range,
				      unsigned int pin)
{
	return cs7542_set_mux(pctldev, CS7542_FUNCTION_GPIO, pin);
}

static bool cs7542_function_is_gpio(struct pinctrl_dev *pctldev,
				    unsigned int selector)
{
	return selector == CS7542_FUNCTION_GPIO;
}

static const struct pinmux_ops cs7542_pinmux_ops = {
	.get_functions_count = cs7542_get_functions_count,
	.get_function_name = cs7542_get_function_name,
	.get_function_groups = cs7542_get_function_groups,
	.function_is_gpio = cs7542_function_is_gpio,
	.set_mux = cs7542_set_mux,
	.gpio_request_enable = cs7542_gpio_request_enable,
	.strict = true,
};

static int cs7542_pinctrl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cs7542_pinctrl *pctl;
	struct pinctrl_dev *pctldev;
	unsigned int i;
	int ret;

	pctl = devm_kzalloc(dev, sizeof(*pctl), GFP_KERNEL);
	if (!pctl)
		return -ENOMEM;

	pctl->map = syscon_node_to_regmap(dev->of_node->parent);
	if (IS_ERR(pctl->map))
		return dev_err_probe(dev, PTR_ERR(pctl->map), "cannot get global regmap\n");

	for (i = 0; i < CS7542_NUM_PINS; i++) {
		pctl->groups[i] = devm_kasprintf(dev, GFP_KERNEL, "gpio%u", i);
		if (!pctl->groups[i])
			return -ENOMEM;
		pctl->pins[i].number = i;
		pctl->pins[i].name = pctl->groups[i];
	}

	pctl->desc.name = dev_name(dev);
	pctl->desc.owner = THIS_MODULE;
	pctl->desc.pins = pctl->pins;
	pctl->desc.npins = CS7542_NUM_PINS;
	pctl->desc.pctlops = &cs7542_pinctrl_ops;
	pctl->desc.pmxops = &cs7542_pinmux_ops;

	ret = devm_pinctrl_register_and_init(dev, &pctl->desc, pctl, &pctldev);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register pin controller\n");

	return pinctrl_enable(pctldev);
}

static const struct of_device_id cs7542_pinctrl_match[] = {
	{ .compatible = "cortina,cs7542-pinctrl" },
	{ }
};
MODULE_DEVICE_TABLE(of, cs7542_pinctrl_match);

static struct platform_driver cs7542_pinctrl_driver = {
	.probe = cs7542_pinctrl_probe,
	.driver = {
		.name = "cs7542-pinctrl",
		.of_match_table = cs7542_pinctrl_match,
	},
};
module_platform_driver(cs7542_pinctrl_driver);

MODULE_DESCRIPTION("Cortina Systems CS7542 pin multiplexer");
MODULE_LICENSE("GPL");
