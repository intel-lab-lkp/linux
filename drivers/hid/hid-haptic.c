// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  HID Haptic support for Linux
 *
 *  Copyright (c) 2021 Angela Czubak <acz@semihalf.com>
 */

#define pr_fmt(fmt) "hid-haptic: " fmt
#define dev_fmt pr_fmt

#include <linux/device.h>
#include <linux/err.h>
#include <linux/input/mt.h>
#include <linux/list.h>
#include <linux/module.h>

#include "hid-haptic.h"
#include "hid-ids.h"

static bool hid_haptic_report_seen(struct hid_haptic_device *haptic, struct hid_report *report)
{
	/*
	 * The collections/usages may share a report, so fetch each unique
	 * report only once.
	 */
	return report == haptic->waveform_list_report ||
	       report == haptic->duration_list_report ||
	       report == haptic->auto_trigger_report;
}

static void hid_haptic_get_report(struct hid_device *hdev, struct hid_haptic_device *haptic,
				  struct hid_report *report)
{
	if (hid_haptic_report_seen(haptic, report))
		return;

	hid_device_io_start(hdev);
	hid_hw_request(hdev, report, HID_REQ_GET_REPORT);
	hid_hw_wait(hdev);
	hid_device_io_stop(hdev);
}

static const struct hid_device_id hid_haptic_quirks[] = {
	/*
	 * Logitech Bolt receiver. No device other than Logitech MX Master 4
	 * supports HID haptic, so we can safely match the receiver.
	 */
	{ HID_USB_DEVICE(USB_VENDOR_ID_LOGITECH, USB_DEVICE_ID_LOGITECH_BOLT_RECEIVER),
		.driver_data = HID_HAPTIC_QUIRK_NO_RETRIGGER },
	/* Logitech MX Master 4 over Bluetooth */
	{ HID_BLUETOOTH_DEVICE(USB_VENDOR_ID_LOGITECH, 0xb042),
		.driver_data = HID_HAPTIC_QUIRK_NO_RETRIGGER },
	{ }
};

static u32 hid_haptic_match_quirks(struct hid_device *hdev)
{
	const struct hid_device_id *id = hid_match_id(hdev, hid_haptic_quirks);
	u32 quirks;

	quirks = id ? id->driver_data : 0;

	if (quirks & HID_HAPTIC_QUIRK_NO_RETRIGGER)
		hid_notice(hdev, "Device does not support retriggering\n");

	return quirks;
}

static void __hid_haptic_feature_mapping(struct hid_device *hdev, struct hid_haptic_device *haptic,
					 struct hid_field *field, struct hid_usage *usage)
{
	u16 usage_hid;

	switch (usage->hid) {
	case HID_HP_AUTOTRIGGER:
		if (usage->usage_index >= field->report_count) {
			hid_err(hdev, "HID_HP_AUTOTRIGGER out of range\n");
			return;
		}

		hid_haptic_get_report(hdev, haptic, field->report);
		haptic->auto_trigger_report = field->report;
		haptic->default_auto_trigger = field->value[usage->usage_index];
		break;
	case HID_HP_WAVEFORMVENDORID:
		haptic->vendor_id = field->value[usage->usage_index];
		break;
	case HID_HP_WAVEFORMVENDORPAGE:
		haptic->vendor_page = field->value[usage->usage_index];
		break;
	case HID_OD_RANGE:
		usage_hid = usage->hid & HID_USAGE;
		switch (field->logical) {
		case HID_HP_WAVEFORMLIST:
			hid_haptic_get_report(hdev, haptic, field->report);
			haptic->waveform_list_report = field->report;
			if (usage_hid > haptic->max_waveform_id)
				haptic->max_waveform_id = usage_hid;
			break;
		case HID_HP_DURATIONLIST:
			hid_haptic_get_report(hdev, haptic, field->report);
			haptic->duration_list_report = field->report;
			if (usage_hid > haptic->max_duration_id)
				haptic->max_duration_id = usage_hid;
			break;
		default:
			break;
		}
		break;
	default:
		break;
	}
}

static bool __hid_haptic_check_pressure_unit(struct hid_haptic_device *haptic,
					     struct hid_input *hi, struct hid_field *field)
{
	if (IS_ERR(haptic->input_dev))
		return false;

