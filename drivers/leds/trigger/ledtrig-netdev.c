// SPDX-License-Identifier: GPL-2.0
// Copyright 2017 Ben Whitten <ben.whitten@gmail.com>
// Copyright 2007 Oliver Jowett <oliver@opencloud.com>
//
// LED Kernel Netdev Trigger
//
// Toggles the LED to reflect the link and traffic state of a named net device
//
// Derived from ledtrig-timer.c which is:
//  Copyright 2005-2006 Openedhand Ltd.
//  Author: Richard Purdie <rpurdie@openedhand.com>

#include <linux/atomic.h>
#include <linux/ctype.h>
#include <linux/device.h>
#include <linux/ethtool.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/leds.h>
#include <linux/linkmode.h>
#include <linux/list.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/mutex.h>
#include <linux/phy.h>
#include <linux/rtnetlink.h>
#include <linux/timer.h>
#include <net/netdev_lock.h>
#include "../leds.h"

#define NETDEV_LED_DEFAULT_INTERVAL	50

/* Rate mode: a measured rate is kept for two counter refresh intervals before
 * it counts as stale, capped so that a dead link cannot blink for long.
 * NETDEV_RATE_MAX_ELAPSED_MS keeps the u32 divisor of div_u64() in range.
 */
#define NETDEV_RATE_STALE_MULT		2
#define NETDEV_RATE_STALE_MAX		(10 * HZ)
#define NETDEV_RATE_MAX_ELAPSED_MS	1000000

/* Afterglow: when the counter goes quiet the blink does not cut off at once;
 * the last measured peak fades out quadratically over this window, mirroring
 * the decay shape of the userspace activity daemons this mode replaces in the
 * field, so a transfer that pauses briefly does not look like the LED died.
 */
#define NETDEV_RATE_AFTERGLOW		(20 * HZ)

/*
 * Configurable sysfs attributes:
 *
 * device_name - network device name to monitor
 * interval - duration of LED blink, in milliseconds
 * link -  LED's normal state reflects whether the link is up
 *         (has carrier) or not
 * tx -  LED blinks on transmitted data
 * rx -  LED blinks on receive data
 * tx_err -  LED blinks on transmit error
 * rx_err -  LED blinks on receive error
 * rate_threshold - KiB/s; when non-zero the trigger blinks according to
 *         the interface byte rate (ladder 50..150 ms) instead of per-packet,
 *         resting in the baseline (link) state below the threshold.
 *         Byte-rate mode sees traffic that packet counters miss once the
 *         driver reports wire bytes in its stats (e.g. cached switch MIB on
 *         DSA ports). The rate is measured between two counter updates
 *         rather than over a fixed window, so counters that are refreshed
 *         in bursts report their true average rate.
 *
 * Note: If the user selects a mode that is not supported by hw, default
 * behavior is to fall back to software control of the LED. However not every
 * hw supports software control. LED callbacks brightness_set() and
 * brightness_set_blocking() are NULL in this case. hw_control_is_supported()
 * should use available means supported by hw to inform the user that selected
 * mode isn't supported by hw. This could be switching off the LED or any
 * hw blink mode. If software control fallback isn't possible, we return
 * -EOPNOTSUPP to the user, but still store the selected mode. This is needed
 * in case an intermediate unsupported mode is necessary to switch from one
 * supported mode to another.
 */

struct led_netdev_data {
	struct mutex lock;

	struct delayed_work work;
	struct notifier_block notifier;

	struct led_classdev *led_cdev;
	struct net_device *net_dev;

	char device_name[IFNAMSIZ];
	atomic_t interval;
	unsigned int last_activity;

	/* Rate mode state: rate_bytes/rate_jiffies anchor the last observed
	 * counter change, rate_interval is the time that produced it,
	 * rate_kbps the rate measured over that interval, and rate_last_ms the
	 * blink period currently armed (0 = solid). rate_threshold_kbps is the
	 * threshold in KiB/s, 0 = rate mode disabled.
	 */
	u64 rate_bytes;
	unsigned long rate_jiffies;
	unsigned long rate_interval;
	unsigned long rate_kbps;
	unsigned long rate_last_ms;
	unsigned long rate_threshold_kbps;
	unsigned long rate_smooth;
	unsigned long rate_peak;
	unsigned long rate_ag;
	bool rate_valid;

	unsigned long mode;
	int link_speed;
	__ETHTOOL_DECLARE_LINK_MODE_MASK(supported_link_modes);
	u8 duplex;

	bool carrier_link_up;
	bool hw_control;
};

static const struct attribute_group netdev_trig_link_speed_attrs_group;

/*
 * The resting (non-blinking) state of a netdev LED. The link and duplex
 * mode bits decide whether it is lit at all, and the level it is lit at is
 * blink_brightness rather than LED_ON, so that a multi-level LED is not
 * dimmed to its lowest step and a tx/rx-only LED is not left solid once the
 * traffic stops. Both the baseline path and the rate-mode path that returns
 * the LED to rest after a blink use this, so they cannot drift apart.
 */
