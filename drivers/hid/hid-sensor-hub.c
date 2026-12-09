// SPDX-License-Identifier: GPL-2.0-only
/*
 * HID Sensors Driver
 * Copyright (c) 2012, Intel Corporation.
 */

#include <linux/device.h>
#include <linux/hid.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/mfd/core.h>
#include <linux/list.h>
#include <linux/hid-sensor-ids.h>
#include <linux/hid-sensor-hub.h>
#include <linux/unaligned.h>
#include "hid-ids.h"

#define HID_SENSOR_HUB_ENUM_QUIRK	0x01

#ifndef USB_VENDOR_ID_SHINETECH
#define USB_VENDOR_ID_SHINETECH			0x3277
#endif
#ifndef USB_DEVICE_ID_SHINETECH_ASUS_FHD_CAM
#define USB_DEVICE_ID_SHINETECH_ASUS_FHD_CAM	0x0059
#endif

/**
 * struct sensor_hub_data - Hold a instance data for a HID hub device
 * @mutex:		Mutex to serialize synchronous request.
 * @lock:		Spin lock to protect pending request structure.
 * @dyn_callback_list:	Holds callback function
 * @dyn_callback_lock:	spin lock to protect callback list
 * @hid_sensor_hub_client_devs:	Stores all MFD cells for a hub instance.
 * @hid_sensor_client_cnt: Number of MFD cells, (no of sensors attached).
 * @ref_cnt:		Number of MFD clients have opened this device
 */
struct sensor_hub_data {
	struct mutex mutex;
	spinlock_t lock;
	struct list_head dyn_callback_list;
	spinlock_t dyn_callback_lock;
	struct mfd_cell *hid_sensor_hub_client_devs;
	int hid_sensor_client_cnt;
	int ref_cnt;
};

/**
 * struct hid_sensor_hub_callbacks_list - Stores callback list
 * @list:		list head.
 * @usage_id:		usage id for a physical device.
 * @hsdev:		Stored hid instance for current hub device.
 * @usage_callback:	Stores registered callback functions.
 * @priv:		Private data for a physical device.
 */
struct hid_sensor_hub_callbacks_list {
	struct list_head list;
	u32 usage_id;
	struct hid_sensor_hub_device *hsdev;
	struct hid_sensor_hub_callbacks *usage_callback;
	void *priv;
};

static struct hid_report *sensor_hub_report(int id, struct hid_device *hdev,
						int dir)
{
	struct hid_report *report;

	list_for_each_entry(report, &hdev->report_enum[dir].report_list, list) {
		if (report->id == id)
			return report;
	}
	hid_warn(hdev, "No report with id 0x%x found\n", id);

	return NULL;
}

static int sensor_hub_get_physical_device_count(struct hid_device *hdev)
{
	int i;
	int count = 0;

	for (i = 0; i < hdev->maxcollection; ++i) {
		struct hid_collection *collection = &hdev->collection[i];
		if (collection->type == HID_COLLECTION_PHYSICAL ||
		    collection->type == HID_COLLECTION_APPLICATION)
			++count;
	}

	return count;
}

static void sensor_hub_fill_attr_info(
		struct hid_sensor_hub_attribute_info *info,
		s32 index, s32 report_id, struct hid_field *field)
{
	info->index = index;
	info->report_id = report_id;
	info->units = field->unit;
	info->unit_expo = field->unit_exponent;
	info->size = (field->report_size * field->report_count)/8;
	info->logical_minimum = field->logical_minimum;
	info->logical_maximum = field->logical_maximum;
}

static struct hid_sensor_hub_callbacks *sensor_hub_get_callback(
					struct hid_device *hdev,
					u32 usage_id,
					int collection_index,
					struct hid_sensor_hub_device **hsdev,
					void **priv)
{
	struct hid_sensor_hub_callbacks_list *callback;
	struct sensor_hub_data *pdata = hid_get_drvdata(hdev);
	unsigned long flags;

	spin_lock_irqsave(&pdata->dyn_callback_lock, flags);
	list_for_each_entry(callback, &pdata->dyn_callback_list, list)
		if ((callback->usage_id == usage_id ||
		     callback->usage_id == HID_USAGE_SENSOR_COLLECTION) &&
			(collection_index >=
				callback->hsdev->start_collection_index) &&
			(collection_index <
				callback->hsdev->end_collection_index)) {
			*priv = callback->priv;
			*hsdev = callback->hsdev;
			spin_unlock_irqrestore(&pdata->dyn_callback_lock,
					       flags);
			return callback->usage_callback;
		}
	spin_unlock_irqrestore(&pdata->dyn_callback_lock, flags);

	return NULL;
}

int sensor_hub_register_callback(struct hid_sensor_hub_device *hsdev,
			u32 usage_id,
			struct hid_sensor_hub_callbacks *usage_callback)
{
	struct hid_sensor_hub_callbacks_list *callback;
	struct sensor_hub_data *pdata = hid_get_drvdata(hsdev->hdev);
	unsigned long flags;