	/* Don't care, return the cache result. */
	if (hi->application != HID_DG_TOUCHPAD)
		return !!haptic->input_dev;

	if (field->unit != HID_UNIT_GRAM && field->unit != HID_UNIT_NEWTON)
		goto reject;

	if (!haptic->input_dev) {
		haptic->input_dev = hi->input;
		haptic->pressure_field = field;
		haptic->force_resolution = input_abs_get_res(hi->input, ABS_MT_PRESSURE);
		return true;
	}

	if (haptic->input_dev == hi->input &&
	    haptic->pressure_field->unit == field->unit &&
	    haptic->pressure_field->logical_minimum == field->logical_minimum &&
	    haptic->pressure_field->physical_minimum == field->physical_minimum &&
	    haptic->force_resolution == input_abs_get_res(hi->input, ABS_MT_PRESSURE))
		return true;

reject:
	/*
	 * Reject if:
	 * - there are multiple input devices with pressure sensors
	 * - there is any touchpad application with a non-force unit
	 * - pressure annotations mismatch among HID_DG_TIPPRESSURE usages
	 */
	haptic->input_dev = ERR_PTR(-EPROTO);
	return false;
}

static void parse_waveform_list(struct hid_haptic_device *haptic, struct hid_field *field)
{
	int count = field->report_count;
	int n;
	u16 usage_hid;

	if (field->logical != HID_HP_WAVEFORMLIST)
		return;

	for (n = 0; n < count; n++) {
		switch (field->usage[n].hid) {
		case HID_OD_RANGE:
			usage_hid = field->usage[n].hid & HID_USAGE;
			haptic->hid_usage_map[usage_hid] = field->value[n];
			if (field->value[n] == (HID_HP_WAVEFORMPRESS & HID_USAGE))
				haptic->press_ordinal = usage_hid;
			else if (field->value[n] == (HID_HP_WAVEFORMRELEASE & HID_USAGE))
				haptic->release_ordinal = usage_hid;
			break;
		default:
			break;
		}
	}
}

static void parse_duration_list(struct hid_haptic_device *haptic, struct hid_field *field)
{
	int count = field->report_count;
	int n;
	u16 usage_hid;

	if (field->logical != HID_HP_DURATIONLIST)
		return;

	for (n = 0; n < count; n++) {
		switch (field->usage[n].hid) {
		case HID_OD_RANGE:
			usage_hid = field->usage[n].hid & HID_USAGE;
			haptic->duration_map[usage_hid] = field->value[n];
			break;
		default:
			break;
		}
	}
}

static void fill_effect_buf(struct hid_haptic_device *haptic,
			    struct ff_haptic_effect *effect,
			    struct hid_haptic_effect *haptic_effect,
			    int waveform_ordinal)
{
	struct hid_report *rep = haptic->manual_trigger_report;
	struct hid_usage *usage;
	struct hid_field *field;
	s32 value;
	int i, j;
	u8 *buf = haptic_effect->report_buf;

	mutex_lock(&haptic->manual_trigger_mutex);
	for (i = 0; i < rep->maxfield; i++) {
		field = rep->field[i];
		/* Ignore if report count is out of bounds. */
		if (field->report_count < 1)
			continue;

		for (j = 0; j < field->maxusage; j++) {
			usage = &field->usage[j];

			switch (usage->hid) {
			case HID_HP_INTENSITY:
				if (effect->intensity > 100) {
					value = field->logical_maximum;
				} else {
					value = field->logical_minimum +
						effect->intensity *
						(field->logical_maximum -
						 field->logical_minimum) / 100;
				}
				break;
			case HID_HP_REPEATCOUNT:
				value = effect->repeat_count;
				break;
			case HID_HP_RETRIGGERPERIOD:
				value = effect->retrigger_period;
				break;
			case HID_HP_MANUALTRIGGER:
				value = waveform_ordinal;
				break;
			default:
				continue;
			}

			field->value[j] = value;
		}
	}

	hid_output_report(rep, buf);
	mutex_unlock(&haptic->manual_trigger_mutex);
}

