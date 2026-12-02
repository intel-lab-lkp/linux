// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Novatek NVT touchscreen controller - bus independent core
 *
 * The controllers this driver supports expose a flat register space and one
 * touch event packet format; the bus attachments only provide the register
 * read framing.
 *
 * Copyright (c) 2023 Hans de Goede <hdegoede@redhat.com>
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/input/mt.h>
#include <linux/module.h>
#include <linux/property.h>

#include <linux/unaligned.h>

#include "novatek-nvt-ts.h"

static const int nvt_ts_irq_type[4] = {
	IRQF_TRIGGER_RISING,
	IRQF_TRIGGER_FALLING,
	IRQF_TRIGGER_LOW,
	IRQF_TRIGGER_HIGH
};

static int nvt_ts_read_data(struct nvt_ts_data *data, u8 reg, u8 *buf, size_t count)
{
	return data->bus_ops->read(data, reg, buf, count);
}

/*
 * NT11205/NT36672A packet: one record per touch slot, 6 bytes each, 12 bit
 * coordinates packed as x = b[1] << 4 | b[3] >> 4, y = b[2] << 4 | b[3] & 0xf.
 */
static int nvt_ts_report_nt11205(struct nvt_ts_data *data)
{
	struct device *dev = data->dev;
	int i, error, slot, x, y;
	bool active;
	u8 *touch;

	error = nvt_ts_read_data(data, NVT_TS_TOUCH_START, data->buf,
				 data->max_touches * NVT_TS_TOUCH_SIZE);
	if (error)
		return error;

	for (i = 0; i < data->max_touches; i++) {
		touch = &data->buf[i * NVT_TS_TOUCH_SIZE];

		if (touch[0] == NVT_TS_TOUCH_INVALID)
			continue;

		slot = touch[0] >> NVT_TS_TOUCH_SLOT_SHIFT;
		if (slot < 1 || slot > data->max_touches) {
			dev_warn(dev, "slot %d out of range, ignoring\n", slot);
			continue;
		}

		switch (touch[0] & NVT_TS_TOUCH_TYPE_MASK) {
		case NVT_TS_TOUCH_NEW:
		case NVT_TS_TOUCH_UPDATE:
			active = true;
			break;
		case NVT_TS_TOUCH_RELEASE:
			active = false;
			break;
		default:
			dev_warn(dev, "slot %d unknown state %d\n", slot, touch[0] & 7);
			continue;
		}

		slot--;
		x = (touch[1] << 4) | (touch[3] >> 4);
		y = (touch[2] << 4) | (touch[3] & 0x0f);

		input_mt_slot(data->input, slot);
		input_mt_report_slot_state(data->input, MT_TOOL_FINGER, active);
		touchscreen_report_pos(data->input, &data->prop, x, y, true);
	}

	input_mt_sync_frame(data->input);
	input_sync(data->input);

	return 0;
}

/*
 * NT36xxx checksum: the byte at NVT_TS_NT36XXX_CHECKSUM is the two's
 * complement of the sum of the first 64 bytes of the report.
 */
static bool nvt_ts_nt36xxx_checksum_ok(const u8 *buf)
{
	u8 sum = 0;
	int i;

	for (i = 0; i < NVT_TS_NT36XXX_CHECKSUM; i++)
		sum += buf[i];

	return (u8)(~sum + 1) == buf[NVT_TS_NT36XXX_CHECKSUM];
}

/*
 * NT36xxx packet: 6 byte touch records at the start of the report with the
 * checksum at offset 64, coordinates are 16 bit big endian and b[5] carries
 * the width.
 */