	spin_lock_irqsave(&pdata->dyn_callback_lock, flags);
	list_for_each_entry(callback, &pdata->dyn_callback_list, list)
		if (callback->usage_id == usage_id &&
						callback->hsdev == hsdev) {
			spin_unlock_irqrestore(&pdata->dyn_callback_lock, flags);
			return -EINVAL;
		}
	callback = kzalloc_obj(*callback, GFP_ATOMIC);
	if (!callback) {
		spin_unlock_irqrestore(&pdata->dyn_callback_lock, flags);
		return -ENOMEM;
	}
	callback->hsdev = hsdev;
	callback->usage_callback = usage_callback;
	callback->usage_id = usage_id;
	callback->priv = NULL;
	/*
	 * If there is a handler registered for the collection type, then
	 * it will handle all reports for sensors in this collection. If
	 * there is also an individual sensor handler registration, then
	 * we want to make sure that the reports are directed to collection
	 * handler, as this may be a fusion sensor. So add collection handlers
	 * to the beginning of the list, so that they are matched first.
	 */
	if (usage_id == HID_USAGE_SENSOR_COLLECTION)
		list_add(&callback->list, &pdata->dyn_callback_list);
	else
		list_add_tail(&callback->list, &pdata->dyn_callback_list);
	spin_unlock_irqrestore(&pdata->dyn_callback_lock, flags);

	return 0;
}
EXPORT_SYMBOL_GPL(sensor_hub_register_callback);

int sensor_hub_remove_callback(struct hid_sensor_hub_device *hsdev,
				u32 usage_id)
{
	struct hid_sensor_hub_callbacks_list *callback;
	struct sensor_hub_data *pdata = hid_get_drvdata(hsdev->hdev);
	unsigned long flags;

	spin_lock_irqsave(&pdata->dyn_callback_lock, flags);
	list_for_each_entry(callback, &pdata->dyn_callback_list, list)
		if (callback->usage_id == usage_id &&
						callback->hsdev == hsdev) {
			list_del(&callback->list);
			kfree(callback);
			break;
		}
	spin_unlock_irqrestore(&pdata->dyn_callback_lock, flags);

	return 0;
}
EXPORT_SYMBOL_GPL(sensor_hub_remove_callback);

int sensor_hub_set_feature(struct hid_sensor_hub_device *hsdev, u32 report_id,
			   u32 field_index, int buffer_size, void *buffer)
{
	struct hid_report *report;
	struct sensor_hub_data *data = hid_get_drvdata(hsdev->hdev);
	__s32 *buf32 = buffer;
	int i = 0;
	int remaining_bytes;
	__s32 value;
	int ret = 0;

	mutex_lock(&data->mutex);
	report = sensor_hub_report(report_id, hsdev->hdev, HID_FEATURE_REPORT);
	if (!report || (field_index >= report->maxfield)) {
		ret = -EINVAL;
		goto done_proc;
	}

	remaining_bytes = buffer_size % sizeof(__s32);
	buffer_size = buffer_size / sizeof(__s32);
	if (buffer_size) {
		for (i = 0; i < buffer_size; ++i) {
			ret = hid_set_field(report->field[field_index], i,
					    (__force __s32)cpu_to_le32(*buf32));
			if (ret)
				goto done_proc;

			++buf32;
		}
	}
	if (remaining_bytes) {
		value = 0;
		memcpy(&value, (u8 *)buf32, remaining_bytes);
		ret = hid_set_field(report->field[field_index], i,
				    (__force __s32)cpu_to_le32(value));
		if (ret)
			goto done_proc;
	}
	hid_hw_request(hsdev->hdev, report, HID_REQ_SET_REPORT);
	hid_hw_wait(hsdev->hdev);

done_proc:
	mutex_unlock(&data->mutex);

	return ret;
}
EXPORT_SYMBOL_GPL(sensor_hub_set_feature);

int sensor_hub_get_feature(struct hid_sensor_hub_device *hsdev, u32 report_id,
			   u32 field_index, int buffer_size, void *buffer)
{
	struct hid_report *report;
	struct hid_field *field;
	struct sensor_hub_data *data = hid_get_drvdata(hsdev->hdev);
	size_t field_size;
	size_t report_size;
	size_t copied = 0;
	size_t to_copy;
	int ret = 0;
	unsigned int i;

	if (!buffer || buffer_size <= 0)
		return -EINVAL;

	memset(buffer, 0, buffer_size);

	mutex_lock(&data->mutex);
	report = sensor_hub_report(report_id, hsdev->hdev, HID_FEATURE_REPORT);
	if (!report || (field_index >= report->maxfield) ||
	    report->field[field_index]->report_count < 1) {
		ret = -EINVAL;
		goto done_proc;
	}
	hid_hw_request(hsdev->hdev, report, HID_REQ_GET_REPORT);
	hid_hw_wait(hsdev->hdev);

	field = report->field[field_index];

	/* calculate number of bytes required to read this field */
	field_size = DIV_ROUND_UP(field->report_size, 8);
	/* HID core stores each parsed report value in a __s32 slot. */
	if (!field_size || field_size > sizeof(field->value[0])) {
		ret = -EINVAL;
		goto done_proc;
	}
	if (field->report_count > SIZE_MAX / field_size) {
		ret = -EINVAL;
		goto done_proc;
	}

	report_size = field_size * field->report_count;
	report_size = min_t(size_t, report_size, buffer_size);

	for (i = 0; i < field->report_count && copied < report_size; ++i) {
		to_copy = min(field_size, report_size - copied);
		memcpy(&((u8 *)buffer)[copied], &field->value[i], to_copy);
		copied += to_copy;
	}
	ret = copied;

done_proc:
	mutex_unlock(&data->mutex);

	return ret;
}
EXPORT_SYMBOL_GPL(sensor_hub_get_feature);