static bool netdev_baseline_on(struct led_netdev_data *trigger_data)
{
	if (test_bit(TRIGGER_NETDEV_LINK, &trigger_data->mode))
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_10, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_10)
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_100, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_100)
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_1000, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_1000)
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_2500, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_2500)
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_5000, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_5000)
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_10000, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_10000)
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_25000, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_25000)
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_40000, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_40000)
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_50000, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_50000)
		return true;

	if (test_bit(TRIGGER_NETDEV_LINK_100000, &trigger_data->mode) &&
	    trigger_data->link_speed == SPEED_100000)
		return true;

	if (test_bit(TRIGGER_NETDEV_HALF_DUPLEX, &trigger_data->mode) &&
	    trigger_data->duplex == DUPLEX_HALF)
		return true;

	if (test_bit(TRIGGER_NETDEV_FULL_DUPLEX, &trigger_data->mode) &&
	    trigger_data->duplex == DUPLEX_FULL)
		return true;

	return false;
}

static void netdev_set_resting(struct led_netdev_data *trigger_data)
{
	struct led_classdev *led_cdev = trigger_data->led_cdev;

	if (trigger_data->carrier_link_up && netdev_baseline_on(trigger_data))
		led_set_brightness(led_cdev, led_cdev->blink_brightness);
	else
		led_set_brightness(led_cdev, LED_OFF);
}

static void set_baseline_state(struct led_netdev_data *trigger_data)
{
	int current_brightness;
	struct led_classdev *led_cdev = trigger_data->led_cdev;

	/* Already validated, hw control is possible with the requested mode */
	if (trigger_data->hw_control) {
		led_cdev->hw_control_set(led_cdev, trigger_data->mode);

		return;
	}

	/* While a rate-mode software blink is still armed, the solid
	 * brightness below only lands in blink_brightness (LED_BLINK_SW),
	 * and the work re-arms the blink only on a ladder step change: with
	 * rate_last_ms cleared, a below-threshold sample computes the same
	 * zero step and the old blink keeps running. Stop it here; the work
	 * re-arms it from the measured rate, as rate_threshold_store() does.
	 */
	if (trigger_data->rate_threshold_kbps)
		led_stop_software_blink(led_cdev);

	current_brightness = led_cdev->brightness;
	if (current_brightness)
		led_cdev->blink_brightness = current_brightness;
	if (!led_cdev->blink_brightness)
		led_cdev->blink_brightness = led_cdev->max_brightness;

	netdev_set_resting(trigger_data);

	/* If we are looking for RX/TX (or a rate threshold is set) start
	 * periodically checking stats
	 */
	if (trigger_data->carrier_link_up &&
	    (test_bit(TRIGGER_NETDEV_TX, &trigger_data->mode) ||
	     test_bit(TRIGGER_NETDEV_RX, &trigger_data->mode) ||
	     test_bit(TRIGGER_NETDEV_TX_ERR, &trigger_data->mode) ||
	     test_bit(TRIGGER_NETDEV_RX_ERR, &trigger_data->mode) ||
	     trigger_data->rate_threshold_kbps)) {
		/* Rate mode re-arms the blink only when the ladder step
		 * changes, and the brightness has just been set to a solid
		 * state, so forget the step that was armed before this.
		 */
		trigger_data->rate_last_ms = 0;
		schedule_delayed_work(&trigger_data->work, 0);
	}
}

/* Drop the measured rate whenever the counter source changes, so that the
 * next sample re-anchors instead of subtracting counters of two interfaces.
 */
static void netdev_trig_rate_reset(struct led_netdev_data *trigger_data)
{
	trigger_data->rate_valid = false;
	trigger_data->rate_kbps = 0;
	trigger_data->rate_smooth = 0;
	trigger_data->rate_peak = 0;
	trigger_data->rate_ag = 0;
}

static bool supports_hw_control(struct led_classdev *led_cdev)
{
	if (!led_cdev->hw_control_get || !led_cdev->hw_control_set ||
	    !led_cdev->hw_control_is_supported)
		return false;

	return !strcmp(led_cdev->hw_control_trigger, led_cdev->trigger->name);
}

/*
 * Validate the configured netdev is the same as the one associated with
 * the LED driver in hw control.
 */
static bool validate_net_dev(struct led_classdev *led_cdev,
			     struct net_device *net_dev)
{
	struct device *dev = led_cdev->hw_control_get_device(led_cdev);
	struct net_device *ndev;

	if (!dev)
		return false;

	ndev = to_net_dev(dev);

	return ndev == net_dev;
}

