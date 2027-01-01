// SPDX-License-Identifier: GPL-2.0-only
/*
 * PixArt PAJ7620 Gesture Sensor - Input driver
 *
 * Copyright (C) 2027 Harpreet Saini <sainiharpreet29@yahoo.com>
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/spinlock.h>

/* Registers */
#define PAJ7620_REG_PART_ID_L		0x00
#define PAJ7620_REG_PART_ID_H		0x01
#define PAJ7620_PART_ID			0x7620
#define PAJ7620_REG_SUSPEND_CMD		0x03	/* Bank 0 */
#define PAJ7620_REG_INT_EN1		0x41	/* Bank 0 */
#define PAJ7620_REG_INT_EN2		0x42	/* Bank 0 */
#define PAJ7620_REG_GES_RESULT1		0x43	/* Bank 0 */
#define PAJ7620_REG_GES_RESULT2		0x44	/* Bank 0 */
#define PAJ7620_REG_TG_ENABLE		0x72	/* Bank 1 */
#define PAJ7620_REG_BANK_SEL		0xEF

#define PAJ_MAX_GESTURES		9

struct paj7620_data {
	struct i2c_client *client;
	struct regmap *regmap;
	struct input_dev *idev;
	struct regulator_bulk_data supplies[3];
	u32 keymap[PAJ_MAX_GESTURES];
	bool powered;
};

/*
 * Hardware gesture bits in GES_RESULT1 (bits 0..7) and GES_RESULT2 (bit 8)
 * ordered to match the DT binding's linux,keycodes index order.
 */
static const u16 paj7620_gesture_bits[PAJ_MAX_GESTURES] = {
	BIT(2), /* Up */
	BIT(3), /* Down */
	BIT(1), /* Left */
	BIT(0), /* Right */
	BIT(4), /* Forward */
	BIT(5), /* Backward */
	BIT(6), /* Clockwise */
	BIT(7), /* Counter-clockwise */
	BIT(8), /* Wave */
};

static const u32 paj7620_default_keymap[PAJ_MAX_GESTURES] = {
	KEY_UP,
	KEY_DOWN,
	KEY_LEFT,
	KEY_RIGHT,
	KEY_ENTER,
	KEY_BACK,
	KEY_NEXT,
	KEY_PREVIOUS,
	KEY_MENU,
};

/*
 * Undocumented register sequences required to initialize the sensor's
 * internal DSP and gesture engine, derived from vendor reference code.
 */
static const struct reg_sequence init_register[] = {
	{ 0xEF, 0x00 }, { 0x37, 0x07 }, { 0x38, 0x17 }, { 0x39, 0x06 },
	{ 0x41, 0x00 }, { 0x42, 0x00 }, { 0x46, 0x2D }, { 0x47, 0x0F },
	{ 0x48, 0x3C }, { 0x49, 0x00 }, { 0x4A, 0x1E }, { 0x4C, 0x20 },
	{ 0x51, 0x10 }, { 0x5E, 0x10 }, { 0x60, 0x27 }, { 0x80, 0x42 },
	{ 0x81, 0x44 }, { 0x82, 0x04 }, { 0x8B, 0x01 }, { 0x90, 0x06 },
	{ 0x95, 0x0A }, { 0x96, 0x0C }, { 0x97, 0x05 }, { 0x9A, 0x14 },
	{ 0x9C, 0x3F }, { 0xA5, 0x19 }, { 0xCC, 0x19 }, { 0xCD, 0x0B },
	{ 0xCE, 0x13 }, { 0xCF, 0x64 }, { 0xD0, 0x21 }, { 0xEF, 0x01 },
	{ 0x02, 0x0F }, { 0x03, 0x10 }, { 0x04, 0x02 }, { 0x25, 0x01 },
	{ 0x27, 0x39 }, { 0x28, 0x7F }, { 0x29, 0x08 }, { 0x3E, 0xFF },
	{ 0x5E, 0x3D }, { 0x65, 0x96 }, { 0x67, 0x97 }, { 0x69, 0xCD },
	{ 0x6A, 0x01 }, { 0x6D, 0x2C }, { 0x6E, 0x01 }, { 0x72, 0x01 },
	{ 0x73, 0x35 }, { 0x74, 0x00 }, { 0x77, 0x01 },
};

static const struct reg_sequence init_gesture_array[] = {
	{ 0xEF, 0x00 }, { 0x41, 0x00 }, { 0x42, 0x00 },
	{ 0x48, 0x3C }, { 0x49, 0x00 }, { 0x51, 0x10 }, { 0x83, 0x20 },
	{ 0x9F, 0xF9 }, { 0xEF, 0x01 }, { 0x01, 0x1E }, { 0x02, 0x0F },
	{ 0x03, 0x10 }, { 0x04, 0x02 }, { 0x41, 0x40 }, { 0x43, 0x30 },
	{ 0x65, 0x96 }, { 0x66, 0x00 }, { 0x67, 0x97 }, { 0x68, 0x01 },
	{ 0x69, 0xCD }, { 0x6A, 0x01 }, { 0x6B, 0xB0 }, { 0x6C, 0x04 },
	{ 0x6D, 0x2C }, { 0x6E, 0x01 }, { 0x74, 0x00 }, { 0xEF, 0x00 },
	{ 0x41, 0xFF }, { 0x42, 0x01 },
};

