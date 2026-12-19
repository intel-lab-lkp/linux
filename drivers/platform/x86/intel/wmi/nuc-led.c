// SPDX-License-Identifier: GPL-2.0-only
/*
 * Intel NUC LED WMI driver
 *
 * Controls the power button LED and the ring LED of the Intel NUC Kit
 * NUC6CAY, using the WMI interface that Intel documented in its support
 * article 000023426, "Use WMI Explorer to Program the Ring LED and Button
 * LED".
 *
 * The firmware only accepts commands for an LED that is set to "SW control"
 * in the BIOS setup (Advanced > Power > Secondary Power Settings), so only
 * those LEDs are registered.
 *
 * The firmware keeps the last setting of an LED through reboots and while
 * the system is off, so this driver reads the LEDs' setting at probe and
 * doesn't turn them off when it is removed.
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/dmi.h>
#include <linux/errno.h>
#include <linux/led-class-multicolor.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/wmi.h>

#define NUC_LED_GUID "8C5DA44C-CDC3-46B3-8619-4E26D34390B7"

#define NUC_LED_METHOD_GET_STATE	1
#define NUC_LED_METHOD_SET_STATE	2

/*
 * Both methods take 4 bytes: the LED ID, then for SetState its brightness,
 * behavior and color. GetState returns a status code followed by the
 * brightness, behavior and color. SetState returns one status code each for
 * the brightness, behavior and color; the firmware applies every valid field
 * even if another one is rejected.
 */
#define NUC_LED_ARGS_SIZE		4
#define NUC_LED_ARG_ID			0
#define NUC_LED_ARG_BRIGHTNESS		1
#define NUC_LED_ARG_BEHAVIOR		2
#define NUC_LED_ARG_COLOR		3
#define NUC_LED_SET_STATUS_COUNT	3

#define NUC_LED_STATUS_OK		0x00
#define NUC_LED_STATUS_NOT_SUPPORTED	0xe1
#define NUC_LED_STATUS_UNDEFINED_DEVICE	0xe2	/* LED not in SW control */
#define NUC_LED_STATUS_EC_NO_RESPONSE	0xe3
#define NUC_LED_STATUS_INVALID_PARAM	0xe4

#define NUC_LED_ID_POWER		1
#define NUC_LED_ID_RING			2

/* Firmware behaviors: always on, or a hardware blink or fade */
enum nuc_led_behavior {
	NUC_LED_BLINK_1HZ	= 1,
	NUC_LED_BLINK_0_25HZ	= 2,
	NUC_LED_FADE_1HZ	= 3,
	NUC_LED_ALWAYS_ON	= 4,
	NUC_LED_BLINK_0_5HZ	= 5,
	NUC_LED_FADE_0_25HZ	= 6,
	NUC_LED_FADE_0_5HZ	= 7,
};

#define NUC_LED_MAX_BRIGHTNESS		100
#define NUC_LED_MAX_CHANNELS		3

/*
 * The firmware selects colors by number. Each LED is a multicolor LED whose
 * channels are either on or off; a mask with one bit per channel, in
 * channel order, maps to the firmware's color number and back.
 */
struct nuc_led_desc {
	u8 id;
	const char *label;
	unsigned int num_channels;
	unsigned int channels[NUC_LED_MAX_CHANNELS];
	/* channel mask -> firmware color, indexed by mask */
	const u8 *mask_to_color;
	/* firmware color -> channel mask, indexed by color */
	const u8 *color_to_mask;
	unsigned int num_colors;
	/* channel mask to use while the firmware reports the LED as off */
	u8 default_mask;
};

/* Channel mask bits, in the channel order of nuc_led_descs[] */
#define NUC_LED_POWER_BLUE		BIT(0)
#define NUC_LED_POWER_AMBER		BIT(1)

#define NUC_LED_RING_RED		BIT(0)
#define NUC_LED_RING_GREEN		BIT(1)
#define NUC_LED_RING_BLUE		BIT(2)
#define NUC_LED_RING_ALL		(NUC_LED_RING_RED | NUC_LED_RING_GREEN | \
					 NUC_LED_RING_BLUE)

