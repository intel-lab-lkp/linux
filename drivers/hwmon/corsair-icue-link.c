// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * corsair-icue-link.c - Linux hwmon driver for Corsair iCUE LINK System Hub
 *
 * Copyright (c) 2026 Sofia Schneider <sofia@schn.dev>
 *
 * Communicates with the hub using 513-byte HID output reports and 512-byte
 * HID input reports (no numbered Report IDs). The driver connects with
 * HID_CONNECT_HIDRAW so userspace tools can still control RGB/LCD features,
 * though concurrent hidraw access can interleave reports.
 */

#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/hid.h>
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define USB_VENDOR_ID_CORSAIR                   0x1b1c
#define USB_PRODUCT_ID_CORSAIR_ICUE_LINK        0x0c3f

#define MAX_SUBDEVICES          24
#define CMD_TIMEOUT_MS          1000
#define KEEPALIVE_INTERVAL_MS   15000
#define HEADER_SIZE     3
#define IN_BUFFER_SIZE  512
#define OUT_BUFFER_SIZE (IN_BUFFER_SIZE + 1)
#define MAX_WRITE_SIZE  (7 + (4 * MAX_SUBDEVICES))

#define ENDPOINT_ID_GET_SPEED           0x17
#define ENDPOINT_ID_SET_SPEED           0x18
#define ENDPOINT_ID_GET_TEMP            0x21
#define ENDPOINT_ID_GET_SUBDEVICES      0x36

#define DATA_TYPE_GET_SPEED             0x25
#define DATA_TYPE_SET_SPEED             0x07
#define DATA_TYPE_GET_TEMP              0x10
#define DATA_TYPE_GET_SUBDEVICES        0x21

struct cmd {
	const u8 *bytes;
	u8 len;
};

#define DEFINE_CMD(...) { .bytes = (const u8[]){ __VA_ARGS__ }, \
			  .len = sizeof((const u8[]){ __VA_ARGS__ }) }

/*
 * Hub HID packet layout:
 * - Output (513 bytes): [0]=0x00 (Report ID), [1]=0x00, [2]=0x01, [3..]=cmd + payload
 * - Input  (512 bytes): [0..1]=0x00, [2]=cmd echo, [3]=status (0x00=ok, 0x03=wrong mode),
 *                       [4..5]=data type (for endpoint reads), [6..]=payload
 *
 * Endpoint transactions follow: ENTER_SW_MODE -> CLOSE -> OPEN -> READ/WRITE -> CLOSE.
 * Closing before opening clears any stale endpoint handle left open by another client.
 */
static const struct cmd CMD_ENTER_HW_MODE       = DEFINE_CMD(0x01, 0x03, 0x00, 0x01);
static const struct cmd CMD_ENTER_SW_MODE       = DEFINE_CMD(0x01, 0x03, 0x00, 0x02);
static const struct cmd CMD_GET_FIRMWARE        = DEFINE_CMD(0x02, 0x13);
static const struct cmd CMD_CLOSE_ENDPOINT      = DEFINE_CMD(0x05, 0x01, 0x01);
static const struct cmd CMD_OPEN_ENDPOINT       = DEFINE_CMD(0x0d, 0x01);
static const struct cmd CMD_WRITE_ENDPOINT      = DEFINE_CMD(0x06, 0x01);
static const struct cmd CMD_READ_ENDPOINT       = DEFINE_CMD(0x08, 0x01);

#define CAP_TEMP        BIT(0)
#define CAP_SPEED       BIT(1)
#define CAP_PWM         BIT(2)

struct subdev_info {
	const u8 id;
	const u8 model;
	const char *name;
};

struct subdev {
	const char *name;
	int temperature;
	u16 rpm;
	u8 channel;
	u8 caps;
	u8 pwm_value;
	u8 pwm_enable;
	bool pwm_set;
	bool rpm_valid;
	bool temp_valid;
};

