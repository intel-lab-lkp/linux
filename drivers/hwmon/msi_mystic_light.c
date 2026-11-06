// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * hwmon driver for the voltage sensors of the MSI Mystic Light USB
 * controller (0db0:0076) found on MSI 800-series motherboards
 *
 * The microcontroller that drives the RGB LED headers of these boards also
 * measures a few voltage rails that are not monitored by the Super I/O chip.
 * They are returned in HID feature report 0xf0. This driver only reads that
 * report and never sends anything else to the device. The hidraw interface
 * is kept, so user space LED control keeps working.
 *
 * The rails and their position in the report depend on the motherboard.
 * The board is identified by the MSI board code in the first four
 * characters of the USB serial number, for example "7E61" for the
 * MAG B850M MORTAR WIFI (MS-7E61). On boards without a known layout the
 * driver binds to the device, but does not register a hwmon device.
 *
 * Copyright (C) 2026 Tomasz Bojanowski <tomasz@bojanowski.me>
 */

#include <linux/hid.h>
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#define USB_VENDOR_ID_MSI_MB		0x0db0
#define USB_PRODUCT_ID_MYSTIC_LIGHT	0x0076

#define MSI_ML_SENSOR_REPORT_ID		0xf0
#define MSI_ML_SENSOR_REPORT_SIZE	64

/* Every sensor report starts with this header (after the report ID) */
#define MSI_ML_SENSOR_CMD_OFFSET	1
#define MSI_ML_SENSOR_CMD		0xa0
#define MSI_ML_SENSOR_PAGE_OFFSET	9
#define MSI_ML_SENSOR_PAGE_HI		0x01
#define MSI_ML_SENSOR_PAGE_LO		0xfc

#define MSI_ML_BOARD_CODE_LEN		4
#define MSI_ML_MAX_IN			3
#define MSI_ML_CACHE_TIME		HZ

struct msi_ml_board {
	const char *code;		/* MSI board code, start of USB serial */
	int num_in;
	const char *const *in_label;
	const u8 *in_offset;		/* little endian u16 in mV */
};

/* MAG B850M MORTAR WIFI (MS-7E61) */
static const char *const msi_ml_7e61_in_label[] = {
	"CPU 1P8", "CHIP Core", "VDD MISC",
};

static const u8 msi_ml_7e61_in_offset[] = { 23, 17, 25 };

static const struct msi_ml_board msi_ml_boards[] = {
	{
		.code = "7E61",
		.num_in = ARRAY_SIZE(msi_ml_7e61_in_label),
		.in_label = msi_ml_7e61_in_label,
		.in_offset = msi_ml_7e61_in_offset,
	},
};

struct msi_ml_data {
	struct hid_device *hdev;
	struct device *hwmon_dev;
	const struct msi_ml_board *board;
	u8 *buf;			/* report buffer, must be DMA safe */
	u16 in[MSI_ML_MAX_IN];		/* mV, 0 = no reading */
	unsigned long updated;		/* jiffies */
	bool valid;
};

static const struct msi_ml_board *msi_ml_find_board(struct hid_device *hdev)
{
	int i;

	if (strnlen(hdev->uniq, sizeof(hdev->uniq)) < MSI_ML_BOARD_CODE_LEN)
		return NULL;

	for (i = 0; i < ARRAY_SIZE(msi_ml_boards); i++) {
		if (!strncasecmp(hdev->uniq, msi_ml_boards[i].code,
				 MSI_ML_BOARD_CODE_LEN))
			return &msi_ml_boards[i];
	}

	return NULL;
}

/*
 * Read the sensor report, at most once per MSI_ML_CACHE_TIME. Only called
 * from the hwmon read callback, which the hwmon core serializes, so no
 * additional locking is needed for the buffer and the cached values.
 */
static int msi_ml_update(struct msi_ml_data *priv)
{
	const struct msi_ml_board *board = priv->board;
	u8 *buf = priv->buf;
	int i, ret;

	if (priv->valid && time_before(jiffies, priv->updated + MSI_ML_CACHE_TIME))
		return 0;

	memset(buf, 0, MSI_ML_SENSOR_REPORT_SIZE);
	buf[0] = MSI_ML_SENSOR_REPORT_ID;

	ret = hid_hw_raw_request(priv->hdev, MSI_ML_SENSOR_REPORT_ID, buf,
				 MSI_ML_SENSOR_REPORT_SIZE, HID_FEATURE_REPORT,
				 HID_REQ_GET_REPORT);
	if (ret < 0)
		return ret;
	if (ret != MSI_ML_SENSOR_REPORT_SIZE)
		return -EPROTO;

	if (buf[0] != MSI_ML_SENSOR_REPORT_ID ||
	    buf[MSI_ML_SENSOR_CMD_OFFSET] != MSI_ML_SENSOR_CMD ||
	    buf[MSI_ML_SENSOR_PAGE_OFFSET] != MSI_ML_SENSOR_PAGE_HI ||
	    buf[MSI_ML_SENSOR_PAGE_OFFSET + 1] != MSI_ML_SENSOR_PAGE_LO)
		return -EPROTO;

	for (i = 0; i < board->num_in; i++)
		priv->in[i] = get_unaligned_le16(buf + board->in_offset[i]);

	priv->updated = jiffies;
	priv->valid = true;

	return 0;
}