/*
 * Power button LED: blue or amber. The firmware accepts color 3 as well,
 * which shows amber like color 2. Blue and amber can't be lit together,
 * so amber wins when both channels are on.
 */
static const u8 nuc_led_power_mask_to_color[] = {
	[0] = 0,
	[NUC_LED_POWER_BLUE] = 1,
	[NUC_LED_POWER_AMBER] = 2,
	[NUC_LED_POWER_BLUE | NUC_LED_POWER_AMBER] = 2,
};

static const u8 nuc_led_power_color_to_mask[] = {
	[0] = 0,
	[1] = NUC_LED_POWER_BLUE,
	[2] = NUC_LED_POWER_AMBER,
	[3] = NUC_LED_POWER_AMBER,
};

static const u8 nuc_led_ring_mask_to_color[] = {
	[0] = 0,						/* off */
	[NUC_LED_RING_RED] = 5,					/* red */
	[NUC_LED_RING_GREEN] = 6,				/* green */
	[NUC_LED_RING_RED | NUC_LED_RING_GREEN] = 3,		/* yellow */
	[NUC_LED_RING_BLUE] = 4,				/* blue */
	[NUC_LED_RING_RED | NUC_LED_RING_BLUE] = 2,		/* pink */
	[NUC_LED_RING_GREEN | NUC_LED_RING_BLUE] = 1,		/* cyan */
	[NUC_LED_RING_ALL] = 7,					/* white */
};

static const u8 nuc_led_ring_color_to_mask[] = {
	[0] = 0,
	[1] = NUC_LED_RING_GREEN | NUC_LED_RING_BLUE,
	[2] = NUC_LED_RING_RED | NUC_LED_RING_BLUE,
	[3] = NUC_LED_RING_RED | NUC_LED_RING_GREEN,
	[4] = NUC_LED_RING_BLUE,
	[5] = NUC_LED_RING_RED,
	[6] = NUC_LED_RING_GREEN,
	[7] = NUC_LED_RING_ALL,
};

static const struct nuc_led_desc nuc_led_descs[] = {
	{
		.id = NUC_LED_ID_POWER,
		.label = "multi:" LED_FUNCTION_POWER,
		.num_channels = 2,
		.channels = { LED_COLOR_ID_BLUE, LED_COLOR_ID_AMBER },
		.mask_to_color = nuc_led_power_mask_to_color,
		.color_to_mask = nuc_led_power_color_to_mask,
		.num_colors = ARRAY_SIZE(nuc_led_power_color_to_mask),
		.default_mask = NUC_LED_POWER_BLUE,
	},
	{
		.id = NUC_LED_ID_RING,
		.label = "rgb:" LED_FUNCTION_INDICATOR,
		.num_channels = 3,
		.channels = { LED_COLOR_ID_RED, LED_COLOR_ID_GREEN, LED_COLOR_ID_BLUE },
		.mask_to_color = nuc_led_ring_mask_to_color,
		.color_to_mask = nuc_led_ring_color_to_mask,
		.num_colors = ARRAY_SIZE(nuc_led_ring_color_to_mask),
		.default_mask = NUC_LED_RING_ALL,
	},
};

struct nuc_led_priv;

struct nuc_led {
	struct led_classdev_mc mc_cdev;
	struct mc_subled subleds[NUC_LED_MAX_CHANNELS];
	const struct nuc_led_desc *desc;
	struct nuc_led_priv *priv;
	/* behavior to use while lit */
	enum nuc_led_behavior behavior;
};

struct nuc_led_priv {
	struct wmi_device *wdev;
	/* The firmware method uses a single buffer for every call. */
	struct mutex lock;
	struct nuc_led leds[ARRAY_SIZE(nuc_led_descs)];
};

static int nuc_led_status_to_errno(u8 status)
{
	switch (status) {
	case NUC_LED_STATUS_OK:
		return 0;
	case NUC_LED_STATUS_NOT_SUPPORTED:
		return -EOPNOTSUPP;
	case NUC_LED_STATUS_UNDEFINED_DEVICE:
		return -ENODEV;
	case NUC_LED_STATUS_EC_NO_RESPONSE:
		return -ETIMEDOUT;
	case NUC_LED_STATUS_INVALID_PARAM:
		return -EINVAL;
	default:
		return -EIO;
	}
}