static void switch_mode(struct hid_device *hdev, struct hid_haptic_device *haptic,
			int mode)
{
	struct hid_report *rep = haptic->auto_trigger_report;
	struct hid_field *field;
	s32 value;
	int i, j;

	if (!rep)
		return;

	if (mode == HID_HAPTIC_MODE_HOST)
		value = HID_HAPTIC_ORDINAL_WAVEFORMSTOP;
	else
		value = haptic->default_auto_trigger;

	mutex_lock(&haptic->auto_trigger_mutex);
	for (i = 0; i < rep->maxfield; i++) {
		field = rep->field[i];
		/* Ignore if report count is out of bounds. */
		if (field->report_count < 1)
			continue;

		for (j = 0; j < field->maxusage; j++) {
			if (field->usage[j].hid == HID_HP_AUTOTRIGGER)
				field->value[j] = value;
		}
	}

	/* send the report */
	hid_hw_request(hdev, rep, HID_REQ_SET_REPORT);
	mutex_unlock(&haptic->auto_trigger_mutex);
	haptic->mode = mode;
}

static int hid_haptic_upload_effect(struct input_dev *dev, struct ff_effect *effect,
				    struct ff_effect *old)
{
	struct hid_device *hdev = input_get_drvdata(dev);
	struct ff_device *ff = dev->ff;
	struct hid_haptic_device *haptic = ff->private;
	int i, ordinal = 0;
	bool switch_modes = false;

	/* If vendor range, check vendor id and page */
	if (effect->u.haptic.hid_usage >= (HID_HP_VENDORWAVEFORMMIN & HID_USAGE) &&
	    effect->u.haptic.hid_usage <= (HID_HP_VENDORWAVEFORMMAX & HID_USAGE) &&
	    (effect->u.haptic.vendor_id != haptic->vendor_id ||
	     effect->u.haptic.vendor_waveform_page != haptic->vendor_page))
		return -EINVAL;

	/* Check hid_usage */
	for (i = 1; i <= haptic->max_waveform_id; i++) {
		if (haptic->hid_usage_map[i] == effect->u.haptic.hid_usage) {
			ordinal = i;
			break;
		}
	}
	if (ordinal < 1)
		return -EINVAL;

	if (haptic->quirks & HID_HAPTIC_QUIRK_NO_RETRIGGER) {
		effect->u.haptic.repeat_count = 0;
		effect->u.haptic.retrigger_period = 0;
	}

	/* Fill the buffer for the effect id */
	fill_effect_buf(haptic, &effect->u.haptic, &haptic->effect[effect->id],
			ordinal);

	if (effect->u.haptic.hid_usage == (HID_HP_WAVEFORMPRESS & HID_USAGE) ||
			effect->u.haptic.hid_usage == (HID_HP_WAVEFORMRELEASE & HID_USAGE))
		switch_modes = true;

	/* If device is in autonomous mode, and the uploaded effect signals userspace
	 * wants control of the device, change modes
	 */
	if (switch_modes && haptic->mode == HID_HAPTIC_MODE_DEVICE)
		switch_mode(hdev, haptic, HID_HAPTIC_MODE_HOST);

	return 0;
}

static int play_effect(struct hid_device *hdev, struct hid_haptic_device *haptic,
		       struct hid_haptic_effect *effect)
{
	int ret;

	ret = hid_hw_output_report(hdev, effect->report_buf,
				   haptic->manual_trigger_report_len);
	if (ret < 0) {
		ret = hid_hw_raw_request(hdev,
					 haptic->manual_trigger_report->id,
					 effect->report_buf,
					 haptic->manual_trigger_report_len,
					 HID_OUTPUT_REPORT, HID_REQ_SET_REPORT);
	}

	return ret;
}

static void haptic_work_handler(struct work_struct *work)
{

	struct hid_haptic_effect *effect = container_of(work,
							struct hid_haptic_effect,
							work);
	struct input_dev *dev = effect->input_dev;
	struct hid_device *hdev = input_get_drvdata(dev);
	struct hid_haptic_device *haptic = dev->ff->private;

	mutex_lock(&haptic->manual_trigger_mutex);
	if (effect != &haptic->stop_effect)
		play_effect(hdev, haptic, &haptic->stop_effect);

	play_effect(hdev, haptic, effect);
	mutex_unlock(&haptic->manual_trigger_mutex);

}

