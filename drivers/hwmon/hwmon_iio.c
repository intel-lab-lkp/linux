// SPDX-License-Identifier: GPL-2.0-only
/*
 * hwmon_iio.c - IIO subsystem integration for hardware monitoring core
 */

#include <linux/align.h>
#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/iio/buffer.h>
#include <linux/iio/events.h>
#include <linux/iio/iio.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>
#include <linux/interrupt.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/property.h>
#include <linux/spinlock.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include <asm/barrier.h>

#include "hwmon.h"

#define HWMON_IIO_ATTR_NONE	U32_MAX

struct hwmon_iio_attr {
	enum hwmon_sensor_types type;
	u32 attr;
	umode_t mode;
};

struct hwmon_iio_thresh {
	struct hwmon_iio_attr val;
	struct hwmon_iio_attr hyst;
	bool hyst_is_delta;
};

struct hwmon_iio_chan {
	enum hwmon_sensor_types hwmon_type;
	enum iio_chan_type iio_type;
	int hwmon_channel;
	int iio_channel;
	struct hwmon_iio_attr input;
	struct hwmon_iio_attr average;
	struct hwmon_iio_attr peak;
	struct hwmon_iio_attr trough;
	struct hwmon_iio_attr enable;
	struct hwmon_iio_attr calibbias;
	struct hwmon_iio_attr int_time;
	struct hwmon_iio_attr label;
	struct hwmon_iio_thresh rising;
	struct hwmon_iio_thresh falling;
	bool has_rising_alarm;
	bool has_falling_alarm;
	bool has_either_alarm;
	bool has_fault;
	struct iio_event_spec event_specs[4];
	char datasheet_name[24];
};

struct hwmon_iio_chip_attr {
	int channel;
	umode_t mode;
};

struct hwmon_iio_data {
	struct device *hdev;
	struct iio_info info;
	struct hwmon_iio_chip_attr update_interval;
	struct hwmon_iio_chip_attr update_interval_us;
	struct hwmon_iio_chip_attr samples;
	struct hwmon_iio_chip_attr type_samples[hwmon_max];
	struct iio_chan_spec *channels;
	unsigned int num_data_chans;
	unsigned int num_scan_chans;
	unsigned int *scan_to_chan;
	u8 *scan_buf;
	size_t scan_buf_size;
	struct hwmon_iio_chan chans[];
};