static int nuc_led_call(struct nuc_led_priv *priv, u32 method_id,
			const u8 in[NUC_LED_ARGS_SIZE], u8 out[NUC_LED_ARGS_SIZE])
{
	u8 args[NUC_LED_ARGS_SIZE];
	const struct wmi_buffer input = { .length = sizeof(args), .data = args };
	struct wmi_buffer output;
	int ret;

	memcpy(args, in, sizeof(args));

	scoped_guard(mutex, &priv->lock)
		ret = wmidev_invoke_method(priv->wdev, 0, method_id, &input, &output,
					   NUC_LED_ARGS_SIZE);
	if (ret)
		return ret;

	memcpy(out, output.data, NUC_LED_ARGS_SIZE);
	kfree(output.data);

	return 0;
}

static int nuc_led_get_state(struct nuc_led_priv *priv, u8 id,
			     u8 state[NUC_LED_ARGS_SIZE])
{
	const u8 in[NUC_LED_ARGS_SIZE] = { [NUC_LED_ARG_ID] = id };
	int ret;

	ret = nuc_led_call(priv, NUC_LED_METHOD_GET_STATE, in, state);
	if (ret)
		return ret;

	return nuc_led_status_to_errno(state[0]);
}

static int nuc_led_set_state(struct nuc_led *led, u8 brightness,
			     enum nuc_led_behavior behavior, u8 color)
{
	const u8 in[NUC_LED_ARGS_SIZE] = {
		[NUC_LED_ARG_ID] = led->desc->id,
		[NUC_LED_ARG_BRIGHTNESS] = brightness,
		[NUC_LED_ARG_BEHAVIOR] = behavior,
		[NUC_LED_ARG_COLOR] = color,
	};
	u8 out[NUC_LED_ARGS_SIZE];
	int i, ret;

	ret = nuc_led_call(led->priv, NUC_LED_METHOD_SET_STATE, in, out);
	if (ret)
		return ret;

	for (i = 0; i < NUC_LED_SET_STATUS_COUNT; i++) {
		ret = nuc_led_status_to_errno(out[i]);
		if (ret)
			return ret;
	}

	return 0;
}

static struct nuc_led *to_nuc_led(struct led_classdev *cdev)
{
	return container_of(lcdev_to_mccdev(cdev), struct nuc_led, mc_cdev);
}

/* The firmware color for the channels that are currently on */
static u8 nuc_led_color(struct nuc_led *led)
{
	unsigned int i;
	u8 mask = 0;

	for (i = 0; i < led->mc_cdev.num_colors; i++)
		if (led->subleds[i].intensity)
			mask |= BIT(i);

	return led->desc->mask_to_color[mask];
}

static int nuc_led_update(struct nuc_led *led, enum led_brightness brightness)
{
	u8 color = nuc_led_color(led);

	/*
	 * Brightness 0 ends any hardware blink or fade, as the LED core
	 * expects. With every channel off, the blink or fade resumes once a
	 * channel is turned back on.
	 */
	if (!brightness)
		led->behavior = NUC_LED_ALWAYS_ON;

	/* The firmware rejects behavior 0, so "off" uses a valid behavior. */
	if (!brightness || !color)
		return nuc_led_set_state(led, 0, NUC_LED_ALWAYS_ON, 0);

	return nuc_led_set_state(led, brightness, led->behavior, color);
}

static int nuc_led_brightness_set(struct led_classdev *cdev,
				  enum led_brightness brightness)
{
	return nuc_led_update(to_nuc_led(cdev), brightness);
}

/*
 * Hardware blinks are on, then off, for half a period each; hardware fades
 * ramp up, then down, for half a period each.
 */
