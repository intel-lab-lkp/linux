// SPDX-License-Identifier: GPL-2.0+
/*
 * Fast-charge control for Apple "MFi" devices
 *
 * Copyright (C) 2019 Bastien Nocera <hadess@hadess.net>
 */

/* Standard include files */
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/usb.h>

MODULE_AUTHOR("Bastien Nocera <hadess@hadess.net>");
MODULE_DESCRIPTION("Fast-charge control for Apple \"MFi\" devices");
MODULE_LICENSE("GPL");

#define TRICKLE_CURRENT_MA		0
#define FAST_CURRENT_MA			2500

#define APPLE_VENDOR_ID			0x05ac	/* Apple */

/* Vendor-defined request that sets the current the device may draw */
#define APPLE_MFI_REQ_SET_CURRENT	0x40

/* The product ID is defined as starting with 0x12nn, as per the
 * "Choosing an Apple Device USB Configuration" section in
 * release R9 (2012) of the "MFi Accessory Hardware Specification"
 *
 * To distinguish an Apple device, a USB host can check the device
 * descriptor of attached USB devices for the following fields:
 * ■ Vendor ID: 0x05AC
 * ■ Product ID: 0x12nn
 *
 * Those checks will be done in .match() and .probe().
 */

static const struct usb_device_id mfi_fc_id_table[] = {
	{ .idVendor = APPLE_VENDOR_ID,
	  .match_flags = USB_DEVICE_ID_MATCH_VENDOR },
	{},
};

MODULE_DEVICE_TABLE(usb, mfi_fc_id_table);

/* Driver-local specific stuff */
struct mfi_device {
	struct usb_device *udev;
	int charge_type;
	struct mutex lock;
	struct power_supply_desc battery_desc;
};

static int apple_mfi_fc_send_current(struct mfi_device *mfi, int current_ma)
{
	int retval;

	retval = usb_control_msg(mfi->udev, usb_sndctrlpipe(mfi->udev, 0),
				 APPLE_MFI_REQ_SET_CURRENT,
				 USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
				 current_ma, /* wValue, current offset */
				 current_ma, /* wIndex, current offset */
				 NULL, 0, USB_CTRL_SET_TIMEOUT);
	if (retval < 0)
		dev_err(&mfi->udev->dev, "Failed to set charge current: %d\n", retval);

	return retval;
}

static int apple_mfi_fc_set_charge_type(struct mfi_device *mfi,
					const union power_supply_propval *val)
{
	int current_ma;
	int ret;

	switch (val->intval) {
	case POWER_SUPPLY_CHARGE_TYPE_TRICKLE:
		current_ma = TRICKLE_CURRENT_MA;
		break;
	case POWER_SUPPLY_CHARGE_TYPE_FAST:
		current_ma = FAST_CURRENT_MA;
		break;
	default:
		return -EINVAL;
	}

	guard(mutex)(&mfi->lock);
	if (mfi->charge_type == val->intval) {
		dev_dbg(&mfi->udev->dev, "charge type %d already set\n",
			mfi->charge_type);
		return 0;
	}

	ret = apple_mfi_fc_send_current(mfi, current_ma);
	if (ret < 0)
		return ret;

	mfi->charge_type = val->intval;

	return 0;
}

static int apple_mfi_fc_get_property(struct power_supply *psy,
		enum power_supply_property psp,
		union power_supply_propval *val)
{
	struct mfi_device *mfi = power_supply_get_drvdata(psy);

	dev_dbg(&mfi->udev->dev, "prop: %d\n", psp);

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_TYPE: {
		guard(mutex)(&mfi->lock);
		val->intval = mfi->charge_type;
		break;
	}
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	default:
		return -ENODATA;
	}

	return 0;
}

