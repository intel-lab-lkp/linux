// SPDX-License-Identifier: GPL-2.0
/*
 * STMicroelectronics FTM5 (FingerTip) touchscreen driver
 *
 * The FTM5 firmware generation uses a different command set than the FTM4
 * controllers handled by stmfts.c: hardware registers are accessed through
 * the 0xFA command, scanning is started with 0xA0 <mode> <settings> and
 * touch events are fixed size 8 byte records that are pulled out with 0x86.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#define FTS5_CMD_HW_REG			0xfa
#define FTS5_CMD_SCAN_MODE		0xa0
#define FTS5_CMD_READ_EVENTS		0x86

#define FTS5_REG_CHIP_ID		0x20000000
#define FTS5_REG_SYSTEM_RESET		0x20000024
#define FTS5_SYSTEM_RESET		0x81

#define FTS5_EVENT_SIZE			8
#define FTS5_FIFO_DEPTH			32

#define FTS5_SCAN_MODE_ACTIVE		0x00
#define FTS5_SCAN_MODE_LOW_POWER	0x01
#define FTS5_SCAN_MULTI_TOUCH		BIT(0)

/* the upper nibble of the first event byte selects the event class */
#define FTS5_EVENT_ID(ev)		((ev)[0] & 0xf0)
#define FTS5_EVENT_ID_READY		0x00
#define FTS5_EVENT_ID_ENTER		0x10
#define FTS5_EVENT_ID_MOTION		0x20
#define FTS5_EVENT_ID_LEAVE		0x30
#define FTS5_EVENT_ID_ERROR		0xf0

#define FTS5_MAX_CONTACTS		10

struct fts5_data {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct regulator_bulk_data supplies[2];
	u8 *buf;
	unsigned long contacts;
	bool ready;
	struct delayed_work poll;
};

static int fts5_i2c_write(struct fts5_data *ts, const u8 *data, int len)
{
	struct i2c_msg msg = {
		.addr = ts->client->addr,
		.len = len,
		.buf = (u8 *)data,
	};

	if (i2c_transfer(ts->client->adapter, &msg, 1) != 1)
		return -EIO;

	return 0;
}

static int fts5_i2c_wr_rd(struct fts5_data *ts, const u8 *wbuf, int wlen,
			  u8 *rbuf, int rlen)
{
	struct i2c_msg msg[2] = {
		{
			.addr = ts->client->addr,
			.len = wlen,
			.buf = (u8 *)wbuf,
		}, {
			.addr = ts->client->addr,
			.flags = I2C_M_RD,
			.len = rlen,
			.buf = rbuf,
		},
	};

	if (i2c_transfer(ts->client->adapter, msg, 2) != 2)
		return -EIO;

	return 0;
}

static int fts5_reg_read(struct fts5_data *ts, u32 reg, u8 *val, int len)
{
	u8 cmd[5] = {
		FTS5_CMD_HW_REG,
		(u8)(reg >> 24),
		(u8)(reg >> 16),
		(u8)(reg >> 8),
		(u8)reg,
	};

	return fts5_i2c_wr_rd(ts, cmd, sizeof(cmd), val, len);
}

static int fts5_reg_write(struct fts5_data *ts, u32 reg, u8 val)
{
	u8 cmd[6] = {
		FTS5_CMD_HW_REG,
		(u8)(reg >> 24),
		(u8)(reg >> 16),
		(u8)(reg >> 8),
		(u8)reg,
		val,
	};

	return fts5_i2c_write(ts, cmd, sizeof(cmd));
}

static int fts5_read_events(struct fts5_data *ts, u8 *buf, int count)
{
	u8 cmd = FTS5_CMD_READ_EVENTS;

	return fts5_i2c_wr_rd(ts, &cmd, 1, buf, FTS5_EVENT_SIZE * count);
}

static int fts5_scan_mode(struct fts5_data *ts, u8 mode, u8 settings)
{
	/* select the FTM5 system command page */
	const u8 page[7] = {
		FTS5_CMD_HW_REG, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00,
	};
	u8 scan[3] = { FTS5_CMD_SCAN_MODE, mode, settings };
	int ret;

	ret = fts5_i2c_write(ts, page, sizeof(page));
	if (ret)
		return ret;

	return fts5_i2c_write(ts, scan, sizeof(scan));
}

