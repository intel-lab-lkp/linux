// SPDX-License-Identifier: BSD-3-Clause-Clear

#include <linux/relay.h>
#include <linux/debugfs.h>
#include <linux/completion.h>
#include "mt7996.h"

#define MT7996_SPECTRUM_DEFAULT_DELAY_MS	10
#define MT7996_SPECTRUM_CHANNEL_FULL_DELAY_MS	50
#define MT7996_SPECTRUM_RETRY_DELAY_MS		500
#define MT7996_SPECTRUM_MAX_RETRIES		3
#define MT7996_SPECTRUM_ADC_BITS		14
#define MT7996_SPECTRUM_OVERSAMPLING		2
#define MT7996_SPECTRUM_MAX_SAMPLERATE		320

static int mt7996_spectrum_repeat_get(void *data, u64 *val)
{
	struct mt7996_dev *dev = data;

	*val = READ_ONCE(dev->spectrum.user.repeat);

	return 0;
}

static int mt7996_spectrum_repeat_set(void *data, u64 val)
{
	struct mt7996_dev *dev = data;

	if (val > U32_MAX)
		return -EINVAL;

	WRITE_ONCE(dev->spectrum.user.repeat, val);

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(fops_spectrum_repeat, mt7996_spectrum_repeat_get,
			 mt7996_spectrum_repeat_set, "%llu\n");

static int mt7996_spectrum_samples_get(void *data, u64 *val)
{
	struct mt7996_dev *dev = data;

	*val = READ_ONCE(dev->spectrum.user.samples);

	return 0;
}

static int mt7996_spectrum_samples_set(void *data, u64 val)
{
	struct mt7996_dev *dev = data;

	if (val < 1 || val > MT7996_SPECTRUM_MAX_SAMPLES)
		return -EINVAL;

	WRITE_ONCE(dev->spectrum.user.samples, val);

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(fops_spectrum_samples,
			 mt7996_spectrum_samples_get,
			 mt7996_spectrum_samples_set, "%llu\n");

static ssize_t
mt7996_spectrum_band_read(struct file *file, char __user *user_buf,
			  size_t count, loff_t *ppos)
{
	struct mt7996_dev *dev = file->private_data;
	enum nl80211_band band;
	const char *string;
	size_t len;

	band = READ_ONCE(dev->spectrum.user.band);

	switch (band) {
	case NL80211_BAND_2GHZ:
		string = "2\n";
		break;
	case NL80211_BAND_5GHZ:
		string = "5\n";
		break;
	case NL80211_BAND_6GHZ:
		string = "6\n";
		break;
	default:
		return -EINVAL;
	}

	len = strlen(string);
	return simple_read_from_buffer(user_buf, count, ppos, string, len);
}

static ssize_t
mt7996_spectrum_band_write(struct file *file, const char __user *user_buf,
			   size_t count, loff_t *ppos)
{
	struct mt7996_dev *dev = file->private_data;
	enum nl80211_band band;
	char buf[32];

	if (count > sizeof(buf) - 1)
		return -EINVAL;

	if (copy_from_user(buf, user_buf, count))
		return -EFAULT;

	buf[count] = '\0';

	if (sysfs_streq(buf, "2"))
		band = NL80211_BAND_2GHZ;
	else if (sysfs_streq(buf, "5"))
		band = NL80211_BAND_5GHZ;
	else if (sysfs_streq(buf, "6"))
		band = NL80211_BAND_6GHZ;
	else
		return -EINVAL;

	WRITE_ONCE(dev->spectrum.user.band, band);

	return count;
}

static const struct file_operations fops_spectrum_band = {
	.read = mt7996_spectrum_band_read,
	.write = mt7996_spectrum_band_write,
	.open = simple_open,
	.owner = THIS_MODULE,
	.llseek = default_llseek,
};

static ssize_t
mt7996_spectrum_bw_read(struct file *file, char __user *user_buf,
			size_t count, loff_t *ppos)
{
	struct mt7996_dev *dev = file->private_data;
	enum mt7996_spectrum_bw bw;
	const char *string;
	size_t len;

	bw = READ_ONCE(dev->spectrum.user.bw);

	switch (bw) {
	case MT7996_SPECTRUM_BW_20:
		string = "20\n";
		break;
	case MT7996_SPECTRUM_BW_40:
		string = "40\n";
		break;
	case MT7996_SPECTRUM_BW_80:
		string = "80\n";
		break;
	case MT7996_SPECTRUM_BW_160:
		string = "160\n";
		break;
	case MT7996_SPECTRUM_BW_320:
		string = "320\n";
		break;
	case MT7996_SPECTRUM_BW_AUTO:
		string = "auto\n";
		break;
	}

	len = strlen(string);
	return simple_read_from_buffer(user_buf, count, ppos, string, len);
}

static ssize_t
mt7996_spectrum_bw_write(struct file *file, const char __user *user_buf,
			 size_t count, loff_t *ppos)
{
	struct mt7996_dev *dev = file->private_data;
	enum mt7996_spectrum_bw bw;
	char buf[32];

	if (count > sizeof(buf) - 1)
		return -EINVAL;

	if (copy_from_user(buf, user_buf, count))
		return -EFAULT;

	buf[count] = '\0';

	if (sysfs_streq(buf, "20"))
		bw = MT7996_SPECTRUM_BW_20;
	else if (sysfs_streq(buf, "40"))
		bw = MT7996_SPECTRUM_BW_40;
	else if (sysfs_streq(buf, "80"))
		bw = MT7996_SPECTRUM_BW_80;
	else if (sysfs_streq(buf, "160"))
		bw = MT7996_SPECTRUM_BW_160;
	else if (sysfs_streq(buf, "320"))
		bw = MT7996_SPECTRUM_BW_320;
	else if (sysfs_streq(buf, "auto"))
		bw = MT7996_SPECTRUM_BW_AUTO;
	else
		return -EINVAL;

	WRITE_ONCE(dev->spectrum.user.bw, bw);

	return count;
}

static const struct file_operations fops_spectrum_bw = {
	.read = mt7996_spectrum_bw_read,
	.write = mt7996_spectrum_bw_write,
	.open = simple_open,
	.owner = THIS_MODULE,
	.llseek = default_llseek,
};

static const s8 mt7996_spectrum_gain_db[] = {
	-1, /* invalid: auto gain has no usable dB value */

	55, 47, 39, 31, 23, 15, 5,
};

static u16 mt7996_spectrum_band_gain_db(enum nl80211_band band)
{
	return band == NL80211_BAND_2GHZ ? 46 : 44;
}

static int mt7996_spectrum_gain_get(void *data, u64 *val)
{
	struct mt7996_dev *dev = data;
	u8 gain_idx;

	gain_idx = READ_ONCE(dev->spectrum.user.gain);
	*val = mt7996_spectrum_gain_db[gain_idx];

	return 0;
}

static int mt7996_spectrum_gain_set(void *data, u64 val)
{
	struct mt7996_dev *dev = data;
	u8 i;

	for (i = 0; i < ARRAY_SIZE(mt7996_spectrum_gain_db); i++) {
		if (mt7996_spectrum_gain_db[i] < 0)
			continue;

		if (mt7996_spectrum_gain_db[i] == val) {
			WRITE_ONCE(dev->spectrum.user.gain, i);
			return 0;
		}
	}

	return -EINVAL;
}

DEFINE_DEBUGFS_ATTRIBUTE(fops_spectrum_gain,
			 mt7996_spectrum_gain_get,
			 mt7996_spectrum_gain_set, "%llu\n");

static ssize_t
mt7996_spectrum_available_gains_read(struct file *file, char __user *user_buf,
				     size_t count, loff_t *ppos)
{
	/* each item needs at most 3 digits + 1 separator */
	char buf[ARRAY_SIZE(mt7996_spectrum_gain_db) * 4];
	size_t off = 0;
	s8 gain_db;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(mt7996_spectrum_gain_db); i++) {
		gain_db = mt7996_spectrum_gain_db[i];
		if (gain_db < 0)
			continue;
		off += scnprintf(buf + off, sizeof(buf) - off, "%u ", gain_db);
	}

	buf[off - 1] = '\n';

	return simple_read_from_buffer(user_buf, count, ppos, buf, off);
}

static const struct file_operations fops_spectrum_available_gains = {
	.read = mt7996_spectrum_available_gains_read,
	.open = simple_open,
	.owner = THIS_MODULE,
	.llseek = default_llseek,
};

static int mt7996_spectrum_subbuf_start(struct rchan_buf *buf, void *subbuf,
					void *prev_subbuf)
{
	struct mt7996_dev *dev = buf->chan->private_data;

	if (relay_buf_full(buf)) {
		/* All operations which could call the subbuf_start callback on
		 * dev->spectrum.relay are guarded by dev->spectrum.mutex. Thus
		 * when mt7996_spectrum_subbuf_start() is called,
		 * dev->spectrum.mutex is always held.
		 */
		context_unsafe(dev->spectrum.relay_full = true);
		dev_warn_ratelimited(dev->mt76.dev,
				     "spectrum: relay full, dropped capture\n");
		return 0;
	}

	return 1;
}

static struct dentry *
mt7996_spectrum_create_buf_file(const char *filename, struct dentry *parent,
				umode_t mode, struct rchan_buf *buf,
				int *is_global)
{
	*is_global = 1;

	return debugfs_create_file(filename, mode, parent, buf,
				   &relay_file_operations);
}

static int mt7996_spectrum_remove_buf_file(struct dentry *f)
{
	debugfs_remove(f);

	return 0;
}

static int mt7996_spectrum_relay_open(struct mt7996_dev *dev)
	__must_hold(&dev->spectrum.mutex)
{
	static const struct rchan_callbacks relay_cb = {
		.subbuf_start = mt7996_spectrum_subbuf_start,
		.create_buf_file = mt7996_spectrum_create_buf_file,
		.remove_buf_file = mt7996_spectrum_remove_buf_file,
	};

	dev->spectrum.relay = relay_open("spectrum_data", dev->debugfs_dir,
					 MT7996_SPECTRUM_SUBBUF_SIZE,
					 MT7996_SPECTRUM_SUBBUFS,
					 &relay_cb, dev);
	if (!dev->spectrum.relay)
		return -ENOMEM;

	return 0;
}

static void mt7996_spectrum_relay_close(struct mt7996_dev *dev)
	__must_hold(&dev->spectrum.mutex)
{
	if (!dev->spectrum.relay)
		return;

	relay_close(dev->spectrum.relay);
	dev->spectrum.relay = NULL;
}

static void mt7996_spectrum_relay_reset(struct mt7996_dev *dev)
	__must_hold(&dev->spectrum.mutex)
{
	struct rchan_buf *buf = *per_cpu_ptr(dev->spectrum.relay->buf, 0);
	struct inode *inode = d_inode(buf->dentry);

	/* read() updates the consumed counters under the inode lock of the
	 * buffer file. relay_reset() clears them. Without the lock, a running
	 * read() writes its old values back over the reset.
	 *
	 * The channel is global, so its only buffer is the one of CPU 0. The
	 * channel is opened with a file name and relay_open() fails if it
	 * cannot create the buffer file. So buf and its dentry always exist.
	 */
	inode_lock(inode);
	relay_reset(dev->spectrum.relay);
	inode_unlock(inode);
}

static int mt7996_spectrum_alloc(struct mt7996_dev *dev)
	__must_hold(&dev->spectrum.mutex)
{
	struct mt7996_spectrum_capture *capture;
	int ret;

	if (dev->spectrum.capture)
		return 0;

	capture = devm_kzalloc(dev->mt76.dev,
			       struct_size(capture, data, MT7996_SPECTRUM_MAX_SAMPLES),
			       GFP_KERNEL);
	if (!capture) {
		ret = -ENOMEM;
		goto err;
	}

	/* relay always NULL at this point, if buf was NULL */

	ret = mt7996_spectrum_relay_open(dev);
	if (ret)
		goto err_free;

	dev->spectrum.capture = capture;

	return 0;

err_free:
	devm_kfree(dev->mt76.dev, capture);
err:
	dev_warn_once(dev->mt76.dev,
		      "spectrum: error while allocating buffers\n");
	return ret;
}

static int mt7996_spectrum_trigger_set(struct mt7996_dev *dev,
				       enum mt7996_spectrum_trigger trigger)
{
	int ret = 0;

	cancel_delayed_work_sync(&dev->spectrum.rearm_work);

	mutex_lock(&dev->spectrum.mutex);

	if (dev->spectrum.dead) {
		ret = -ENODEV;
		goto out;
	}

	if (trigger == MT7996_SPECTRUM_TRIGGER_DISABLE) {
		if (dev->spectrum.relay)
			relay_flush(dev->spectrum.relay);
		dev->spectrum.trigger = trigger;
		goto out;
	}

	ret = mt7996_spectrum_alloc(dev);
	if (ret)
		goto out;

	mt7996_spectrum_relay_reset(dev);

	dev->spectrum.trigger = trigger;
	dev->spectrum.run.seq = 0;
	dev->spectrum.run.retries = 0;
	queue_delayed_work(system_dfl_wq, &dev->spectrum.rearm_work, 0);

out:
	mutex_unlock(&dev->spectrum.mutex);
	return ret;
}

static ssize_t
mt7996_spectrum_trigger_write(struct file *file, const char __user *user_buf,
			      size_t count, loff_t *ppos)
{
	struct mt7996_dev *dev = file->private_data;
	enum mt7996_spectrum_trigger trigger;
	char buf[32];
	int ret;

	if (count > sizeof(buf) - 1)
		return -EINVAL;

	if (copy_from_user(buf, user_buf, count))
		return -EFAULT;

	buf[count] = '\0';

	if (sysfs_streq(buf, "disable"))
		trigger = MT7996_SPECTRUM_TRIGGER_DISABLE;
	else if (sysfs_streq(buf, "manual"))
		trigger = MT7996_SPECTRUM_TRIGGER_MANUAL;
	else if (sysfs_streq(buf, "background"))
		trigger = MT7996_SPECTRUM_TRIGGER_BACKGROUND;
	else
		return -EINVAL;

	ret = mt7996_spectrum_trigger_set(dev, trigger);
	if (ret)
		return ret;

	return count;
}

static ssize_t
mt7996_spectrum_trigger_read(struct file *file, char __user *user_buf,
			     size_t count, loff_t *ppos)
{
	struct mt7996_dev *dev = file->private_data;
	enum mt7996_spectrum_trigger trigger;
	const char *string;
	size_t len;

	if (mutex_lock_interruptible(&dev->spectrum.mutex))
		return -ERESTARTSYS;

	trigger = dev->spectrum.trigger;
	mutex_unlock(&dev->spectrum.mutex);

	switch (trigger) {
	case MT7996_SPECTRUM_TRIGGER_DISABLE:
		string = "disable\n";
		break;
	case MT7996_SPECTRUM_TRIGGER_MANUAL:
		string = "manual\n";
		break;
	case MT7996_SPECTRUM_TRIGGER_BACKGROUND:
		string = "background\n";
		break;
	}

	len = strlen(string);
	return simple_read_from_buffer(user_buf, count, ppos, string, len);
}

static const struct file_operations fops_spectrum_trigger = {
	.read = mt7996_spectrum_trigger_read,
	.write = mt7996_spectrum_trigger_write,
	.open = simple_open,
	.owner = THIS_MODULE,
	.llseek = default_llseek,
};

static int mt7996_spectrum_bw_to_mhz(enum mt7996_spectrum_bw bw, u16 *mhz)
{
	switch (bw) {
	case MT7996_SPECTRUM_BW_20:
		*mhz = 20;
		break;
	case MT7996_SPECTRUM_BW_40:
		*mhz = 40;
		break;
	case MT7996_SPECTRUM_BW_80:
		*mhz = 80;
		break;
	case MT7996_SPECTRUM_BW_160:
		*mhz = 160;
		break;
	case MT7996_SPECTRUM_BW_320:
		*mhz = 320;
		break;
	default:
		return -1;
	}

	return 0;
}

static int mt7996_spectrum_relay_emit(struct mt7996_dev *dev)
	__must_hold(&dev->spectrum.mutex)
{
	struct mt7996_spectrum_capture *capture = dev->spectrum.capture;
	u32 samples = dev->spectrum.curr.samples;
	u16 samplerate;
	u16 gain_mb;
	u16 bw_mhz;

	if (WARN(mt7996_spectrum_bw_to_mhz(dev->spectrum.curr.bw, &bw_mhz),
		 "%s encountered unresolved bandwidth", __func__)) {
		return -EINVAL;
	}

	samplerate = min(bw_mhz * MT7996_SPECTRUM_OVERSAMPLING,
			 MT7996_SPECTRUM_MAX_SAMPLERATE);

	gain_mb = 100 * (mt7996_spectrum_band_gain_db(dev->spectrum.curr.band) +
			 mt7996_spectrum_gain_db[dev->spectrum.curr.gain]);

	spin_lock_bh(&dev->spectrum.lock);

	capture->tlv.type = MT7996_SPECTRUM_CAPTURE_TYPE;
	capture->tlv.length = cpu_to_be16(struct_size(capture, data, samples) -
					  sizeof(capture->tlv));
	capture->adc_bits = MT7996_SPECTRUM_ADC_BITS;
	capture->seq = cpu_to_le32(dev->spectrum.run.seq);
	capture->timestamp = cpu_to_le64(dev->spectrum.curr.timestamp);
	capture->capture_node = cpu_to_le32(dev->spectrum.curr.capture_node);
	capture->center_freq_mhz = cpu_to_le32(dev->spectrum.curr.center_freq);
	capture->bandwidth_mhz = cpu_to_le16(bw_mhz);
	capture->samplerate_mhz = cpu_to_le16(samplerate);
	capture->gain_mb = cpu_to_le16(gain_mb);
	capture->band = dev->spectrum.curr.band;

	relay_write(dev->spectrum.relay, capture,
		    struct_size(capture, data, samples));

	spin_unlock_bh(&dev->spectrum.lock);

	return 0;
}

static void mt7996_spectrum_rearm_work(struct work_struct *work)
{
	struct mt7996_dev *dev = container_of(work, struct mt7996_dev,
					      spectrum.rearm_work.work);
	unsigned long delay;
	u32 repeat;
	int ret;

	delay = msecs_to_jiffies(MT7996_SPECTRUM_DEFAULT_DELAY_MS);

	mutex_lock(&dev->spectrum.mutex);

	if (dev->spectrum.trigger == MT7996_SPECTRUM_TRIGGER_DISABLE)
		goto out;

	if (WARN_ON(!dev->spectrum.capture)) {
		dev->spectrum.trigger = MT7996_SPECTRUM_TRIGGER_DISABLE;
		goto out;
	}

	repeat = READ_ONCE(dev->spectrum.user.repeat);
	if (dev->spectrum.run.seq >= repeat &&
	    dev->spectrum.trigger != MT7996_SPECTRUM_TRIGGER_BACKGROUND)
		goto err_flush_disable;

	/* Optimistically check if capture would stop on MCU reset. */
	if (test_bit(MT76_MCU_RESET, &dev->mphy.state))
		goto err_flush_disable;

	ret = mt7996_mcu_spectrum_capture(dev);
	if (ret) {
		delay = msecs_to_jiffies(MT7996_SPECTRUM_RETRY_DELAY_MS);
		dev->spectrum.run.retries++;
		if (ret != -EAGAIN ||
		    dev->spectrum.run.retries > MT7996_SPECTRUM_MAX_RETRIES) {
			dev_warn(dev->mt76.dev,
				 "spectrum: capture failed (%d), stopping after %d tries\n",
				 ret, dev->spectrum.run.retries);
			goto err_flush_disable;
		}
		goto requeue;
	}

	dev->spectrum.relay_full = false;
	mt7996_spectrum_relay_emit(dev);
	if (dev->spectrum.relay_full)
		delay = msecs_to_jiffies(MT7996_SPECTRUM_CHANNEL_FULL_DELAY_MS);

	dev->spectrum.run.seq++;
	dev->spectrum.run.retries = 0;

requeue:
	queue_delayed_work(system_dfl_wq, &dev->spectrum.rearm_work, delay);
	goto out;

err_flush_disable:
	relay_flush(dev->spectrum.relay);
	dev->spectrum.trigger = MT7996_SPECTRUM_TRIGGER_DISABLE;

out:
	mutex_unlock(&dev->spectrum.mutex);
}

void mt7996_spectrum_init(struct mt7996_dev *dev)
{
	struct dentry *dir = dev->debugfs_dir;

	mutex_init(&dev->spectrum.mutex);
	init_completion(&dev->spectrum.all_data_arrived);
	INIT_DELAYED_WORK(&dev->spectrum.rearm_work,
			  mt7996_spectrum_rearm_work);

	WRITE_ONCE(dev->spectrum.user.repeat, 1);
	WRITE_ONCE(dev->spectrum.user.samples, 256);
	WRITE_ONCE(dev->spectrum.user.band, 0);
	WRITE_ONCE(dev->spectrum.user.bw, MT7996_SPECTRUM_BW_20);
	WRITE_ONCE(dev->spectrum.user.gain, 1);

	debugfs_create_file_unsafe("spectrum_repeat", 0600, dir, dev,
				   &fops_spectrum_repeat);
	debugfs_create_file_unsafe("spectrum_samples", 0600, dir, dev,
				   &fops_spectrum_samples);
	debugfs_create_file_unsafe("spectrum_gain", 0600, dir, dev,
				   &fops_spectrum_gain);
	debugfs_create_file("spectrum_available_gains", 0400, dir, dev,
			    &fops_spectrum_available_gains);
	debugfs_create_file("spectrum_band", 0600, dir, dev,
			    &fops_spectrum_band);
	debugfs_create_file("spectrum_bandwidth", 0600, dir, dev,
			    &fops_spectrum_bw);
	debugfs_create_file("spectrum_trigger", 0600, dir, dev,
			    &fops_spectrum_trigger);
}

void mt7996_spectrum_free(struct mt7996_dev *dev)
{
	disable_delayed_work_sync(&dev->spectrum.rearm_work);
	mutex_lock(&dev->spectrum.mutex);
	dev->spectrum.dead = true;
	mt7996_spectrum_relay_close(dev);
	mutex_unlock(&dev->spectrum.mutex);
}