static const struct reg_sequence paj7620_suspend_regs[] = {
	{ PAJ7620_REG_BANK_SEL, 0x00 },
	{ PAJ7620_REG_INT_EN1, 0x00 },
	{ PAJ7620_REG_INT_EN2, 0x00 },
	{ PAJ7620_REG_BANK_SEL, 0x01 },
	{ PAJ7620_REG_TG_ENABLE, 0x00 },
	{ PAJ7620_REG_BANK_SEL, 0x00 },
	{ PAJ7620_REG_SUSPEND_CMD, 0x01 },
};

static void paj7620_report_keys(struct paj7620_data *data, unsigned int gesture)
{
	unsigned int key;
	int i;

	for (i = 0; i < PAJ_MAX_GESTURES; i++) {
		if (gesture & paj7620_gesture_bits[i]) {
			scoped_guard(spinlock_irqsave, &data->idev->event_lock)
				key = data->keymap[i];

			input_report_key(data->idev, key, 1);
			input_sync(data->idev);
			input_report_key(data->idev, key, 0);
			input_sync(data->idev);
		}
	}
}

static irqreturn_t paj7620_irq_thread(int irq, void *ptr)
{
	struct paj7620_data *data = ptr;
	unsigned int g1, g2;
	int error;

	error = regmap_write(data->regmap, PAJ7620_REG_BANK_SEL, 0x00);
	if (error)
		return IRQ_NONE;

	error = regmap_read(data->regmap, PAJ7620_REG_GES_RESULT1, &g1);
	if (error)
		return IRQ_NONE;

	error = regmap_read(data->regmap, PAJ7620_REG_GES_RESULT2, &g2);
	if (error)
		return IRQ_NONE;

	if (g1 || g2)
		paj7620_report_keys(data, (g2 << 8) | g1);

	return IRQ_HANDLED;
}

static int paj7620_wake_and_check_id(struct paj7620_data *data)
{
	unsigned int id_l = 0, id_h = 0;
	u16 part_id;
	int error, ret;

	/* Stabilization delay after enabling regulators */
	usleep_range(1000, 2000);

	/*
	 * Initial I2C accesses after power-on or suspend may NACK while
	 * the internal oscillator wakes up; retry until Bank 0 responds.
	 */
	error = read_poll_timeout(regmap_write, ret, ret == 0,
				  1000, 15000, false,
				  data->regmap, PAJ7620_REG_BANK_SEL, 0x00);
	if (error) {
		dev_err(&data->client->dev, "Sensor wake-up failed (%d)\n", ret);
		return ret;
	}

	error = read_poll_timeout(regmap_read, ret,
				  ret == 0 && id_l == (PAJ7620_PART_ID & 0xff),
				  1000, 15000, false,
				  data->regmap, PAJ7620_REG_PART_ID_L, &id_l);
	if (error) {
		dev_err(&data->client->dev,
			"Failed to read part ID low (%d, 0x%02x)\n", ret, id_l);
		return ret ? ret : error;
	}

	error = regmap_read(data->regmap, PAJ7620_REG_PART_ID_H, &id_h);
	if (error)
		return error;

	part_id = (id_h << 8) | id_l;
	if (part_id != PAJ7620_PART_ID) {
		dev_err(&data->client->dev,
			"Unexpected part ID: 0x%04x\n", part_id);
		return -ENODEV;
	}

	return 0;
}

static void paj7620_power_off(struct paj7620_data *data)
{
	int error;

	error = regmap_multi_reg_write(data->regmap, paj7620_suspend_regs,
				       ARRAY_SIZE(paj7620_suspend_regs));
	if (error)
		dev_warn(&data->client->dev,
			 "Failed to write suspend registers (%d)\n", error);

	regulator_bulk_disable(ARRAY_SIZE(data->supplies), data->supplies);
}

static int paj7620_power_on(struct paj7620_data *data)
{
	unsigned int dummy;
	int error;

	error = regulator_bulk_enable(ARRAY_SIZE(data->supplies), data->supplies);
	if (error)
		return error;

	error = paj7620_wake_and_check_id(data);
	if (error) {
		regulator_bulk_disable(ARRAY_SIZE(data->supplies), data->supplies);
		return error;
	}

	error = regmap_multi_reg_write(data->regmap, init_register,
				       ARRAY_SIZE(init_register));
	if (error) {
		dev_err(&data->client->dev,
			"Init register write failed (%d)\n", error);
		goto err_power_off;
	}

	error = regmap_multi_reg_write(data->regmap, init_gesture_array,
				       ARRAY_SIZE(init_gesture_array));
	if (error) {
		dev_err(&data->client->dev,
			"Gesture register write failed (%d)\n", error);
		goto err_power_off;
	}

	/* Clear any stale latched gesture flags so edge-triggered IRQs fire */
	error = regmap_read(data->regmap, PAJ7620_REG_GES_RESULT1, &dummy);
	if (error)
		goto err_power_off;

	error = regmap_read(data->regmap, PAJ7620_REG_GES_RESULT2, &dummy);
	if (error)
		goto err_power_off;

	return 0;

err_power_off:
	paj7620_power_off(data);
	return error;
}