static const struct subdev_info subdevice_info_list[] = {
	{ .id = 0x01, .model = 0x00, .name = "iCUE LINK QX RGB" },
	{ .id = 0x02, .model = 0x00, .name = "iCUE LINK LX RGB" },
	{ .id = 0x03, .model = 0x00, .name = "iCUE LINK RX RGB MAX" },
	{ .id = 0x13, .model = 0x00, .name = "iCUE LINK RX" },
	{ .id = 0x0f, .model = 0x00, .name = "iCUE LINK RX RGB" },
	{ .id = 0x04, .model = 0x00, .name = "iCUE LINK RX MAX" },
	{ .id = 0x07, .model = 0x02, .name = "iCUE LINK H150i" },
	{ .id = 0x07, .model = 0x05, .name = "iCUE LINK H150i" },
	{ .id = 0x07, .model = 0x01, .name = "iCUE LINK H115i" },
	{ .id = 0x07, .model = 0x03, .name = "iCUE LINK H170i" },
	{ .id = 0x07, .model = 0x00, .name = "iCUE LINK H100i" },
	{ .id = 0x07, .model = 0x04, .name = "iCUE LINK H100i" },
	{ .id = 0x09, .model = 0x00, .name = "iCUE LINK XC7 ELITE" },
	{ .id = 0x09, .model = 0x01, .name = "iCUE LINK XC7 ELITE" },
	{ .id = 0x0a, .model = 0x00, .name = "iCUE LINK XG3 HYBRID" },
	{ .id = 0x0c, .model = 0x00, .name = "iCUE LINK XD5 ELITE" },
	{ .id = 0x0c, .model = 0x01, .name = "iCUE LINK XD5 ELITE" },
	{ .id = 0x19, .model = 0x00, .name = "iCUE LINK XD6 ELITE" },
	{ .id = 0x19, .model = 0x01, .name = "iCUE LINK XD6 ELITE" },
	{ .id = 0x10, .model = 0x00, .name = "VRM Cooler Module" },
	{ .id = 0x11, .model = 0x00, .name = "iCUE LINK TITAN 240" },
	{ .id = 0x11, .model = 0x04, .name = "iCUE LINK TITAN 240" },
	{ .id = 0x11, .model = 0x02, .name = "iCUE LINK TITAN 360" },
	{ .id = 0x11, .model = 0x05, .name = "iCUE LINK TITAN 360" },
	{ .id = 0x11, .model = 0x01, .name = "iCUE LINK TITAN 280" },
	{ .id = 0x11, .model = 0x03, .name = "iCUE LINK TITAN 420" },
	{ .id = 0x1b, .model = 0x00, .name = "iCUE COMMANDER DUO" },
	{ .id = 0x0b, .model = 0x00, .name = "iCUE LINK HX1000i" },
	{ .id = 0x0b, .model = 0x01, .name = "iCUE LINK HX1200i" },
	{ .id = 0x0b, .model = 0x02, .name = "iCUE LINK HX1500i" },
	{ .id = 0x1a, .model = 0x01, .name = "iCUE LINK GENERIC AIO PUMP" },
	{ .id = 0x1a, .model = 0x00, .name = "iCUE LINK FANS" },
};

struct icue_link_device {
	struct hid_device *hdev;
	struct device *hwmon_dev;

	struct completion wait_input;
	/* Protects wait_input, in_buffer, and expected_cmd */
	spinlock_t wait_input_lock;

	/* Serializes USB HID command transactions and subdevice state */
	struct mutex mutex;
	struct delayed_work keepalive_work;
	u8 *out_buffer;
	u8 *in_buffer;
	u8 expected_cmd;

	struct subdev subdevice_list[MAX_SUBDEVICES];
	u8 subdevice_count;
	u8 firmware_ver[4];
	bool suspended;

	u64 last_read_temperature;      /* In jiffies */
	u64 last_read_speed;            /* In jiffies */
};

static int icue_link_send_command(struct icue_link_device *drvdata, const struct cmd *cmd, u8 *data,
				  size_t data_len, u8 *input, size_t input_len)
{
	int ret;

	if (data_len > OUT_BUFFER_SIZE - HEADER_SIZE - cmd->len || input_len > IN_BUFFER_SIZE)
		return -EINVAL;

	memset(drvdata->out_buffer, 0x00, OUT_BUFFER_SIZE);

	drvdata->out_buffer[2] = 0x01;
	memcpy(drvdata->out_buffer + HEADER_SIZE, cmd->bytes, cmd->len);
	if (data)
		memcpy(drvdata->out_buffer + HEADER_SIZE + cmd->len, data, data_len);

	/*
	 * Disable interrupts to stop raw_event from interrupting mid-reinit.
	 * Reinit is needed since hidraw can trigger raw_event and mark the completion as done.
	 */
	spin_lock_irq(&drvdata->wait_input_lock);
	drvdata->expected_cmd = cmd->bytes[0];
	reinit_completion(&drvdata->wait_input);
	spin_unlock_irq(&drvdata->wait_input_lock);

	ret = hid_hw_output_report(drvdata->hdev, drvdata->out_buffer, OUT_BUFFER_SIZE);
	if (ret < 0)
		return ret;

	if (!wait_for_completion_timeout(&drvdata->wait_input, msecs_to_jiffies(CMD_TIMEOUT_MS)))
		return -ETIMEDOUT;

	spin_lock_irq(&drvdata->wait_input_lock);
	if (drvdata->in_buffer[2] != cmd->bytes[0] || drvdata->in_buffer[3] != 0x00) {
		ret = -EPROTO;
		goto unlock_spin;
	}
	if (input)
		memcpy(input, drvdata->in_buffer, input_len);
	ret = 0;

unlock_spin:
	spin_unlock_irq(&drvdata->wait_input_lock);

	return ret;
}