int sensor_hub_input_attr_read_values(struct hid_sensor_hub_device *hsdev,
				      u32 usage_id, u32 attr_usage_id,
				      u32 report_id,
				      enum sensor_hub_read_flags flag,
				      u32 buffer_size, u8 *buffer)
{
	struct sensor_hub_data *data = hid_get_drvdata(hsdev->hdev);
	struct hid_report *report;
	unsigned long flags;
	long cycles;
	int ret;

	report = sensor_hub_report(report_id, hsdev->hdev, HID_INPUT_REPORT);
	if (!report)
		return -EINVAL;

	mutex_lock(hsdev->mutex_ptr);
	if (flag == SENSOR_HUB_SYNC) {
		memset(&hsdev->pending, 0, sizeof(hsdev->pending));
		init_completion(&hsdev->pending.ready);
		hsdev->pending.usage_id = usage_id;
		hsdev->pending.attr_usage_id = attr_usage_id;
		hsdev->pending.max_raw_size = buffer_size;
		hsdev->pending.raw_data = buffer;

		spin_lock_irqsave(&data->lock, flags);
		hsdev->pending.status = true;
		spin_unlock_irqrestore(&data->lock, flags);
	}
	mutex_lock(&data->mutex);
	hid_hw_request(hsdev->hdev, report, HID_REQ_GET_REPORT);
	mutex_unlock(&data->mutex);
	ret = 0;
	if (flag == SENSOR_HUB_SYNC) {
		cycles = wait_for_completion_interruptible_timeout(&hsdev->pending.ready,
								   HZ * 5);
		if (cycles == 0)
			ret = -ETIMEDOUT;
		else if (cycles < 0)
			ret = cycles;

		spin_lock_irqsave(&data->lock, flags);
		hsdev->pending.status = false;
		spin_unlock_irqrestore(&data->lock, flags);
	}
	mutex_unlock(hsdev->mutex_ptr);

	return ret;
}
EXPORT_SYMBOL_GPL(sensor_hub_input_attr_read_values);

int sensor_hub_input_attr_get_raw_value(struct hid_sensor_hub_device *hsdev,
					u32 usage_id,
					u32 attr_usage_id, u32 report_id,
					enum sensor_hub_read_flags flag,
					bool is_signed)
{
	struct sensor_hub_data *data = hid_get_drvdata(hsdev->hdev);
	unsigned long flags;
	struct hid_report *report;
	int ret_val = 0;

	report = sensor_hub_report(report_id, hsdev->hdev,
				   HID_INPUT_REPORT);
	if (!report)
		return -EINVAL;

	mutex_lock(hsdev->mutex_ptr);
	if (flag == SENSOR_HUB_SYNC) {
		memset(&hsdev->pending, 0, sizeof(hsdev->pending));
		init_completion(&hsdev->pending.ready);
		hsdev->pending.usage_id = usage_id;
		hsdev->pending.attr_usage_id = attr_usage_id;
		hsdev->pending.raw_size = 0;

		spin_lock_irqsave(&data->lock, flags);
		hsdev->pending.status = true;
		spin_unlock_irqrestore(&data->lock, flags);
	}
	mutex_lock(&data->mutex);
	hid_hw_request(hsdev->hdev, report, HID_REQ_GET_REPORT);
	mutex_unlock(&data->mutex);
	if (flag == SENSOR_HUB_SYNC) {
		u8 *raw_buf;
		int raw_sz;

		wait_for_completion_interruptible_timeout(
						&hsdev->pending.ready, HZ*5);
		spin_lock_irqsave(&data->lock, flags);
		raw_buf = hsdev->pending.raw_data;
		raw_sz = hsdev->pending.raw_size;
		hsdev->pending.raw_data = NULL;
		hsdev->pending.raw_size = 0;
		hsdev->pending.status = false;
		spin_unlock_irqrestore(&data->lock, flags);

		if (raw_buf) {
			switch (raw_sz) {
			case 1:
				if (is_signed)
					ret_val = *(s8 *)raw_buf;
				else
					ret_val = *(u8 *)raw_buf;
				break;
			case 2:
				if (is_signed)
					ret_val = (s16)get_unaligned_le16(raw_buf);
				else
					ret_val = get_unaligned_le16(raw_buf);
				break;
			case 4:
				ret_val = get_unaligned_le32(raw_buf);
				break;
			default:
				ret_val = 0;
			}
			kfree(raw_buf);
		}
	}
	mutex_unlock(hsdev->mutex_ptr);

	return ret_val;
}
EXPORT_SYMBOL_GPL(sensor_hub_input_attr_get_raw_value);

