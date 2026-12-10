// SPDX-License-Identifier: GPL-2.0-only
#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/uleds.h>

#include "lan9303.h"

#define LAN9303_LED_CFG				0x6f
# define LAN9303_LED_CFG_LED_FUN_SHIFT		8
# define LAN9303_LED_CFG_LED_FUN_MASK		GENMASK(9, 8)
# define LAN9354_LED_CFG_LED_FUN_MASK		GENMASK(10, 8)

#define LAN9303_GPIO_CFG			0x78
# define LAN9354_GPIO_CFG_1588_EN_SHIFT		8

#define LAN9303_GPIO_DATA_DIR			0x79
# define LAN9303_GPIO_DIR_SHIFT			16

#define LAN9303_NBR_LEDS_PER_PORT		3

#define T_LINK		BIT(TRIGGER_NETDEV_LINK)
#define T_LINK10	BIT(TRIGGER_NETDEV_LINK_10)
#define T_LINK100	BIT(TRIGGER_NETDEV_LINK_100)
#define T_TX		BIT(TRIGGER_NETDEV_TX)
#define T_RX		BIT(TRIGGER_NETDEV_RX)
#define T_FD		BIT(TRIGGER_NETDEV_FULL_DUPLEX)
#define T_COL		(BIT(TRIGGER_NETDEV_TX_ERR) | BIT(TRIGGER_NETDEV_RX_ERR))
#define T_ACT		(T_TX | T_RX)
#define T_LINK_ACT	(T_LINK | T_ACT)
#define T_LINK10_ACT	(T_LINK10 | T_ACT)
#define T_LINK100_ACT	(T_LINK100 | T_ACT)
#define T_FD_COL	(T_FD | T_COL)

#define to_lan9303_led(led_cdev)					\
	container_of((led_cdev), struct lan9303_led, cdev)

/**
 * struct lan9303_led - per-LED state for a LED pin
 * @cdev: LED class device
 * @chip: back-pointer to the switch
 * @flags: flags describing the LED function when offloaded to hardware.
 * @port_num: external switch port number (1 or 2)
 * @led_num: physical LED number (0-5)
 * @en: offloaded to hardware
 * @active_low: open-drain / push-pull
 */
struct lan9303_led {
	struct led_classdev cdev;
	struct lan9303 *chip;
	unsigned long flags;
	int port_num;
	int led_num;
	bool en;
	bool active_low;
};

/**
 * struct lan9303_led_variant - chip-specific LED_FUN description
 * @fun_mask: mask of the LED_FUN field in LED_CFG
 * @fun_shift: shift of the LED_FUN field in LED_CFG
 * @n_preset_to_flags: number of presets in @preset_to_flags
 * @preset_to_flags: preset-to-LED-pin flags mapping
 */
struct lan9303_led_variant {
	u32 fun_mask;
	u32 fun_shift;
	unsigned int n_preset_to_flags;
	const unsigned long (*preset_to_flags)[LAN9303_NBR_LEDS];
};

static int __maybe_unused lan9303_led_find_preset(struct lan9303 *chip, struct lan9303_led *target,
						  unsigned long requested_flags)
{
	struct lan9303_led *other;
	unsigned long preset_flags;
	unsigned int preset, i;

	if (!requested_flags)
		return -EOPNOTSUPP;

	for (preset = 0; preset < chip->led_variant->n_preset_to_flags; preset++) {
		preset_flags = chip->led_variant->preset_to_flags[preset][target->led_num];

		/*
		 * Preset must be supported and satisfy the target LED's
		 * requested function.
		 */
		if (!preset_flags || preset_flags != requested_flags)
			continue;

		for (i = 0; i < LAN9303_NBR_LEDS; i++) {
			other = chip->leds[i];

			/* Skip LEDs not configured, self, and those not offloaded to hardware. */
			if (!other || other == target || !other->en)
				continue;

			preset_flags = chip->led_variant->preset_to_flags[preset][other->led_num];

			/* All offloaded LEDs must be satisfied by this preset. */
			if (preset_flags != other->flags)
				break;
		}

		if (i == LAN9303_NBR_LEDS)
			return preset;
	}

	return -EOPNOTSUPP;
}

