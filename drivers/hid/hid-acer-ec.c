// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HID driver for the embedded controller of the Acer Predator Atlas 8
 *
 * The EC is an I2C HID device that takes commands through feature report 0xa0:
 * the host sets the report with a request and gets it back with the reply.
 * This driver exposes the firmware's performance modes as a platform profile.
 *
 * After boot, the EC does not run its fan control until the host selects a
 * mode (the Windows software does this at startup), so the driver selects the
 * current mode again on probe.
 *
 * Copyright (c) 2026 David Melikidze <mezigore@gmail.com>
 */

#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/hid.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_profile.h>
#include <linux/slab.h>

#include "hid-ids.h"

#define ACER_EC_REPORT_ID	0xa0
#define ACER_EC_REPORT_SIZE	65
#define ACER_EC_REQUEST		0xa0
#define ACER_EC_REPLY		0xe0
#define ACER_EC_RETRIES		3

#define ACER_EC_CMD_MODE	0x01
#define ACER_EC_MODE_SET	0x01
#define ACER_EC_MODE_GET	0x02

enum acer_ec_mode {
	ACER_EC_MODE_TURBO	= 0,
	ACER_EC_MODE_BALANCED	= 1,
	ACER_EC_MODE_QUIET	= 2,
	ACER_EC_MODE_MANUAL	= 3,
};

struct acer_ec {
	struct hid_device *hdev;
	struct device *ppdev;
	struct mutex lock;	/* serialises request/reply pairs */
	u8 *buf;
	enum platform_profile_option profile;	/* last profile requested */
};

/*
 * Request: <id> 00 a0 <cmd> <args...>, reply: <id> 00 e0 <cmd> <data...>.
 * The EC may need a moment before the reply is ready; it then still returns an
 * old report, so check the reply and retry.
 */
static int acer_ec_query(struct acer_ec *ec, const u8 *req, size_t len)
{
	int ret, i;

	lockdep_assert_held(&ec->lock);

	for (i = 0; i < ACER_EC_RETRIES; i++) {
		memset(ec->buf, 0, ACER_EC_REPORT_SIZE);
		ec->buf[0] = ACER_EC_REPORT_ID;
		ec->buf[2] = ACER_EC_REQUEST;
		memcpy(&ec->buf[3], req, len);
		ret = hid_hw_raw_request(ec->hdev, ACER_EC_REPORT_ID, ec->buf,
					 ACER_EC_REPORT_SIZE, HID_FEATURE_REPORT,
					 HID_REQ_SET_REPORT);
		if (ret < 0)
			return ret;

		msleep(30);

		memset(ec->buf, 0, ACER_EC_REPORT_SIZE);
		ec->buf[0] = ACER_EC_REPORT_ID;
		ret = hid_hw_raw_request(ec->hdev, ACER_EC_REPORT_ID, ec->buf,
					 ACER_EC_REPORT_SIZE, HID_FEATURE_REPORT,
					 HID_REQ_GET_REPORT);
		if (ret < 0)
			return ret;

		if (ret >= 6 && ec->buf[2] == ACER_EC_REPLY && ec->buf[3] == req[0])
			return 0;

		msleep(100);
	}

	return -EIO;
}

static int acer_ec_get_mode(struct acer_ec *ec, u8 *mode)
{
	static const u8 req[] = { ACER_EC_CMD_MODE, 0x00, ACER_EC_MODE_GET };
	int ret;

	ret = acer_ec_query(ec, req, sizeof(req));
	if (ret)
		return ret;

	*mode = ec->buf[5];
	return 0;
}

static int acer_ec_set_mode(struct acer_ec *ec, u8 mode)
{
	const u8 req[] = { ACER_EC_CMD_MODE, 0x00, ACER_EC_MODE_SET, mode };

	return acer_ec_query(ec, req, sizeof(req));
}

static int acer_ec_profile_to_mode(enum platform_profile_option profile)
{
	switch (profile) {
	case PLATFORM_PROFILE_LOW_POWER:
	case PLATFORM_PROFILE_QUIET:
		return ACER_EC_MODE_QUIET;
	case PLATFORM_PROFILE_BALANCED:
		return ACER_EC_MODE_BALANCED;
	case PLATFORM_PROFILE_PERFORMANCE:
		return ACER_EC_MODE_TURBO;
	default:
		return -EOPNOTSUPP;
	}
}

static int acer_ec_profile_probe(void *drvdata, unsigned long *choices)
{
	set_bit(PLATFORM_PROFILE_QUIET, choices);
	set_bit(PLATFORM_PROFILE_BALANCED, choices);
	set_bit(PLATFORM_PROFILE_PERFORMANCE, choices);

	return 0;
}