static int icue_link_read_endpoint(struct icue_link_device *drvdata, u8 *buf, size_t len,
				   u8 endpoint_id, bool continuation)
{
	size_t expected_len = continuation ? IN_BUFFER_SIZE * 2 : IN_BUFFER_SIZE;
	int close_ret, ret;
	u8 type;

	if (len < expected_len)
		return -EINVAL;

	switch (endpoint_id) {
	case ENDPOINT_ID_GET_SPEED:
		type = DATA_TYPE_GET_SPEED;
		break;
	case ENDPOINT_ID_GET_TEMP:
		type = DATA_TYPE_GET_TEMP;
		break;
	case ENDPOINT_ID_GET_SUBDEVICES:
		type = DATA_TYPE_GET_SUBDEVICES;
		break;
	default:
		return -EINVAL;
	}

	/*
	 * The hub silently drops back to hardware mode after ~40s of USB inactivity,
	 * and endpoint reads fail in hardware mode, so ensure software mode first.
	 */
	ret = icue_link_send_command(drvdata, &CMD_ENTER_SW_MODE, NULL, 0, NULL, 0);
	if (ret)
		return ret;

	ret = icue_link_send_command(drvdata, &CMD_CLOSE_ENDPOINT, &endpoint_id, 1, NULL, 0);
	if (ret)
		return ret;

	ret = icue_link_send_command(drvdata, &CMD_OPEN_ENDPOINT, &endpoint_id, 1, NULL, 0);
	if (ret)
		return ret;

	ret = icue_link_send_command(drvdata, &CMD_READ_ENDPOINT, NULL, 0, buf, IN_BUFFER_SIZE);
	if (ret)
		goto close_endpoint;

	if (buf[4] != type || buf[5] != 0x00) {
		ret = -EPROTO;
		goto close_endpoint;
	}

	if (continuation) {
		ret = icue_link_send_command(drvdata, &CMD_READ_ENDPOINT, NULL, 0,
					     buf + IN_BUFFER_SIZE, IN_BUFFER_SIZE);
		if (ret)
			goto close_endpoint;
	}

close_endpoint:
	close_ret = icue_link_send_command(drvdata, &CMD_CLOSE_ENDPOINT, &endpoint_id, 1, NULL, 0);

	return ret ? ret : close_ret;
}

static int icue_link_write_endpoint(struct icue_link_device *drvdata, u8 *buf, size_t len,
				    u8 endpoint_id)
{
	int close_ret, ret;

	ret = icue_link_send_command(drvdata, &CMD_ENTER_SW_MODE, NULL, 0, NULL, 0);
	if (ret)
		return ret;

	ret = icue_link_send_command(drvdata, &CMD_CLOSE_ENDPOINT, &endpoint_id, 1, NULL, 0);
	if (ret)
		return ret;

	ret = icue_link_send_command(drvdata, &CMD_OPEN_ENDPOINT, &endpoint_id, 1, NULL, 0);
	if (ret)
		return ret;

	ret = icue_link_send_command(drvdata, &CMD_WRITE_ENDPOINT, buf, len, NULL, 0);

	close_ret = icue_link_send_command(drvdata, &CMD_CLOSE_ENDPOINT, &endpoint_id, 1, NULL, 0);

	return ret ? ret : close_ret;
}

static int icue_link_enter_hw_mode(struct icue_link_device *drvdata)
{
	int ret;

	ret = icue_link_send_command(drvdata, &CMD_ENTER_HW_MODE, NULL, 0, NULL, 0);
	if (ret)
		hid_notice(drvdata->hdev, "Failed to enter hardware mode. %d\n", ret);

	return ret;
}

static int icue_link_get_fw_version(struct icue_link_device *drvdata)
{
	int ret;
	u8 buf[8] = { 0 };

	ret = icue_link_send_command(drvdata, &CMD_GET_FIRMWARE, NULL, 0, buf, sizeof(buf));
	if (ret) {
		hid_notice(drvdata->hdev, "Failed to read firmware version.\n");
		return ret;
	}

	memcpy(drvdata->firmware_ver, buf + 4, 4);

	return 0;
}

static const char *icue_link_match_subdevice_name(u8 id, u8 model)
{
	for (int i = 0; i < ARRAY_SIZE(subdevice_info_list); i++)
		if (subdevice_info_list[i].id == id && subdevice_info_list[i].model == model)
			return subdevice_info_list[i].name;

	return "iCUE LINK Subdevice";
}

/*
 * Speed and temperature payload format:
 * - buf[6]: total 3-byte slot count, including the hub itself at slot 0
 * - buf[7 + channel * 3]: [0]=status (0x00=available), [1..2]=le16 value
 *   (RPM for speed; signed 0.1 degC for temperature)
 */
static int icue_link_parse_speed(struct icue_link_device *drvdata)
{
	u8 buf[IN_BUFFER_SIZE] = { 0 };
	u8 count;
	int ret;

	ret = icue_link_read_endpoint(drvdata, buf, IN_BUFFER_SIZE, ENDPOINT_ID_GET_SPEED, false);
	if (ret) {
		hid_err(drvdata->hdev, "Failed to read subdevice speed.\n");
		return ret;
	}

	drvdata->last_read_speed = get_jiffies_64();

	count = min_t(u8, buf[6], (IN_BUFFER_SIZE - 7) / 3);
	for (u8 chan = 0; chan < drvdata->subdevice_count; chan++) {
		struct subdev *subdev = &drvdata->subdevice_list[chan];
		u8 *data;

		if (subdev->channel >= count) {
			subdev->rpm_valid = false;
			continue;
		}

		data = buf + 7 + subdev->channel * 3;
		if (data[0] != 0x00) {
			subdev->rpm_valid = false;
			continue;
		}

		subdev->rpm = get_unaligned_le16(data + 1);
		subdev->rpm_valid = true;
	}

	return 0;
}

