/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DRIVERS_HWMON_HWMON_H_
#define _DRIVERS_HWMON_HWMON_H_

#include <linux/device.h>
#include <linux/hwmon.h>
#include <linux/list.h>
#include <linux/lockdep.h>
#include <linux/mutex.h>
#include <linux/spinlock_types.h>
#include <linux/sysfs.h>

struct iio_dev;

struct hwmon_device {
	const char *name;
	const char *label;
	struct device dev;
	const struct hwmon_chip_info *chip;
	struct lock_class_key lock_key;
	struct mutex lock;		/* serializes hwmon driver ops */
	struct list_head tzdata;
#ifdef CONFIG_HWMON_IIO
	spinlock_t iio_event_lock;	/* protects indio_dev & iio_push_event */
	struct iio_dev *indio_dev;
#endif
	struct attribute_group group;
	const struct attribute_group **groups;
};

#define to_hwmon_device(d) container_of(d, struct hwmon_device, dev)

umode_t hwmon_is_visible(const struct hwmon_ops *ops, const void *drvdata,
			 enum hwmon_sensor_types type, u32 attr, int channel);
int hwmon_attr_base(enum hwmon_sensor_types type);

#ifdef CONFIG_HWMON_IIO
int hwmon_iio_register(struct device *hdev);
void hwmon_iio_notify(struct device *dev, enum hwmon_sensor_types type,
		      u32 attr, int channel);
#else
static inline int hwmon_iio_register(struct device *hdev)
{
	return 0;
}

static inline void hwmon_iio_notify(struct device *dev,
				    enum hwmon_sensor_types type,
				    u32 attr, int channel)
{
}
#endif

#endif /* _DRIVERS_HWMON_HWMON_H_ */