static const struct {
	unsigned long half_period_ms;
	enum nuc_led_behavior blink;
	enum nuc_led_behavior fade;
} nuc_led_rates[] = {
	{  500, NUC_LED_BLINK_1HZ, NUC_LED_FADE_1HZ },
	{ 1000, NUC_LED_BLINK_0_5HZ, NUC_LED_FADE_0_5HZ },
	{ 2000, NUC_LED_BLINK_0_25HZ, NUC_LED_FADE_0_25HZ },
};

static int nuc_led_find_rate(unsigned long half_period_ms)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(nuc_led_rates); i++)
		if (nuc_led_rates[i].half_period_ms == half_period_ms)
			return i;

	return -EINVAL;
}

/* Light the LED with a hardware blink or fade. */
static int nuc_led_set_behavior(struct nuc_led *led,
				enum nuc_led_behavior behavior,
				enum led_brightness brightness)
{
	int ret;

	led->behavior = behavior;

	ret = nuc_led_update(led, brightness);
	if (ret) {
		led->behavior = NUC_LED_ALWAYS_ON;
		return ret;
	}

	/*
	 * The LED core doesn't record the brightness of a hardware blink or
	 * pattern, but reapplies cdev->brightness when the color changes.
	 */
	led->mc_cdev.led_cdev.brightness = brightness;

	return 0;
}

static int nuc_led_blink_set(struct led_classdev *cdev, unsigned long *delay_on,
			     unsigned long *delay_off)
{
	struct nuc_led *led = to_nuc_led(cdev);
	int rate;

	if (!*delay_on && !*delay_off)
		*delay_on = *delay_off = nuc_led_rates[0].half_period_ms;

	/*
	 * Only an exact match blinks in hardware. Anything else falls back to
	 * the LED core's software blink, which needs the LED steady; the timer
	 * trigger sets delay_on and delay_off one at a time, so rounding here
	 * would make some rates unreachable.
	 */
	rate = *delay_on == *delay_off ? nuc_led_find_rate(*delay_on) : -EINVAL;
	if (rate < 0 || !nuc_led_color(led)) {
		led->behavior = NUC_LED_ALWAYS_ON;
		return -EINVAL;
	}

	/*
	 * Coming from a software blink, the brightness is 0 if the blink was
	 * stopped while off; the LED core keeps the on level in
	 * blink_brightness.
	 */
	return nuc_led_set_behavior(led, nuc_led_rates[rate].blink,
				    cdev->brightness ?: cdev->blink_brightness ?:
				    cdev->max_brightness);
}

/*
 * The only hardware pattern is a fade, "0 T B T": up to brightness B in T ms
 * and back down in T ms, repeated indefinitely. T is 500, 1000 or 2000. The
 * firmware's fade doesn't quite reach off at the bottom.
 */
static int nuc_led_pattern_set(struct led_classdev *cdev,
			       struct led_pattern *pattern, u32 len, int repeat)
{
	struct nuc_led *led = to_nuc_led(cdev);
	int rate;

	if (repeat > 0 || len != 2 || pattern[0].brightness != 0 ||
	    !pattern[1].brightness ||
	    pattern[1].brightness > cdev->max_brightness ||
	    pattern[0].delta_t != pattern[1].delta_t)
		return -EINVAL;

	rate = nuc_led_find_rate(pattern[0].delta_t);
	if (rate < 0 || !nuc_led_color(led))
		return -EINVAL;

	return nuc_led_set_behavior(led, nuc_led_rates[rate].fade,
				    pattern[1].brightness);
}

static int nuc_led_pattern_clear(struct led_classdev *cdev)
{
	return nuc_led_update(to_nuc_led(cdev), LED_OFF);
}