int hid_sensor_get_usage_index(struct hid_sensor_hub_device *hsdev,
				u32 report_id, int field_index, u32 usage_id)
{
	struct hid_report *report;
	struct hid_field *field;
	int i;

	report = sensor_hub_report(report_id, hsdev->hdev, HID_FEATURE_REPORT);
	if (!report || (field_index >= report->maxfield))
		goto done_proc;

	field = report->field[field_index];
	for (i = 0; i < field->maxusage; ++i) {
		if (field->usage[i].hid == usage_id)
			return field->usage[i].usage_index;
	}

done_proc:
	return -EINVAL;
}
EXPORT_SYMBOL_GPL(hid_sensor_get_usage_index);

int sensor_hub_input_get_attribute_info(struct hid_sensor_hub_device *hsdev,
				u8 type,
				u32 usage_id,
				u32 attr_usage_id,
				struct hid_sensor_hub_attribute_info *info)
{
	int ret = -1;
	int i;
	struct hid_report *report;
	struct hid_field *field;
	struct hid_report_enum *report_enum;
	struct hid_device *hdev = hsdev->hdev;

	/* Initialize with defaults */
	info->usage_id = usage_id;
	info->attrib_id = attr_usage_id;
	info->report_id = -1;
	info->index = -1;
	info->units = -1;
	info->unit_expo = -1;

	report_enum = &hdev->report_enum[type];
	list_for_each_entry(report, &report_enum->report_list, list) {
		for (i = 0; i < report->maxfield; ++i) {
			field = report->field[i];
			if (field->maxusage) {
				if ((field->logical & HID_USAGE_PAGE) == HID_UP_ORDINAL &&
				    (usage_id & HID_USAGE_PAGE) != HID_UP_ORDINAL &&
				    (attr_usage_id & HID_USAGE_PAGE) != HID_UP_ORDINAL)
					continue;

				if ((field->physical == usage_id ||
				     field->application == usage_id) &&
					(field->logical == attr_usage_id ||
					field->usage[0].hid ==
							attr_usage_id) &&
					(field->usage[0].collection_index >=
					hsdev->start_collection_index) &&
					(field->usage[0].collection_index <
					hsdev->end_collection_index)) {

					sensor_hub_fill_attr_info(info, i,
								report->id,
								field);
					ret = 0;
					break;
				}
			}
		}

	}

	return ret;
}
EXPORT_SYMBOL_GPL(sensor_hub_input_get_attribute_info);

static int sensor_hub_suspend(struct hid_device *hdev, pm_message_t message)
{
	struct sensor_hub_data *pdata = hid_get_drvdata(hdev);
	struct hid_sensor_hub_callbacks_list *callback;
	unsigned long flags;

	hid_dbg(hdev, " sensor_hub_suspend\n");
	spin_lock_irqsave(&pdata->dyn_callback_lock, flags);
	list_for_each_entry(callback, &pdata->dyn_callback_list, list) {
		if (callback->usage_callback->suspend)
			callback->usage_callback->suspend(
					callback->hsdev, callback->priv);
	}
	spin_unlock_irqrestore(&pdata->dyn_callback_lock, flags);

	return 0;
}

static int sensor_hub_resume(struct hid_device *hdev)
{
	struct sensor_hub_data *pdata = hid_get_drvdata(hdev);
	struct hid_sensor_hub_callbacks_list *callback;
	unsigned long flags;

	hid_dbg(hdev, " sensor_hub_resume\n");
	spin_lock_irqsave(&pdata->dyn_callback_lock, flags);
	list_for_each_entry(callback, &pdata->dyn_callback_list, list) {
		if (callback->usage_callback->resume)
			callback->usage_callback->resume(
					callback->hsdev, callback->priv);
	}
	spin_unlock_irqrestore(&pdata->dyn_callback_lock, flags);

	return 0;
}

static int sensor_hub_reset_resume(struct hid_device *hdev)
{
	return 0;
}

/*
 * Check whether a scalar raw report field value lies within its HID
 * [logical_minimum..logical_maximum] bounds (rejecting NullState sentinels
 * such as 0xFF for 0..1 or 0xFFFF for 0..65534).
 */
static bool sensor_hub_raw_value_in_range(const struct hid_field *field,
					  const u8 *ptr, int sz, s64 *out_val)
{
	s64 val;

	if (field->report_count != 1)
		return false;

	switch (sz) {
	case 1:
		if (field->logical_minimum < 0)
			val = *(const s8 *)ptr;
		else
			val = *(const u8 *)ptr;
		break;
	case 2:
		if (field->logical_minimum < 0)
			val = (s16)get_unaligned_le16(ptr);
		else
			val = (u16)get_unaligned_le16(ptr);
		break;
	case 4:
		if (field->logical_minimum < 0)
			val = (s32)get_unaligned_le32(ptr);
		else
			val = (u32)get_unaligned_le32(ptr);
		break;
	default:
		return false;
	}

	if (out_val)
		*out_val = val;

	if (field->logical_minimum < 0)
		return val >= field->logical_minimum &&
		       val <= field->logical_maximum;

	return (u64)val >= (u32)field->logical_minimum &&
	       (u64)val <= (u32)field->logical_maximum;
}