static bool can_hw_control(struct led_netdev_data *trigger_data)
{
	unsigned long default_interval = msecs_to_jiffies(NETDEV_LED_DEFAULT_INTERVAL);
	unsigned int interval = atomic_read(&trigger_data->interval);
	struct led_classdev *led_cdev = trigger_data->led_cdev;
	int ret;

	if (!supports_hw_control(led_cdev))
		return false;

	/*
	 * Interval must be set to the default
	 * value. Any different value is rejected if in hw
	 * control.
	 */
	if (interval != default_interval)
		return false;

	/*
	 * net_dev must be set with hw control, otherwise no
	 * blinking can be happening and there is nothing to
	 * offloaded. Additionally, for hw control to be
	 * valid, the configured netdev must be the same as
	 * netdev associated to the LED.
	 */
	if (!validate_net_dev(led_cdev, trigger_data->net_dev))
		return false;

	/* Check if the requested mode is supported */
	ret = led_cdev->hw_control_is_supported(led_cdev, trigger_data->mode);
	/* Fall back to software blinking if not supported */
	if (ret == -EOPNOTSUPP)
		return false;
	if (ret) {
		dev_warn(led_cdev->dev,
			 "Current mode check failed with error %d\n", ret);
		return false;
	}

	return true;
}

static void get_device_state(struct led_netdev_data *trigger_data)
{
	struct ethtool_link_ksettings cmd;

	trigger_data->carrier_link_up = netif_carrier_ok(trigger_data->net_dev);

	if (netif_get_link_ksettings(trigger_data->net_dev, &cmd))
		return;

	if (trigger_data->carrier_link_up) {
		trigger_data->link_speed = cmd.base.speed;
		trigger_data->duplex = cmd.base.duplex;
	}

	/*
	 * Have a local copy of the link speed supported to avoid rtnl lock every time
	 * modes are refreshed on any change event
	 */
	linkmode_copy(trigger_data->supported_link_modes, cmd.link_modes.supported);
}

static ssize_t device_name_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct led_netdev_data *trigger_data = led_trigger_get_drvdata(dev);
	ssize_t len;

	mutex_lock(&trigger_data->lock);
	len = sprintf(buf, "%s\n", trigger_data->device_name);
	mutex_unlock(&trigger_data->lock);

	return len;
}

static int set_device_name(struct led_netdev_data *trigger_data,
			   const char *name, size_t size)
{
	struct net_device *new_dev = NULL;
	char device_name[IFNAMSIZ];

	if (size >= IFNAMSIZ)
		return -EINVAL;

	cancel_delayed_work_sync(&trigger_data->work);

	memcpy(device_name, name, size);
	device_name[size] = 0;
	if (size > 0 && device_name[size - 1] == '\n')
		device_name[size - 1] = 0;

	/*
	 * Lock order: rtnl_lock -> netdev instance lock -> trigger_data lock.
	 */
	rtnl_lock();
	if (device_name[0]) {
		new_dev = dev_get_by_name(&init_net, device_name);
		if (new_dev)
			netdev_lock_ops(new_dev);
	}
	mutex_lock(&trigger_data->lock);

	dev_put(trigger_data->net_dev);
	trigger_data->net_dev = new_dev;
	strscpy(trigger_data->device_name, device_name);

	trigger_data->carrier_link_up = false;
	trigger_data->link_speed = SPEED_UNKNOWN;
	trigger_data->duplex = DUPLEX_UNKNOWN;
	if (trigger_data->net_dev)
		get_device_state(trigger_data);

	trigger_data->last_activity = 0;
	netdev_trig_rate_reset(trigger_data);

	/* Skip if we're called from netdev_trig_activate() and hw_control is true */
	if (!trigger_data->hw_control || led_get_trigger_data(trigger_data->led_cdev))
		set_baseline_state(trigger_data);

	mutex_unlock(&trigger_data->lock);
	if (new_dev)
		netdev_unlock_ops(new_dev);
	rtnl_unlock();

	return 0;
}

static ssize_t device_name_store(struct device *dev,
				 struct device_attribute *attr, const char *buf,
				 size_t size)
{
	struct led_netdev_data *trigger_data = led_trigger_get_drvdata(dev);
	int ret;

	ret = set_device_name(trigger_data, buf, size);

	if (ret < 0)
		return ret;

	/* Refresh link_speed visibility */
	sysfs_update_group(&dev->kobj, &netdev_trig_link_speed_attrs_group);

	return size;
}

static DEVICE_ATTR_RW(device_name);

static ssize_t netdev_led_attr_show(struct device *dev, char *buf,
				    enum led_trigger_netdev_modes attr)
{
	struct led_netdev_data *trigger_data = led_trigger_get_drvdata(dev);
	int bit;

	switch (attr) {
	case TRIGGER_NETDEV_LINK:
	case TRIGGER_NETDEV_LINK_10:
	case TRIGGER_NETDEV_LINK_100:
	case TRIGGER_NETDEV_LINK_1000:
	case TRIGGER_NETDEV_LINK_2500:
	case TRIGGER_NETDEV_LINK_5000:
	case TRIGGER_NETDEV_LINK_10000:
	case TRIGGER_NETDEV_LINK_25000:
	case TRIGGER_NETDEV_LINK_40000:
	case TRIGGER_NETDEV_LINK_50000:
	case TRIGGER_NETDEV_LINK_100000:
	case TRIGGER_NETDEV_HALF_DUPLEX:
	case TRIGGER_NETDEV_FULL_DUPLEX:
	case TRIGGER_NETDEV_TX:
	case TRIGGER_NETDEV_RX:
	case TRIGGER_NETDEV_TX_ERR:
	case TRIGGER_NETDEV_RX_ERR:
		bit = attr;
		break;
	default:
		return -EINVAL;
	}

