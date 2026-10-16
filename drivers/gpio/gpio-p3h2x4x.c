// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2026 NXP
 *
 * GPIO expander driver for the NXP P3H2x4x I3C hub.
 *
 * Each target port that is put in GPIO mode contributes its two bus pins as
 * generic IOs: SCL becomes GPIOn0 and SDA becomes GPIOn1 (datasheet 8.8.5).
 * Ports are placed in GPIO mode by the hub driver, which owns the protected
 * port mode register; this driver only drives the direction and level
 * registers, which are not protected.
 */
#include <linux/bitops.h>
#include <linux/gpio/driver.h>
#include <linux/mfd/p3h2840.h>
#include <linux/mod_devicetable.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

/*
 * Two GPIOs per target port. The SCL pin is the even line and the SDA pin the
 * odd one, matching the GPIOn0 and GPIOn1 names used by the datasheet.
 */
#define P3H2X4X_GPIO_PER_PORT			2
#define P3H2X4X_GPIO_PIN_SCL			0

/*
 * Target port direction and level registers, one bit per target port. These are
 * not protected, so unlike the GPIO mode enable in the shared MFD header they
 * are private to this driver. The output enable doubles as the direction: with
 * it cleared the pin stays in Hi-Z, and the input level register reads back the
 * pin in both directions.
 */
#define P3H2X4X_TP_SCL_OUT_EN			0x54
#define P3H2X4X_TP_SDA_OUT_EN			0x55
#define P3H2X4X_TP_SCL_OUT_LEVEL		0x56
#define P3H2X4X_TP_SDA_OUT_LEVEL		0x57
#define P3H2X4X_TP_SCL_IN_LEVEL_STS		0x60
#define P3H2X4X_TP_SDA_IN_LEVEL_STS		0x61

struct p3h2x4x_gpio {
	struct gpio_chip chip;
	struct regmap *regmap;
};

static unsigned int p3h2x4x_gpio_port(unsigned int offset)
{
	return offset / P3H2X4X_GPIO_PER_PORT;
}

static bool p3h2x4x_gpio_is_scl(unsigned int offset)
{
	return (offset % P3H2X4X_GPIO_PER_PORT) == P3H2X4X_GPIO_PIN_SCL;
}

static unsigned int p3h2x4x_gpio_out_en_reg(unsigned int offset)
{
	return p3h2x4x_gpio_is_scl(offset) ? P3H2X4X_TP_SCL_OUT_EN :
					     P3H2X4X_TP_SDA_OUT_EN;
}

static unsigned int p3h2x4x_gpio_out_level_reg(unsigned int offset)
{
	return p3h2x4x_gpio_is_scl(offset) ? P3H2X4X_TP_SCL_OUT_LEVEL :
					     P3H2X4X_TP_SDA_OUT_LEVEL;
}

static unsigned int p3h2x4x_gpio_in_level_reg(unsigned int offset)
{
	return p3h2x4x_gpio_is_scl(offset) ? P3H2X4X_TP_SCL_IN_LEVEL_STS :
					     P3H2X4X_TP_SDA_IN_LEVEL_STS;
}

static int p3h2x4x_gpio_get_direction(struct gpio_chip *chip,
				      unsigned int offset)
{
	struct p3h2x4x_gpio *gpio = gpiochip_get_data(chip);
	unsigned int val;
	int ret;

	ret = regmap_read(gpio->regmap, p3h2x4x_gpio_out_en_reg(offset), &val);
	if (ret)
		return ret;

	return (val & BIT(p3h2x4x_gpio_port(offset))) ? GPIO_LINE_DIRECTION_OUT :
							GPIO_LINE_DIRECTION_IN;
}

static int p3h2x4x_gpio_direction_input(struct gpio_chip *chip,
					unsigned int offset)
{
	struct p3h2x4x_gpio *gpio = gpiochip_get_data(chip);

	/* Clearing the output enable puts the pin in Hi-Z. */
	return regmap_clear_bits(gpio->regmap, p3h2x4x_gpio_out_en_reg(offset),
				 BIT(p3h2x4x_gpio_port(offset)));
}

static int p3h2x4x_gpio_set(struct gpio_chip *chip, unsigned int offset,
			    int value)
{
	struct p3h2x4x_gpio *gpio = gpiochip_get_data(chip);

	return regmap_update_bits(gpio->regmap,
				  p3h2x4x_gpio_out_level_reg(offset),
				  BIT(p3h2x4x_gpio_port(offset)),
				  value ? BIT(p3h2x4x_gpio_port(offset)) : 0);
}

static int p3h2x4x_gpio_direction_output(struct gpio_chip *chip,
					 unsigned int offset, int value)
{
	struct p3h2x4x_gpio *gpio = gpiochip_get_data(chip);
	int ret;

	/* Drive the requested level before enabling the output buffer. */
	ret = p3h2x4x_gpio_set(chip, offset, value);
	if (ret)
		return ret;

	return regmap_set_bits(gpio->regmap, p3h2x4x_gpio_out_en_reg(offset),
			       BIT(p3h2x4x_gpio_port(offset)));
}

static int p3h2x4x_gpio_get(struct gpio_chip *chip, unsigned int offset)
{
	struct p3h2x4x_gpio *gpio = gpiochip_get_data(chip);
	unsigned int val;
	int ret;

	/*
	 * The input level status register reflects the pin level in both
	 * directions, so it also reads back what an output is driving.
	 */
	ret = regmap_read(gpio->regmap, p3h2x4x_gpio_in_level_reg(offset), &val);
	if (ret)
		return ret;

	return !!(val & BIT(p3h2x4x_gpio_port(offset)));
}