static umode_t msi_ml_is_visible(const void *data,
				 enum hwmon_sensor_types type, u32 attr,
				 int channel)
{
	const struct msi_ml_data *priv = data;

	if (type == hwmon_in && channel < priv->board->num_in)
		return 0444;

	return 0;
}

static int msi_ml_read(struct device *dev, enum hwmon_sensor_types type,
		       u32 attr, int channel, long *val)
{
	struct msi_ml_data *priv = dev_get_drvdata(dev);
	int ret;

	ret = msi_ml_update(priv);
	if (ret)
		return ret;

	/* A rail that reads 0 has no valid measurement */
	if (!priv->in[channel])
		return -ENODATA;

	*val = priv->in[channel];

	return 0;
}

static int msi_ml_read_string(struct device *dev, enum hwmon_sensor_types type,
			      u32 attr, int channel, const char **str)
{
	struct msi_ml_data *priv = dev_get_drvdata(dev);

	*str = priv->board->in_label[channel];

	return 0;
}

static const struct hwmon_ops msi_ml_hwmon_ops = {
	.is_visible = msi_ml_is_visible,
	.read = msi_ml_read,
	.read_string = msi_ml_read_string,
};

static const struct hwmon_channel_info *const msi_ml_info[] = {
	HWMON_CHANNEL_INFO(in,
			   HWMON_I_INPUT | HWMON_I_LABEL,
			   HWMON_I_INPUT | HWMON_I_LABEL,
			   HWMON_I_INPUT | HWMON_I_LABEL),
	NULL
};

static const struct hwmon_chip_info msi_ml_chip_info = {
	.ops = &msi_ml_hwmon_ops,
	.info = msi_ml_info,
};

static int msi_ml_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct msi_ml_data *priv;
	int ret;

	priv = devm_kzalloc(&hdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->buf = devm_kzalloc(&hdev->dev, MSI_ML_SENSOR_REPORT_SIZE, GFP_KERNEL);
	if (!priv->buf)
		return -ENOMEM;

	priv->hdev = hdev;
	priv->board = msi_ml_find_board(hdev);
	hid_set_drvdata(hdev, priv);

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	/* Keep the hidraw interface for user space LED control */
	ret = hid_hw_start(hdev, HID_CONNECT_HIDRAW);
	if (ret)
		return ret;

	if (!priv->board) {
		hid_info(hdev, "no sensor layout for board code \"%.4s\"\n",
			 hdev->uniq);
		return 0;
	}

	ret = hid_hw_open(hdev);
	if (ret)
		goto fail_stop;

	priv->hwmon_dev = hwmon_device_register_with_info(&hdev->dev,
							  "msi_mystic_light",
							  priv,
							  &msi_ml_chip_info,
							  NULL);
	if (IS_ERR(priv->hwmon_dev)) {
		ret = PTR_ERR(priv->hwmon_dev);
		goto fail_close;
	}

	return 0;

fail_close:
	hid_hw_close(hdev);
fail_stop:
	hid_hw_stop(hdev);
	return ret;
}

static void msi_ml_remove(struct hid_device *hdev)
{
	struct msi_ml_data *priv = hid_get_drvdata(hdev);

	if (priv->board) {
		hwmon_device_unregister(priv->hwmon_dev);
		hid_hw_close(hdev);
	}

	hid_hw_stop(hdev);
}

static const struct hid_device_id msi_ml_table[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_MSI_MB, USB_PRODUCT_ID_MYSTIC_LIGHT) },
	{ }
};
MODULE_DEVICE_TABLE(hid, msi_ml_table);

static struct hid_driver msi_ml_driver = {
	.name = "msi_mystic_light",
	.id_table = msi_ml_table,
	.probe = msi_ml_probe,
	.remove = msi_ml_remove,
};

static int __init msi_ml_init(void)
{
	return hid_register_driver(&msi_ml_driver);
}

static void __exit msi_ml_exit(void)
{
	hid_unregister_driver(&msi_ml_driver);
}

/* When built into the kernel, register after the HID bus is initialized */
late_initcall(msi_ml_init);
module_exit(msi_ml_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Tomasz Bojanowski <tomasz@bojanowski.me>");
MODULE_DESCRIPTION("Hwmon driver for MSI Mystic Light USB controller voltage sensors");