static int hwmon_to_iio_chan_type(enum hwmon_sensor_types type,
				  enum iio_chan_type *iio_type)
{
	switch (type) {
	case hwmon_temp:
		*iio_type = IIO_TEMP;
		return 0;
	case hwmon_in:
		*iio_type = IIO_VOLTAGE;
		return 0;
	case hwmon_curr:
		*iio_type = IIO_CURRENT;
		return 0;
	case hwmon_power:
		*iio_type = IIO_POWER;
		return 0;
	case hwmon_energy:
	case hwmon_energy64:
		*iio_type = IIO_ENERGY;
		return 0;
	case hwmon_humidity:
		*iio_type = IIO_HUMIDITYRELATIVE;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const char *hwmon_iio_chan_prefix(enum hwmon_sensor_types type)
{
	switch (type) {
	case hwmon_temp:
		return "temp";
	case hwmon_in:
		return "in";
	case hwmon_curr:
		return "curr";
	case hwmon_power:
		return "power";
	case hwmon_energy:
	case hwmon_energy64:
		return "energy";
	case hwmon_humidity:
		return "humidity";
	default:
		return "chan";
	}
}

static u32 hwmon_iio_type_samples_attr(enum hwmon_sensor_types type)
{
	switch (type) {
	case hwmon_temp:
		return hwmon_chip_temp_samples;
	case hwmon_in:
		return hwmon_chip_in_samples;
	case hwmon_curr:
		return hwmon_chip_curr_samples;
	case hwmon_power:
		return hwmon_chip_power_samples;
	default:
		return HWMON_IIO_ATTR_NONE;
	}
}

static umode_t hwmon_iio_attr_mode(const struct hwmon_ops *ops,
				   const void *drvdata,
				   enum hwmon_sensor_types type,
				   u32 config, u32 attr, int channel)
{
	if (!(config & BIT(attr)))
		return 0;

	return hwmon_is_visible(ops, drvdata, type, attr, channel);
}

static int hwmon_iio_read_attr(struct device *hdev,
			       const struct hwmon_iio_attr *hattr,
			       int channel, s64 *val64)
{
	struct hwmon_device *hwdev = to_hwmon_device(hdev);
	long val;
	int ret;

	if (hattr->attr == HWMON_IIO_ATTR_NONE || !(hattr->mode & 0444) ||
	    !hwdev->chip->ops->read)
		return -EOPNOTSUPP;

	ret = hwdev->chip->ops->read(hdev, hattr->type, hattr->attr, channel,
				     (hattr->type == hwmon_energy64) ?
				     (long *)val64 : &val);
	if (ret < 0)
		return ret;

	if (hattr->type != hwmon_energy64)
		*val64 = val;

	return 0;
}

static int hwmon_iio_write_attr(struct device *hdev,
				const struct hwmon_iio_attr *hattr,
				int channel, long val)
{
	struct hwmon_device *hwdev = to_hwmon_device(hdev);

	if (hattr->attr == HWMON_IIO_ATTR_NONE || !(hattr->mode & 0222) ||
	    !hwdev->chip->ops->write)
		return -EOPNOTSUPP;

	return hwdev->chip->ops->write(hdev, hattr->type, hattr->attr,
				       channel, val);
}

static int hwmon_iio_format_s64(s64 v, int *val, int *val2)
{
	if (v >= INT_MIN && v <= INT_MAX) {
		*val = v;
		return IIO_VAL_INT;
	}

	iio_val_s64_decompose(v, val, val2);
	return IIO_VAL_INT_64;
}

static int hwmon_iio_read_samp_freq(struct hwmon_iio_data *data,
				    int *val, int *val2)
{
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	long interval;
	u64 num, uhz;
	int ret;

	if ((data->update_interval_us.mode & 0444) && hwdev->chip->ops->read) {
		ret = hwdev->chip->ops->read(data->hdev, hwmon_chip,
					     hwmon_chip_update_interval_us,
					     data->update_interval_us.channel,
					     &interval);
		num = 1000000;
	} else if ((data->update_interval.mode & 0444) &&
		   hwdev->chip->ops->read) {
		ret = hwdev->chip->ops->read(data->hdev, hwmon_chip,
					     hwmon_chip_update_interval,
					     data->update_interval.channel,
					     &interval);
		num = 1000;
	} else {
		return -EOPNOTSUPP;
	}

	if (ret < 0)
		return ret;
	if (interval <= 0)
		return -EINVAL;

	if (interval <= INT_MAX) {
		*val = num;
		*val2 = interval;
		return IIO_VAL_FRACTIONAL;
	}

	uhz = div64_u64(num * 1000000ULL, interval);
	*val = 0;
	*val2 = uhz;
	return IIO_VAL_INT_PLUS_MICRO;
}

static int hwmon_iio_write_samp_freq(struct hwmon_iio_data *data,
				     int val, int val2)
{
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	u64 freq_uhz, interval;

	if (val < 0 || val2 < 0)
		return -EINVAL;

	freq_uhz = (u64)val * 1000000ULL + val2;
	if (!freq_uhz)
		return -EINVAL;

	if (!hwdev->chip->ops->write)
		return -EOPNOTSUPP;

	if (data->update_interval_us.mode & 0222) {
		interval = DIV64_U64_ROUND_CLOSEST(1000000000000ULL, freq_uhz);
		if (interval > LONG_MAX)
			return -EINVAL;
		return hwdev->chip->ops->write(data->hdev, hwmon_chip,
					       hwmon_chip_update_interval_us,
					       data->update_interval_us.channel,
					       (long)interval);
	}

	if (data->update_interval.mode & 0222) {
		interval = DIV64_U64_ROUND_CLOSEST(1000000000ULL, freq_uhz);
		if (interval > LONG_MAX)
			return -EINVAL;
		return hwdev->chip->ops->write(data->hdev, hwmon_chip,
					       hwmon_chip_update_interval,
					       data->update_interval.channel,
					       (long)interval);
	}

	return -EOPNOTSUPP;
}

static int hwmon_iio_read_oversampling(struct hwmon_iio_data *data,
				       const struct hwmon_iio_chan *ch,
				       int *val, int *val2)
{
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	const struct hwmon_iio_chip_attr *cattr;
	u32 attr;
	long v;
	int ret;

	if (!hwdev->chip->ops->read)
		return -EOPNOTSUPP;

	if (data->type_samples[ch->hwmon_type].mode) {
		cattr = &data->type_samples[ch->hwmon_type];
		attr = hwmon_iio_type_samples_attr(ch->hwmon_type);
	} else {
		cattr = &data->samples;
		attr = hwmon_chip_samples;
	}

	if (!(cattr->mode & 0444) || attr == HWMON_IIO_ATTR_NONE)
		return -EOPNOTSUPP;

	ret = hwdev->chip->ops->read(data->hdev, hwmon_chip, attr,
				     cattr->channel, &v);
	if (ret < 0)
		return ret;

	return hwmon_iio_format_s64(v, val, val2);
}

static int hwmon_iio_write_oversampling(struct hwmon_iio_data *data,
					const struct hwmon_iio_chan *ch,
					int val)
{
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	const struct hwmon_iio_chip_attr *cattr;
	u32 attr;

	if (val < 0)
		return -EINVAL;
	if (!hwdev->chip->ops->write)
		return -EOPNOTSUPP;

	if (data->type_samples[ch->hwmon_type].mode) {
		cattr = &data->type_samples[ch->hwmon_type];
		attr = hwmon_iio_type_samples_attr(ch->hwmon_type);
	} else {
		cattr = &data->samples;
		attr = hwmon_chip_samples;
	}

	if (!(cattr->mode & 0222) || attr == HWMON_IIO_ATTR_NONE)
		return -EOPNOTSUPP;

	return hwdev->chip->ops->write(data->hdev, hwmon_chip, attr,
				       cattr->channel, val);
}

static int hwmon_iio_read_raw(struct iio_dev *indio_dev,
			      struct iio_chan_spec const *chan,
			      int *val, int *val2, long mask)
{
	struct hwmon_iio_data *data = iio_priv(indio_dev);
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	const struct hwmon_iio_chan *ch;
	s64 v;
	int ret;

	if (chan->address >= data->num_data_chans)
		return -EINVAL;

	ch = &data->chans[chan->address];

	if (mask == IIO_CHAN_INFO_SCALE) {
		switch (chan->type) {
		case IIO_POWER:
			*val = 1;
			*val2 = 1000;
			return IIO_VAL_FRACTIONAL;
		case IIO_ENERGY:
			*val = 1;
			*val2 = 1000000;
			return IIO_VAL_FRACTIONAL;
		default:
			return -EINVAL;
		}
	}

	guard(mutex)(&hwdev->lock);

	switch (mask) {
	case IIO_CHAN_INFO_PROCESSED:
	case IIO_CHAN_INFO_RAW:
		ret = hwmon_iio_read_attr(data->hdev, &ch->input,
					  ch->hwmon_channel, &v);
		if (ret < 0)
			return ret;
		return hwmon_iio_format_s64(v, val, val2);
	case IIO_CHAN_INFO_AVERAGE_RAW:
		ret = hwmon_iio_read_attr(data->hdev, &ch->average,
					  ch->hwmon_channel, &v);
		if (ret < 0)
			return ret;
		return hwmon_iio_format_s64(v, val, val2);
	case IIO_CHAN_INFO_PEAK:
		ret = hwmon_iio_read_attr(data->hdev, &ch->peak,
					  ch->hwmon_channel, &v);
		if (ret < 0)
			return ret;
		return hwmon_iio_format_s64(v, val, val2);
	case IIO_CHAN_INFO_TROUGH:
		ret = hwmon_iio_read_attr(data->hdev, &ch->trough,
					  ch->hwmon_channel, &v);
		if (ret < 0)
			return ret;
		return hwmon_iio_format_s64(v, val, val2);
	case IIO_CHAN_INFO_ENABLE:
		ret = hwmon_iio_read_attr(data->hdev, &ch->enable,
					  ch->hwmon_channel, &v);
		if (ret < 0)
			return ret;
		*val = !!v;
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_CALIBBIAS:
		ret = hwmon_iio_read_attr(data->hdev, &ch->calibbias,
					  ch->hwmon_channel, &v);
		if (ret < 0)
			return ret;
		return hwmon_iio_format_s64(v, val, val2);
	case IIO_CHAN_INFO_INT_TIME: {
		s64 sec;
		s32 rem_ms;

		ret = hwmon_iio_read_attr(data->hdev, &ch->int_time,
					  ch->hwmon_channel, &v);
		if (ret < 0)
			return ret;
		if (v < 0)
			return -EINVAL;
		sec = div_s64_rem(v, 1000, &rem_ms);
		if (sec > INT_MAX) {
			iio_val_s64_decompose(v, val, val2);
			return IIO_VAL_DECIMAL64_MILLI;
		}
		*val = sec;
		*val2 = rem_ms * 1000;
		return IIO_VAL_INT_PLUS_MICRO;
	}
	case IIO_CHAN_INFO_SAMP_FREQ:
		return hwmon_iio_read_samp_freq(data, val, val2);
	case IIO_CHAN_INFO_OVERSAMPLING_RATIO:
		return hwmon_iio_read_oversampling(data, ch, val, val2);
	default:
		return -EINVAL;
	}
}

static int hwmon_iio_write_raw_get_fmt(struct iio_dev *indio_dev,
				       struct iio_chan_spec const *chan,
				       long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_SAMP_FREQ:
	case IIO_CHAN_INFO_INT_TIME:
		return IIO_VAL_INT_PLUS_MICRO;
	default:
		return IIO_VAL_INT;
	}
}

static int hwmon_iio_write_raw(struct iio_dev *indio_dev,
			       struct iio_chan_spec const *chan,
			       int val, int val2, long mask)
{
	struct hwmon_iio_data *data = iio_priv(indio_dev);
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	const struct hwmon_iio_chan *ch;

	if (chan->address >= data->num_data_chans)
		return -EINVAL;

	ch = &data->chans[chan->address];

	guard(mutex)(&hwdev->lock);

	switch (mask) {
	case IIO_CHAN_INFO_ENABLE:
		if (val2 || val < 0 || val > 1)
			return -EINVAL;
		return hwmon_iio_write_attr(data->hdev, &ch->enable,
					    ch->hwmon_channel, val);
	case IIO_CHAN_INFO_CALIBBIAS:
		if (val2)
			return -EINVAL;
		return hwmon_iio_write_attr(data->hdev, &ch->calibbias,
					    ch->hwmon_channel, val);
	case IIO_CHAN_INFO_INT_TIME: {
		u64 ms;

		if (val < 0 || val2 < 0)
			return -EINVAL;
		ms = (u64)val * 1000ULL + DIV_U64_ROUND_CLOSEST(val2, 1000);
		if (ms > LONG_MAX)
			return -EINVAL;
		return hwmon_iio_write_attr(data->hdev, &ch->int_time,
					    ch->hwmon_channel, (long)ms);
	}
	case IIO_CHAN_INFO_SAMP_FREQ:
		return hwmon_iio_write_samp_freq(data, val, val2);
	case IIO_CHAN_INFO_OVERSAMPLING_RATIO:
		if (val2)
			return -EINVAL;
		return hwmon_iio_write_oversampling(data, ch, val);
	default:
		return -EOPNOTSUPP;
	}
}

static int hwmon_iio_read_label(struct iio_dev *indio_dev,
				struct iio_chan_spec const *chan,
				char *label)
{
	struct hwmon_iio_data *data = iio_priv(indio_dev);
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	const struct hwmon_iio_chan *ch;
	const char *s;
	int ret;

	if (chan->address >= data->num_data_chans)
		return -EINVAL;

	ch = &data->chans[chan->address];
	if (ch->label.attr == HWMON_IIO_ATTR_NONE || !hwdev->chip->ops->read_string)
		return -EINVAL;

	guard(mutex)(&hwdev->lock);

	ret = hwdev->chip->ops->read_string(data->hdev, ch->label.type,
					    ch->label.attr, ch->hwmon_channel,
					    &s);
	if (ret < 0)
		return ret;

	return sysfs_emit(label, "%s\n", s);
}

static const struct hwmon_iio_thresh *
hwmon_iio_get_thresh(const struct hwmon_iio_chan *ch,
		     enum iio_event_type type,
		     enum iio_event_direction dir)
{
	if (type != IIO_EV_TYPE_THRESH)
		return NULL;