	return sprintf(buf, "%u\n", test_bit(bit, &trigger_data->mode));
}

static ssize_t netdev_led_attr_store(struct device *dev, const char *buf,
				     size_t size, enum led_trigger_netdev_modes attr)
{
	struct led_netdev_data *trigger_data = led_trigger_get_drvdata(dev);
	struct led_classdev *led_cdev = trigger_data->led_cdev;
	unsigned long state, mode = trigger_data->mode;
	int ret;
	int bit;

	ret = kstrtoul(buf, 0, &state);
	if (ret)
		return ret;

	switch (attr) {
	case TRIGGER_NETDEV_LINK:
	case TRIGGER_NETDEV_LINK_10:
	case TRIGGER_NETDEV_LINK_100:
	case TRIGGER_NETDEV_LINK_1000:
	case TRIGGER_NETDEV_LINK_2500:
	case TRIGGER_NETDEV_LINK_5000:
	case TRIGGER_NETDEV_LINK_10000:
	case TRIGGER_NETDEV_LINK_25000:
	case TRIGGER_NETDEV_LINK_40000:
	case TRIGGER_NETDEV_LINK_50000:
	case TRIGGER_NETDEV_LINK_100000:
	case TRIGGER_NETDEV_HALF_DUPLEX:
	case TRIGGER_NETDEV_FULL_DUPLEX:
	case TRIGGER_NETDEV_TX:
	case TRIGGER_NETDEV_RX:
	case TRIGGER_NETDEV_TX_ERR:
	case TRIGGER_NETDEV_RX_ERR:
		bit = attr;
		break;
	default:
		return -EINVAL;
	}

	assign_bit(bit, &mode, state);

	if (test_bit(TRIGGER_NETDEV_LINK, &mode) &&
	    (test_bit(TRIGGER_NETDEV_LINK_10, &mode) ||
	     test_bit(TRIGGER_NETDEV_LINK_100, &mode) ||
	     test_bit(TRIGGER_NETDEV_LINK_1000, &mode) ||
	     test_bit(TRIGGER_NETDEV_LINK_2500, &mode) ||
	     test_bit(TRIGGER_NETDEV_LINK_5000, &mode) ||
	     test_bit(TRIGGER_NETDEV_LINK_10000, &mode) ||
	     test_bit(TRIGGER_NETDEV_LINK_25000, &mode) ||
	     test_bit(TRIGGER_NETDEV_LINK_40000, &mode) ||
	     test_bit(TRIGGER_NETDEV_LINK_50000, &mode) ||
	     test_bit(TRIGGER_NETDEV_LINK_100000, &mode)))
		return -EINVAL;

	cancel_delayed_work_sync(&trigger_data->work);

	trigger_data->mode = mode;
	trigger_data->hw_control = can_hw_control(trigger_data);

	if (!led_cdev->brightness_set && !led_cdev->brightness_set_blocking &&
	    !trigger_data->hw_control)
		return -EOPNOTSUPP;

	set_baseline_state(trigger_data);

	return size;
}

#define DEFINE_NETDEV_TRIGGER(trigger_name, trigger) \
	static ssize_t trigger_name##_show(struct device *dev, \
		struct device_attribute *attr, char *buf) \
	{ \
		return netdev_led_attr_show(dev, buf, trigger); \
	} \
	static ssize_t trigger_name##_store(struct device *dev, \
		struct device_attribute *attr, const char *buf, size_t size) \
	{ \
		return netdev_led_attr_store(dev, buf, size, trigger); \
	} \
	static DEVICE_ATTR_RW(trigger_name)

DEFINE_NETDEV_TRIGGER(link, TRIGGER_NETDEV_LINK);
DEFINE_NETDEV_TRIGGER(link_10, TRIGGER_NETDEV_LINK_10);
DEFINE_NETDEV_TRIGGER(link_100, TRIGGER_NETDEV_LINK_100);
DEFINE_NETDEV_TRIGGER(link_1000, TRIGGER_NETDEV_LINK_1000);
DEFINE_NETDEV_TRIGGER(link_2500, TRIGGER_NETDEV_LINK_2500);
DEFINE_NETDEV_TRIGGER(link_5000, TRIGGER_NETDEV_LINK_5000);
DEFINE_NETDEV_TRIGGER(link_10000, TRIGGER_NETDEV_LINK_10000);
DEFINE_NETDEV_TRIGGER(link_25000, TRIGGER_NETDEV_LINK_25000);
DEFINE_NETDEV_TRIGGER(link_40000, TRIGGER_NETDEV_LINK_40000);
DEFINE_NETDEV_TRIGGER(link_50000, TRIGGER_NETDEV_LINK_50000);
DEFINE_NETDEV_TRIGGER(link_100000, TRIGGER_NETDEV_LINK_100000);
DEFINE_NETDEV_TRIGGER(half_duplex, TRIGGER_NETDEV_HALF_DUPLEX);
DEFINE_NETDEV_TRIGGER(full_duplex, TRIGGER_NETDEV_FULL_DUPLEX);
DEFINE_NETDEV_TRIGGER(tx, TRIGGER_NETDEV_TX);
DEFINE_NETDEV_TRIGGER(rx, TRIGGER_NETDEV_RX);
DEFINE_NETDEV_TRIGGER(tx_err, TRIGGER_NETDEV_TX_ERR);
DEFINE_NETDEV_TRIGGER(rx_err, TRIGGER_NETDEV_RX_ERR);