static int lan9303_gpio_set(struct led_classdev *led_cdev, unsigned int value)
{
	struct lan9303_led *led = to_lan9303_led(led_cdev);
	unsigned int mask, val, gpio = led->led_num;
	struct lan9303 *chip = led->chip;
	int ret;

	/* Enables the associated pin as GPIO output. */
	ret = regmap_clear_bits(chip->regmap, LAN9303_LED_CFG, BIT(gpio));
	if (ret)
		return ret;

	led->en = false;
	led->flags = 0;

	mask = BIT(gpio);
	if (chip->kind == LAN9303_KIND_9354)
		mask |= BIT(LAN9354_GPIO_CFG_1588_EN_SHIFT + gpio);

	if (led->active_low)
		val = 0;
	else
		val = BIT(gpio);

	ret = regmap_update_bits(chip->regmap, LAN9303_GPIO_CFG, mask, val);
	if (ret)
		return ret;

	mask = BIT(LAN9303_GPIO_DIR_SHIFT + gpio) | BIT(gpio);
	val = BIT(LAN9303_GPIO_DIR_SHIFT + gpio);
	if (led->active_low)
		val |= value ? 0 : BIT(gpio);
	else
		val |= value ? BIT(gpio) : 0;

	ret = regmap_update_bits(chip->regmap, LAN9303_GPIO_DATA_DIR, mask, val);
	if (ret)
		return ret;

	return 0;
}

static int __maybe_unused lan9303_hw_control_is_supported(struct led_classdev *led_cdev,
							  unsigned long flags)
{
	struct lan9303_led *target = to_lan9303_led(led_cdev);
	struct lan9303 *chip = target->chip;
	int ret;

	guard(mutex)(&chip->led_mutex);

	ret = lan9303_led_find_preset(chip, target, flags);
	if (ret < 0) {
		target->en = false;
		target->flags = 0;

		return ret;
	}

	target->en = true;
	target->flags = flags;

	return ret;
}

static int __maybe_unused lan9303_hw_control_get(struct led_classdev *led_cdev,
						 unsigned long *flagsp)
{
	struct lan9303_led *led = to_lan9303_led(led_cdev);
	struct lan9303 *chip = led->chip;
	unsigned int val;
	bool en;
	u8 preset;
	int ret;

	guard(mutex)(&chip->led_mutex);

	ret = regmap_read(chip->regmap, LAN9303_LED_CFG, &val);
	if (ret)
		return ret;

	preset = (val & chip->led_variant->fun_mask) >> chip->led_variant->fun_shift;
	en = (val & BIT(led->led_num)) != 0;

	if (en)
		*flagsp = chip->led_variant->preset_to_flags[preset][led->led_num];
	else
		*flagsp = 0;

	led->en = en;
	led->flags = *flagsp;

	return 0;
}

static struct device __maybe_unused *lan9303_hw_control_get_device(struct led_classdev *led_cdev)
{
	struct lan9303_led *led = to_lan9303_led(led_cdev);
	struct lan9303 *chip = led->chip;
	struct dsa_port *dp;

	if (!chip->ds)
		return NULL;

	dp = dsa_to_port(chip->ds, led->port_num);
	if (!dp)
		return NULL;

	return dp->user ? &dp->user->dev : NULL;
}

static int __maybe_unused lan9303_hw_control_set(struct led_classdev *led_cdev, unsigned long flags)
{
	struct lan9303_led *led = to_lan9303_led(led_cdev);
	struct lan9303 *chip = led->chip;
	unsigned int bits, mask;
	int preset, ret;

	guard(mutex)(&chip->led_mutex);

	ret = lan9303_led_find_preset(chip, led, flags);
	if (unlikely(ret < 0))
		goto fail;

	preset = ret;

	/* Enable the associated pin as LED output and select the function. */
	mask = chip->led_variant->fun_mask | BIT(led->led_num);
	bits = (preset << chip->led_variant->fun_shift) | BIT(led->led_num);

	/*
	 * If the LED is offloaded to hardware, open-drain/open-source depends
	 * upon the strap value sampled at reset.
	 */
	ret = regmap_update_bits(chip->regmap, LAN9303_LED_CFG, mask, bits);
	if (ret)
		goto fail;

	led->en = true;
	led->flags = flags;

	return 0;

fail:
	led->en = false;
	led->flags = 0;

	return ret;
}

static int lan9303_brightness_set_blocking(struct led_classdev *led_cdev,
					   enum led_brightness brightness)
{
	struct lan9303_led *led = to_lan9303_led(led_cdev);
	struct lan9303 *chip = led->chip;

	guard(mutex)(&chip->led_mutex);

	return lan9303_gpio_set(led_cdev, brightness);
}

static unsigned int lan9303_led_pin(unsigned int port_num, unsigned int led_num)
{
	return (port_num - 1) * LAN9303_NBR_LEDS_PER_PORT + led_num;
}

static int lan9303_led_set_default_state(struct lan9303_led *led, struct fwnode_handle *fwnode)
{
	struct led_classdev *led_cdev = &led->cdev;
	enum led_default_state state;

	state = led_init_default_state_get(fwnode);

	switch (state) {
	case LEDS_DEFSTATE_KEEP:
		return 0;
	case LEDS_DEFSTATE_OFF:
	case LEDS_DEFSTATE_ON:
		led_cdev->brightness = state == LEDS_DEFSTATE_ON;
		break;
	}

	return lan9303_brightness_set_blocking(led_cdev, led_cdev->brightness);
}