/*
 * Return true if an earlier top-level (non-logical/non-ordinal) field for the
 * same sensor collection in this INPUT report already carries an in-range
 * non-zero measurement for usage_hid.
 */
static bool sensor_hub_global_field_has_value(struct hid_report *report,
					      const struct hid_sensor_hub_device *hsdev,
					      const u8 *raw_data, int size,
					      int max_idx, u32 usage_hid)
{
	int off = report->id ? 1 : 0;
	int j;

	for (j = 0; j < max_idx; j++) {
		struct hid_field *gfield = report->field[j];
		int gsz = (gfield->report_size * gfield->report_count) / 8;
		s64 gval = 0;

		if (off + gsz > size)
			break;

		if (gfield->logical == 0 && gfield->maxusage &&
		    gfield->usage[0].collection_index >= hsdev->start_collection_index &&
		    gfield->usage[0].collection_index < hsdev->end_collection_index &&
		    gfield->usage[0].hid == usage_hid) {
			if (sensor_hub_raw_value_in_range(gfield, raw_data + off,
							  gsz, &gval) &&
			    gval != 0)
				return true;
		}
		off += gsz;
	}

	return false;
}

/*
 * Return true if the received INPUT packet contains a subsequent Ordinal 1
 * field belonging to hsdev with the requested usage_hid.
 */
static bool sensor_hub_has_ordinal1_fallback(struct hid_report *report,
					     const struct hid_sensor_hub_device *hsdev,
					     int start_idx, int start_off,
					     int size, u32 usage_hid)
{
	int off = start_off;
	int j;

	for (j = start_idx; j < report->maxfield; j++) {
		struct hid_field *ofield = report->field[j];
		int osz = (ofield->report_size * ofield->report_count) / 8;

		if (off + osz > size)
			break;

		if (ofield->logical == (HID_UP_ORDINAL | 1) &&
		    ofield->maxusage &&
		    ofield->usage[0].collection_index >= hsdev->start_collection_index &&
		    ofield->usage[0].collection_index < hsdev->end_collection_index &&
		    ofield->usage[0].hid == usage_hid)
			return true;

		off += osz;
	}

	return false;
}

static void sensor_hub_append_pending_chunk(struct hid_sensor_hub_device *hsdev,
					    const u8 *ptr, int sz)
{
	struct sensor_hub_pending *pending = &hsdev->pending;
	u32 avail, copy_size;

	if (sz <= 0 || pending->index >= pending->max_raw_size)
		return;

	avail = pending->max_raw_size - pending->index;
	copy_size = min_t(u32, (u32)sz, avail);
	memcpy(pending->raw_data + pending->index, ptr, copy_size);
	pending->index += copy_size;
	if (pending->index >= pending->max_raw_size) {
		pending->raw_size = pending->index;
		pending->status = false;
		complete(&pending->ready);
	}
}

static void sensor_hub_store_pending_value(struct hid_sensor_hub_device *hsdev,
					   const u8 *ptr, int sz,
					   bool complete_now)
{
	struct sensor_hub_pending *pending = &hsdev->pending;

	kfree(pending->raw_data);
	pending->raw_data = kmemdup(ptr, sz, GFP_ATOMIC);
	pending->raw_size = pending->raw_data ? sz : 0;
	if (complete_now || !pending->raw_data) {
		pending->status = false;
		complete(&pending->ready);
	}
}

static bool sensor_hub_process_pending_field(struct hid_device *hdev,
					     struct hid_report *report,
					     struct hid_sensor_hub_device *hsdev,
					     const struct hid_field *field,
					     const u8 *raw_data, int size,
					     int field_idx, const u8 *ptr,
					     int sz)
{
	struct sensor_hub_pending *pending = &hsdev->pending;
	u32 attr_id = pending->attr_usage_id;
	bool want_ordinal = (attr_id & HID_USAGE_PAGE) == HID_UP_ORDINAL;
	bool is_ordinal = (field->logical & HID_USAGE_PAGE) == HID_UP_ORDINAL;
	bool is_ordinal1 = field->logical == (HID_UP_ORDINAL | 1);
	bool has_fallback;
	bool valid_nonzero;
	int next_off;
	s64 val = 0;

	if (!pending->status)
		return false;

	if (want_ordinal) {
		if (attr_id != field->logical)
			return false;
		if (pending->max_raw_size)
			sensor_hub_append_pending_chunk(hsdev, ptr, sz);
		else
			sensor_hub_store_pending_value(hsdev, ptr, sz, true);
		return false;
	}

	if (!is_ordinal) {
		if (attr_id != field->usage->hid && attr_id != field->logical)
			return false;

		hid_dbg(hdev, "data was pending ...\n");
		if (pending->max_raw_size) {
			sensor_hub_append_pending_chunk(hsdev, ptr, sz);
			return false;
		}

		valid_nonzero = sensor_hub_raw_value_in_range(field, ptr, sz,
							      &val) &&
				val != 0;
		next_off = (ptr - raw_data) + sz;
		has_fallback = !valid_nonzero &&
			       sensor_hub_has_ordinal1_fallback(report, hsdev,
								field_idx + 1,
								next_off, size,
								attr_id);
		sensor_hub_store_pending_value(hsdev, ptr, sz, !has_fallback);
		return has_fallback && pending->status;
	}

	if (!is_ordinal1 || pending->max_raw_size ||
	    attr_id != field->usage->hid)
		return false;

	if (!sensor_hub_global_field_has_value(report, hsdev, raw_data, size,
					       field_idx, field->usage->hid) &&
	    sensor_hub_raw_value_in_range(field, ptr, sz, NULL)) {
		sensor_hub_store_pending_value(hsdev, ptr, sz, true);
	} else if (pending->raw_data) {
		pending->status = false;
		complete(&pending->ready);
	}

	return false;
}