static ssize_t interval_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct led_netdev_data *trigger_data = led_trigger_get_drvdata(dev);

	return sprintf(buf, "%u\n",
		       jiffies_to_msecs(atomic_read(&trigger_data->interval)));
}

static ssize_t interval_store(struct device *dev,
			      struct device_attribute *attr, const char *buf,
			      size_t size)
{
	struct led_netdev_data *trigger_data = led_trigger_get_drvdata(dev);
	unsigned long value;
	int ret;

	if (trigger_data->hw_control)
		return -EINVAL;

	ret = kstrtoul(buf, 0, &value);
	if (ret)
		return ret;

	/* impose some basic bounds on the timer interval */
	if (value >= 5 && value <= 10000) {
		cancel_delayed_work_sync(&trigger_data->work);

		atomic_set(&trigger_data->interval, msecs_to_jiffies(value));
		set_baseline_state(trigger_data);	/* resets timer */
	}

	return size;
}

static ssize_t rate_threshold_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct led_netdev_data *trigger_data = led_trigger_get_drvdata(dev);

	return sprintf(buf, "%lu\n", trigger_data->rate_threshold_kbps);
}

static ssize_t rate_threshold_store(struct device *dev,
				    struct device_attribute *attr, const char *buf,
				    size_t size)
{
	struct led_netdev_data *trigger_data = led_trigger_get_drvdata(dev);
	unsigned long value;
	int ret;

	if (trigger_data->hw_control)
		return -EINVAL;

	ret = kstrtoul(buf, 0, &value);
	if (ret)
		return ret;

	cancel_delayed_work_sync(&trigger_data->work);

	trigger_data->rate_threshold_kbps = value;
	trigger_data->rate_last_ms = 0;
	netdev_trig_rate_reset(trigger_data);

	/* Leaving rate mode has to undo the blink it armed: while a software
	 * blink is running led_set_brightness() only changes the blink
	 * brightness, and the packet mode below touches the LED only when the
	 * activity counter changes, so a link-only LED would keep blinking.
	 */
	led_stop_software_blink(trigger_data->led_cdev);
	set_baseline_state(trigger_data);	/* resets timer */

	if (value)
		schedule_delayed_work(&trigger_data->work, 0);

	return size;
}

static DEVICE_ATTR_RW(interval);
static DEVICE_ATTR_RW(rate_threshold);

static ssize_t offloaded_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct led_netdev_data *trigger_data = led_trigger_get_drvdata(dev);

	return sprintf(buf, "%d\n", trigger_data->hw_control);
}

static DEVICE_ATTR_RO(offloaded);