static int lan9303_led_setup(struct lan9303 *priv, int port_num, struct fwnode_handle *fwnode)
{
	struct led_init_data init_data = {};
	struct device *dev = priv->ds->dev;
	struct led_classdev *led_cdev;
	char name[LED_MAX_NAME_SIZE];
	struct lan9303_led *led;
	u32 led_num;
	int ret;

	ret = fwnode_property_read_u32(fwnode, "reg", &led_num);
	if (ret)
		return ret;

	if (port_num < 1 || port_num > LAN9303_NBR_PORTS) {
		dev_err(dev, "Invalid port %d\n", port_num);
		return -EINVAL;
	}

	if (led_num >= LAN9303_NBR_LEDS_PER_PORT) {
		dev_err(dev, "Invalid LED reg %u for port %d\n", led_num, port_num);
		return -EINVAL;
	}

	led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;

	led->chip = priv;
	led->port_num = port_num;
	led->led_num = lan9303_led_pin(port_num, led_num);
	led->active_low = !fwnode_property_read_bool(fwnode, "active-high");

	mutex_lock(&priv->led_mutex);
	if (priv->leds[led->led_num]) {
		mutex_unlock(&priv->led_mutex);
		dev_err(dev, "LED %u for port %d already configured\n", led_num, port_num);
		return -EEXIST;
	}
	priv->leds[led->led_num] = led;
	mutex_unlock(&priv->led_mutex);

	led_cdev = &led->cdev;
	led_cdev->max_brightness = 1;
	led_cdev->brightness_set_blocking = lan9303_brightness_set_blocking;
#ifdef CONFIG_LEDS_TRIGGERS
	led_cdev->hw_control_trigger = "netdev";
	led_cdev->hw_control_get_device = lan9303_hw_control_get_device;
	led_cdev->hw_control_is_supported = lan9303_hw_control_is_supported;
	led_cdev->hw_control_get = lan9303_hw_control_get;
	led_cdev->hw_control_set = lan9303_hw_control_set;
#endif

	ret = lan9303_led_set_default_state(led, fwnode);
	if (ret) {
		dev_err(dev, "Failed to apply default state to LED %u for port %d: %d\n", led_num,
			port_num, ret);
		return ret;
	}

	snprintf(name, sizeof(name), LAN9303_NAME "-%u:%02d:%02u", priv->ds->index, port_num,
		 led_num);

	init_data.fwnode = fwnode;
	init_data.devicename = name;
	init_data.default_label = ":port";
	init_data.devname_mandatory = true;

	ret = devm_led_classdev_register_ext(dev, led_cdev, &init_data);
	if (ret) {
		dev_err(dev, "Failed to register LED %s: %d\n", name, ret);
		return ret;
	}

	return 0;
}

static int lan9303_leds_setup_port(struct lan9303 *priv, int port)
{
	struct dsa_switch *ds = priv->ds;
	struct device_node *leds_np;
	struct dsa_port *dp;

	dp = dsa_to_port(ds, port);
	leds_np = of_get_child_by_name(dp->dn, "leds");
	if (!leds_np)
		return 0;

	for_each_child_of_node_scoped(leds_np, led_np) {
		/* Allow partial LEDs configuration, ignore return value. */
		lan9303_led_setup(priv, port, of_fwnode_handle(led_np));
	}

	of_node_put(leds_np);
	return 0;
}