static int p3h2x4x_gpio_get_multiple(struct gpio_chip *chip,
				     unsigned long *mask, unsigned long *bits)
{
	struct p3h2x4x_gpio *gpio = gpiochip_get_data(chip);
	unsigned int scl, sda, off;
	int ret;

	/* One register per pin type covers every port, so two reads suffice. */
	ret = regmap_read(gpio->regmap, P3H2X4X_TP_SCL_IN_LEVEL_STS, &scl);
	if (ret)
		return ret;

	ret = regmap_read(gpio->regmap, P3H2X4X_TP_SDA_IN_LEVEL_STS, &sda);
	if (ret)
		return ret;

	for_each_set_bit(off, mask, chip->ngpio) {
		unsigned int val = p3h2x4x_gpio_is_scl(off) ? scl : sda;

		__assign_bit(off, bits, val & BIT(p3h2x4x_gpio_port(off)));
	}

	return 0;
}

static int p3h2x4x_gpio_set_multiple(struct gpio_chip *chip,
				     unsigned long *mask, unsigned long *bits)
{
	struct p3h2x4x_gpio *gpio = gpiochip_get_data(chip);
	unsigned int scl_mask = 0, scl_val = 0;
	unsigned int sda_mask = 0, sda_val = 0;
	unsigned int off;
	int ret;

	/* Coalesce the requested lines into one write per pin type. */
	for_each_set_bit(off, mask, chip->ngpio) {
		unsigned int bit = BIT(p3h2x4x_gpio_port(off));

		if (p3h2x4x_gpio_is_scl(off)) {
			scl_mask |= bit;
			if (test_bit(off, bits))
				scl_val |= bit;
		} else {
			sda_mask |= bit;
			if (test_bit(off, bits))
				sda_val |= bit;
		}
	}

	if (scl_mask) {
		ret = regmap_update_bits(gpio->regmap,
					 P3H2X4X_TP_SCL_OUT_LEVEL,
					 scl_mask, scl_val);
		if (ret)
			return ret;
	}

	if (sda_mask)
		return regmap_update_bits(gpio->regmap,
					  P3H2X4X_TP_SDA_OUT_LEVEL,
					  sda_mask, sda_val);

	return 0;
}

/*
 * Only the ports the device tree describes as "gpio" are usable as GPIOs. The
 * remaining lines belong to ports running I2C, I3C or SMBus traffic and must
 * not be handed out to consumers.
 *
 * The port function is derived from the device tree rather than from
 * P3H2X4X_TP_GPIO_MODE_EN, because the hub child that programs that register
 * and this child are independent MFD devices with no probe ordering
 * guarantee. Reading the register here could therefore observe its reset
 * value and mask off every line.
 */
static int p3h2x4x_gpio_init_valid_mask(struct gpio_chip *chip,
					unsigned long *valid_mask,
					unsigned int ngpios)
{
	unsigned int num_ports = ngpios / P3H2X4X_GPIO_PER_PORT;
	struct device_node *np = dev_of_node(chip->parent);

	bitmap_zero(valid_mask, ngpios);

	for_each_available_child_of_node_scoped(np, child) {
		u32 tp;

		if (!of_node_name_eq(child, "gpio"))
			continue;

		if (of_property_read_u32(child, "reg", &tp) || tp >= num_ports)
			continue;

		bitmap_set(valid_mask, tp * P3H2X4X_GPIO_PER_PORT,
			   P3H2X4X_GPIO_PER_PORT);
	}

	return 0;
}

static int p3h2x4x_gpio_probe(struct platform_device *pdev)
{
	struct p3h2x4x *p3h2x4x = dev_get_drvdata(pdev->dev.parent);
	struct device *dev = &pdev->dev;
	struct p3h2x4x_gpio *gpio;

	gpio = devm_kzalloc(dev, sizeof(*gpio), GFP_KERNEL);
	if (!gpio)
		return -ENOMEM;

	gpio->regmap = p3h2x4x->regmap;

	device_set_of_node_from_dev(dev, dev->parent);

	gpio->chip.label = dev_name(dev);
	gpio->chip.parent = dev;
	gpio->chip.owner = THIS_MODULE;
	gpio->chip.base = -1;
	gpio->chip.ngpio = p3h2x4x->num_target_ports * P3H2X4X_GPIO_PER_PORT;
	gpio->chip.can_sleep = true;
	gpio->chip.get_direction = p3h2x4x_gpio_get_direction;
	gpio->chip.direction_input = p3h2x4x_gpio_direction_input;
	gpio->chip.direction_output = p3h2x4x_gpio_direction_output;
	gpio->chip.get = p3h2x4x_gpio_get;
	gpio->chip.get_multiple = p3h2x4x_gpio_get_multiple;
	gpio->chip.set = p3h2x4x_gpio_set;
	gpio->chip.set_multiple = p3h2x4x_gpio_set_multiple;
	gpio->chip.init_valid_mask = p3h2x4x_gpio_init_valid_mask;

	return devm_gpiochip_add_data(dev, &gpio->chip, gpio);
}

static const struct platform_device_id p3h2x4x_gpio_id[] = {
	{ .name = "p3h2x4x-gpio" },
	{ }
};
MODULE_DEVICE_TABLE(platform, p3h2x4x_gpio_id);

static struct platform_driver p3h2x4x_gpio_driver = {
	.driver = {
		.name = "p3h2x4x-gpio",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = p3h2x4x_gpio_probe,
	.id_table = p3h2x4x_gpio_id,
};
module_platform_driver(p3h2x4x_gpio_driver);

MODULE_AUTHOR("Lakshay Piplani <lakshay.piplani@nxp.com>");
MODULE_DESCRIPTION("NXP P3H2X4X I3C HUB GPIO driver");
MODULE_LICENSE("GPL");