static int hid_haptic_playback(struct input_dev *dev, int effect_id, int value)
{
	struct hid_haptic_device *haptic = dev->ff->private;

	if (value)
		queue_work(haptic->wq, &haptic->effect[effect_id].work);
	else
		queue_work(haptic->wq, &haptic->stop_effect.work);

	return 0;
}

static void effect_set_default(struct ff_effect *effect)
{
	effect->type = FF_HAPTIC;
	effect->id = -1;
	effect->u.haptic.hid_usage = HID_HP_WAVEFORMNONE & HID_USAGE;
	effect->u.haptic.intensity = 100;
	effect->u.haptic.retrigger_period = 0;
	effect->u.haptic.repeat_count = 0;
}

static int hid_haptic_erase(struct input_dev *dev, int effect_id)
{
	struct hid_haptic_device *haptic = dev->ff->private;
	struct hid_device *hdev = input_get_drvdata(dev);
	struct ff_effect effect;
	int ordinal;

	effect_set_default(&effect);

	if (effect.u.haptic.hid_usage == (HID_HP_WAVEFORMRELEASE & HID_USAGE)) {
		ordinal = haptic->release_ordinal;
		if (!ordinal) {
			ordinal = HID_HAPTIC_ORDINAL_WAVEFORMNONE;
			if (haptic->mode == HID_HAPTIC_MODE_HOST)
				switch_mode(hdev, haptic, HID_HAPTIC_MODE_DEVICE);
		} else
			effect.u.haptic.hid_usage = HID_HP_WAVEFORMRELEASE & HID_USAGE;

		fill_effect_buf(haptic, &effect.u.haptic, &haptic->effect[effect_id],
				ordinal);
	} else if (effect.u.haptic.hid_usage == (HID_HP_WAVEFORMPRESS & HID_USAGE)) {
		ordinal = haptic->press_ordinal;
		if (!ordinal) {
			ordinal = HID_HAPTIC_ORDINAL_WAVEFORMNONE;
			if (haptic->mode == HID_HAPTIC_MODE_HOST)
				switch_mode(hdev, haptic, HID_HAPTIC_MODE_DEVICE);
		}
		else
			effect.u.haptic.hid_usage = HID_HP_WAVEFORMPRESS & HID_USAGE;

		fill_effect_buf(haptic, &effect.u.haptic, &haptic->effect[effect_id],
				ordinal);
	}

	return 0;
}

static void hid_haptic_destroy(struct ff_device *ff)
{
	struct hid_haptic_device *haptic = ff->private;
	int r;

	destroy_workqueue(haptic->wq);
	haptic->wq = NULL;

	kfree(haptic->stop_effect.report_buf);
	haptic->stop_effect.report_buf = NULL;

	if (haptic->effect) {
		for (r = 0; r < ff->max_effects; r++)
			kfree(haptic->effect[r].report_buf);
		kfree(haptic->effect);
	}
	haptic->effect = NULL;

	kfree(haptic->duration_map);
	haptic->duration_map = NULL;

	kfree(haptic->hid_usage_map);
	haptic->hid_usage_map = NULL;

	/* Our private data is managed by hid-plugin. */
	ff->private = NULL;
}

static int hid_haptic_init(struct hid_device *hdev, struct hid_haptic_device *haptic,
			   struct input_dev *dev)
{
	struct ff_device *ff;
	int ret = 0, r;
	struct ff_haptic_effect stop_effect = {
		.hid_usage = HID_HP_WAVEFORMSTOP & HID_USAGE,
	};

	haptic->quirks = hid_haptic_match_quirks(hdev);

	haptic->hdev = hdev;
	haptic->max_waveform_id = max(2u, haptic->max_waveform_id);
	haptic->max_duration_id = max(2u, haptic->max_duration_id);

	haptic->hid_usage_map = kzalloc_objs(u16, haptic->max_waveform_id + 1);
	if (!haptic->hid_usage_map) {
		ret = -ENOMEM;
		goto exit;
	}
	haptic->duration_map = kzalloc_objs(u32, haptic->max_duration_id + 1);
	if (!haptic->duration_map) {
		ret = -ENOMEM;
		goto usage_map;
	}

	if (haptic->max_waveform_id != haptic->max_duration_id)
		hid_warn(hdev,
			 "Haptic duration and waveform lists have different max id (%u and %u).\n",
			 haptic->max_duration_id, haptic->max_waveform_id);