	switch (dir) {
	case IIO_EV_DIR_RISING:
		return &ch->rising;
	case IIO_EV_DIR_FALLING:
		return &ch->falling;
	default:
		return NULL;
	}
}

static int hwmon_iio_read_event_value(struct iio_dev *indio_dev,
				      const struct iio_chan_spec *chan,
				      enum iio_event_type type,
				      enum iio_event_direction dir,
				      enum iio_event_info info,
				      int *val, int *val2)
{
	struct hwmon_iio_data *data = iio_priv(indio_dev);
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	const struct hwmon_iio_chan *ch;
	const struct hwmon_iio_thresh *thresh;
	s64 limit, hyst, delta;
	int ret;

	if (chan->address >= data->num_data_chans)
		return -EINVAL;

	ch = &data->chans[chan->address];
	thresh = hwmon_iio_get_thresh(ch, type, dir);
	if (!thresh)
		return -EINVAL;

	guard(mutex)(&hwdev->lock);

	switch (info) {
	case IIO_EV_INFO_VALUE:
		ret = hwmon_iio_read_attr(data->hdev, &thresh->val,
					  ch->hwmon_channel, &limit);
		if (ret < 0)
			return ret;
		return hwmon_iio_format_s64(limit, val, val2);
	case IIO_EV_INFO_HYSTERESIS:
		if (thresh->hyst_is_delta) {
			ret = hwmon_iio_read_attr(data->hdev, &thresh->hyst,
						  ch->hwmon_channel, &hyst);
			if (ret < 0)
				return ret;
			return hwmon_iio_format_s64(hyst, val, val2);
		}
		ret = hwmon_iio_read_attr(data->hdev, &thresh->val,
					  ch->hwmon_channel, &limit);
		if (ret < 0)
			return ret;
		ret = hwmon_iio_read_attr(data->hdev, &thresh->hyst,
					  ch->hwmon_channel, &hyst);
		if (ret < 0)
			return ret;
		delta = (dir == IIO_EV_DIR_RISING) ? (limit - hyst) :
						     (hyst - limit);
		return hwmon_iio_format_s64(delta, val, val2);
	default:
		return -EINVAL;
	}
}

static int hwmon_iio_write_event_value(struct iio_dev *indio_dev,
				       const struct iio_chan_spec *chan,
				       enum iio_event_type type,
				       enum iio_event_direction dir,
				       enum iio_event_info info,
				       int val, int val2)
{
	struct hwmon_iio_data *data = iio_priv(indio_dev);
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	const struct hwmon_iio_chan *ch;
	const struct hwmon_iio_thresh *thresh;
	s64 limit, target;
	int ret;

	if (chan->address >= data->num_data_chans || val2)
		return -EINVAL;

	ch = &data->chans[chan->address];
	thresh = hwmon_iio_get_thresh(ch, type, dir);
	if (!thresh)
		return -EINVAL;

	guard(mutex)(&hwdev->lock);

	switch (info) {
	case IIO_EV_INFO_VALUE:
		return hwmon_iio_write_attr(data->hdev, &thresh->val,
					    ch->hwmon_channel, val);
	case IIO_EV_INFO_HYSTERESIS:
		if (val < 0)
			return -EINVAL;
		if (thresh->hyst.attr == HWMON_IIO_ATTR_NONE ||
		    !(thresh->hyst.mode & 0222) || !hwdev->chip->ops->write)
			return -EOPNOTSUPP;
		if (thresh->hyst_is_delta)
			return hwmon_iio_write_attr(data->hdev, &thresh->hyst,
						    ch->hwmon_channel, val);
		ret = hwmon_iio_read_attr(data->hdev, &thresh->val,
					  ch->hwmon_channel, &limit);
		if (ret < 0)
			return ret;
		target = (dir == IIO_EV_DIR_RISING) ? (limit - val) :
						      (limit + val);
		if (target != (long)target)
			return -EINVAL;
		return hwmon_iio_write_attr(data->hdev, &thresh->hyst,
					    ch->hwmon_channel, (long)target);
	default:
		return -EINVAL;
	}
}

static irqreturn_t hwmon_iio_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct hwmon_iio_data *data = iio_priv(indio_dev);
	struct hwmon_device *hwdev = to_hwmon_device(data->hdev);
	size_t offset = 0;
	unsigned int bit;
	int ret = 0;