static int apple_mfi_fc_set_property(struct power_supply *psy,
		enum power_supply_property psp,
		const union power_supply_propval *val)
{
	struct mfi_device *mfi = power_supply_get_drvdata(psy);
	int ret;

	dev_dbg(&mfi->udev->dev, "prop: %d\n", psp);

	ret = pm_runtime_resume_and_get(&mfi->udev->dev);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		ret = apple_mfi_fc_set_charge_type(mfi, val);
		break;
	default:
		ret = -EINVAL;
	}

	pm_runtime_put_autosuspend(&mfi->udev->dev);

	return ret;
}

static int apple_mfi_fc_property_is_writeable(struct power_supply *psy,
					      enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		return 1;
	default:
		return 0;
	}
}

static const enum power_supply_property apple_mfi_fc_properties[] = {
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_SCOPE
};

static bool mfi_fc_match(struct usb_device *udev)
{
	int idProduct;

	idProduct = le16_to_cpu(udev->descriptor.idProduct);
	/* See comment above mfi_fc_id_table[] */
	return (idProduct >= 0x1200 && idProduct <= 0x12ff);
}

static int mfi_fc_probe(struct usb_device *udev)
{
	struct power_supply_config battery_cfg = {};
	struct power_supply_desc *battery_desc;
	struct power_supply *battery;
	struct mfi_device *mfi;
	int ret;

	mfi = devm_kzalloc_obj(&udev->dev, *mfi);
	if (!mfi)
		return -ENOMEM;

	ret = devm_mutex_init(&udev->dev, &mfi->lock);
	if (ret)
		return ret;

	battery_desc = &mfi->battery_desc;
	battery_desc->name = devm_kasprintf(&udev->dev, GFP_KERNEL, "apple_mfi_fastcharge_%s",
						dev_name(&udev->dev));
	if (!battery_desc->name)
		return -ENOMEM;

	battery_desc->type = POWER_SUPPLY_TYPE_USB;
	battery_desc->properties = apple_mfi_fc_properties;
	battery_desc->num_properties = ARRAY_SIZE(apple_mfi_fc_properties);
	battery_desc->get_property = apple_mfi_fc_get_property;
	battery_desc->set_property = apple_mfi_fc_set_property;
	battery_desc->property_is_writeable = apple_mfi_fc_property_is_writeable;

	battery_cfg.drv_data = mfi;

	mfi->charge_type = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
	mfi->udev = udev;

	battery = devm_power_supply_register(&udev->dev, battery_desc, &battery_cfg);
	if (IS_ERR(battery))
		return PTR_ERR(battery);

	dev_set_drvdata(&udev->dev, mfi);
	usb_enable_autosuspend(udev);

	return 0;
}

static int mfi_fc_resume(struct usb_device *udev, pm_message_t message)
{
	struct mfi_device *mfi = dev_get_drvdata(&udev->dev);

	guard(mutex)(&mfi->lock);

	/*
	 * A failure here must not fail the resume: the USB core would then
	 * skip resuming the device's interfaces. Fall back to trickle so a
	 * later write of "Fast" is sent to the device again.
	 */
	if (mfi->charge_type == POWER_SUPPLY_CHARGE_TYPE_FAST &&
	    apple_mfi_fc_send_current(mfi, FAST_CURRENT_MA) < 0)
		mfi->charge_type = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;

	return 0;
}

static struct usb_device_driver mfi_fc_driver = {
	.name =		"apple-mfi-fastcharge",
	.probe =	mfi_fc_probe,
	.resume =	mfi_fc_resume,
	.id_table =	mfi_fc_id_table,
	.match =	mfi_fc_match,
	.generic_subclass = 1,
	.supports_autosuspend = 1,
};

static int __init mfi_fc_driver_init(void)
{
	return usb_register_device_driver(&mfi_fc_driver);
}

static void __exit mfi_fc_driver_exit(void)
{
	usb_deregister_device_driver(&mfi_fc_driver);
}

module_init(mfi_fc_driver_init);
module_exit(mfi_fc_driver_exit);