	haptic->hid_usage_map[HID_HAPTIC_ORDINAL_WAVEFORMNONE] =
		HID_HP_WAVEFORMNONE & HID_USAGE;
	haptic->hid_usage_map[HID_HAPTIC_ORDINAL_WAVEFORMSTOP] =
		HID_HP_WAVEFORMSTOP & HID_USAGE;

	mutex_init(&haptic->auto_trigger_mutex);
	for (r = 0; r < haptic->waveform_list_report->maxfield; r++)
		parse_waveform_list(haptic, haptic->waveform_list_report->field[r]);
	for (r = 0; r < haptic->duration_list_report->maxfield; r++)
		parse_duration_list(haptic, haptic->duration_list_report->field[r]);

	haptic->input_dev = dev;
	haptic->manual_trigger_report_len =
		hid_report_len(haptic->manual_trigger_report);
	mutex_init(&haptic->manual_trigger_mutex);

	haptic->effect = kzalloc_objs(struct hid_haptic_effect, FF_MAX_EFFECTS);
	if (!haptic->effect) {
		ret = -ENOMEM;
		goto duration_map;
	}
	for (r = 0; r < FF_MAX_EFFECTS; r++) {
		haptic->effect[r].report_buf =
			hid_alloc_report_buf(haptic->manual_trigger_report,
					     GFP_KERNEL);
		if (!haptic->effect[r].report_buf) {
			hid_err(hdev, "Failed to allocate a buffer for an effect.\n");
			ret = -ENOMEM;
			goto buffer_free;
		}
		haptic->effect[r].input_dev = dev;
		INIT_WORK(&haptic->effect[r].work, haptic_work_handler);
	}
	haptic->stop_effect.report_buf =
		hid_alloc_report_buf(haptic->manual_trigger_report,
				     GFP_KERNEL);
	if (!haptic->stop_effect.report_buf) {
		hid_err(hdev, "Failed to allocate a buffer for stop effect.\n");
		ret = -ENOMEM;
		goto buffer_free;
	}
	haptic->stop_effect.input_dev = dev;
	INIT_WORK(&haptic->stop_effect.work, haptic_work_handler);
	fill_effect_buf(haptic, &stop_effect, &haptic->stop_effect,
			HID_HAPTIC_ORDINAL_WAVEFORMSTOP);

	haptic->wq = alloc_ordered_workqueue("hid-haptic %s", 0, dev_name(&dev->dev));
	if (!haptic->wq) {
		ret = -ENOMEM;
		goto stop_buffer_free;
	}

	input_set_capability(dev, EV_FF, FF_HAPTIC);

	ret = input_ff_create(dev, FF_MAX_EFFECTS);
	if (ret) {
		hid_err(hdev, "Failed to create ff device.\n");
		goto reset_evbit;
	}

	ff = dev->ff;
	ff->private = haptic;
	ff->upload = hid_haptic_upload_effect;
	ff->playback = hid_haptic_playback;
	ff->erase = hid_haptic_erase;
	ff->destroy = hid_haptic_destroy;
	return 0;

reset_evbit:
	__clear_bit(EV_FF, dev->evbit);
	destroy_workqueue(haptic->wq);
	haptic->wq = NULL;
stop_buffer_free:
	kfree(haptic->stop_effect.report_buf);
	haptic->stop_effect.report_buf = NULL;
buffer_free:
	while (--r >= 0)
		kfree(haptic->effect[r].report_buf);
	kfree(haptic->effect);
	haptic->effect = NULL;
duration_map:
	kfree(haptic->duration_map);
	haptic->duration_map = NULL;
usage_map:
	kfree(haptic->hid_usage_map);
	haptic->hid_usage_map = NULL;
exit:
	hid_warn(hdev, "Cannot allocate haptic for %s: %d\n", hdev->name, ret);
	return ret;
}

static int hid_haptic_check_prerequisites(struct hid_device *hdev,
					  struct hid_haptic_device *haptic, struct hid_input *hi)
{
	if (!haptic->waveform_list_report || !haptic->duration_list_report ||
	    !haptic->manual_trigger_report)
		return -ENOENT;

	/* Check the prerequisites only. */
	if (!hi)
		return 1;