static int nvt_ts_report_nt36xxx(struct nvt_ts_data *data)
{
	struct device *dev = data->dev;
	int i, error;

	error = nvt_ts_read_data(data, NVT_TS_TOUCH_START, data->buf,
				 NVT_TS_NT36XXX_PACKET_SIZE);
	if (error)
		return error;

	if (!nvt_ts_nt36xxx_checksum_ok(data->buf)) {
		dev_dbg(dev, "bad touch packet checksum\n");
		return -EIO;
	}

	for (i = 0; i < data->max_touches; i++) {
		const u8 *touch = &data->buf[i * NVT_TS_TOUCH_SIZE];
		u8 state = FIELD_GET(NVT_TS_TOUCH_TYPE_MASK, touch[0]);
		unsigned int id = (touch[0] >> NVT_TS_TOUCH_SLOT_SHIFT) - 1;
		unsigned int x, y, width;

		if (state != NVT_TS_TOUCH_NEW && state != NVT_TS_TOUCH_UPDATE)
			continue;
		if (id >= data->max_touches)
			continue;

		x = get_unaligned_be16(&touch[1]);
		y = get_unaligned_be16(&touch[3]);
		width = touch[5] ?: 1;

		input_mt_slot(data->input, id);
		input_mt_report_slot_state(data->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(data->input, &data->prop, x, y, true);
		input_report_abs(data->input, ABS_MT_TOUCH_MAJOR, width);
	}

	input_mt_sync_frame(data->input);
	input_sync(data->input);

	return 0;
}

static irqreturn_t nvt_ts_irq(int irq, void *dev_id)
{
	struct nvt_ts_data *data = dev_id;

	data->chip->report_touches(data);

	return IRQ_HANDLED;
}

static int nvt_ts_start(struct input_dev *dev)
{
	struct nvt_ts_data *data = input_get_drvdata(dev);
	int error;

	error = regulator_bulk_enable(ARRAY_SIZE(data->regulators), data->regulators);
	if (error) {
		dev_err(data->dev, "failed to enable regulators\n");
		return error;
	}

	enable_irq(data->irq);
	gpiod_set_value_cansleep(data->reset_gpio, 0);

	return 0;
}

static void nvt_ts_stop(struct input_dev *dev)
{
	struct nvt_ts_data *data = input_get_drvdata(dev);

	disable_irq(data->irq);
	gpiod_set_value_cansleep(data->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(data->regulators), data->regulators);
}

int nvt_ts_suspend(struct device *dev)
{
	struct nvt_ts_data *data = dev_get_drvdata(dev);

	guard(mutex)(&data->input->mutex);

	if (input_device_enabled(data->input))
		nvt_ts_stop(data->input);

	return 0;
}
EXPORT_SYMBOL_GPL(nvt_ts_suspend);

int nvt_ts_resume(struct device *dev)
{
	struct nvt_ts_data *data = dev_get_drvdata(dev);

	guard(mutex)(&data->input->mutex);

	if (input_device_enabled(data->input))
		nvt_ts_start(data->input);

	return 0;
}
EXPORT_SYMBOL_GPL(nvt_ts_resume);

int nvt_ts_probe(struct device *dev, const struct nvt_ts_bus_ops *bus_ops,
		 const struct nvt_ts_chip_data *chip, int irq,
		 unsigned int bustype, const char *name)
{
	unsigned long irq_flags;
	int error, width, height, irq_type;
	struct nvt_ts_data *data;
	struct input_dev *input;

	if (!irq) {
		dev_err(dev, "Error no irq specified\n");
		return -EINVAL;
	}

	data = devm_kzalloc_obj(dev, *data);
	if (!data)
		return -ENOMEM;

	dev_set_drvdata(dev, data);

	data->dev = dev;
	data->bus_ops = bus_ops;
	data->chip = chip;
	data->irq = irq;

	/*
	 * VCC is the analog voltage supply
	 * IOVCC is the digital voltage supply
	 */
	data->regulators[0].supply = "vcc";
	data->regulators[1].supply = "iovcc";
	error = devm_regulator_bulk_get(dev, ARRAY_SIZE(data->regulators), data->regulators);
	if (error) {
		dev_err(dev, "cannot get regulators: %d\n", error);
		return error;
	}

	error = regulator_bulk_enable(ARRAY_SIZE(data->regulators), data->regulators);
	if (error) {
		dev_err(dev, "failed to enable regulators: %d\n", error);
		return error;
	}

	/*
	 * The reset line is optional: some boards reset the controller in band
	 * and have no such GPIO.  gpiod_set_value_cansleep() ignores NULL.
	 */
	data->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	error = PTR_ERR_OR_ZERO(data->reset_gpio);
	if (error) {
		regulator_bulk_disable(ARRAY_SIZE(data->regulators), data->regulators);
		dev_err(dev, "failed to request reset GPIO: %d\n", error);
		return error;
	}

	/* Wait for controller to come out of reset before params read */
	msleep(100);

	width = 0;
	height = 0;
	irq_type = -1;

	if (chip->chip_id) {
		/*
		 * NT11205/NT36672A describe themselves: geometry, slot count
		 * and interrupt type all come from the parameter block.
		 */
		error = nvt_ts_read_data(data, NVT_TS_PARAMETERS_START,
					 data->buf, NVT_TS_PARAMS_SIZE);
		if (error)
			goto out_power_down;

		width = get_unaligned_be16(&data->buf[NVT_TS_PARAMS_WIDTH]);
		height = get_unaligned_be16(&data->buf[NVT_TS_PARAMS_HEIGHT]);
		data->max_touches = data->buf[NVT_TS_PARAMS_MAX_TOUCH];
		irq_type = data->buf[NVT_TS_PARAMS_IRQ_TYPE];

		if (width > NVT_TS_MAX_SIZE || height >= NVT_TS_MAX_SIZE ||
		    data->max_touches > NVT_TS_MAX_TOUCHES ||
		    irq_type >= ARRAY_SIZE(nvt_ts_irq_type) ||
		    data->buf[NVT_TS_PARAMS_CHIP_ID] != chip->chip_id) {
			dev_err(dev, "Unsupported touchscreen parameters: %*ph\n",
				NVT_TS_PARAMS_SIZE, data->buf);
			error = -EIO;
			goto out_power_down;
		}

		dev_dbg(dev, "Detected %dx%d touchscreen with %d max touches\n",
			width, height, data->max_touches);

		if (data->buf[NVT_TS_PARAMS_MAX_BUTTONS])
			dev_warn(dev, "Touchscreen buttons are not supported\n");
	} else {
		/* No parameter block: geometry comes from DT, slots from chip data */
		data->max_touches = chip->max_touches;
	}

out_power_down:
	gpiod_set_value_cansleep(data->reset_gpio, 1); /* Put back in reset */
	regulator_bulk_disable(ARRAY_SIZE(data->regulators), data->regulators);
	if (error)
		return error;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	input->name = name;
	input->id.bustype = bustype;
	input->open = nvt_ts_start;
	input->close = nvt_ts_stop;

	if (width)
		input_set_abs_params(input, ABS_MT_POSITION_X, 0, width - 1, 0, 0);
	else
		input_set_capability(input, EV_ABS, ABS_MT_POSITION_X);
	if (height)
		input_set_abs_params(input, ABS_MT_POSITION_Y, 0, height - 1, 0, 0);
	else
		input_set_capability(input, EV_ABS, ABS_MT_POSITION_Y);
	if (chip->reports_width)
		input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	touchscreen_parse_properties(input, true, &data->prop);
	if (!input_abs_get_max(input, ABS_MT_POSITION_X) ||
	    !input_abs_get_max(input, ABS_MT_POSITION_Y)) {
		dev_err(dev, "touchscreen-size-x and/or -y missing\n");
		return -EINVAL;
	}

	error = input_mt_init_slots(input, data->max_touches,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (error)
		return error;

	data->input = input;
	input_set_drvdata(input, data);

	if (irq_type >= 0)
		irq_flags = nvt_ts_irq_type[irq_type];
	else
		irq_flags = irq_get_trigger_type(data->irq) ?: IRQF_TRIGGER_FALLING;

	error = devm_request_threaded_irq(dev, data->irq, NULL, nvt_ts_irq,
					  IRQF_ONESHOT | IRQF_NO_AUTOEN | irq_flags,
					  name, data);
	if (error) {
		dev_err(dev, "failed to request irq: %d\n", error);
		return error;
	}

	error = input_register_device(input);
	if (error) {
		dev_err(dev, "failed to register input device: %d\n", error);
		return error;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(nvt_ts_probe);

const struct nvt_ts_chip_data nvt_nt11205_ts_data = {
	.chip_id = 0x05,
	.report_touches = nvt_ts_report_nt11205,
};
EXPORT_SYMBOL_GPL(nvt_nt11205_ts_data);

const struct nvt_ts_chip_data nvt_nt36672a_ts_data = {
	.chip_id = 0x08,
	.report_touches = nvt_ts_report_nt11205,
};
EXPORT_SYMBOL_GPL(nvt_nt36672a_ts_data);

/*
 * NT36xxx parts have no parameter block and (in the no-flash variants) need
 * their firmware downloaded by the host, so max_touches comes from here.
 */
const struct nvt_ts_chip_data nvt_nt36536_ts_data = {
	.max_touches = NVT_TS_MAX_TOUCHES,
	.reports_width = true,
	.report_touches = nvt_ts_report_nt36xxx,
};
EXPORT_SYMBOL_GPL(nvt_nt36536_ts_data);

MODULE_DESCRIPTION("Novatek NVT touchscreen core driver");
MODULE_AUTHOR("Hans de Goede <hdegoede@redhat.com>");
MODULE_LICENSE("GPL");