static int icue_link_parse_temperature(struct icue_link_device *drvdata)
{
	u8 buf[IN_BUFFER_SIZE] = { 0 };
	u8 count;
	int ret;

	ret = icue_link_read_endpoint(drvdata, buf, IN_BUFFER_SIZE, ENDPOINT_ID_GET_TEMP, false);
	if (ret) {
		hid_err(drvdata->hdev, "Failed to read subdevice temperature.\n");
		return ret;
	}

	drvdata->last_read_temperature = get_jiffies_64();

	count = min_t(u8, buf[6], (IN_BUFFER_SIZE - 7) / 3);
	for (u8 chan = 0; chan < drvdata->subdevice_count; chan++) {
		struct subdev *subdev = &drvdata->subdevice_list[chan];
		u8 *data;

		if (subdev->channel >= count) {
			subdev->temp_valid = false;
			continue;
		}

		data = buf + 7 + subdev->channel * 3;
		if (data[0] != 0x00) {
			subdev->temp_valid = false;
			continue;
		}

		subdev->temperature = (s16)get_unaligned_le16(data + 1) * 100;
		subdev->temp_valid = true;
	}

	return 0;
}

static int icue_link_parse_subdevices(struct icue_link_device *drvdata)
{
	u8 *buf;
	u8 channels;
	int ret;

	mutex_lock(&drvdata->mutex);

	u8 *fw_ver = drvdata->firmware_ver;
	/* Firmware v2.5 and above supports a continuation packet, raising max subdevices to 24 */
	bool continuation = (fw_ver[0] == 2 && fw_ver[1] >= 5) || fw_ver[0] >= 3;
	size_t len = continuation ? IN_BUFFER_SIZE * 2 : IN_BUFFER_SIZE;

	buf = kzalloc(len, GFP_KERNEL);
	if (!buf) {
		ret = -ENOMEM;
		goto unlock_mutex;
	}

	ret = icue_link_read_endpoint(drvdata, buf, len, ENDPOINT_ID_GET_SUBDEVICES, continuation);
	if (ret)
		goto unlock_mutex;

	if (continuation)
		memmove(buf + IN_BUFFER_SIZE, buf + IN_BUFFER_SIZE + 4, IN_BUFFER_SIZE - 4);

	/*
	 * Byte 6 is the highest occupied channel index
	 * Channels start at 0x01, since 0x00 is the hub itself
	 */
	channels = buf[6];
	size_t valid_len = continuation ? (IN_BUFFER_SIZE * 2 - 4) : IN_BUFFER_SIZE;
	u8 *end = buf + valid_len;
	u8 *data = buf + 7;

	/*
	 * Each occupied channel entry starts with an 8-byte header:
	 * [2]=device id, [3]=model, [7]=ASCII device ID length (0 if empty),
	 * followed by id_len bytes of ASCII device ID.
	 */
	for (int chan = 1; chan <= channels && drvdata->subdevice_count < MAX_SUBDEVICES; chan++) {
		if (end - data < 8) {
			ret = -EPROTO;
			goto unlock_mutex;
		}

		u8 id_len = data[7];

		if (id_len == 0x00) {
			data += 8;
			continue;
		}

		/*
		 * Hub firmware can drop a byte across the 512-byte continuation
		 * boundary, leaving the ASCII device ID shorter than id_len and
		 * immediately followed by the next entry's leading 0x00 byte.
		 */
		size_t avail = end - (data + 8);
		size_t actual_id_len = strnlen((const char *)(data + 8),
					       min_t(size_t, id_len, avail));
		if (actual_id_len == avail && actual_id_len < id_len) {
			ret = -EPROTO;
			goto unlock_mutex;
		}

		u8 id = data[2];
		u8 model = data[3];
		const char *name = icue_link_match_subdevice_name(id, model);

		data += 8 + actual_id_len;

		drvdata->subdevice_list[drvdata->subdevice_count++] =
			(struct subdev){ .channel = chan, .name = name, .pwm_enable = 2 };
	}

	/* Probe live speed and temperature responses once to detect channel capabilities */
	ret = icue_link_parse_speed(drvdata);
	if (ret)
		goto unlock_mutex;

	ret = icue_link_parse_temperature(drvdata);
	if (ret)
		goto unlock_mutex;

	for (u8 i = 0; i < drvdata->subdevice_count; i++) {
		struct subdev *subdev = &drvdata->subdevice_list[i];

		if (subdev->rpm_valid)
			subdev->caps |= CAP_SPEED | CAP_PWM;
		if (subdev->temp_valid)
			subdev->caps |= CAP_TEMP;
	}

unlock_mutex:
	mutex_unlock(&drvdata->mutex);
	kfree(buf);
	return ret;
}