	memset(data->scan_buf, 0, data->scan_buf_size);

	scoped_guard(mutex, &hwdev->lock) {
		iio_for_each_active_channel(indio_dev, bit) {
			unsigned int idx;
			const struct hwmon_iio_chan *ch;
			const struct iio_chan_spec *spec;
			const struct hwmon_iio_attr *src;
			s64 val64;

			if (bit >= data->num_scan_chans)
				continue;

			idx = data->scan_to_chan[bit];
			ch = &data->chans[idx];
			spec = &data->channels[idx];
			src = (ch->input.attr != HWMON_IIO_ATTR_NONE) ?
			      &ch->input : &ch->average;
			ret = hwmon_iio_read_attr(data->hdev, src,
						  ch->hwmon_channel, &val64);
			if (ret < 0)
				break;

			if (spec->scan_type.storagebits == 64) {
				offset = ALIGN(offset, sizeof(s64));
				*(s64 *)(data->scan_buf + offset) = val64;
				offset += sizeof(s64);
			} else {
				offset = ALIGN(offset, sizeof(s32));
				*(s32 *)(data->scan_buf + offset) = val64;
				offset += sizeof(s32);
			}
		}
	}

	if (!ret)
		iio_push_to_buffers_with_ts(indio_dev, data->scan_buf,
					    data->scan_buf_size,
					    iio_get_time_ns(indio_dev));

	iio_trigger_notify_done(indio_dev->trig);

	return IRQ_HANDLED;
}

static void hwmon_iio_init_attr(struct hwmon_iio_attr *a)
{
	a->attr = HWMON_IIO_ATTR_NONE;
}

static bool hwmon_iio_set_attr(struct hwmon_iio_attr *dst,
			       const struct hwmon_ops *ops,
			       const void *drvdata,
			       enum hwmon_sensor_types type,
			       u32 config, u32 attr, int channel,
			       bool require_readable)
{
	umode_t mode;

	if (dst->attr != HWMON_IIO_ATTR_NONE)
		return false;

	mode = hwmon_iio_attr_mode(ops, drvdata, type, config, attr, channel);
	if (!mode || (require_readable && !(mode & 0444)))
		return false;

	dst->type = type;
	dst->attr = attr;
	dst->mode = mode;

	return true;
}

static void hwmon_iio_set_thresh(struct hwmon_iio_thresh *thresh,
				 const struct hwmon_ops *ops,
				 const void *drvdata,
				 enum hwmon_sensor_types type,
				 u32 config, u32 val_attr, u32 hyst_attr,
				 bool hyst_is_delta, int channel)
{
	if (!hwmon_iio_set_attr(&thresh->val, ops, drvdata, type, config,
				val_attr, channel, false))
		return;

	if (hyst_attr != HWMON_IIO_ATTR_NONE &&
	    (hyst_is_delta || (thresh->val.mode & 0444))) {
		if (hwmon_iio_set_attr(&thresh->hyst, ops, drvdata, type,
				       config, hyst_attr, channel, false))
			thresh->hyst_is_delta = hyst_is_delta;
	}
}

static bool hwmon_iio_has_any_attr(const struct hwmon_ops *ops,
				   const void *drvdata,
				   enum hwmon_sensor_types type,
				   u32 config, int channel,
				   const u32 *attrs, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (hwmon_iio_attr_mode(ops, drvdata, type, config,
					attrs[i], channel))
			return true;
	}

	return false;
}

static void hwmon_iio_init_chan(struct hwmon_iio_chan *ch,
				enum hwmon_sensor_types hwmon_type,
				enum iio_chan_type iio_type,
				int hwmon_channel)
{
	ch->hwmon_type = hwmon_type;
	ch->iio_type = iio_type;
	ch->hwmon_channel = hwmon_channel;
	ch->iio_channel = hwmon_channel;
	hwmon_iio_init_attr(&ch->input);
	hwmon_iio_init_attr(&ch->average);
	hwmon_iio_init_attr(&ch->peak);
	hwmon_iio_init_attr(&ch->trough);
	hwmon_iio_init_attr(&ch->enable);
	hwmon_iio_init_attr(&ch->calibbias);
	hwmon_iio_init_attr(&ch->int_time);
	hwmon_iio_init_attr(&ch->label);
	hwmon_iio_init_attr(&ch->rising.val);
	hwmon_iio_init_attr(&ch->rising.hyst);
	hwmon_iio_init_attr(&ch->falling.val);
	hwmon_iio_init_attr(&ch->falling.hyst);
}

static bool hwmon_iio_chan_has_content(const struct hwmon_iio_chan *ch)
{
	return ch->input.attr != HWMON_IIO_ATTR_NONE ||
	       ch->average.attr != HWMON_IIO_ATTR_NONE ||
	       ch->peak.attr != HWMON_IIO_ATTR_NONE ||
	       ch->trough.attr != HWMON_IIO_ATTR_NONE ||
	       ch->enable.attr != HWMON_IIO_ATTR_NONE ||
	       ch->calibbias.attr != HWMON_IIO_ATTR_NONE ||
	       ch->int_time.attr != HWMON_IIO_ATTR_NONE ||
	       ch->rising.val.attr != HWMON_IIO_ATTR_NONE ||
	       ch->falling.val.attr != HWMON_IIO_ATTR_NONE ||
	       ch->has_rising_alarm || ch->has_falling_alarm ||
	       ch->has_either_alarm || ch->has_fault;
}