	/*
	 * Honor the HID driver's choice.
	 *
	 * If the driver didn't choose an input device or failed its
	 * prerequisites check, initialize the haptic device without the
	 * integration with the driver.
	 */
	if (IS_ERR_OR_NULL(haptic->input_dev))
		haptic->input_dev = NULL;
	else
		return haptic->input_dev != hi->input;

	/*
	 * A Simple Haptic Controller may be either a Collection Logical (CL) or
	 * a Collection Application (CA):
	 *
	 * A CL is contained within another HID application. Choose the HID
	 * input device associated with the said HID application to reflect the
	 * same hierarchy. Haptic Touchpad and Stylus usually fall into this
	 * category.
	 *
	 * A CA is a dedicated HID application, i.e., not associated with other
	 * HID applications. Choose the first HID input device to attach the FF
	 * device as other drivers do. Haptic Mouse usually falls into this
	 * category.
	 *
	 * For non-INPUT_PRE_APP devices, the collection hierarchy makes no
	 * sense anyway, so the first input device is always chosen.
	 */
	if (haptic->manual_trigger_report->application != HID_HP_SIMPLECONTROLLER &&
	    (hdev->quirks & HID_QUIRK_INPUT_PER_APP) && hdev->maxapplication > 1) {
		struct hid_report *report =
			list_first_entry(&hi->reports, struct hid_report, hidinput_list);

		/*
		 * Some drivers manipulate hi->application and could potentially
		 * cause double input devices for the same CA. If this is the
		 * case, the second one usually has nothing to do with the
		 * driver's input, so choose the first one instead by matching
		 * the original application usage from the report.
		 */
		if (report->application == haptic->manual_trigger_report->application)
			return 0;
	} else if (list_is_first(&hi->list, &hdev->inputs))
		return 0;

	return 1; /* Waiting for the relevant input device. */
}

static int __hid_haptic_input_configured(struct hid_device *hdev,
					 struct hid_haptic_device *haptic, struct hid_input *hi)
{
	bool driver_integration;
	int ret;

	ret = hid_haptic_check_prerequisites(hdev, haptic, hi);
	if (ret)
		return ret;

	driver_integration = haptic->input_dev == hi->input;

	ret = hid_haptic_init(hdev, haptic, hi->input);
	if (ret)
		return ret;

	hid_info(hdev, "Haptic FF connected to %s\n", dev_name(&hi->input->dev));

	if (driver_integration && hi->application == HID_DG_TOUCHPAD)
		__set_bit(INPUT_PROP_PRESSUREPAD, hi->input->propbit);

	return 0;
}

static const struct hid_plugin_haptic hid_plugin_haptic;

static void *hid_haptic_plugin_connect(struct hid_device *hdev)
{
	struct hid_haptic_device *haptic = kzalloc_obj(*haptic);

	if (!haptic)
		return ERR_PTR(-ENOMEM);

	haptic->hdev = hdev;
	haptic->plugin = &hid_plugin_haptic;
	return haptic;
}

static bool hid_haptic_plugin_bound(struct hid_device *hdev, void *data)
{
	struct hid_haptic_device *haptic = data;

	return !!haptic->hid_usage_map;
}

static void hid_haptic_plugin_disconnect(struct hid_device *hdev, void *data)
{
	/*
	 * The FF device must have been destroyed when we reach here, but if
	 * something goes wrong, leak our private data and pray...
	 */
	if (!WARN_ON(hid_haptic_plugin_bound(hdev, data)))
		kfree(data);
}

static const struct hid_plugin_haptic hid_plugin_haptic = {
	.hp = {
		.owner = THIS_MODULE,
		.connect = hid_haptic_plugin_connect,
		.disconnect = hid_haptic_plugin_disconnect,
		.bound = hid_haptic_plugin_bound,
	},
	.feature_mapping = __hid_haptic_feature_mapping,
	.check_pressure_unit = __hid_haptic_check_pressure_unit,
	.input_configured = __hid_haptic_input_configured,
};
module_hid_plugin(haptic, HID_PLUGIN_HAPTIC, &hid_plugin_haptic.hp);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Angela Czubak <aczubak@google.com>");
MODULE_AUTHOR("Jonathan Denose <jdenose@google.com>");
MODULE_AUTHOR("Rong Zhang <i@rong.moe>");
MODULE_DESCRIPTION("HID helpers for Haptics Page");