static void fts5_report_contact(struct fts5_data *ts, const u8 *ev, bool down)
{
	struct input_dev *input = ts->input;
	unsigned int slot = ev[1] >> 4;
	unsigned int x = (((int)ev[3] & 0x0f) << 8) | ev[2];
	unsigned int y = ((int)ev[4] << 4) | ((ev[3] & 0xf0) >> 4);
	unsigned int pressure = ev[5] ? ev[5] : 1;
	unsigned int major = ((ev[0] & 0x0c) << 2) | (ev[6] >> 4);
	unsigned int minor = ((ev[7] & 0xc0) >> 2) | (ev[6] & 0x0f);

	if (slot >= FTS5_MAX_CONTACTS)
		return;

	if (ts->prop.max_x)
		x = clamp_val(x, 0, ts->prop.max_x);
	if (ts->prop.max_y)
		y = clamp_val(y, 0, ts->prop.max_y);

	input_mt_slot(input, slot);

	if (down) {
		__set_bit(slot, &ts->contacts);
		input_mt_report_slot_state(input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(input, &ts->prop, x, y, true);
		input_report_abs(input, ABS_MT_PRESSURE, pressure);
		input_report_abs(input, ABS_MT_TOUCH_MAJOR, major);
		input_report_abs(input, ABS_MT_TOUCH_MINOR, minor);
		input_report_key(input, BTN_TOUCH, 1);
	} else {
		__clear_bit(slot, &ts->contacts);
		input_mt_report_slot_state(input, MT_TOOL_FINGER, false);
		if (!ts->contacts)
			input_report_key(input, BTN_TOUCH, 0);
	}
}

static void fts5_handle_event(struct fts5_data *ts, const u8 *ev)
{
	switch (FTS5_EVENT_ID(ev)) {
	case FTS5_EVENT_ID_ENTER:
	case FTS5_EVENT_ID_MOTION:
		fts5_report_contact(ts, ev, true);
		break;
	case FTS5_EVENT_ID_LEAVE:
		fts5_report_contact(ts, ev, false);
		break;
	case FTS5_EVENT_ID_ERROR:
		dev_warn_ratelimited(&ts->client->dev, "firmware error %*ph\n",
				     6, ev + 1);
		break;
	default:
		break;
	}
}

static int fts5_drain(struct fts5_data *ts)
{
	int count = 0;
	int i, ret;

	for (i = 0; i < 2 * FTS5_FIFO_DEPTH; i++) {
		ret = fts5_read_events(ts, ts->buf, 1);
		if (ret) {
			dev_warn_ratelimited(&ts->client->dev, "read events: %d\n",
					     ret);
			break;
		}

		if (!FTS5_EVENT_ID(ts->buf))
			break;

		fts5_handle_event(ts, ts->buf);
		count++;
	}

	if (count)
		input_sync(ts->input);

	return count;
}

/*
 * The controller drives nIRQ low while its FIFO is not empty, so a missed
 * edge silences the panel until the next event.  Empty the FIFO from a slow
 * workqueue as well, which keeps the line moving regardless of the IRQ state.
 */
static void fts5_poll(struct work_struct *work)
{
	struct fts5_data *ts = container_of(to_delayed_work(work),
					    struct fts5_data, poll);

	if (ts->ready)
		fts5_drain(ts);

	schedule_delayed_work(&ts->poll, msecs_to_jiffies(100));
}

static irqreturn_t fts5_irq(int irq, void *data)
{
	struct fts5_data *ts = data;

	if (ts->ready)
		fts5_drain(ts);

	return IRQ_HANDLED;
}

static int fts5_startup(struct fts5_data *ts)
{
	struct device *dev = &ts->client->dev;
	u8 id[4];
	int ret, i;

	ret = fts5_reg_read(ts, FTS5_REG_CHIP_ID, id, sizeof(id));
	if (ret)
		return ret;

	dev_dbg(dev, "chip id %*ph\n", 4, id);

	ret = fts5_reg_write(ts, FTS5_REG_SYSTEM_RESET, FTS5_SYSTEM_RESET);
	if (ret)
		return ret;

	msleep(150);

	/*
	 * A freshly reset controller reports CONTROLLER_READY; firmware that is
	 * already running does not, so a timeout is not fatal.
	 */
	for (i = 0; i < 20; i++) {
		ret = fts5_read_events(ts, ts->buf, 1);
		if (!ret && FTS5_EVENT_ID(ts->buf) == FTS5_EVENT_ID_READY)
			break;

		msleep(20);
	}

	if (i == 20)
		dev_dbg(dev, "no CONTROLLER_READY event\n");

	return fts5_scan_mode(ts, FTS5_SCAN_MODE_ACTIVE, FTS5_SCAN_MULTI_TOUCH);
}

static void fts5_release_contacts(struct fts5_data *ts)
{
	int i;

	for (i = 0; i < FTS5_MAX_CONTACTS; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}

	input_report_key(ts->input, BTN_TOUCH, 0);
	input_sync(ts->input);
	ts->contacts = 0;
}

static int fts5_suspend(struct device *dev)
{
	struct fts5_data *ts = dev_get_drvdata(dev);
	int ret;

	if (!ts)
		return 0;

	ts->ready = false;
	disable_irq(ts->client->irq);
	cancel_delayed_work_sync(&ts->poll);
	fts5_release_contacts(ts);

	ret = fts5_scan_mode(ts, FTS5_SCAN_MODE_LOW_POWER, 0);
	if (ret)
		dev_warn(dev, "failed to stop scanning: %d\n", ret);

	return 0;
}

static int fts5_resume(struct device *dev)
{
	struct fts5_data *ts = dev_get_drvdata(dev);
	int ret;

	if (!ts)
		return 0;

	ret = fts5_startup(ts);
	if (ret)
		dev_err(dev, "failed to resume: %d\n", ret);

	ts->ready = !ret;
	fts5_drain(ts);
	enable_irq(ts->client->irq);
	schedule_delayed_work(&ts->poll, msecs_to_jiffies(100));

	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(fts5_pm_ops, fts5_suspend, fts5_resume);

static void fts5_power_off(void *data)
{
	struct fts5_data *ts = data;

	regulator_bulk_disable(ARRAY_SIZE(ts->supplies), ts->supplies);
}

static void fts5_remove(struct i2c_client *client)
{
	struct fts5_data *ts = i2c_get_clientdata(client);

	ts->ready = false;
	cancel_delayed_work_sync(&ts->poll);
	fts5_release_contacts(ts);
}

static int fts5_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct fts5_data *ts;
	struct input_dev *input;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	ts->buf = devm_kzalloc(dev, FTS5_EVENT_SIZE * FTS5_FIFO_DEPTH,
			       GFP_KERNEL);
	if (!ts->buf)
		return -ENOMEM;

	ts->supplies[0].supply = "avdd";
	ts->supplies[1].supply = "vdd";

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ts->supplies),
				      ts->supplies);
	if (ret)
		return ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ts->supplies), ts->supplies);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, fts5_power_off, ts);
	if (ret)
		return ret;

	/* let the rails settle before the controller is talked to */
	msleep(20);

	ret = fts5_startup(ts);
	if (ret) {
		dev_err(dev, "failed to start: %d\n", ret);
		return ret;
	}

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	input->name = "STMicroelectronics FTM5 Touchscreen";
	input->id.bustype = BUS_I2C;

	/*
	 * Declare the multi-touch axes before parsing, touchscreen_parse_properties()
	 * only fills in the limits that the device tree provides.
	 */
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 0, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 0, 0, 0);
	touchscreen_parse_properties(input, true, &ts->prop);

	input_set_abs_params(input, ABS_MT_PRESSURE, 0, 255, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_capability(input, EV_KEY, BTN_TOUCH);

	ret = input_mt_init_slots(input, FTS5_MAX_CONTACTS, INPUT_MT_DIRECT);
	if (ret)
		return ret;

	ret = input_register_device(input);
	if (ret)
		return ret;

	ts->input = input;

	/*
	 * The trigger type comes from the device tree, so request the
	 * interrupt without IRQF_TRIGGER_* flags.
	 */
	ret = devm_request_threaded_irq(dev, client->irq, NULL, fts5_irq,
					IRQF_ONESHOT, dev_name(dev), ts);
	if (ret) {
		dev_err(dev, "failed to request irq %d: %d\n", client->irq, ret);
		return ret;
	}

	INIT_DELAYED_WORK(&ts->poll, fts5_poll);
	schedule_delayed_work(&ts->poll, msecs_to_jiffies(100));
	ts->ready = true;

	i2c_set_clientdata(client, ts);

	return 0;
}

static const struct of_device_id fts5_of_match[] = {
	{ .compatible = "st,fts" },
	{ }
};
MODULE_DEVICE_TABLE(of, fts5_of_match);

static const struct i2c_device_id fts5_id[] = {
	{ "fts5_touch" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fts5_id);

static struct i2c_driver fts5_driver = {
	.driver = {
		.name = "fts5_touch",
		.of_match_table = fts5_of_match,
		.pm = pm_sleep_ptr(&fts5_pm_ops),
	},
	.probe = fts5_probe,
	.remove = fts5_remove,
	.id_table = fts5_id,
};
module_i2c_driver(fts5_driver);

MODULE_DESCRIPTION("STMicroelectronics FTM5 touchscreen driver");
MODULE_LICENSE("GPL");