static void hwmon_iio_populate_chan(struct hwmon_iio_chan *ch,
				    const struct hwmon_ops *ops,
				    const void *drvdata,
				    enum hwmon_sensor_types type,
				    u32 config, int channel)
{
	switch (type) {
	case hwmon_temp: {
		static const u32 rising_alarms[] = {
			hwmon_temp_max_alarm, hwmon_temp_crit_alarm,
			hwmon_temp_emergency_alarm,
		};
		static const u32 falling_alarms[] = {
			hwmon_temp_min_alarm, hwmon_temp_lcrit_alarm,
		};

		hwmon_iio_set_attr(&ch->input, ops, drvdata, type, config,
				   hwmon_temp_input, channel, true);
		hwmon_iio_set_attr(&ch->peak, ops, drvdata, type, config,
				   hwmon_temp_highest, channel, true);
		hwmon_iio_set_attr(&ch->trough, ops, drvdata, type, config,
				   hwmon_temp_lowest, channel, true);
		hwmon_iio_set_attr(&ch->enable, ops, drvdata, type, config,
				   hwmon_temp_enable, channel, false);
		hwmon_iio_set_attr(&ch->calibbias, ops, drvdata, type, config,
				   hwmon_temp_offset, channel, false);
		hwmon_iio_set_attr(&ch->label, ops, drvdata, type, config,
				   hwmon_temp_label, channel, true);

		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_temp_max, hwmon_temp_max_hyst,
				     false, channel);
		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_temp_crit, hwmon_temp_crit_hyst,
				     false, channel);
		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_temp_emergency,
				     hwmon_temp_emergency_hyst, false, channel);

		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_temp_min, hwmon_temp_min_hyst,
				     false, channel);
		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_temp_lcrit, hwmon_temp_lcrit_hyst,
				     false, channel);

		ch->has_rising_alarm |= hwmon_iio_has_any_attr(ops, drvdata,
			type, config, channel, rising_alarms,
			ARRAY_SIZE(rising_alarms));
		ch->has_falling_alarm |= hwmon_iio_has_any_attr(ops, drvdata,
			type, config, channel, falling_alarms,
			ARRAY_SIZE(falling_alarms));
		ch->has_either_alarm |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_temp_alarm, channel);
		ch->has_fault |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_temp_fault, channel);
		break;
	}
	case hwmon_in: {
		static const u32 rising_alarms[] = {
			hwmon_in_max_alarm, hwmon_in_crit_alarm,
			hwmon_in_emergency_alarm,
		};
		static const u32 falling_alarms[] = {
			hwmon_in_min_alarm, hwmon_in_lcrit_alarm,
			hwmon_in_lemergency_alarm,
		};

		hwmon_iio_set_attr(&ch->input, ops, drvdata, type, config,
				   hwmon_in_input, channel, true);
		hwmon_iio_set_attr(&ch->average, ops, drvdata, type, config,
				   hwmon_in_average, channel, true);
		hwmon_iio_set_attr(&ch->peak, ops, drvdata, type, config,
				   hwmon_in_highest, channel, true);
		hwmon_iio_set_attr(&ch->trough, ops, drvdata, type, config,
				   hwmon_in_lowest, channel, true);
		hwmon_iio_set_attr(&ch->enable, ops, drvdata, type, config,
				   hwmon_in_enable, channel, false);
		hwmon_iio_set_attr(&ch->label, ops, drvdata, type, config,
				   hwmon_in_label, channel, true);

		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_in_max, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_in_crit, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_in_emergency, HWMON_IIO_ATTR_NONE,
				     false, channel);

		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_in_min, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_in_lcrit, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_in_lemergency, HWMON_IIO_ATTR_NONE,
				     false, channel);

		ch->has_rising_alarm |= hwmon_iio_has_any_attr(ops, drvdata,
			type, config, channel, rising_alarms,
			ARRAY_SIZE(rising_alarms));
		ch->has_falling_alarm |= hwmon_iio_has_any_attr(ops, drvdata,
			type, config, channel, falling_alarms,
			ARRAY_SIZE(falling_alarms));
		ch->has_either_alarm |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_in_alarm, channel);
		ch->has_fault |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_in_fault, channel);
		break;
	}
	case hwmon_curr: {
		static const u32 rising_alarms[] = {
			hwmon_curr_max_alarm, hwmon_curr_crit_alarm,
			hwmon_curr_emergency_alarm,
		};
		static const u32 falling_alarms[] = {
			hwmon_curr_min_alarm, hwmon_curr_lcrit_alarm,
		};

		hwmon_iio_set_attr(&ch->input, ops, drvdata, type, config,
				   hwmon_curr_input, channel, true);
		hwmon_iio_set_attr(&ch->average, ops, drvdata, type, config,
				   hwmon_curr_average, channel, true);
		hwmon_iio_set_attr(&ch->peak, ops, drvdata, type, config,
				   hwmon_curr_highest, channel, true);
		hwmon_iio_set_attr(&ch->trough, ops, drvdata, type, config,
				   hwmon_curr_lowest, channel, true);
		hwmon_iio_set_attr(&ch->enable, ops, drvdata, type, config,
				   hwmon_curr_enable, channel, false);
		hwmon_iio_set_attr(&ch->label, ops, drvdata, type, config,
				   hwmon_curr_label, channel, true);

		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_curr_max, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_curr_crit, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_curr_emergency, HWMON_IIO_ATTR_NONE,
				     false, channel);

		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_curr_min, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_curr_lcrit, HWMON_IIO_ATTR_NONE,
				     false, channel);

		ch->has_rising_alarm |= hwmon_iio_has_any_attr(ops, drvdata,
			type, config, channel, rising_alarms,
			ARRAY_SIZE(rising_alarms));
		ch->has_falling_alarm |= hwmon_iio_has_any_attr(ops, drvdata,
			type, config, channel, falling_alarms,
			ARRAY_SIZE(falling_alarms));
		ch->has_either_alarm |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_curr_alarm, channel);
		break;
	}
	case hwmon_power: {
		static const u32 rising_alarms[] = {
			hwmon_power_max_alarm, hwmon_power_crit_alarm,
			hwmon_power_cap_alarm,
		};
		static const u32 falling_alarms[] = {
			hwmon_power_min_alarm, hwmon_power_lcrit_alarm,
		};

		hwmon_iio_set_attr(&ch->input, ops, drvdata, type, config,
				   hwmon_power_input, channel, true);
		hwmon_iio_set_attr(&ch->average, ops, drvdata, type, config,
				   hwmon_power_average, channel, true);
		hwmon_iio_set_attr(&ch->peak, ops, drvdata, type, config,
				   hwmon_power_input_highest, channel, true);
		hwmon_iio_set_attr(&ch->peak, ops, drvdata, type, config,
				   hwmon_power_average_highest, channel, true);
		hwmon_iio_set_attr(&ch->trough, ops, drvdata, type, config,
				   hwmon_power_input_lowest, channel, true);
		hwmon_iio_set_attr(&ch->trough, ops, drvdata, type, config,
				   hwmon_power_average_lowest, channel, true);
		hwmon_iio_set_attr(&ch->enable, ops, drvdata, type, config,
				   hwmon_power_enable, channel, false);
		hwmon_iio_set_attr(&ch->int_time, ops, drvdata, type, config,
				   hwmon_power_average_interval, channel, false);
		hwmon_iio_set_attr(&ch->label, ops, drvdata, type, config,
				   hwmon_power_label, channel, true);

		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_power_max, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_power_crit, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_power_cap, hwmon_power_cap_hyst,
				     true, channel);
		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_power_average_max,
				     HWMON_IIO_ATTR_NONE, false, channel);

		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_power_min, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_power_lcrit, HWMON_IIO_ATTR_NONE,
				     false, channel);
		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_power_average_min,
				     HWMON_IIO_ATTR_NONE, false, channel);

		ch->has_rising_alarm |= hwmon_iio_has_any_attr(ops, drvdata,
			type, config, channel, rising_alarms,
			ARRAY_SIZE(rising_alarms));
		ch->has_falling_alarm |= hwmon_iio_has_any_attr(ops, drvdata,
			type, config, channel, falling_alarms,
			ARRAY_SIZE(falling_alarms));
		ch->has_either_alarm |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_power_alarm, channel);
		break;
	}
	case hwmon_energy:
	case hwmon_energy64:
		hwmon_iio_set_attr(&ch->input, ops, drvdata, type, config,
				   hwmon_energy_input, channel, true);
		hwmon_iio_set_attr(&ch->enable, ops, drvdata, type, config,
				   hwmon_energy_enable, channel, false);
		hwmon_iio_set_attr(&ch->label, ops, drvdata, type, config,
				   hwmon_energy_label, channel, true);
		break;
	case hwmon_humidity:
		hwmon_iio_set_attr(&ch->input, ops, drvdata, type, config,
				   hwmon_humidity_input, channel, true);
		hwmon_iio_set_attr(&ch->enable, ops, drvdata, type, config,
				   hwmon_humidity_enable, channel, false);
		hwmon_iio_set_attr(&ch->label, ops, drvdata, type, config,
				   hwmon_humidity_label, channel, true);

		hwmon_iio_set_thresh(&ch->rising, ops, drvdata, type, config,
				     hwmon_humidity_max,
				     hwmon_humidity_max_hyst, false, channel);
		hwmon_iio_set_thresh(&ch->falling, ops, drvdata, type, config,
				     hwmon_humidity_min,
				     hwmon_humidity_min_hyst, false, channel);

		ch->has_rising_alarm |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_humidity_max_alarm, channel);
		ch->has_falling_alarm |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_humidity_min_alarm, channel);
		ch->has_either_alarm |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_humidity_alarm, channel);
		ch->has_fault |= !!hwmon_iio_attr_mode(ops, drvdata,
			type, config, hwmon_humidity_fault, channel);
		break;
	default:
		break;
	}
}