static int icue_link_get_data(struct icue_link_device *drvdata, u8 endpoint_id, u8 channel,
			      long *val)
{
	int ret = 0;

	mutex_lock(&drvdata->mutex);

	if (drvdata->suspended) {
		ret = -EBUSY;
		goto unlock_mutex;
	}

	if (endpoint_id == ENDPOINT_ID_GET_SPEED) {
		if (time_after64(get_jiffies_64(), drvdata->last_read_speed + HZ)) {
			ret = icue_link_parse_speed(drvdata);
			if (ret)
				goto unlock_mutex;
		}

		if (!drvdata->subdevice_list[channel].rpm_valid) {
			ret = -ENODATA;
			goto unlock_mutex;
		}
		*val = drvdata->subdevice_list[channel].rpm;
	} else if (endpoint_id == ENDPOINT_ID_GET_TEMP) {
		if (time_after64(get_jiffies_64(), drvdata->last_read_temperature + HZ)) {
			ret = icue_link_parse_temperature(drvdata);
			if (ret)
				goto unlock_mutex;
		}

		if (!drvdata->subdevice_list[channel].temp_valid) {
			ret = -ENODATA;
			goto unlock_mutex;
		}
		*val = drvdata->subdevice_list[channel].temperature;
	}

unlock_mutex:
	mutex_unlock(&drvdata->mutex);
	return ret;
}

static int icue_link_create_speed_data(u8 *channels, u8 *speeds, size_t data_len, u8 *buf,
				       size_t buf_len)
{
	/*
	 * Header format (7 bytes):
	 * [0..3] = payload length after this 4-byte header (little-endian)
	 * [4,5]  = data type
	 * [6]    = number of channels
	 *
	 * After the last byte of the header, a packed array of channel data follows.
	 *
	 * Channel data format (4 bytes):
	 * [0]   = channel number
	 * [1]   = 0x00
	 * [2]   = pwm percent
	 * [3]   = 0x00
	 */

	int total_len, payload_len;

	if (data_len > MAX_SUBDEVICES)
		return -EINVAL;

	total_len = 7 + (4 * data_len);
	payload_len = total_len - 4;

	if (buf_len < total_len)
		return -EINVAL;

	put_unaligned_le32(payload_len, buf);
	buf[4] = DATA_TYPE_SET_SPEED;
	buf[6] = data_len;

	for (int channel = 0; channel < data_len; channel++) {
		u8 *data = buf + 7 + channel * 4;

		data[0] = channels[channel];
		data[2] = speeds[channel];
	}

	return total_len;
}

static int icue_link_set_data(struct icue_link_device *drvdata, u8 channel, long val)
{
	u8 buf[MAX_WRITE_SIZE] = { 0 };
	int len, ret;

	if (val < 0 || val > 255)
		return -EINVAL;

	u8 percent = DIV_ROUND_CLOSEST(val * 100, 255);

	len = icue_link_create_speed_data(&drvdata->subdevice_list[channel].channel, &percent, 1,
					  buf, MAX_WRITE_SIZE);
	if (len < 0)
		return len;

	ret = icue_link_write_endpoint(drvdata, buf, len, ENDPOINT_ID_SET_SPEED);
	if (!ret) {
		drvdata->subdevice_list[channel].pwm_value = val;
		drvdata->subdevice_list[channel].pwm_set = true;
	}

	return ret;
}

static int icue_link_apply_manual_speeds(struct icue_link_device *drvdata, int skip_channel)
{
	u8 channels[MAX_SUBDEVICES] = { 0 };
	u8 speeds[MAX_SUBDEVICES] = { 0 };
	u8 buf[MAX_WRITE_SIZE] = { 0 };
	u8 to_change_count = 0;
	int len;

	for (int i = 0; i < drvdata->subdevice_count; i++) {
		struct subdev *subdev = &drvdata->subdevice_list[i];

		if (i == skip_channel || subdev->pwm_enable == 2)
			continue;
		if (subdev->pwm_enable == 1 && !subdev->pwm_set)
			continue;

		channels[to_change_count] = subdev->channel;
		speeds[to_change_count] = DIV_ROUND_CLOSEST(subdev->pwm_value * 100, 255);
		to_change_count++;
	}

	if (to_change_count == 0)
		return 0;

	len = icue_link_create_speed_data(channels, speeds, to_change_count, buf, MAX_WRITE_SIZE);
	if (len < 0)
		return len;

	return icue_link_write_endpoint(drvdata, buf, len, ENDPOINT_ID_SET_SPEED);
}

static int icue_link_reset_speed(struct icue_link_device *drvdata, u8 skip_channel)
{
	int ret;

	/*
	 * The hub protocol has no per-channel "return to auto" command. Entering
	 * hardware mode resets all channels to their onboard curves; re-entering
	 * software mode (via write_endpoint) and re-applying only the remaining
	 * manual channels leaves untouched channels on their hardware curves.
	 */
	ret = icue_link_enter_hw_mode(drvdata);
	if (ret)
		return ret;

	return icue_link_apply_manual_speeds(drvdata, skip_channel);
}

