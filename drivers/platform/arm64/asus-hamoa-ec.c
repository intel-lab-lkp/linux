// SPDX-License-Identifier: GPL-2.0-only
/*
 * Embedded Controller driver for the ASUS Zenbook A14 with a Snapdragon X1
 * (UX3407QA).
 *
 * The EC is an ITE chip with ASUS firmware. It has a single I2C interface at
 * 0x5b, the same one as the custom ASUS interface on the Snapdragon X2 models
 * (see asus-glymur-ec.c, which this driver is based on). The Qualcomm derived
 * interface at 0x76 of the X2 models does not exist here.
 *
 * Registers are read and written in pages: write the page and the register
 * to 0x10, then read or write the data byte at 0x11. Commands go through a
 * mailbox on page 0xc4, the same way the ACPI tables of the laptop do it.
 */

#include <linux/cleanup.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/leds.h>
#include <linux/lockdep.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>

#define ASUS_EC_REQ_REG			0x10
#define ASUS_EC_RESP_REG		0x11

#define ASUS_EC_PAGE_MAILBOX		0xc4
 #define ASUS_EC_MBOX_REG_CMD		0x30
 #define ASUS_EC_MBOX_REG_SUBCMD	0x31
 #define ASUS_EC_MBOX_REG_DATA		0x32

#define ASUS_EC_MBOX_CMD_KBD		0x01
 #define ASUS_EC_MBOX_SUBCMD_KBD_EN	0x81
  #define ASUS_EC_MBOX_DATA_KBD_EN	0x04
 #define ASUS_EC_MBOX_SUBCMD_KBD_LVL	0x87

#define ASUS_EC_KBD_MAX_BRIGHTNESS	3

static const u8 asus_ec_kbd_levels[] = {
	[0] = 0x00,
	[1] = 0x55,
	[2] = 0xaa,
	[3] = 0xff,
};

struct asus_ec {
	struct i2c_client *client;
	/* Serializes all EC access, a mailbox command takes several transfers */
	struct mutex lock;
	struct led_classdev kbd_led;
	struct input_handler kbd_handler;
};

static int asus_ec_readb(struct asus_ec *ec, u8 page, u8 reg, u8 *out)
{
	u8 sel[2] = { page, reg };
	int ret;

	lockdep_assert_held(&ec->lock);

	ret = i2c_smbus_write_i2c_block_data(ec->client, ASUS_EC_REQ_REG,
					     sizeof(sel), sel);
	if (ret < 0)
		return ret;

	ret = i2c_smbus_read_byte_data(ec->client, ASUS_EC_RESP_REG);
	if (ret < 0)
		return ret;

	*out = ret;

	return 0;
}

static int asus_ec_writeb(struct asus_ec *ec, u8 page, u8 reg, u8 data)
{
	u8 sel[2] = { page, reg };
	int ret;

	lockdep_assert_held(&ec->lock);

	ret = i2c_smbus_write_i2c_block_data(ec->client, ASUS_EC_REQ_REG,
					     sizeof(sel), sel);
	if (ret < 0)
		return ret;

	return i2c_smbus_write_byte_data(ec->client, ASUS_EC_RESP_REG, data);
}

static int asus_ec_wait_mailbox(struct asus_ec *ec)
{
	int ret, tries;
	u8 status;

	lockdep_assert_held(&ec->lock);

	for (tries = 5; tries > 0; tries--) {
		ret = asus_ec_readb(ec, ASUS_EC_PAGE_MAILBOX,
				    ASUS_EC_MBOX_REG_CMD, &status);
		if (ret < 0)
			return ret;
		if (!status)
			return 0;
		usleep_range(5000, 6000);
	}

	return -ETIMEDOUT;
}

static int asus_ec_mailbox_write(struct asus_ec *ec, u8 cmd, u8 sub, u8 data)
{
	int ret;

	lockdep_assert_held(&ec->lock);

	ret = asus_ec_wait_mailbox(ec);
	if (ret < 0)
		return ret == -ETIMEDOUT ? -EBUSY : ret;

	ret = asus_ec_writeb(ec, ASUS_EC_PAGE_MAILBOX, ASUS_EC_MBOX_REG_SUBCMD, sub);
	if (ret < 0)
		return ret;

	ret = asus_ec_writeb(ec, ASUS_EC_PAGE_MAILBOX, ASUS_EC_MBOX_REG_DATA, data);
	if (ret < 0)
		return ret;

	ret = asus_ec_writeb(ec, ASUS_EC_PAGE_MAILBOX, ASUS_EC_MBOX_REG_CMD, cmd);
	if (ret < 0)
		return ret;

	return asus_ec_wait_mailbox(ec);
}

static int asus_ec_kbd_led_set(struct led_classdev *led,
			       enum led_brightness brightness)
{
	struct asus_ec *ec = container_of(led, struct asus_ec, kbd_led);
	int ret;

	if (brightness > ASUS_EC_KBD_MAX_BRIGHTNESS)
		brightness = ASUS_EC_KBD_MAX_BRIGHTNESS;

	guard(mutex)(&ec->lock);

