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
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/input/mt.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/slab.h>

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

static int nvt_ts_write_data(struct nvt_ts_data *data, const u8 *buf,
			     size_t count)
{
	return data->bus_ops->write(data, buf, count);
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

/*
 * NT36xxx firmware download
 *
 * The no-flash parts come out of reset with nothing but a bootloader; the host
 * has to upload the image into SRAM and start it. The image is a container of
 * partitions, each with a file offset, a SRAM address, a length and a CRC of
 * the data the bootloader ends up with.
 */
#define NVT_TS_FW_XFER_LEN		15360
#define NVT_TS_FW_MAX_PARTITIONS	32
#define NVT_TS_FW_END_FLAG_LEN		3
#define NVT_TS_FW_PID			0x6097

#define NVT_TS_FW_ENG_RESET_ADDR	0x7fff80
#define NVT_TS_FW_TRIM_ADDR		0x1fb104
#define NVT_TS_FW_BOOTLOADER_RST_ADDR	0x1fb43e
#define NVT_TS_FW_BOOT_RDY_ADDR		0x1fb50d
#define NVT_TS_FW_AUTO_COPY_ADDR	0x1fc825
#define NVT_TS_FW_CASCADE_STRAP_ADDR	0x1fb12c
#define NVT_TS_FW_ILM_DES_ADDR		0x1fcc30
#define NVT_TS_FW_ILM_LENGTH_ADDR	0x1fcc34
#define NVT_TS_FW_ILM_CRC_ADDR		0x1fcc38
#define NVT_TS_FW_DLM_DES_ADDR		0x1fcc40
#define NVT_TS_FW_DLM_LENGTH_ADDR	0x1fcc44
#define NVT_TS_FW_DLM_CRC_ADDR		0x1fcc48
#define NVT_TS_FW_EVENT_BUF_ADDR	0x130900

#define NVT_TS_FW_EVENT_HOST_CMD	0x50
#define NVT_TS_FW_EVENT_RESET_DONE	0x60
#define NVT_TS_FW_EVENT_INFO		0x78
#define NVT_TS_FW_RESET_STATE_MIN	0xa0
#define NVT_TS_FW_RESET_STATE_MAX	0xaf

struct nvt_ts_fw_partition {
	u32 file_offs;
	u32 sram_addr;
	u32 size;
	u32 crc;
};

static int nvt_ts_fw_set_page(struct nvt_ts_data *data, u32 addr)
{
	u8 buf[] = { 0xff, (addr >> 15) & 0xff, (addr >> 7) & 0xff };

	return nvt_ts_write_data(data, buf, sizeof(buf));
}

static int nvt_ts_fw_write_byte(struct nvt_ts_data *data, u32 addr, u8 value)
{
	u8 buf[] = { (addr & 0x7f) | BIT(7), value };
	int error;

	error = nvt_ts_fw_set_page(data, addr);
	if (error)
		return error;

	return nvt_ts_write_data(data, buf, sizeof(buf));
}

static int nvt_ts_fw_write_value(struct nvt_ts_data *data, u32 addr, u32 value,
				 unsigned int size)
{
	u8 buf[] = {
		(addr & 0x7f) | BIT(7),
		value & 0xff,
		(value >> 8) & 0xff,
		(value >> 16) & 0xff,
		(value >> 24) & 0xff,
	};
	int error;

	error = nvt_ts_fw_set_page(data, addr);
	if (error)
		return error;

	return nvt_ts_write_data(data, buf, size + 1);
}

static int nvt_ts_fw_read_block(struct nvt_ts_data *data, u32 addr, u8 *buf,
				size_t count)
{
	int error;

	error = nvt_ts_fw_set_page(data, addr);
	if (error)
		return error;

	return nvt_ts_read_data(data, addr & 0x7f, buf, count);
}

static int nvt_ts_fw_bootloader_reset(struct nvt_ts_data *data)
{
	int error;

	error = nvt_ts_fw_write_byte(data, NVT_TS_FW_BOOTLOADER_RST_ADDR, 0x69);
	if (error)
		return error;

	usleep_range(5000, 5500);

	return 0;
}

static int nvt_ts_fw_identify(struct nvt_ts_data *data)
{
	u8 trim[7] = { (NVT_TS_FW_TRIM_ADDR & 0x7f) | BIT(7) };
	u8 strap;
	int error;

	error = nvt_ts_fw_write_byte(data, NVT_TS_FW_ENG_RESET_ADDR, 0x5a);
	if (error)
		return error;

	usleep_range(11000, 11500);

	error = nvt_ts_fw_bootloader_reset(data);
	if (error)
		return error;

	/* The bootloader latches the trim read address from a write */
	error = nvt_ts_fw_set_page(data, NVT_TS_FW_TRIM_ADDR);
	if (error)
		return error;

	error = nvt_ts_write_data(data, trim, sizeof(trim));
	if (error)
		return error;

	error = nvt_ts_read_data(data, NVT_TS_FW_TRIM_ADDR & 0x7f, trim + 1,
				 sizeof(trim) - 1);
	if (error)
		return error;

	/* The firmware image is only valid for this silicon */
	if (trim[1] != 0x15 || trim[4] != 0x23 ||
	    trim[5] != 0x65 || trim[6] != 0x03) {
		dev_err(data->dev, "unexpected trim ID %*ph\n",
			(int)sizeof(trim) - 1, trim + 1);
		return -ENODEV;
	}

	error = nvt_ts_fw_read_block(data, NVT_TS_FW_CASCADE_STRAP_ADDR, &strap,
				     1);
	if (error)
		return error;

	dev_dbg(data->dev, "cascade strap %02x\n", strap);

	return 0;
}

static int nvt_ts_fw_add_partition(const struct firmware *fw,
				   struct nvt_ts_fw_partition *partitions,
				   unsigned int *num_partitions, u32 file_offs,
				   u32 sram_addr, u32 size, u32 crc)
{
	struct nvt_ts_fw_partition *partition;

	if (!size)
		return 0;
	if (*num_partitions >= NVT_TS_FW_MAX_PARTITIONS)
		return -E2BIG;
	if (file_offs >= fw->size || size >= fw->size - file_offs)
		return -EINVAL;
	if (sram_addr > 0x7fffff || size > 0x7fffff - sram_addr)
		return -EINVAL;

	partition = &partitions[(*num_partitions)++];
	partition->file_offs = file_offs;
	partition->sram_addr = sram_addr;
	partition->size = size;
	partition->crc = crc;

	return 0;
}

/*
 * The image starts with a header that ends at the file offset stored in its
 * first word, followed by the second header of a cascade pair. The end of the
 * first header is marked by the only descriptor that describes a non-zero
 * length copied from the start of the file.
 */
static int nvt_ts_fw_parse(const struct firmware *fw,
			   struct nvt_ts_fw_partition *partitions,
			   unsigned int *num_partitions, bool *cascade)
{
	const u8 *data = fw->data;
	u32 header_end, limit, pos;
	u32 file_offs, sram_addr, size, crc;
	unsigned int i;
	int error;

	if (fw->size < 4096 ||
	    memcmp(data + fw->size - NVT_TS_FW_END_FLAG_LEN, "NVT",
		   NVT_TS_FW_END_FLAG_LEN))
		return -EINVAL;
	if (data[fw->size - 4096] + data[fw->size - 4095] != 0xff)
		return -EINVAL;

	header_end = get_unaligned_le32(data);
	if (header_end < 0x30 || header_end > fw->size || header_end % 16)
		return -EINVAL;

	/* Overlay images need a separate DLM header parser */
	if (data[0x28] & BIT(4))
		return -EOPNOTSUPP;

	*cascade = !!(data[0x20] & BIT(1));
	if (*cascade && (data[0x29] & BIT(0)))
		return -EOPNOTSUPP;

	*num_partitions = 0;

	limit = header_end;
	for (pos = 0x30; pos <= header_end - 0x10; pos += 0x10) {
		if (get_unaligned_le32(data + pos + 4) &&
		    !get_unaligned_le32(data + pos + 8)) {
			limit = pos + 0x10;
			break;
		}
	}
	if (*cascade && limit > header_end / 2)
		return -EINVAL;

	for (i = 0; i < 2; i++) {
		pos = i * 12;
		file_offs = get_unaligned_le32(data + pos);
		sram_addr = get_unaligned_le32(data + pos + 4);
		size = get_unaligned_le32(data + pos + 8);
		crc = get_unaligned_le32(data + 0x18 + i * 4);
		if (!size)
			return -EINVAL;

		error = nvt_ts_fw_add_partition(fw, partitions, num_partitions,
						file_offs, sram_addr, size, crc);
		if (error)
			return error;
	}

	for (pos = 0x30; pos <= limit - 0x10; pos += 0x10) {
		sram_addr = get_unaligned_le32(data + pos);
		size = get_unaligned_le32(data + pos + 4);
		file_offs = get_unaligned_le32(data + pos + 8);
		crc = get_unaligned_le32(data + pos + 12);

		error = nvt_ts_fw_add_partition(fw, partitions, num_partitions,
						file_offs, sram_addr, size, crc);
		if (error)
			return error;
	}

	if (*cascade) {
		pos = 2 * limit - 0x10;
		sram_addr = get_unaligned_le32(data + pos);
		size = get_unaligned_le32(data + pos + 4);
		file_offs = get_unaligned_le32(data + pos + 8);
		crc = get_unaligned_le32(data + pos + 12);
		if (!size || file_offs != limit)
			return -EINVAL;

		error = nvt_ts_fw_add_partition(fw, partitions, num_partitions,
						file_offs, sram_addr, size, crc);
		if (error)
			return error;
	}

	return *num_partitions >= 2 ? 0 : -EINVAL;
}

static int nvt_ts_fw_write_partition(struct nvt_ts_data *data,
				     const struct firmware *fw,
				     const struct nvt_ts_fw_partition *partition,
				     u8 *xfer)
{
	/*
	 * The container stores the file offset of the last byte of a
	 * partition, not its length: both headers of a cascade image are
	 * `limit` bytes long and carry limit - 1, and the length registers are
	 * programmed with the same value.  Copy that last byte as well, the
	 * boot loader does not start the automatic copy without it.
	 */
	size_t remaining = partition->size + 1;
	u32 file_offs = partition->file_offs;
	u32 sram_addr = partition->sram_addr;
	int error;

	while (remaining) {
		size_t len = min_t(size_t, remaining, NVT_TS_FW_XFER_LEN);

		error = nvt_ts_fw_set_page(data, sram_addr);
		if (error)
			return error;

		xfer[0] = (sram_addr & 0x7f) | BIT(7);
		memcpy(xfer + 1, fw->data + file_offs, len);

		error = nvt_ts_write_data(data, xfer, len + 1);
		if (error)
			return error;

		sram_addr += len;
		file_offs += len;
		remaining -= len;
	}

	return 0;
}

static int nvt_ts_fw_set_crc_banks(struct nvt_ts_data *data,
				   const struct nvt_ts_fw_partition *partitions)
{
	int error;

	error = nvt_ts_fw_write_value(data, NVT_TS_FW_ILM_DES_ADDR,
				      partitions[0].sram_addr, 3);
	if (error)
		return error;

	error = nvt_ts_fw_write_value(data, NVT_TS_FW_ILM_LENGTH_ADDR,
				      partitions[0].size, 3);
	if (error)
		return error;

	error = nvt_ts_fw_write_value(data, NVT_TS_FW_ILM_CRC_ADDR,
				      partitions[0].crc, 4);
	if (error)
		return error;

	error = nvt_ts_fw_write_value(data, NVT_TS_FW_DLM_DES_ADDR,
				      partitions[1].sram_addr, 3);
	if (error)
		return error;

	error = nvt_ts_fw_write_value(data, NVT_TS_FW_DLM_LENGTH_ADDR,
				      partitions[1].size, 3);
	if (error)
		return error;

	return nvt_ts_fw_write_value(data, NVT_TS_FW_DLM_CRC_ADDR,
				     partitions[1].crc, 4);
}

static int nvt_ts_fw_wait_auto_copy(struct nvt_ts_data *data)
{
	u8 status;
	int error, retry;

	for (retry = 0; retry < 200; retry++) {
		error = nvt_ts_fw_read_block(data, NVT_TS_FW_AUTO_COPY_ADDR,
					     &status, 1);
		if (error)
			return error;
		if (!status)
			return 0;

		usleep_range(1000, 1500);
	}

	dev_err(data->dev, "auto-copy timed out, status %02x\n", status);

	return -ETIMEDOUT;
}

static int nvt_ts_fw_wait_reset(struct nvt_ts_data *data)
{
	u8 state[5];
	int error, retry;

	for (retry = 0; retry < 100; retry++) {
		usleep_range(10000, 11000);
		error = nvt_ts_fw_read_block(data,
					     NVT_TS_FW_EVENT_BUF_ADDR |
					     NVT_TS_FW_EVENT_RESET_DONE,
					     state, sizeof(state));
		if (error)
			return error;
		if (state[0] >= NVT_TS_FW_RESET_STATE_MIN &&
		    state[0] <= NVT_TS_FW_RESET_STATE_MAX)
			return 0;
	}

	dev_err(data->dev, "reset state timeout: %*ph\n", (int)sizeof(state),
		state);

	return -ETIMEDOUT;
}

static int nvt_ts_fw_check_info(struct nvt_ts_data *data)
{
	u8 info[38];
	u16 pid;
	int error;

	error = nvt_ts_fw_read_block(data, NVT_TS_FW_EVENT_BUF_ADDR |
				    NVT_TS_FW_EVENT_INFO, info, sizeof(info));
	if (error)
		return error;

	if (info[0] + info[1] != 0xff)
		return -EIO;

	pid = (info[35] << 8) | info[34];
	dev_dbg(data->dev, "firmware %02x.%02x event protocol %02x PID %04x\n",
		info[0], info[13], info[12], pid);

	return pid == NVT_TS_FW_PID ? 0 : -ENODEV;
}

static int nvt_ts_fw_upload(struct nvt_ts_data *data,
			    const struct firmware *fw)
{
	u8 *xfer __free(kfree) = NULL;
	struct nvt_ts_fw_partition partitions[NVT_TS_FW_MAX_PARTITIONS] = {};
	unsigned int num_partitions, i;
	u8 reset_done[7] = { NVT_TS_FW_EVENT_RESET_DONE | BIT(7) };
	u8 host_cmd[] = { NVT_TS_FW_EVENT_HOST_CMD | BIT(7), 0xae, 0 };
	bool cascade;
	int error;

	error = nvt_ts_fw_parse(fw, partitions, &num_partitions, &cascade);
	if (error)
		return error;

	xfer = kmalloc(NVT_TS_FW_XFER_LEN + 1, GFP_KERNEL);
	if (!xfer)
		return -ENOMEM;

	error = nvt_ts_fw_identify(data);
	if (error)
		return error;

	error = nvt_ts_fw_bootloader_reset(data);
	if (error)
		return error;

	error = nvt_ts_fw_set_crc_banks(data, partitions);
	if (error)
		return error;

	if (cascade) {
		error = nvt_ts_fw_write_byte(data, NVT_TS_FW_AUTO_COPY_ADDR, 0x56);
		if (error)
			return error;
	}

	for (i = 0; i < num_partitions; i++) {
		error = nvt_ts_fw_write_partition(data, fw, &partitions[i], xfer);
		if (error)
			return error;
	}

	if (cascade) {
		error = nvt_ts_fw_wait_auto_copy(data);
		if (error)
			return error;
	}

	error = nvt_ts_fw_set_page(data, NVT_TS_FW_EVENT_BUF_ADDR);
	if (error)
		return error;

	/* Clear a pending reset event, then ask for the CRC check and boot */
	error = nvt_ts_write_data(data, reset_done, sizeof(reset_done));
	if (error)
		return error;

	error = nvt_ts_write_data(data, host_cmd, sizeof(host_cmd));
	if (error)
		return error;

	error = nvt_ts_fw_write_byte(data, NVT_TS_FW_BOOT_RDY_ADDR, 1);
	if (error)
		return error;

	error = nvt_ts_fw_wait_reset(data);
	if (error)
		return error;

	return nvt_ts_fw_check_info(data);
}

static int nvt_ts_load_firmware(struct nvt_ts_data *data)
{
	const struct firmware *fw __free(firmware) = NULL;
	int error;

	if (!data->firmware_name)
		return 0;

	error = request_firmware(&fw, data->firmware_name, data->dev);
	if (error) {
		dev_err(data->dev, "failed to load %s: %d\n",
			data->firmware_name, error);
		return error;
	}

	return nvt_ts_fw_upload(data, fw);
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

	gpiod_set_value_cansleep(data->reset_gpio, 0);

	/*
	 * A controller without on-board flash only starts reporting touches
	 * once its firmware has been uploaded, and it loses the firmware when
	 * it is powered down again.
	 */
	error = nvt_ts_load_firmware(data);
	if (error) {
		gpiod_set_value_cansleep(data->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(data->regulators),
				       data->regulators);
		return error;
	}

	enable_irq(data->irq);
	data->powered = true;

	return 0;
}

static void nvt_ts_stop(struct input_dev *dev)
{
	struct nvt_ts_data *data = input_get_drvdata(dev);

	if (!data->powered)
		return;

	data->powered = false;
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
	 * firmware-name is optional: without it the controller is used as is,
	 * which leaves the no-flash parts without firmware and thus without
	 * touches, but keeps the flash based ones working.
	 */
	error = device_property_read_string(dev, "firmware-name",
					    &data->firmware_name);
	if (error) {
		data->firmware_name = NULL;
	} else if (!bus_ops->write) {
		dev_err(dev, "firmware-name given, but this bus cannot write\n");
		return -EOPNOTSUPP;
	}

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