/*
 * Handle raw report as sent by device
 */
static int sensor_hub_raw_event(struct hid_device *hdev,
		struct hid_report *report, u8 *raw_data, int size)
{
	int i;
	u8 *ptr;
	int sz;
	struct sensor_hub_data *pdata = hid_get_drvdata(hdev);
	unsigned long flags;
	struct hid_sensor_hub_callbacks *callback = NULL;
	struct hid_collection *collection = NULL;
	void *priv = NULL;
	struct hid_sensor_hub_device *hsdev = NULL;
	bool any_deferred = false;

	hid_dbg(hdev, "sensor_hub_raw_event report id:0x%x size:%d type:%d\n",
			 report->id, size, report->type);
	hid_dbg(hdev, "maxfield:%d\n", report->maxfield);
	if (report->type != HID_INPUT_REPORT)
		return 1;

	ptr = raw_data;
	if (report->id)
		ptr++; /* Skip report id */

	spin_lock_irqsave(&pdata->lock, flags);

	for (i = 0; i < report->maxfield; ++i, ptr += sz) {
		struct hid_field *field = report->field[i];
		bool is_ordinal;
		bool is_ordinal1;

		sz = (field->report_size * field->report_count) / 8;
		if ((ptr - raw_data) + sz > size)
			break;
		if (!field->maxusage)
			continue;

		hid_dbg(hdev, "%d collection_index:%x hid:%x sz:%x\n",
				i, field->usage->collection_index,
				field->usage->hid, sz);
		collection = &hdev->collection[field->usage->collection_index];
		hid_dbg(hdev, "collection->usage %x\n",
					collection->usage);

		callback = sensor_hub_get_callback(hdev,
				field->physical ? field->physical :
						  field->application,
				field->usage[0].collection_index,
				&hsdev, &priv);
		if (!callback)
			continue;

		is_ordinal = (field->logical & HID_USAGE_PAGE) == HID_UP_ORDINAL;
		is_ordinal1 = field->logical == (HID_UP_ORDINAL | 1);

		if (hsdev->pending.status &&
		    sensor_hub_process_pending_field(hdev, report, hsdev, field,
						     raw_data, size, i, ptr, sz))
			any_deferred = true;

		if (!callback->capture_sample)
			continue;

		if (!is_ordinal) {
			u32 sample_id = field->logical ? field->logical :
							 field->usage->hid;

			callback->capture_sample(hsdev, sample_id, sz, ptr,
						 callback->pdev);
		} else if (is_ordinal1 &&
			   !sensor_hub_global_field_has_value(report, hsdev,
							      raw_data, size, i,
							      field->usage->hid) &&
			   sensor_hub_raw_value_in_range(field, ptr, sz, NULL)) {
			callback->capture_sample(hsdev, field->usage->hid, sz,
						 ptr, callback->pdev);
		}
	}

	if (any_deferred) {
		struct hid_sensor_hub_callbacks_list *cb_entry;
		unsigned long cb_flags;

		spin_lock_irqsave(&pdata->dyn_callback_lock, cb_flags);
		list_for_each_entry(cb_entry, &pdata->dyn_callback_list, list) {
			struct hid_sensor_hub_device *c_hsdev = cb_entry->hsdev;

			if (c_hsdev->pending.status &&
			    !c_hsdev->pending.max_raw_size &&
			    c_hsdev->pending.raw_data) {
				c_hsdev->pending.status = false;
				complete(&c_hsdev->pending.ready);
			}
		}
		spin_unlock_irqrestore(&pdata->dyn_callback_lock, cb_flags);
	}

	if (callback && collection && callback->send_event)
		callback->send_event(hsdev, collection->usage,
				callback->pdev);
	spin_unlock_irqrestore(&pdata->lock, flags);

	return 1;
}