static void hwmon_iio_parse_chip_attrs(struct hwmon_iio_data *data,
				       const struct hwmon_ops *ops,
				       const void *drvdata,
				       const struct hwmon_channel_info *info)
{
	int j;

	for (j = 0; info->config[j]; j++) {
		u32 cfg = info->config[j];
		umode_t mode;

		if (!data->update_interval.mode) {
			mode = hwmon_iio_attr_mode(ops, drvdata, hwmon_chip,
						   cfg,
						   hwmon_chip_update_interval,
						   j);
			if (mode) {
				data->update_interval.channel = j;
				data->update_interval.mode = mode;
			}
		}
		if (!data->update_interval_us.mode) {
			mode = hwmon_iio_attr_mode(ops, drvdata, hwmon_chip,
						   cfg,
						   hwmon_chip_update_interval_us,
						   j);
			if (mode) {
				data->update_interval_us.channel = j;
				data->update_interval_us.mode = mode;
			}
		}
		if (!data->samples.mode) {
			mode = hwmon_iio_attr_mode(ops, drvdata, hwmon_chip,
						   cfg, hwmon_chip_samples, j);
			if (mode) {
				data->samples.channel = j;
				data->samples.mode = mode;
			}
		}
		if (!data->type_samples[hwmon_temp].mode) {
			mode = hwmon_iio_attr_mode(ops, drvdata, hwmon_chip,
						   cfg,
						   hwmon_chip_temp_samples, j);
			if (mode) {
				data->type_samples[hwmon_temp].channel = j;
				data->type_samples[hwmon_temp].mode = mode;
			}
		}
		if (!data->type_samples[hwmon_in].mode) {
			mode = hwmon_iio_attr_mode(ops, drvdata, hwmon_chip,
						   cfg, hwmon_chip_in_samples,
						   j);
			if (mode) {
				data->type_samples[hwmon_in].channel = j;
				data->type_samples[hwmon_in].mode = mode;
			}
		}
		if (!data->type_samples[hwmon_curr].mode) {
			mode = hwmon_iio_attr_mode(ops, drvdata, hwmon_chip,
						   cfg,
						   hwmon_chip_curr_samples, j);
			if (mode) {
				data->type_samples[hwmon_curr].channel = j;
				data->type_samples[hwmon_curr].mode = mode;
			}
		}
		if (!data->type_samples[hwmon_power].mode) {
			mode = hwmon_iio_attr_mode(ops, drvdata, hwmon_chip,
						   cfg,
						   hwmon_chip_power_samples, j);
			if (mode) {
				data->type_samples[hwmon_power].channel = j;
				data->type_samples[hwmon_power].mode = mode;
			}
		}
	}
}

static struct hwmon_iio_chan *
hwmon_iio_find_chan(struct hwmon_iio_data *data, unsigned int num_chans,
		    enum iio_chan_type iio_type, int hwmon_channel)
{
	unsigned int i;

	for (i = 0; i < num_chans; i++) {
		if (data->chans[i].iio_type == iio_type &&
		    data->chans[i].hwmon_channel == hwmon_channel)
			return &data->chans[i];
	}

	return NULL;
}

static void hwmon_iio_free_dev(void *indio_dev)
{
	iio_device_free(indio_dev);
}

static void hwmon_iio_remove(void *data)
{
	struct hwmon_device *hwdev = data;

	guard(spinlock_irqsave)(&hwdev->iio_event_lock);
	WRITE_ONCE(hwdev->indio_dev, NULL);
}