#define CHECK_LINK_MODE_ATTR(link_speed) \
	do { \
		if (attr == &dev_attr_link_##link_speed.attr && \
		    link_ksettings.base.speed == SPEED_##link_speed) \
			return attr->mode; \
	} while (0)

static umode_t netdev_trig_link_speed_visible(struct kobject *kobj,
					      struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct led_netdev_data *trigger_data;
	unsigned long *supported_link_modes;
	u32 mode;

	trigger_data = led_trigger_get_drvdata(dev);
	supported_link_modes = trigger_data->supported_link_modes;

	/*
	 * Search in the supported link mode mask a matching supported mode.
	 * Stop at the first matching entry as we care only to check if a particular
	 * speed is supported and not the kind.
	 */
	for_each_set_bit(mode, supported_link_modes, __ETHTOOL_LINK_MODE_MASK_NBITS) {
		struct ethtool_link_ksettings link_ksettings;

		ethtool_params_from_link_mode(&link_ksettings, mode);

		CHECK_LINK_MODE_ATTR(10);
		CHECK_LINK_MODE_ATTR(100);
		CHECK_LINK_MODE_ATTR(1000);
		CHECK_LINK_MODE_ATTR(2500);
		CHECK_LINK_MODE_ATTR(5000);
		CHECK_LINK_MODE_ATTR(10000);
		CHECK_LINK_MODE_ATTR(25000);
		CHECK_LINK_MODE_ATTR(40000);
		CHECK_LINK_MODE_ATTR(50000);
		CHECK_LINK_MODE_ATTR(100000);
	}

	return 0;
}

static struct attribute *netdev_trig_link_speed_attrs[] = {
	&dev_attr_link_10.attr,
	&dev_attr_link_100.attr,
	&dev_attr_link_1000.attr,
	&dev_attr_link_2500.attr,
	&dev_attr_link_5000.attr,
	&dev_attr_link_10000.attr,
	&dev_attr_link_25000.attr,
	&dev_attr_link_40000.attr,
	&dev_attr_link_50000.attr,
	&dev_attr_link_100000.attr,
	NULL
};

static const struct attribute_group netdev_trig_link_speed_attrs_group = {
	.attrs = netdev_trig_link_speed_attrs,
	.is_visible = netdev_trig_link_speed_visible,
};

static struct attribute *netdev_trig_attrs[] = {
	&dev_attr_device_name.attr,
	&dev_attr_link.attr,
	&dev_attr_full_duplex.attr,
	&dev_attr_half_duplex.attr,
	&dev_attr_rx.attr,
	&dev_attr_tx.attr,
	&dev_attr_rx_err.attr,
	&dev_attr_tx_err.attr,
	&dev_attr_interval.attr,
	&dev_attr_rate_threshold.attr,
	&dev_attr_offloaded.attr,
	NULL
};

static const struct attribute_group netdev_trig_attrs_group = {
	.attrs = netdev_trig_attrs,
};

static const struct attribute_group *netdev_trig_groups[] = {
	&netdev_trig_attrs_group,
	&netdev_trig_link_speed_attrs_group,
	NULL,
};

static int netdev_trig_notify(struct notifier_block *nb,
			      unsigned long evt, void *dv)
{
	struct net_device *dev =
		netdev_notifier_info_to_dev((struct netdev_notifier_info *)dv);
	struct led_netdev_data *trigger_data =
		container_of(nb, struct led_netdev_data, notifier);
	struct led_classdev *led_cdev = trigger_data->led_cdev;

	if (evt != NETDEV_UP && evt != NETDEV_DOWN && evt != NETDEV_CHANGE
	    && evt != NETDEV_REGISTER && evt != NETDEV_UNREGISTER
	    && evt != NETDEV_CHANGENAME)
		return NOTIFY_DONE;

	if (!(dev == trigger_data->net_dev ||
	      (evt == NETDEV_CHANGENAME && !strcmp(dev->name, trigger_data->device_name)) ||
	      (evt == NETDEV_REGISTER && !strcmp(dev->name, trigger_data->device_name))))
		return NOTIFY_DONE;

	cancel_delayed_work_sync(&trigger_data->work);

	mutex_lock(&trigger_data->lock);

	trigger_data->carrier_link_up = false;
	trigger_data->link_speed = SPEED_UNKNOWN;
	trigger_data->duplex = DUPLEX_UNKNOWN;
	switch (evt) {
	case NETDEV_CHANGENAME:
	case NETDEV_REGISTER:
		dev_put(trigger_data->net_dev);
		dev_hold(dev);
		trigger_data->net_dev = dev;
		netdev_trig_rate_reset(trigger_data);
		if (evt == NETDEV_CHANGENAME)
			get_device_state(trigger_data);
		break;
	case NETDEV_UNREGISTER:
		dev_put(trigger_data->net_dev);
		trigger_data->net_dev = NULL;
		netdev_trig_rate_reset(trigger_data);
		break;
	case NETDEV_UP:
		trigger_data->hw_control = can_hw_control(trigger_data);
		fallthrough;
	case NETDEV_CHANGE:
		get_device_state(trigger_data);
		/* Refresh link_speed visibility */
		if (evt == NETDEV_CHANGE)
			sysfs_update_group(&led_cdev->dev->kobj,
					   &netdev_trig_link_speed_attrs_group);
		break;
	}

	set_baseline_state(trigger_data);

	mutex_unlock(&trigger_data->lock);

	return NOTIFY_DONE;
}

/* here's the real work! */
static void netdev_trig_work(struct work_struct *work)
{
	struct led_netdev_data *trigger_data =
		container_of(work, struct led_netdev_data, work.work);
	struct rtnl_link_stats64 *dev_stats;
	unsigned int new_activity;
	struct rtnl_link_stats64 temp;
	unsigned long interval;
	unsigned long now, ms, elapsed, stale;
	u64 bytes;
	int invert;

	/* If we dont have a device, insure we are off */
	if (!trigger_data->net_dev) {
		led_set_brightness(trigger_data->led_cdev, LED_OFF);
		return;
	}

	/* Rate mode: blink on a ladder driven by the interface byte rate instead
	 * of per packet. Independent of the packet-mode bits so that interfaces
	 * whose packet counters are blind to hardware-forwarded traffic still
	 * show activity, and so that a sub-threshold link rests in its baseline
	 * state (solid with a link bit, dark without one).
	 *
	 * The rate is measured over the interval between two observed counter
	 * changes, not over a fixed window. Counters that are refreshed in
	 * bursts - a cached switch MIB polled every few seconds, for instance -
	 * dump their whole accumulation into the first fixed window that follows
	 * the refresh, which reports a rate several times too high and then
	 * zero until the next refresh. Measuring between changes makes the
	 * trigger independent of how often the driver refreshes its counters,
	 * and keeps the blink running for as long as the traffic does.
	 */
	if (trigger_data->rate_threshold_kbps && !trigger_data->hw_control) {
		dev_stats = dev_get_stats(trigger_data->net_dev, &temp);
		bytes = dev_stats->rx_bytes + dev_stats->tx_bytes;
		now = jiffies;

		if (!trigger_data->rate_valid) {
			trigger_data->rate_bytes = bytes;
			trigger_data->rate_jiffies = now;
			trigger_data->rate_interval = HZ;
			trigger_data->rate_valid = true;
		} else if (bytes != trigger_data->rate_bytes) {
			if (bytes > trigger_data->rate_bytes) {
				trigger_data->rate_interval =
					now - trigger_data->rate_jiffies;
				elapsed = jiffies_to_msecs(trigger_data->rate_interval);
				if (elapsed > NETDEV_RATE_MAX_ELAPSED_MS)
					elapsed = NETDEV_RATE_MAX_ELAPSED_MS;
				trigger_data->rate_kbps =
					div_u64((bytes - trigger_data->rate_bytes) * 1000,
						elapsed * 1024);
			} else {
				/* Counters went backwards (reset or wrapped):
				 * re-anchor instead of reporting a huge rate.
				 */
				trigger_data->rate_kbps = 0;
			}
			trigger_data->rate_bytes = bytes;
			trigger_data->rate_jiffies = now;
		} else {
			/* No change: keep the last measured rate for as long as
			 * the counter keeps being refreshed, then fall back to
			 * the link state.
			 */
			stale = trigger_data->rate_interval * NETDEV_RATE_STALE_MULT;
			if (stale > NETDEV_RATE_STALE_MAX)
				stale = NETDEV_RATE_STALE_MAX;
			if (time_after(now, trigger_data->rate_jiffies + stale))
				trigger_data->rate_kbps = 0;
		}

		/* Smoothing ported from the userspace daemon this replaces: attack
		 * immediately at or above the threshold so the first evaluation of
		 * a transfer already blinks, rise slowly and release quickly below
		 * it so the ladder step does not chatter when a bursty rate
		 * straddles a boundary.
		 */
		if (trigger_data->rate_kbps >= trigger_data->rate_threshold_kbps)
			trigger_data->rate_smooth = trigger_data->rate_kbps;
		else if (trigger_data->rate_kbps < trigger_data->rate_smooth)
			trigger_data->rate_smooth = (trigger_data->rate_smooth +
				3 * trigger_data->rate_kbps) / 4;
		else
			trigger_data->rate_smooth = (3 * trigger_data->rate_smooth +
				trigger_data->rate_kbps) / 4;

		if (trigger_data->rate_smooth >= trigger_data->rate_threshold_kbps) {
			if (trigger_data->rate_smooth > trigger_data->rate_peak)
				trigger_data->rate_peak = trigger_data->rate_smooth;
			trigger_data->rate_ag = 0;
		}

		ms = 0;
		if (trigger_data->carrier_link_up) {
			unsigned long rate = trigger_data->rate_smooth;

			/* Quadratic afterglow from the last peak: the synthetic rate
			 * decays as peak * remaining^2 / window^2 over
			 * NETDEV_RATE_AFTERGLOW, then the LED returns to the link
			 * state. div_u64() keeps 32-bit builds linking.
			 */
			if (rate < trigger_data->rate_threshold_kbps &&
			    trigger_data->rate_peak >= trigger_data->rate_threshold_kbps &&
			    trigger_data->rate_ag < NETDEV_RATE_AFTERGLOW) {
				unsigned long rem;

				trigger_data->rate_ag += HZ / 2;
				rem = NETDEV_RATE_AFTERGLOW - trigger_data->rate_ag;
				rate = div_u64((u64)trigger_data->rate_peak * rem * rem,
					       NETDEV_RATE_AFTERGLOW *
							NETDEV_RATE_AFTERGLOW);
			}

			if (rate >= trigger_data->rate_threshold_kbps) {
				if (rate >= 4096)
					ms = 50;
				else if (rate >= 1024)
					ms = 60;
				else if (rate >= 256)
					ms = 80;
				else if (rate >= 32)
					ms = 100;
				else
					ms = 150;
			}

			/* During the fade the step only ever gets longer: re-arming
			 * a faster blink mid-decay looks like stutter.
			 */
			if (ms && trigger_data->rate_ag &&
			    ms < trigger_data->rate_last_ms)
				ms = trigger_data->rate_last_ms;
		}

		if (!ms) {
			trigger_data->rate_peak = 0;
			trigger_data->rate_ag = 0;
		}

		/* Re-arm only when the blink period actually changes: every
		 * led_blink_set() restarts the software blink and truncates the
		 * phase in progress, which shows up as an irregular cadence.
		 */
		if (ms != trigger_data->rate_last_ms) {
			led_stop_software_blink(trigger_data->led_cdev);
			if (ms) {
				unsigned long delay_on = ms, delay_off = ms;

				led_blink_set(trigger_data->led_cdev, &delay_on,
					      &delay_off);
			} else {
				/* Resting state == the baseline state: same mode bits,
				 * same brightness level (see netdev_set_resting()).
				 */
				netdev_set_resting(trigger_data);
			}
			trigger_data->rate_last_ms = ms;
		}

		schedule_delayed_work(&trigger_data->work, HZ / 2);
		return;
	}

	/* If we are not looking for RX/TX then return  */
	if (!test_bit(TRIGGER_NETDEV_TX, &trigger_data->mode) &&
	    !test_bit(TRIGGER_NETDEV_RX, &trigger_data->mode) &&
	    !test_bit(TRIGGER_NETDEV_TX_ERR, &trigger_data->mode) &&
	    !test_bit(TRIGGER_NETDEV_RX_ERR, &trigger_data->mode))
		return;

	dev_stats = dev_get_stats(trigger_data->net_dev, &temp);
	new_activity =
	    (test_bit(TRIGGER_NETDEV_TX, &trigger_data->mode) ?
		dev_stats->tx_packets : 0) +
	    (test_bit(TRIGGER_NETDEV_RX, &trigger_data->mode) ?
		dev_stats->rx_packets : 0) +
	    (test_bit(TRIGGER_NETDEV_TX_ERR, &trigger_data->mode) ?
		dev_stats->tx_errors : 0) +
	    (test_bit(TRIGGER_NETDEV_RX_ERR, &trigger_data->mode) ?
		dev_stats->rx_errors : 0);

	if (trigger_data->last_activity != new_activity) {
		led_stop_software_blink(trigger_data->led_cdev);

		invert = test_bit(TRIGGER_NETDEV_LINK, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_10, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_100, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_1000, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_2500, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_5000, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_10000, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_25000, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_40000, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_50000, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_LINK_100000, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_HALF_DUPLEX, &trigger_data->mode) ||
			 test_bit(TRIGGER_NETDEV_FULL_DUPLEX, &trigger_data->mode);
		interval = jiffies_to_msecs(
				atomic_read(&trigger_data->interval));
		/* base state is ON (link present) */
		led_blink_set_oneshot(trigger_data->led_cdev,
				      &interval,
				      &interval,
				      invert);
		trigger_data->last_activity = new_activity;
	}

	schedule_delayed_work(&trigger_data->work,
			(atomic_read(&trigger_data->interval)*2));
}

static int netdev_trig_activate(struct led_classdev *led_cdev)
{
	struct led_netdev_data *trigger_data;
	unsigned long mode = 0;
	struct device *dev;
	int rc;

	trigger_data = kzalloc_obj(struct led_netdev_data);
	if (!trigger_data)
		return -ENOMEM;

	mutex_init(&trigger_data->lock);

	trigger_data->notifier.notifier_call = netdev_trig_notify;
	trigger_data->notifier.priority = 10;

	INIT_DELAYED_WORK(&trigger_data->work, netdev_trig_work);

	trigger_data->led_cdev = led_cdev;
	trigger_data->net_dev = NULL;
	trigger_data->device_name[0] = 0;

	trigger_data->mode = 0;
	atomic_set(&trigger_data->interval, msecs_to_jiffies(NETDEV_LED_DEFAULT_INTERVAL));
	trigger_data->last_activity = 0;

	/* Check if hw control is active by default on the LED.
	 * Init already enabled mode in hw control.
	 */
	if (supports_hw_control(led_cdev)) {
		dev = led_cdev->hw_control_get_device(led_cdev);
		if (dev) {
			const char *name = dev_name(dev);

			trigger_data->hw_control = true;
			set_device_name(trigger_data, name, strlen(name));

			rc = led_cdev->hw_control_get(led_cdev, &mode);
			if (!rc)
				trigger_data->mode = mode;
		}
	}

	led_set_trigger_data(led_cdev, trigger_data);

	rc = register_netdevice_notifier(&trigger_data->notifier);
	if (rc)
		kfree(trigger_data);

	return rc;
}

static void netdev_trig_deactivate(struct led_classdev *led_cdev)
{
	struct led_netdev_data *trigger_data = led_get_trigger_data(led_cdev);

	unregister_netdevice_notifier(&trigger_data->notifier);

	cancel_delayed_work_sync(&trigger_data->work);

	dev_put(trigger_data->net_dev);

	kfree(trigger_data);
}

static bool netdev_trig_hw_offloaded(struct led_classdev *led_cdev)
{
	struct led_netdev_data *trigger_data = led_get_trigger_data(led_cdev);

	return trigger_data->hw_control;
}

static struct led_trigger netdev_led_trigger = {
	.name = "netdev",
	.activate = netdev_trig_activate,
	.deactivate = netdev_trig_deactivate,
	.hw_offloaded = netdev_trig_hw_offloaded,
	.groups = netdev_trig_groups,
};

module_led_trigger(netdev_led_trigger);

MODULE_AUTHOR("Ben Whitten <ben.whitten@gmail.com>");
MODULE_AUTHOR("Oliver Jowett <oliver@opencloud.com>");
MODULE_DESCRIPTION("Netdev LED trigger");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("ledtrig:netdev");
