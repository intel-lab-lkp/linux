// SPDX-License-Identifier: GPL-2.0-only
/*
 * WorldSemi WS2812B (NeoPixel) RGB LED driver using SPI
 *
 * Copyright 2022 Chuanhong Guo <gch981213@gmail.com>
 * Copyright (c) 2026 Utsav Balar
 *
 * The parts are chained on one data line and take one bit from each pulse on
 * it. A long pulse is a one and a short pulse is a zero. The MOSI line of an
 * SPI controller makes these pulses with four SPI bits for each data bit:
 *
 *   data bit   SPI bits   data line, at 3.2 MHz
 *
 *                          __
 *       0        1000     |  |______|    312 ns high, 937 ns low
 *                          ____
 *       1        1100     |    |____|    625 ns high, 625 ns low
 *
 * A part takes 24 bits, most significant bit first, and passes on what follows
 * to the next one. The chain takes over the new colors once the line stays low
 * for 280 us.
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/device-id/of.h>
#include <linux/device-id/spi.h>
#include <linux/led-class-multicolor.h>
#include <linux/leds.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>

#include <asm/byteorder.h>

#include <dt-bindings/leds/common.h>

#define WS2812B_NUM_COLORS	3
#define WS2812B_MAX_LEDS	1024

/*
 * 1024 zero bits hold the line low for at least 300 us. They are sent before
 * the colors too, because MOSI may idle high between two transfers.
 */
#define WS2812B_RESET_WORDS	32

struct ws2812b_led {
	struct led_classdev_mc mc_cdev;
	struct mc_subled subled[WS2812B_NUM_COLORS];
	/* The part's words in the SPI buffer, one for each color */
	__be32 *wire;
};

struct ws2812b {
	struct spi_device *spi;
	/* Protects buf, which all LEDs share */
	struct mutex lock;
	__be32 *buf;
	size_t buf_size;
	unsigned int num_leds;
	struct ws2812b_led leds[] __counted_by(num_leds);
};

/* Triggers set the colors by position, which they take to be red, green, blue. */
static const unsigned int ws2812b_colors[WS2812B_NUM_COLORS] = {
	LED_COLOR_ID_RED, LED_COLOR_ID_GREEN, LED_COLOR_ID_BLUE,
};

/* The word of each color on the wire, where green comes first */
static const unsigned int ws2812b_words[WS2812B_NUM_COLORS] = { 1, 0, 2 };

static __be32 ws2812b_encode(u8 value)
{
	u32 wire = 0;
	int bit;

	for (bit = 7; bit >= 0; bit--)
		wire = wire << 4 | (value & BIT(bit) ? 0xc : 0x8);

	return cpu_to_be32(wire);
}

/* A single part cannot be addressed, so send the colors of the whole chain. */
static int ws2812b_set(struct led_classdev *cdev, enum led_brightness brightness)
{
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(cdev);
	struct ws2812b_led *led = container_of(mc_cdev, struct ws2812b_led, mc_cdev);
	struct ws2812b *ddata = dev_get_drvdata(cdev->dev->parent);
	unsigned int i;

	guard(mutex)(&ddata->lock);

	led_mc_calc_color_components(mc_cdev, brightness);
	for (i = 0; i < WS2812B_NUM_COLORS; i++)
		led->wire[ws2812b_words[i]] = ws2812b_encode(led->subled[i].brightness);

	return spi_write(ddata->spi, ddata->buf, ddata->buf_size);
}