int hwmon_iio_register(struct device *hdev)
{
	struct hwmon_device *hwdev = to_hwmon_device(hdev);
	const struct hwmon_chip_info *chip = hwdev->chip;
	const struct hwmon_channel_info * const *info = chip->info;
	void *drvdata = dev_get_drvdata(hdev);
	struct iio_dev *indio_dev;
	struct hwmon_iio_data *data;
	unsigned int max_chans = 0, num_chans = 0, total_chans, u;
	size_t off_chans, priv_size;
	size_t off_scan_map, off_scan_buf, scan_buf_size;
	bool has_label = false, has_write_raw = false;
	bool has_read_event = false, has_write_event = false;
	bool has_samp_freq;
	int i, err;

	for (i = 0; info[i]; i++) {
		enum iio_chan_type iio_type;
		int j;

		if (hwmon_to_iio_chan_type(info[i]->type, &iio_type))
			continue;

		for (j = 0; info[i]->config[j]; j++)
			max_chans++;
	}

	if (!max_chans)
		return 0;

	total_chans = max_chans + 1; /* +1 for IIO_CHAN_SOFT_TIMESTAMP */

	off_chans = ALIGN(struct_size(data, chans, max_chans),
			  __alignof__(struct iio_chan_spec));
	priv_size = off_chans + array_size(total_chans,
					   sizeof(struct iio_chan_spec));
	off_scan_map = ALIGN(priv_size, __alignof__(unsigned int));
	off_scan_buf = ALIGN(off_scan_map + array_size(max_chans,
						       sizeof(unsigned int)),
			     sizeof(s64));
	scan_buf_size = array_size(max_chans + 1, sizeof(s64));
	priv_size = off_scan_buf + scan_buf_size;
	if (priv_size > INT_MAX)
		return -ENOMEM;

	indio_dev = iio_device_alloc(hdev->parent, priv_size);
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->hdev = hdev;
	data->channels = (struct iio_chan_spec *)((u8 *)data + off_chans);
	data->scan_to_chan = (unsigned int *)((u8 *)data + off_scan_map);
	data->scan_buf = (u8 *)data + off_scan_buf;
	data->scan_buf_size = scan_buf_size;

	for (i = 0; info[i]; i++) {
		enum iio_chan_type iio_type;
		int j;

		if (info[i]->type == hwmon_chip) {
			hwmon_iio_parse_chip_attrs(data, chip->ops, drvdata,
						   info[i]);
			continue;
		}

		if (hwmon_to_iio_chan_type(info[i]->type, &iio_type))
			continue;

		for (j = 0; info[i]->config[j]; j++) {
			struct hwmon_iio_chan *ch;

			ch = hwmon_iio_find_chan(data, num_chans, iio_type, j);
			if (!ch) {
				ch = &data->chans[num_chans++];
				hwmon_iio_init_chan(ch, info[i]->type,
						    iio_type, j);
			}
			hwmon_iio_populate_chan(ch, chip->ops, drvdata,
						info[i]->type,
						info[i]->config[j], j);
		}
	}

	for (u = 0; u < num_chans; u++) {
		if (!hwmon_iio_chan_has_content(&data->chans[u]))
			continue;
		if (data->num_data_chans != u)
			data->chans[data->num_data_chans] = data->chans[u];
		data->num_data_chans++;
	}

	if (!data->num_data_chans) {
		iio_device_free(indio_dev);
		return 0;
	}

	has_samp_freq = data->update_interval_us.mode ||
			data->update_interval.mode;
	if ((data->update_interval_us.mode & 0222) ||
	    (data->update_interval.mode & 0222))
		has_write_raw = true;

	for (u = 0; u < data->num_data_chans; u++) {
		struct hwmon_iio_chan *ch = &data->chans[u];
		struct iio_chan_spec *spec = &data->channels[u];
		unsigned int n_ev = 0;

		scnprintf(ch->datasheet_name, sizeof(ch->datasheet_name),
			  "%s%d", hwmon_iio_chan_prefix(ch->hwmon_type),
			  ch->hwmon_channel + hwmon_attr_base(ch->hwmon_type));

		*spec = (struct iio_chan_spec) {
			.type = ch->iio_type,
			.indexed = 1,
			.channel = ch->iio_channel,
			.address = u,
			.datasheet_name = ch->datasheet_name,
			.scan_index = -1,
		};

		if (ch->input.attr != HWMON_IIO_ATTR_NONE) {
			if (spec->type == IIO_POWER || spec->type == IIO_ENERGY)
				spec->info_mask_separate |= BIT(IIO_CHAN_INFO_RAW);
			else
				spec->info_mask_separate |= BIT(IIO_CHAN_INFO_PROCESSED);
		}
		if (ch->average.attr != HWMON_IIO_ATTR_NONE)
			spec->info_mask_separate |= BIT(IIO_CHAN_INFO_AVERAGE_RAW);
		if (ch->peak.attr != HWMON_IIO_ATTR_NONE)
			spec->info_mask_separate |= BIT(IIO_CHAN_INFO_PEAK);
		if (ch->trough.attr != HWMON_IIO_ATTR_NONE)
			spec->info_mask_separate |= BIT(IIO_CHAN_INFO_TROUGH);
		if (ch->enable.attr != HWMON_IIO_ATTR_NONE)
			spec->info_mask_separate |= BIT(IIO_CHAN_INFO_ENABLE);
		if (ch->calibbias.attr != HWMON_IIO_ATTR_NONE)
			spec->info_mask_separate |= BIT(IIO_CHAN_INFO_CALIBBIAS);
		if (ch->int_time.attr != HWMON_IIO_ATTR_NONE)
			spec->info_mask_separate |= BIT(IIO_CHAN_INFO_INT_TIME);

		if (spec->type == IIO_POWER || spec->type == IIO_ENERGY)
			spec->info_mask_shared_by_type |= BIT(IIO_CHAN_INFO_SCALE);

		if (data->type_samples[ch->hwmon_type].mode) {
			spec->info_mask_shared_by_type |=
				BIT(IIO_CHAN_INFO_OVERSAMPLING_RATIO);
			if (data->type_samples[ch->hwmon_type].mode & 0222)
				has_write_raw = true;
		} else if (data->samples.mode) {
			spec->info_mask_shared_by_all |=
				BIT(IIO_CHAN_INFO_OVERSAMPLING_RATIO);
			if (data->samples.mode & 0222)
				has_write_raw = true;
		}

		if (has_samp_freq)
			spec->info_mask_shared_by_all |= BIT(IIO_CHAN_INFO_SAMP_FREQ);

		if (ch->label.attr != HWMON_IIO_ATTR_NONE)
			has_label = true;

		if ((ch->enable.mode & 0222) || (ch->calibbias.mode & 0222) ||
		    (ch->int_time.mode & 0222))
			has_write_raw = true;

		if (ch->rising.val.attr != HWMON_IIO_ATTR_NONE ||
		    ch->has_rising_alarm) {
			struct iio_event_spec *ev = &ch->event_specs[n_ev++];

			ev->type = IIO_EV_TYPE_THRESH;
			ev->dir = IIO_EV_DIR_RISING;
			if (ch->rising.val.attr != HWMON_IIO_ATTR_NONE)
				ev->mask_separate |= BIT(IIO_EV_INFO_VALUE);
			if (ch->rising.hyst.attr != HWMON_IIO_ATTR_NONE)
				ev->mask_separate |= BIT(IIO_EV_INFO_HYSTERESIS);
		}

		if (ch->falling.val.attr != HWMON_IIO_ATTR_NONE ||
		    ch->has_falling_alarm) {
			struct iio_event_spec *ev = &ch->event_specs[n_ev++];

			ev->type = IIO_EV_TYPE_THRESH;
			ev->dir = IIO_EV_DIR_FALLING;
			if (ch->falling.val.attr != HWMON_IIO_ATTR_NONE)
				ev->mask_separate |= BIT(IIO_EV_INFO_VALUE);
			if (ch->falling.hyst.attr != HWMON_IIO_ATTR_NONE)
				ev->mask_separate |= BIT(IIO_EV_INFO_HYSTERESIS);
		}

		if (ch->has_either_alarm) {
			struct iio_event_spec *ev = &ch->event_specs[n_ev++];

			ev->type = IIO_EV_TYPE_THRESH;
			ev->dir = IIO_EV_DIR_EITHER;
		}

		if (ch->has_fault) {
			struct iio_event_spec *ev = &ch->event_specs[n_ev++];

			ev->type = IIO_EV_TYPE_FAULT;
			ev->dir = IIO_EV_DIR_NONE;
		}

		if (n_ev) {
			spec->event_spec = ch->event_specs;
			spec->num_event_specs = n_ev;
		}

		if ((ch->rising.val.mode & 0444) ||
		    (ch->rising.hyst.mode & 0444) ||
		    (ch->falling.val.mode & 0444) ||
		    (ch->falling.hyst.mode & 0444))
			has_read_event = true;

		if ((ch->rising.val.mode & 0222) ||
		    (ch->rising.hyst.mode & 0222) ||
		    (ch->falling.val.mode & 0222) ||
		    (ch->falling.hyst.mode & 0222))
			has_write_event = true;

		if (ch->input.attr != HWMON_IIO_ATTR_NONE ||
		    ch->average.attr != HWMON_IIO_ATTR_NONE) {
			spec->scan_index = data->num_scan_chans;
			spec->scan_type.format = IIO_SCAN_FORMAT_SIGNED_INT;
			spec->scan_type.endianness = IIO_CPU;
			if (spec->type == IIO_POWER || spec->type == IIO_ENERGY) {
				spec->scan_type.realbits = 64;
				spec->scan_type.storagebits = 64;
			} else {
				spec->scan_type.realbits = 32;
				spec->scan_type.storagebits = 32;
			}
			data->scan_to_chan[data->num_scan_chans++] = u;
		}
	}

	data->info.read_raw = hwmon_iio_read_raw;
	if (has_write_raw && chip->ops->write) {
		data->info.write_raw = hwmon_iio_write_raw;
		data->info.write_raw_get_fmt = hwmon_iio_write_raw_get_fmt;
	}
	if (has_label && chip->ops->read_string)
		data->info.read_label = hwmon_iio_read_label;
	if (has_read_event && chip->ops->read)
		data->info.read_event_value = hwmon_iio_read_event_value;
	if (has_write_event && chip->ops->write)
		data->info.write_event_value = hwmon_iio_write_event_value;

	indio_dev->name = hwdev->name;
	indio_dev->label = hwdev->label;
	indio_dev->info = &data->info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = data->channels;
	indio_dev->num_channels = data->num_data_chans;

	if ((!hdev->parent || !dev_fwnode(hdev->parent)) && hdev->of_node)
		device_set_node(&indio_dev->dev, of_fwnode_handle(hdev->of_node));

	err = devm_add_action_or_reset(hdev, hwmon_iio_free_dev, indio_dev);
	if (err)
		return err;

	if (data->num_scan_chans) {
		data->channels[data->num_data_chans] =
			IIO_CHAN_SOFT_TIMESTAMP(data->num_scan_chans);
		indio_dev->num_channels = data->num_data_chans + 1;

		err = devm_iio_triggered_buffer_setup(hdev, indio_dev, NULL,
						      hwmon_iio_trigger_handler,
						      NULL);
		if (err)
			return err;
	}

	err = devm_iio_device_register(hdev, indio_dev);
	if (err)
		return err;

	spin_lock_init(&hwdev->iio_event_lock);
	/*
	 * Ensure iio_event_lock is initialized before indio_dev becomes
	 * visible to hwmon_iio_notify().
	 */
	smp_store_release(&hwdev->indio_dev, indio_dev);

	return devm_add_action_or_reset(hdev, hwmon_iio_remove, hwdev);
}