int sensor_hub_device_open(struct hid_sensor_hub_device *hsdev)
{
	int ret = 0;
	struct sensor_hub_data *data =  hid_get_drvdata(hsdev->hdev);

	mutex_lock(&data->mutex);
	if (!data->ref_cnt) {
		ret = hid_hw_open(hsdev->hdev);
		if (ret) {
			hid_err(hsdev->hdev, "failed to open hid device\n");
			mutex_unlock(&data->mutex);
			return ret;
		}
	}
	data->ref_cnt++;
	mutex_unlock(&data->mutex);

	return ret;
}
EXPORT_SYMBOL_GPL(sensor_hub_device_open);

void sensor_hub_device_close(struct hid_sensor_hub_device *hsdev)
{
	struct sensor_hub_data *data =  hid_get_drvdata(hsdev->hdev);

	mutex_lock(&data->mutex);
	data->ref_cnt--;
	if (!data->ref_cnt)
		hid_hw_close(hsdev->hdev);
	mutex_unlock(&data->mutex);
}
EXPORT_SYMBOL_GPL(sensor_hub_device_close);

static const __u8 *sensor_hub_report_fixup(struct hid_device *hdev, __u8 *rdesc,
		unsigned int *rsize)
{
	/*
	 * Shinetech ASUS FHD webcam (3277:0059) HPD sensor uses 1-based enum
	 * indices (1..N) in firmware, but declares 0-based logical bounds
	 * (15 00 25 0X = 0..N-1) at 7 enum collections in its 971-byte report
	 * descriptor. Shift all 7 ranges to 1..N after verifying the bytes.
	 */
	if (hdev->vendor == USB_VENDOR_ID_SHINETECH &&
	    hdev->product == USB_DEVICE_ID_SHINETECH_ASUS_FHD_CAM &&
	    *rsize == 971) {
		static const unsigned int enum_offsets[] = {
			19, 44, 72, 106, 140, 450, 487
		};
		bool all_match = true;
		size_t idx;

		for (idx = 0; idx < ARRAY_SIZE(enum_offsets); idx++) {
			unsigned int off = enum_offsets[idx];

			if (rdesc[off] != 0x15 || rdesc[off + 1] != 0x00 ||
			    rdesc[off + 2] != 0x25 || rdesc[off + 3] < 0x02 ||
			    rdesc[off + 3] >= 0x7f) {
				all_match = false;
				break;
			}
		}

		if (all_match) {
			for (idx = 0; idx < ARRAY_SIZE(enum_offsets); idx++) {
				unsigned int off = enum_offsets[idx];

				rdesc[off + 1] = 0x01;
				rdesc[off + 3] += 1;
			}
			hid_info(hdev,
				 "Fixed Shinetech HPD report descriptor 1-based enum bounds\n");
		}
	}

	/*
	 * Checks if the report descriptor of Thinkpad Helix 2 has a logical
	 * minimum for magnetic flux axis greater than the maximum.
	 */
	if (hdev->product == USB_DEVICE_ID_TEXAS_INSTRUMENTS_LENOVO_YOGA &&
		*rsize == 2558 && rdesc[913] == 0x17 && rdesc[914] == 0x40 &&
		rdesc[915] == 0x81 && rdesc[916] == 0x08 &&
		rdesc[917] == 0x00 && rdesc[918] == 0x27 &&
		rdesc[921] == 0x07 && rdesc[922] == 0x00) {
		/* Sets negative logical minimum for mag x, y and z */
		rdesc[914] = rdesc[935] = rdesc[956] = 0xc0;
		rdesc[915] = rdesc[936] = rdesc[957] = 0x7e;
		rdesc[916] = rdesc[937] = rdesc[958] = 0xf7;
		rdesc[917] = rdesc[938] = rdesc[959] = 0xff;
	}

	return rdesc;
}