static int icue_link_read_string(struct device *dev, enum hwmon_sensor_types type, u32 attr,
				 int channel, const char **str)
{
	struct icue_link_device *drvdata = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_fan:
		switch (attr) {
		case hwmon_fan_label:
			*str = drvdata->subdevice_list[channel].name;
			return 0;
		default:
			break;
		}
		break;
	case hwmon_temp:
		switch (attr) {
		case hwmon_temp_label:
			*str = drvdata->subdevice_list[channel].name;
			return 0;
		default:
			break;
		}
		break;
	default:
		break;
	}

	return -EOPNOTSUPP;
}

static int icue_link_read(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel,
			  long *val)
{
	struct icue_link_device *drvdata = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_fan:
		switch (attr) {
		case hwmon_fan_input:
			return icue_link_get_data(drvdata, ENDPOINT_ID_GET_SPEED, channel, val);
		default:
			break;
		}
		break;
	case hwmon_temp:
		switch (attr) {
		case hwmon_temp_input:
			return icue_link_get_data(drvdata, ENDPOINT_ID_GET_TEMP, channel, val);
		default:
			break;
		}
		break;
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
			mutex_lock(&drvdata->mutex);
			*val = drvdata->subdevice_list[channel].pwm_value;
			mutex_unlock(&drvdata->mutex);
			return 0;
		case hwmon_pwm_enable:
			mutex_lock(&drvdata->mutex);
			*val = drvdata->subdevice_list[channel].pwm_enable;
			mutex_unlock(&drvdata->mutex);
			return 0;
		default:
			break;
		}
		break;
	default:
		break;
	}

	return -EOPNOTSUPP;
}

static bool icue_link_has_manual_pwm(struct icue_link_device *drvdata)
{
	for (u8 i = 0; i < drvdata->subdevice_count; i++)
		if (drvdata->subdevice_list[i].pwm_enable != 2)
			return true;

	return false;
}

static void icue_link_keepalive_work(struct work_struct *work)
{
	struct icue_link_device *drvdata =
		container_of(work, struct icue_link_device, keepalive_work.work);

	mutex_lock(&drvdata->mutex);

	if (drvdata->suspended || !icue_link_has_manual_pwm(drvdata))
		goto unlock_mutex;

	/*
	 * The hub reverts to hardware mode after ~38-40s of USB inactivity,
	 * dropping manual PWM speeds. Periodically refresh software mode.
	 */
	icue_link_send_command(drvdata, &CMD_ENTER_SW_MODE, NULL, 0, NULL, 0);

	schedule_delayed_work(&drvdata->keepalive_work,
			      msecs_to_jiffies(KEEPALIVE_INTERVAL_MS));

unlock_mutex:
	mutex_unlock(&drvdata->mutex);
}

static int icue_link_write(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel,
			   long val)
{
	struct icue_link_device *drvdata = dev_get_drvdata(dev);
	struct subdev *subdev = &drvdata->subdevice_list[channel];
	int ret = 0;

	if (type != hwmon_pwm)
		return -EOPNOTSUPP;

	mutex_lock(&drvdata->mutex);

	if (drvdata->suspended) {
		ret = -EBUSY;
		goto unlock_mutex;
	}

	switch (attr) {
	case hwmon_pwm_input:
		if (subdev->pwm_enable != 1) {
			ret = -EOPNOTSUPP;
			break;
		}
		ret = icue_link_set_data(drvdata, channel, val);
		break;
	case hwmon_pwm_enable:
		if (val < 0 || val > 2) {
			ret = -EINVAL;
			break;
		}
		if (val == 0)
			ret = icue_link_set_data(drvdata, channel, 255);
		else if (val == 1 && subdev->pwm_set)
			ret = icue_link_set_data(drvdata, channel, subdev->pwm_value);
		else if (val == 2)
			ret = icue_link_reset_speed(drvdata, channel);

		if (!ret) {
			subdev->pwm_enable = val;
			if (val != 2)
				schedule_delayed_work(&drvdata->keepalive_work,
						      msecs_to_jiffies(KEEPALIVE_INTERVAL_MS));
			else if (!icue_link_has_manual_pwm(drvdata))
				cancel_delayed_work(&drvdata->keepalive_work);
		}
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}

unlock_mutex:
	mutex_unlock(&drvdata->mutex);
	return ret;
}