static int nuc_led_register(struct nuc_led_priv *priv, struct nuc_led *led,
			    const struct nuc_led_desc *desc)
{
	struct device *dev = &priv->wdev->dev;
	struct led_classdev *cdev = &led->mc_cdev.led_cdev;
	u8 state[NUC_LED_ARGS_SIZE];
	u8 brightness, behavior, color, mask;
	unsigned int i;
	int ret;

	ret = nuc_led_get_state(priv, desc->id, state);
	if (ret == -ENODEV) {
		dev_dbg(dev, "%s LED is not in SW control\n", desc->label);
		return ret;
	}
	if (ret)
		return dev_err_probe(dev, ret, "failed to read the %s LED\n",
				     desc->label);

	brightness = state[NUC_LED_ARG_BRIGHTNESS];
	behavior = state[NUC_LED_ARG_BEHAVIOR];
	color = state[NUC_LED_ARG_COLOR];

	/*
	 * Right after an LED is switched to SW control the firmware reports
	 * brightness, behavior and color 0, which isn't a valid setting; treat
	 * that and any other invalid state as off.
	 */
	if (brightness > NUC_LED_MAX_BRIGHTNESS || color >= desc->num_colors ||
	    behavior < NUC_LED_BLINK_1HZ || behavior > NUC_LED_FADE_0_5HZ)
		brightness = 0;

	mask = color < desc->num_colors ? desc->color_to_mask[color] : 0;
	if (!brightness || !mask) {
		brightness = 0;
		mask = desc->default_mask;
	}

	led->desc = desc;
	led->priv = priv;
	/*
	 * A hardware blink or fade set before the driver was loaded keeps
	 * going until the LED is next changed; the LED core can't represent it.
	 */
	led->behavior = NUC_LED_ALWAYS_ON;

	for (i = 0; i < desc->num_channels; i++) {
		led->subleds[i].color_index = desc->channels[i];
		led->subleds[i].max_intensity = 1;
		led->subleds[i].intensity = !!(mask & BIT(i));
	}

	led->mc_cdev.subled_info = led->subleds;
	led->mc_cdev.num_colors = desc->num_channels;

	/* The firmware keeps the setting, so don't turn the LED off on removal. */
	cdev->name = desc->label;
	cdev->flags = LED_RETAIN_AT_SHUTDOWN;
	cdev->max_brightness = NUC_LED_MAX_BRIGHTNESS;
	cdev->brightness = brightness;
	cdev->brightness_set_blocking = nuc_led_brightness_set;
	cdev->blink_set = nuc_led_blink_set;
	cdev->pattern_set = nuc_led_pattern_set;
	cdev->pattern_clear = nuc_led_pattern_clear;

	return devm_led_classdev_multicolor_register(dev, &led->mc_cdev);
}

/*
 * Other NUCs use the same GUID: the NUC8 and later for a different interface,
 * and some (e.g. the NUC6i7KYB) answer with all zeros. Zeros are also what
 * this firmware returns for an LED that was just switched to "SW control",
 * so the interface can't be probed. Only bind on boards known to have it.
 */
static const struct dmi_system_id nuc_led_dmi_table[] = {
	{
		/* NUC6CAY */
		.matches = {
			DMI_MATCH(DMI_BOARD_VENDOR, "Intel Corporation"),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "NUC6CAYB"),
		},
	},
	{ }
};

static int nuc_led_probe(struct wmi_device *wdev, const void *context)
{
	struct device *dev = &wdev->dev;
	struct nuc_led_priv *priv;
	unsigned int i, registered = 0;
	int ret;

	if (!dmi_check_system(nuc_led_dmi_table))
		return -ENODEV;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->wdev = wdev;

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(nuc_led_descs); i++) {
		ret = nuc_led_register(priv, &priv->leds[i], &nuc_led_descs[i]);
		if (ret == -ENODEV)
			continue;
		if (ret)
			return ret;

		registered++;
	}

	return registered ? 0 : -ENODEV;
}

static const struct wmi_device_id nuc_led_id_table[] = {
	{ .guid_string = NUC_LED_GUID },
	{ }
};
MODULE_DEVICE_TABLE(wmi, nuc_led_id_table);

static struct wmi_driver nuc_led_driver = {
	.driver = {
		.name = "intel-wmi-nuc-led",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = nuc_led_id_table,
	.probe = nuc_led_probe,
	.no_singleton = true,
};
module_wmi_driver(nuc_led_driver);

MODULE_AUTHOR("David Lechner <dlechner@baylibre.com>");
MODULE_DESCRIPTION("Intel NUC LED WMI driver");
MODULE_LICENSE("GPL");