static int hwmon_iio_map_event(enum hwmon_sensor_types type, u32 attr,
			       enum iio_chan_type *iio_type,
			       enum iio_event_type *ev_type,
			       enum iio_event_direction *ev_dir)
{
	switch (type) {
	case hwmon_temp:
		*iio_type = IIO_TEMP;
		switch (attr) {
		case hwmon_temp_max_alarm:
		case hwmon_temp_crit_alarm:
		case hwmon_temp_emergency_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_RISING;
			return 0;
		case hwmon_temp_min_alarm:
		case hwmon_temp_lcrit_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_FALLING;
			return 0;
		case hwmon_temp_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_EITHER;
			return 0;
		case hwmon_temp_fault:
			*ev_type = IIO_EV_TYPE_FAULT;
			*ev_dir = IIO_EV_DIR_NONE;
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_in:
		*iio_type = IIO_VOLTAGE;
		switch (attr) {
		case hwmon_in_max_alarm:
		case hwmon_in_crit_alarm:
		case hwmon_in_emergency_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_RISING;
			return 0;
		case hwmon_in_min_alarm:
		case hwmon_in_lcrit_alarm:
		case hwmon_in_lemergency_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_FALLING;
			return 0;
		case hwmon_in_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_EITHER;
			return 0;
		case hwmon_in_fault:
			*ev_type = IIO_EV_TYPE_FAULT;
			*ev_dir = IIO_EV_DIR_NONE;
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_curr:
		*iio_type = IIO_CURRENT;
		switch (attr) {
		case hwmon_curr_max_alarm:
		case hwmon_curr_crit_alarm:
		case hwmon_curr_emergency_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_RISING;
			return 0;
		case hwmon_curr_min_alarm:
		case hwmon_curr_lcrit_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_FALLING;
			return 0;
		case hwmon_curr_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_EITHER;
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_power:
		*iio_type = IIO_POWER;
		switch (attr) {
		case hwmon_power_max_alarm:
		case hwmon_power_crit_alarm:
		case hwmon_power_cap_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_RISING;
			return 0;
		case hwmon_power_min_alarm:
		case hwmon_power_lcrit_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_FALLING;
			return 0;
		case hwmon_power_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_EITHER;
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_humidity:
		*iio_type = IIO_HUMIDITYRELATIVE;
		switch (attr) {
		case hwmon_humidity_max_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_RISING;
			return 0;
		case hwmon_humidity_min_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_FALLING;
			return 0;
		case hwmon_humidity_alarm:
			*ev_type = IIO_EV_TYPE_THRESH;
			*ev_dir = IIO_EV_DIR_EITHER;
			return 0;
		case hwmon_humidity_fault:
			*ev_type = IIO_EV_TYPE_FAULT;
			*ev_dir = IIO_EV_DIR_NONE;
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	default:
		return -EOPNOTSUPP;
	}
}

void hwmon_iio_notify(struct device *dev, enum hwmon_sensor_types type,
		      u32 attr, int channel)
{
	struct hwmon_device *hwdev = to_hwmon_device(dev);
	enum iio_chan_type iio_type;
	enum iio_event_type ev_type;
	enum iio_event_direction ev_dir;
	struct hwmon_iio_data *data;
	struct hwmon_iio_chan *ch;
	u64 ev_code;

	/* Pairs with smp_store_release() in hwmon_iio_register(). */
	if (!smp_load_acquire(&hwdev->indio_dev))
		return;

	if (hwmon_iio_map_event(type, attr, &iio_type, &ev_type, &ev_dir))
		return;

	guard(spinlock_irqsave)(&hwdev->iio_event_lock);

	if (!hwdev->indio_dev)
		return;

	data = iio_priv(hwdev->indio_dev);
	ch = hwmon_iio_find_chan(data, data->num_data_chans, iio_type, channel);
	if (!ch)
		return;

	ev_code = IIO_UNMOD_EVENT_CODE(iio_type, ch->iio_channel,
				       ev_type, ev_dir);
	iio_push_event(hwdev->indio_dev, ev_code,
		       iio_get_time_ns(hwdev->indio_dev));
}