/* See LAN9354 datasheet Table 17-1 (000b-011b) and Table 17-2 (100b-111b). */
static const unsigned long lan9354_led_fun_mapping[][LAN9303_NBR_LEDS] = {
	{
		T_LINK100,		/* LED0/P1: Speed */
		T_FD_COL,		/* LED1/P1: Full-duplex/Collision */
		T_LINK_ACT,		/* LED2/P1: Link/Activity */
		T_LINK100,		/* LED3/P2: Speed */
		T_FD_COL,		/* LED4/P2: Full-duplex/Collision */
		T_LINK_ACT,		/* LED5/P2: Link/Activity */
	},
	{
		T_LINK10_ACT,		/* LED0/P1: 10Link/Activity */
		T_FD_COL,		/* LED1/P1: Full-duplex/Collision */
		T_LINK100_ACT,		/* LED2/P1: 100Link/Activity */
		T_LINK10_ACT,		/* LED3/P2: 10Link/Activity */
		T_FD_COL,		/* LED4/P2: Full-duplex/Collision */
		T_LINK100_ACT,		/* LED5/P2: 100Link/Activity */
	},
	{
		T_LINK100,		/* LED0/P1: Speed */
		T_LINK_ACT,		/* LED1/P1: Link/Activity */
		0,			/* LED2/P0: Unsupported */
		T_LINK100,		/* LED3/P2: Speed */
		T_LINK_ACT,		/* LED4/P2: Link/Activity */
		0,			/* LED5/P0: Unsupported */
	},
	{
		T_LINK100,		/* LED0/P1: Speed */
		T_LINK,			/* LED1/P1: Link */
		T_ACT,			/* LED2/P1: Activity */
		T_LINK100,		/* LED3/P2: Speed */
		T_LINK,			/* LED4/P2: Link */
		T_ACT,			/* LED5/P2: Activity */
	},
	{
		T_FD_COL,		/* LED0/P1: Full-duplex/Collision */
		T_LINK,			/* LED1/P1: Link */
		T_ACT,			/* LED2/P1: Activity */
		T_FD_COL,		/* LED3/P2: Full-duplex/Collision */
		T_LINK,			/* LED4/P2: Link */
		T_ACT,			/* LED5/P2: Activity */
	},
	{
		T_LINK100,		/* LED0/P1: 100Link */
		T_LINK10,		/* LED1/P1: 10Link */
		T_ACT,			/* LED2/P1: Activity */
		T_LINK100,		/* LED3/P2: 100Link */
		T_LINK10,		/* LED4/P2: 10Link */
		T_ACT,			/* LED5/P2: Activity */
	},
	{
		0,			/* Reserved */
		0,			/* Reserved */
		0,			/* Reserved */
		0,			/* Reserved */
		0,			/* Reserved */
		0,			/* Reserved */
	},
	{
		0,			/* Unsupported */
		0,			/* Unsupported */
		0,			/* Unsupported */
		0,			/* Unsupported */
		0,			/* Unsupported */
		0,			/* Unsupported */
	}
};

/* See LAN9303 datasheet Table 12-1. */
static const unsigned long lan9303_led_fun_mapping[][LAN9303_NBR_LEDS] = {
	{
		T_LINK100,		/* LED0/P1: Speed */
		T_FD_COL,		/* LED1/P1: Full-duplex/Collision */
		T_LINK_ACT,		/* LED2/P1: Link/Activity */
		T_LINK100,		/* LED3/P2: Speed */
		T_FD_COL,		/* LED4/P2: Full-duplex/Collision */
		T_LINK_ACT,		/* LED5/P2: Link/Activity */
	},
	{
		T_LINK10_ACT,		/* LED0/P1: 10Link/Activity */
		T_FD_COL,		/* LED1/P1: Full-duplex/Collision */
		T_LINK100_ACT,		/* LED2/P1: 100Link/Activity */
		T_LINK10_ACT,		/* LED3/P2: 10Link/Activity */
		T_FD_COL,		/* LED4/P2: Full-duplex/Collision */
		T_LINK100_ACT,		/* LED5/P2: 100Link/Activity */
	},
	{
		T_LINK100,		/* LED0/P1: Speed */
		T_LINK_ACT,		/* LED1/P1: Link/Activity */
		0,			/* LED2/P0: Unsupported */
		T_LINK100,		/* LED3/P2: Speed */
		T_LINK_ACT,		/* LED4/P2: Link/Activity */
		0,			/* LED5/P0: Unsupported */
	},
	{
		0,			/* Unsupported */
		0,			/* Unsupported */
		0,			/* Unsupported */
		0,			/* Unsupported */
		0,			/* Unsupported */
		0,			/* Unsupported */
	}
};

static const struct lan9303_led_variant lan9303_led_variant = {
	.fun_mask = LAN9303_LED_CFG_LED_FUN_MASK,
	.fun_shift = LAN9303_LED_CFG_LED_FUN_SHIFT,
	.n_preset_to_flags = ARRAY_SIZE(lan9303_led_fun_mapping),
	.preset_to_flags = lan9303_led_fun_mapping,
};

static const struct lan9303_led_variant lan9354_led_variant = {
	.fun_mask = LAN9354_LED_CFG_LED_FUN_MASK,
	.fun_shift = LAN9303_LED_CFG_LED_FUN_SHIFT,
	.n_preset_to_flags = ARRAY_SIZE(lan9354_led_fun_mapping),
	.preset_to_flags = lan9354_led_fun_mapping,
};

int lan9303_leds_setup(struct lan9303 *priv)
{
	struct dsa_switch *ds = priv->ds;
	struct dsa_port *dp;

	switch (priv->kind) {
	case LAN9303_KIND_9303:
		priv->led_variant = &lan9303_led_variant;
		break;
	case LAN9303_KIND_9354:
		priv->led_variant = &lan9354_led_variant;
		break;
	default:
		return -ENODEV;
	}

	dsa_switch_for_each_user_port(dp, ds) {
		if (!dp->dn)
			continue;

		/* Allow partial LEDs configuration, ignore return value. */
		lan9303_leds_setup_port(priv, dp->index);
	}

	return 0;
}
EXPORT_SYMBOL_GPL(lan9303_leds_setup);