/* Keep "low-power" available when combined with the Intel SoC power slider */
static int acer_ec_profile_hidden_choices(void *drvdata, unsigned long *choices)
{
	set_bit(PLATFORM_PROFILE_LOW_POWER, choices);

	return 0;
}

static int acer_ec_profile_get(struct device *dev,
			       enum platform_profile_option *profile)
{
	struct acer_ec *ec = dev_get_drvdata(dev);
	u8 mode;
	int ret;

	scoped_guard(mutex, &ec->lock) {
		ret = acer_ec_get_mode(ec, &mode);
		if (ret)
			return ret;
	}

	/* Report a hidden choice back as long as the EC is still in its mode */
	if (acer_ec_profile_to_mode(ec->profile) == mode) {
		*profile = ec->profile;
		return 0;
	}

	switch (mode) {
	case ACER_EC_MODE_TURBO:
		*profile = PLATFORM_PROFILE_PERFORMANCE;
		break;
	case ACER_EC_MODE_BALANCED:
		*profile = PLATFORM_PROFILE_BALANCED;
		break;
	case ACER_EC_MODE_QUIET:
		*profile = PLATFORM_PROFILE_QUIET;
		break;
	case ACER_EC_MODE_MANUAL:
		*profile = PLATFORM_PROFILE_CUSTOM;
		break;
	default:
		return -EIO;
	}

	return 0;
}

static int acer_ec_profile_set(struct device *dev,
			       enum platform_profile_option profile)
{
	struct acer_ec *ec = dev_get_drvdata(dev);
	int mode, ret;

	mode = acer_ec_profile_to_mode(profile);
	if (mode < 0)
		return mode;

	guard(mutex)(&ec->lock);
	ret = acer_ec_set_mode(ec, mode);
	if (ret)
		return ret;

	ec->profile = profile;
	return 0;
}

static const struct platform_profile_ops acer_ec_profile_ops = {
	.probe = acer_ec_profile_probe,
	.hidden_choices = acer_ec_profile_hidden_choices,
	.profile_get = acer_ec_profile_get,
	.profile_set = acer_ec_profile_set,
};

static int acer_ec_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct acer_ec *ec;
	u8 mode;
	int ret;

	ec = devm_kzalloc(&hdev->dev, sizeof(*ec), GFP_KERNEL);
	if (!ec)
		return -ENOMEM;

	ec->buf = devm_kzalloc(&hdev->dev, ACER_EC_REPORT_SIZE, GFP_KERNEL);
	if (!ec->buf)
		return -ENOMEM;

	ret = devm_mutex_init(&hdev->dev, &ec->lock);
	if (ret)
		return ret;

	ec->hdev = hdev;
	ec->profile = PLATFORM_PROFILE_LAST;
	hid_set_drvdata(hdev, ec);

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	ret = hid_hw_start(hdev, HID_CONNECT_HIDRAW);
	if (ret)
		return ret;

	scoped_guard(mutex, &ec->lock) {
		ret = acer_ec_get_mode(ec, &mode);
		if (!ret)
			ret = acer_ec_set_mode(ec, mode <= ACER_EC_MODE_MANUAL ?
					       mode : ACER_EC_MODE_BALANCED);
	}
	if (ret) {
		hid_err(hdev, "failed to set the performance mode: %d\n", ret);
		goto err_stop;
	}

	ec->ppdev = platform_profile_register(&hdev->dev, "acer-ec", ec,
					      &acer_ec_profile_ops);
	if (IS_ERR(ec->ppdev)) {
		ret = PTR_ERR(ec->ppdev);
		goto err_stop;
	}

	return 0;

err_stop:
	hid_hw_stop(hdev);
	return ret;
}

static void acer_ec_remove(struct hid_device *hdev)
{
	struct acer_ec *ec = hid_get_drvdata(hdev);

	platform_profile_remove(ec->ppdev);
	hid_hw_stop(hdev);
}

static const struct hid_device_id acer_ec_devices[] = {
	{ HID_I2C_DEVICE(I2C_VENDOR_ID_ACER, I2C_DEVICE_ID_ACER_ATLAS_8_EC) },
	{ }
};
MODULE_DEVICE_TABLE(hid, acer_ec_devices);

static struct hid_driver acer_ec_driver = {
	.name = "acer-ec",
	.id_table = acer_ec_devices,
	.probe = acer_ec_probe,
	.remove = acer_ec_remove,
};
module_hid_driver(acer_ec_driver);

MODULE_AUTHOR("David Melikidze <mezigore@gmail.com>");
MODULE_DESCRIPTION("HID driver for the Acer Predator Atlas 8 embedded controller");
MODULE_LICENSE("GPL");