static int paj7620_input_open(struct input_dev *idev)
{
	struct paj7620_data *data = input_get_drvdata(idev);
	int error;

	error = paj7620_power_on(data);
	if (error)
		return error;

	data->powered = true;
	enable_irq(data->client->irq);

	return 0;
}

static void paj7620_input_close(struct input_dev *idev)
{
	struct paj7620_data *data = input_get_drvdata(idev);

	if (data->powered) {
		disable_irq(data->client->irq);
		paj7620_power_off(data);
		data->powered = false;
	}
}

static int paj7620_suspend(struct device *dev)
{
	struct paj7620_data *data = dev_get_drvdata(dev);
	struct input_dev *idev = data->idev;

	guard(mutex)(&idev->mutex);

	if (data->powered) {
		disable_irq(data->client->irq);
		paj7620_power_off(data);
		data->powered = false;
	}

	return 0;
}

static int paj7620_resume(struct device *dev)
{
	struct paj7620_data *data = dev_get_drvdata(dev);
	struct input_dev *idev = data->idev;
	int error;

	guard(mutex)(&idev->mutex);

	if (input_device_enabled(idev) && !data->powered) {
		error = paj7620_power_on(data);
		if (error)
			return error;

		data->powered = true;
		enable_irq(data->client->irq);
	}

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(paj7620_pm_ops, paj7620_suspend, paj7620_resume);

static const struct regmap_config paj7620_reg_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xEF,
};

static int paj7620_probe(struct i2c_client *client)
{
	struct paj7620_data *data;
	int error, i;

	if (client->irq <= 0)
		return dev_err_probe(&client->dev, -EINVAL, "Missing IRQ\n");

	data = devm_kzalloc(&client->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;
	i2c_set_clientdata(client, data);

	data->supplies[0].supply = "vdd";
	data->supplies[1].supply = "vbus";
	data->supplies[2].supply = "vled";

	error = devm_regulator_bulk_get(&client->dev, ARRAY_SIZE(data->supplies),
					data->supplies);
	if (error)
		return dev_err_probe(&client->dev, error, "Failed to get regulators\n");

	error = device_property_read_u32_array(&client->dev, "linux,keycodes",
					       data->keymap, ARRAY_SIZE(data->keymap));
	if (error == -EINVAL)
		memcpy(data->keymap, paj7620_default_keymap, sizeof(data->keymap));
	else if (error)
		return dev_err_probe(&client->dev, error, "Invalid linux,keycodes\n");

	data->regmap = devm_regmap_init_i2c(client, &paj7620_reg_config);
	if (IS_ERR(data->regmap))
		return PTR_ERR(data->regmap);

	/* Power on briefly to verify the 16-bit part ID, then power down */
	error = regulator_bulk_enable(ARRAY_SIZE(data->supplies), data->supplies);
	if (error)
		return dev_err_probe(&client->dev, error, "Failed to enable regulators\n");

	error = paj7620_wake_and_check_id(data);
	if (error) {
		regulator_bulk_disable(ARRAY_SIZE(data->supplies), data->supplies);
		return dev_err_probe(&client->dev, error, "Failed to detect sensor\n");
	}
	paj7620_power_off(data);
	data->idev = devm_input_allocate_device(&client->dev);

	if (!data->idev)
		return -ENOMEM;

	data->idev->name = "PAJ7620 Gesture Sensor";
	data->idev->id.bustype = BUS_I2C;
	data->idev->open = paj7620_input_open;
	data->idev->close = paj7620_input_close;
	data->idev->keycode = data->keymap;
	data->idev->keycodemax = ARRAY_SIZE(data->keymap);
	data->idev->keycodesize = sizeof(u32);

	for (i = 0; i < ARRAY_SIZE(data->keymap); i++)
		input_set_capability(data->idev, EV_KEY, data->keymap[i]);

	input_set_drvdata(data->idev, data);
	error = devm_request_threaded_irq(&client->dev, client->irq,
			NULL, paj7620_irq_thread,
			IRQF_ONESHOT | IRQF_NO_AUTOEN,
			"paj7620", data);

	if (error)
		return dev_err_probe(&client->dev, error, "Failed to request IRQ\n");

	error = input_register_device(data->idev);

	if (error)
		return error;

	return 0;
}

static const struct of_device_id paj7620_of_match[] = {
	{ .compatible = "pixart,paj7620" },
	{ }
};

MODULE_DEVICE_TABLE(of, paj7620_of_match);

static struct i2c_driver paj7620_driver = {
	.driver = {
		.name = "paj7620",
		.of_match_table = paj7620_of_match,
		.pm = pm_sleep_ptr(&paj7620_pm_ops),
	},
	.probe = paj7620_probe,
};

module_i2c_driver(paj7620_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Harpreet Saini sainiharpreet29@yahoo.com");
MODULE_DESCRIPTION("PAJ7620 Gesture Input Driver");