	/* Take the backlight over from the HID side of the EC */
	ret = asus_ec_mailbox_write(ec, ASUS_EC_MBOX_CMD_KBD,
				    ASUS_EC_MBOX_SUBCMD_KBD_EN,
				    ASUS_EC_MBOX_DATA_KBD_EN);
	if (ret < 0)
		return ret;

	return asus_ec_mailbox_write(ec, ASUS_EC_MBOX_CMD_KBD,
				     ASUS_EC_MBOX_SUBCMD_KBD_LVL,
				     asus_ec_kbd_levels[brightness]);
}

/*
 * The backlight key comes from the HID keyboard, not from the EC. Watch for
 * it on the input devices, go one level up and from the highest back to off,
 * and keep the key from userspace, so it does not toggle the light as well.
 */
static bool asus_ec_kbd_filter(struct input_handle *handle, unsigned int type,
			       unsigned int code, int value)
{
	struct asus_ec *ec = handle->private;
	struct led_classdev *led = &ec->kbd_led;
	unsigned int level;

	if (type != EV_KEY || code != KEY_KBDILLUMTOGGLE)
		return false;

	if (value == 1) {
		level = (led->brightness + 1) % (led->max_brightness + 1);
		led_set_brightness(led, level);
		led_classdev_notify_brightness_hw_changed(led, level);
	}

	return true;
}

static int asus_ec_kbd_connect(struct input_handler *handler,
			       struct input_dev *dev,
			       const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	handle = kzalloc_obj(*handle, GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = handler->name;
	handle->private = container_of(handler, struct asus_ec, kbd_handler);

	ret = input_register_handle(handle);
	if (ret)
		goto err_free;

	ret = input_open_device(handle);
	if (ret)
		goto err_unregister;

	return 0;

err_unregister:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return ret;
}

static void asus_ec_kbd_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id asus_ec_kbd_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_KEYBIT,
		.evbit = { BIT_MASK(EV_KEY) },
		.keybit = { [BIT_WORD(KEY_KBDILLUMTOGGLE)] = BIT_MASK(KEY_KBDILLUMTOGGLE) },
	},
	{}
};

static void asus_ec_kbd_handler_unregister(void *data)
{
	input_unregister_handler(data);
}

static int asus_ec_kbd_handler_register(struct device *dev, struct asus_ec *ec)
{
	int ret;

	ec->kbd_handler.filter = asus_ec_kbd_filter;
	ec->kbd_handler.connect = asus_ec_kbd_connect;
	ec->kbd_handler.disconnect = asus_ec_kbd_disconnect;
	ec->kbd_handler.name = "asus-hamoa-ec";
	ec->kbd_handler.id_table = asus_ec_kbd_ids;

	ret = input_register_handler(&ec->kbd_handler);
	if (ret)
		return ret;

	return devm_add_action_or_reset(dev, asus_ec_kbd_handler_unregister,
					&ec->kbd_handler);
}

static int asus_hamoa_ec_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct asus_ec *ec;
	int ret;

	ec = devm_kzalloc_obj(dev, *ec);
	if (!ec)
		return -ENOMEM;

	ec->client = client;
	i2c_set_clientdata(client, ec);

	ret = devm_mutex_init(dev, &ec->lock);
	if (ret)
		return ret;

	/* Make sure the EC answers before registering anything */
	scoped_guard(mutex, &ec->lock)
		ret = asus_ec_wait_mailbox(ec);
	if (ret < 0)
		return dev_err_probe(dev, ret, "EC mailbox not ready\n");

	ec->kbd_led.name = "asus::kbd_backlight";
	ec->kbd_led.max_brightness = ASUS_EC_KBD_MAX_BRIGHTNESS;
	ec->kbd_led.brightness_set_blocking = asus_ec_kbd_led_set;
	ec->kbd_led.flags = LED_CORE_SUSPENDRESUME | LED_BRIGHT_HW_CHANGED;

	ret = devm_led_classdev_register(dev, &ec->kbd_led);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register keyboard LED\n");

	ret = asus_ec_kbd_handler_register(dev, ec);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to watch the backlight key\n");

	return 0;
}

static const struct of_device_id asus_hamoa_ec_of_match[] = {
	{ .compatible = "asus,zenbook-a14-ux3407qa-ec" },
	{}
};
MODULE_DEVICE_TABLE(of, asus_hamoa_ec_of_match);

static const struct i2c_device_id asus_hamoa_ec_id[] = {
	{ "asus-hamoa-ec" },
	{}
};
MODULE_DEVICE_TABLE(i2c, asus_hamoa_ec_id);

static struct i2c_driver asus_hamoa_ec_driver = {
	.driver = {
		.name = "asus-hamoa-ec",
		.of_match_table = asus_hamoa_ec_of_match,
	},
	.probe = asus_hamoa_ec_probe,
	.id_table = asus_hamoa_ec_id,
};
module_i2c_driver(asus_hamoa_ec_driver);

MODULE_AUTHOR("Alexandru Marc Serdeliuc");
MODULE_DESCRIPTION("ASUS Zenbook A14 (Snapdragon X1) Embedded Controller driver");
MODULE_LICENSE("GPL");