static int sensor_hub_probe(struct hid_device *hdev,
				const struct hid_device_id *id)
{
	int ret;
	struct sensor_hub_data *sd;
	int i;
	char *name;
	int dev_cnt;
	struct hid_sensor_hub_device *hsdev;
	struct hid_sensor_hub_device *last_hsdev = NULL;
	struct hid_sensor_hub_device *collection_hsdev = NULL;

	sd = devm_kzalloc_obj(&hdev->dev, *sd);
	if (!sd) {
		hid_err(hdev, "cannot allocate Sensor data\n");
		return -ENOMEM;
	}

	hid_set_drvdata(hdev, sd);

	spin_lock_init(&sd->lock);
	spin_lock_init(&sd->dyn_callback_lock);
	mutex_init(&sd->mutex);
	ret = hid_parse(hdev);
	if (ret) {
		hid_err(hdev, "parse failed\n");
		return ret;
	}
	INIT_LIST_HEAD(&hdev->inputs);

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT | HID_CONNECT_DRIVER);
	if (ret) {
		hid_err(hdev, "hw start failed\n");
		return ret;
	}
	INIT_LIST_HEAD(&sd->dyn_callback_list);
	sd->hid_sensor_client_cnt = 0;

	dev_cnt = sensor_hub_get_physical_device_count(hdev);
	if (dev_cnt > HID_MAX_PHY_DEVICES) {
		hid_err(hdev, "Invalid Physical device count\n");
		ret = -EINVAL;
		goto err_stop_hw;
	}
	sd->hid_sensor_hub_client_devs = devm_kzalloc_objs(&hdev->dev,
							   struct mfd_cell,
							   dev_cnt);
	if (sd->hid_sensor_hub_client_devs == NULL) {
		hid_err(hdev, "Failed to allocate memory for mfd cells\n");
		ret = -ENOMEM;
		goto err_stop_hw;
	}

	for (i = 0; i < hdev->maxcollection; ++i) {
		struct hid_collection *collection = &hdev->collection[i];

		if (collection->type == HID_COLLECTION_PHYSICAL ||
		    collection->type == HID_COLLECTION_APPLICATION) {

			hsdev = devm_kzalloc_obj(&hdev->dev, *hsdev);
			if (!hsdev) {
				hid_err(hdev, "cannot allocate hid_sensor_hub_device\n");
				ret = -ENOMEM;
				goto err_stop_hw;
			}
			hsdev->hdev = hdev;
			hsdev->vendor_id = hdev->vendor;
			hsdev->product_id = hdev->product;
			hsdev->usage = collection->usage;
			hsdev->mutex_ptr = devm_kzalloc_obj(&hdev->dev,
							    struct mutex);
			if (!hsdev->mutex_ptr) {
				ret = -ENOMEM;
				goto err_stop_hw;
			}
			mutex_init(hsdev->mutex_ptr);
			hsdev->start_collection_index = i;
			if (last_hsdev)
				last_hsdev->end_collection_index = i;
			last_hsdev = hsdev;
			name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
					      "HID-SENSOR-%x",
					      collection->usage);
			if (name == NULL) {
				hid_err(hdev, "Failed MFD device name\n");
				ret = -ENOMEM;
				goto err_stop_hw;
			}
			sd->hid_sensor_hub_client_devs[
				sd->hid_sensor_client_cnt].name = name;
			sd->hid_sensor_hub_client_devs[
				sd->hid_sensor_client_cnt].platform_data =
							hsdev;
			sd->hid_sensor_hub_client_devs[
				sd->hid_sensor_client_cnt].pdata_size =
							sizeof(*hsdev);
			hid_dbg(hdev, "Adding %s:%d\n", name,
					hsdev->start_collection_index);
			sd->hid_sensor_client_cnt++;
			if (collection_hsdev)
				collection_hsdev->end_collection_index = i;
			if (collection->type == HID_COLLECTION_APPLICATION &&
			    collection->usage == HID_USAGE_SENSOR_COLLECTION)
				collection_hsdev = hsdev;
		}
	}
	if (last_hsdev)
		last_hsdev->end_collection_index = i;
	if (collection_hsdev)
		collection_hsdev->end_collection_index = i;

	ret = mfd_add_hotplug_devices(&hdev->dev,
			sd->hid_sensor_hub_client_devs,
			sd->hid_sensor_client_cnt);
	if (ret < 0)
		goto err_stop_hw;

	return ret;

err_stop_hw:
	hid_hw_stop(hdev);

	return ret;
}

static int sensor_hub_finalize_pending_fn(struct device *dev, void *data)
{
	struct hid_sensor_hub_device *hsdev = dev->platform_data;

	if (hsdev->pending.status)
		complete(&hsdev->pending.ready);

	return 0;
}

static void sensor_hub_remove(struct hid_device *hdev)
{
	struct sensor_hub_data *data = hid_get_drvdata(hdev);
	unsigned long flags;

	hid_dbg(hdev, " hardware removed\n");
	hid_hw_close(hdev);
	hid_hw_stop(hdev);

	spin_lock_irqsave(&data->lock, flags);
	device_for_each_child(&hdev->dev, NULL,
			      sensor_hub_finalize_pending_fn);
	spin_unlock_irqrestore(&data->lock, flags);

	mfd_remove_devices(&hdev->dev);
	mutex_destroy(&data->mutex);
}

static const struct hid_device_id sensor_hub_devices[] = {
	{ HID_DEVICE(HID_BUS_ANY, HID_GROUP_SENSOR_HUB, HID_ANY_ID,
		     HID_ANY_ID) },
	{ }
};
MODULE_DEVICE_TABLE(hid, sensor_hub_devices);

static struct hid_driver sensor_hub_driver = {
	.name = "hid-sensor-hub",
	.id_table = sensor_hub_devices,
	.probe = sensor_hub_probe,
	.remove = sensor_hub_remove,
	.raw_event = sensor_hub_raw_event,
	.report_fixup = sensor_hub_report_fixup,
	.suspend = pm_ptr(sensor_hub_suspend),
	.resume = pm_ptr(sensor_hub_resume),
	.reset_resume = pm_ptr(sensor_hub_reset_resume),
};
module_hid_driver(sensor_hub_driver);

MODULE_DESCRIPTION("HID Sensor Hub driver");
MODULE_AUTHOR("Srinivas Pandruvada <srinivas.pandruvada@intel.com>");
MODULE_LICENSE("GPL");