static umode_t icue_link_is_visible(const void *data, enum hwmon_sensor_types type, u32 attr,
				    int channel)
{
	const struct icue_link_device *drvdata = data;

	if (channel >= drvdata->subdevice_count)
		return 0;

	switch (type) {
	case hwmon_fan:
		if (!(drvdata->subdevice_list[channel].caps & CAP_SPEED))
			break;

		switch (attr) {
		case hwmon_fan_input:
			return 0444;
		case hwmon_fan_label:
			return 0444;
		default:
			break;
		}
		break;
	case hwmon_temp:
		if (!(drvdata->subdevice_list[channel].caps & CAP_TEMP))
			break;

		switch (attr) {
		case hwmon_temp_input:
			return 0444;
		case hwmon_temp_label:
			return 0444;
		default:
			break;
		}
		break;
	case hwmon_pwm:
		if (!(drvdata->subdevice_list[channel].caps & CAP_PWM))
			break;

		switch (attr) {
		case hwmon_pwm_input:
			return 0644;
		case hwmon_pwm_enable:
			return 0644;
		default:
			break;
		}
		break;
	default:
		break;
	}

	return 0;
}

static const struct hwmon_ops icue_link_hwmon_ops = {
	.is_visible = icue_link_is_visible,
	.read = icue_link_read,
	.read_string = icue_link_read_string,
	.write = icue_link_write,
};

static const struct hwmon_channel_info * const icue_link_info[] = {
	HWMON_CHANNEL_INFO(chip,
			   HWMON_C_REGISTER_TZ),
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL
			),
	HWMON_CHANNEL_INFO(fan,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL
			),
	HWMON_CHANNEL_INFO(pwm,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE
			),
	NULL
};

static const struct hwmon_chip_info icue_link_chip_info = {
	.ops = &icue_link_hwmon_ops,
	.info = icue_link_info,
};

static int icue_link_raw_event(struct hid_device *hdev, struct hid_report *report, u8 *data,
			       int size)
{
	struct icue_link_device *drvdata = hid_get_drvdata(hdev);
	unsigned long flags;

	if (!drvdata)
		return 0;

	spin_lock_irqsave(&drvdata->wait_input_lock, flags);
	/* Ignore unrelated or malformed responses (e.g. from concurrent hidraw traffic) */
	if (!completion_done(&drvdata->wait_input) &&
	    size == IN_BUFFER_SIZE && data[2] == drvdata->expected_cmd) {
		memcpy(drvdata->in_buffer, data, IN_BUFFER_SIZE);
		complete_all(&drvdata->wait_input);
	}
	spin_unlock_irqrestore(&drvdata->wait_input_lock, flags);

	return 0;
}

/*
 * Serializes hid_get/set_drvdata(), hwmon_dev publication, and PM callbacks
 * against probe/remove, since hid_driver_suspend()/resume()/reset_resume()
 * do not hold hdev's device lock.
 */
static DEFINE_MUTEX(icue_link_pm_lock);

static int icue_link_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct icue_link_device *drvdata;
	struct device *hwmon_dev;
	struct hid_report *report;
	int ret;

	drvdata = devm_kzalloc_obj(&hdev->dev, *drvdata);
	if (!drvdata)
		return -ENOMEM;

	drvdata->out_buffer = devm_kmalloc(&hdev->dev, OUT_BUFFER_SIZE, GFP_KERNEL);
	if (!drvdata->out_buffer)
		return -ENOMEM;

	drvdata->in_buffer = devm_kmalloc(&hdev->dev, IN_BUFFER_SIZE, GFP_KERNEL);
	if (!drvdata->in_buffer)
		return -ENOMEM;

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	/*
	 * The device reports two separate descriptors, filter out the unused one
	 * by checking for the presence of an output report.
	 */
	report = hdev->report_enum[HID_OUTPUT_REPORT].report_id_hash[0];
	if (!report)
		return -ENODEV;

	/*
	 * Prevent USB runtime autosuspend while bound so manual fan speeds and
	 * hid_hw_output_report() are not disrupted while the system is running.
	 */
	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret)
		return ret;

	ret = hid_hw_start(hdev, HID_CONNECT_HIDRAW);
	if (ret)
		goto hw_power;

	ret = hid_hw_open(hdev);
	if (ret)
		goto hw_stop;

	drvdata->hdev = hdev;
	mutex_init(&drvdata->mutex);
	spin_lock_init(&drvdata->wait_input_lock);
	init_completion(&drvdata->wait_input);
	INIT_DELAYED_WORK(&drvdata->keepalive_work, icue_link_keepalive_work);

	mutex_lock(&icue_link_pm_lock);
	hid_set_drvdata(hdev, drvdata);
	mutex_unlock(&icue_link_pm_lock);

	hid_device_io_start(hdev);

	ret = icue_link_get_fw_version(drvdata);
	if (ret)
		goto hw_close;

	ret = icue_link_parse_subdevices(drvdata);
	if (ret)
		goto hw_close;

	hwmon_dev = hwmon_device_register_with_info(&hdev->dev,
						    "corsair_icue_link",
						    drvdata,
						    &icue_link_chip_info,
						    NULL);
	if (IS_ERR(hwmon_dev)) {
		ret = PTR_ERR(hwmon_dev);
		goto hw_close;
	}

	/*
	 * Publish hwmon_dev last under icue_link_pm_lock; PM callbacks check
	 * hwmon_dev so they ignore the device while probe is still running.
	 */
	mutex_lock(&icue_link_pm_lock);
	drvdata->hwmon_dev = hwmon_dev;
	mutex_unlock(&icue_link_pm_lock);

	return 0;