static int ws2812b_register_led(struct ws2812b *ddata, struct fwnode_handle *node)
{
	struct led_init_data init_data = { .fwnode = node };
	struct device *dev = &ddata->spi->dev;
	struct ws2812b_led *led;
	unsigned int i;
	u32 cascade;
	int ret;

	ret = fwnode_property_read_u32(node, "reg", &cascade);
	if (ret)
		return dev_err_probe(dev, ret, "%pfwP: no position in the chain\n", node);

	if (cascade >= ddata->num_leds || ddata->leds[cascade].wire)
		return dev_err_probe(dev, -EINVAL, "%pfwP: position %u is used twice or above %u\n",
				     node, cascade, WS2812B_MAX_LEDS - 1);

	led = &ddata->leds[cascade];
	led->wire = &ddata->buf[WS2812B_RESET_WORDS + cascade * WS2812B_NUM_COLORS];

	for (i = 0; i < WS2812B_NUM_COLORS; i++)
		led->subled[i].color_index = ws2812b_colors[i];

	led->mc_cdev.subled_info = led->subled;
	led->mc_cdev.num_colors = WS2812B_NUM_COLORS;
	led->mc_cdev.led_cdev.flags = LED_CORE_SUSPENDRESUME;
	led->mc_cdev.led_cdev.brightness_set_blocking = ws2812b_set;

	ret = devm_led_classdev_multicolor_register_ext(dev, &led->mc_cdev, &init_data);
	if (ret)
		return dev_err_probe(dev, ret, "%pfwP: failed to register the LED\n", node);

	return 0;
}

static int ws2812b_probe(struct spi_device *spi)
{
	unsigned int num_leds = 0, num_words, i;
	struct device *dev = &spi->dev;
	struct ws2812b *ddata;
	u32 cascade;
	int ret;

	/*
	 * The chain reaches to the highest position that is described, also with
	 * parts missing below it. ws2812b_register_led() reports bad positions.
	 */
	device_for_each_child_node_scoped(dev, node) {
		if (!fwnode_property_read_u32(node, "reg", &cascade) && cascade < WS2812B_MAX_LEDS)
			num_leds = max(num_leds, cascade + 1);
	}

	ddata = devm_kzalloc_flex(dev, *ddata, leds, num_leds);
	if (!ddata)
		return -ENOMEM;

	ddata->num_leds = num_leds;
	ddata->spi = spi;
	dev_set_drvdata(dev, ddata);

	/* devres memory is aligned for DMA */
	num_words = num_leds * WS2812B_NUM_COLORS + 2 * WS2812B_RESET_WORDS;
	ddata->buf = devm_kcalloc(dev, num_words, sizeof(*ddata->buf), GFP_KERNEL);
	if (!ddata->buf)
		return -ENOMEM;
	ddata->buf_size = num_words * sizeof(*ddata->buf);

	for (i = WS2812B_RESET_WORDS; i < num_words - WS2812B_RESET_WORDS; i++)
		ddata->buf[i] = ws2812b_encode(0);

	ret = devm_mutex_init(dev, &ddata->lock);
	if (ret)
		return ret;

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable the vdd supply\n");

	/* The parts keep their colors for as long as they have power. */
	ret = spi_write(spi, ddata->buf, ddata->buf_size);
	if (ret)
		return dev_err_probe(dev, ret, "failed to turn the chain off\n");

	device_for_each_child_node_scoped(dev, node) {
		ret = ws2812b_register_led(ddata, node);
		if (ret)
			return ret;
	}

	return 0;
}

static const struct of_device_id ws2812b_of_match[] = {
	{ .compatible = "worldsemi,ws2812b" },
	{ }
};
MODULE_DEVICE_TABLE(of, ws2812b_of_match);

static const struct spi_device_id ws2812b_spi_id[] = {
	{ "ws2812b" },
	{ "xl-3210rgbc-ws2812b" },
	{ }
};
MODULE_DEVICE_TABLE(spi, ws2812b_spi_id);

static struct spi_driver ws2812b_driver = {
	.driver = {
		.name = "ws2812b",
		.of_match_table = ws2812b_of_match,
	},
	.probe = ws2812b_probe,
	.id_table = ws2812b_spi_id,
};
module_spi_driver(ws2812b_driver);

MODULE_AUTHOR("Utsav Balar <utsavbalar1231@gmail.com>");
MODULE_DESCRIPTION("WorldSemi WS2812B LED driver using SPI");
MODULE_LICENSE("GPL");