hw_close:
	hid_device_io_stop(hdev);
	mutex_lock(&icue_link_pm_lock);
	hid_set_drvdata(hdev, NULL);
	mutex_unlock(&icue_link_pm_lock);
	hid_hw_close(hdev);
hw_stop:
	hid_hw_stop(hdev);
hw_power:
	hid_hw_power(hdev, PM_HINT_NORMAL);

	return ret;
}

static int icue_link_suspend(struct hid_device *hdev, pm_message_t message)
{
	struct icue_link_device *drvdata;

	/* Reject runtime autosuspend; only system suspend should put the hub in HW mode */
	if (PMSG_IS_AUTO(message))
		return -EBUSY;

	mutex_lock(&icue_link_pm_lock);

	drvdata = hid_get_drvdata(hdev);
	if (!drvdata || !drvdata->hwmon_dev)
		goto unlock_pm;

	/*
	 * Mark suspended before cancelling keepalive_work so neither the
	 * worker nor icue_link_write() can re-arm it, and drop drvdata->mutex
	 * around cancel_delayed_work_sync() to avoid deadlocking with the worker.
	 */
	mutex_lock(&drvdata->mutex);
	drvdata->suspended = true;
	mutex_unlock(&drvdata->mutex);

	cancel_delayed_work_sync(&drvdata->keepalive_work);

	/* Best-effort: returning an error here aborts system suspend and skips resume */
	mutex_lock(&drvdata->mutex);
	icue_link_enter_hw_mode(drvdata);
	mutex_unlock(&drvdata->mutex);

unlock_pm:
	mutex_unlock(&icue_link_pm_lock);
	return 0;
}

static int icue_link_resume(struct hid_device *hdev)
{
	struct icue_link_device *drvdata;
	int ret = 0;

	mutex_lock(&icue_link_pm_lock);

	drvdata = hid_get_drvdata(hdev);
	if (!drvdata || !drvdata->hwmon_dev)
		goto unlock_pm;

	mutex_lock(&drvdata->mutex);
	drvdata->suspended = false;
	drvdata->last_read_speed = get_jiffies_64() - HZ - 1;
	drvdata->last_read_temperature = get_jiffies_64() - HZ - 1;
	ret = icue_link_apply_manual_speeds(drvdata, -1);
	if (!ret && icue_link_has_manual_pwm(drvdata))
		schedule_delayed_work(&drvdata->keepalive_work,
				      msecs_to_jiffies(KEEPALIVE_INTERVAL_MS));
	mutex_unlock(&drvdata->mutex);

unlock_pm:
	mutex_unlock(&icue_link_pm_lock);
	return ret;
}

static void icue_link_remove(struct hid_device *hdev)
{
	struct icue_link_device *drvdata;
	struct device *hwmon_dev = NULL;

	/*
	 * Clear hwmon_dev first to fence off PM callbacks while keeping
	 * hdev's drvdata intact so raw_event() still receives the reply
	 * to icue_link_enter_hw_mode() below.
	 */
	mutex_lock(&icue_link_pm_lock);
	drvdata = hid_get_drvdata(hdev);
	if (drvdata) {
		hwmon_dev = drvdata->hwmon_dev;
		drvdata->hwmon_dev = NULL;
	}
	mutex_unlock(&icue_link_pm_lock);

	/*
	 * Re-enable HID input before teardown so any in-flight sysfs read or
	 * keepalive command finishes cleanly instead of stalling until timeout.
	 */
	if (drvdata)
		hid_device_io_start(hdev);

	if (hwmon_dev)
		hwmon_device_unregister(hwmon_dev);

	if (drvdata) {
		disable_delayed_work_sync(&drvdata->keepalive_work);

		icue_link_enter_hw_mode(drvdata);
		hid_device_io_stop(hdev);
	}

	hid_hw_close(hdev);
	hid_hw_stop(hdev);
	hid_hw_power(hdev, PM_HINT_NORMAL);

	mutex_lock(&icue_link_pm_lock);
	hid_set_drvdata(hdev, NULL);
	mutex_unlock(&icue_link_pm_lock);
}

static const struct hid_device_id icue_link_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_CORSAIR, USB_PRODUCT_ID_CORSAIR_ICUE_LINK) },
	{}
};
MODULE_DEVICE_TABLE(hid, icue_link_devices);

static struct hid_driver icue_link_driver = {
	.name = "corsair-icue-link",
	.id_table = icue_link_devices,
	.probe = icue_link_probe,
	.raw_event = icue_link_raw_event,
	.remove = icue_link_remove,
	.suspend = pm_ptr(icue_link_suspend),
	.resume = pm_ptr(icue_link_resume),
	.reset_resume = pm_ptr(icue_link_resume),
};
module_hid_driver(icue_link_driver);

MODULE_AUTHOR("Sofia Schneider <sofia@schn.dev>");
MODULE_DESCRIPTION("Corsair iCUE LINK System Hub hwmon driver");
MODULE_LICENSE("GPL");
