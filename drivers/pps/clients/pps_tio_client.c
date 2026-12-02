// SPDX-License-Identifier: GPL-2.0-only
/*
 * Intel Timed I/O PPS Capture Driver
 *
 * Copyright (C) 2026 Intel Corporation
 */

#include <linux/auxiliary_bus.h>
#include <linux/hrtimer.h>
#include <linux/module.h>
#include <linux/pps_kernel.h>
#include <linux/timekeeping.h>

#include "../pps_tio.h"

#define CAPTURE_INTERVAL_NS	(100 * NSEC_PER_MSEC)

struct pps_tio_client {
	struct pps_tio *tio;
	struct pps_device *pps;
	struct hrtimer timer;
	struct system_time_snapshot prev_snapshot;
	u64 capture_count;
	bool removing;
};

static int pps_tio_read_capture(struct pps_tio *tio, u64 *capture, u64 *count)
{
	u64 first_count, capture_count, next_count;
	u32 low, high;
	int retries;

	for (retries = 0; retries < 3; retries++) {
		first_count = hi_lo_readq(tio->base + TIOECCV);
		low = readl(tio->base + TIOTCV);
		capture_count = hi_lo_readq(tio->base + TIOECCV);
		high = readl(tio->base + TIOTCV + sizeof(u32));
		readl(tio->base + TIOTCV);
		next_count = hi_lo_readq(tio->base + TIOECCV);
		if (first_count == capture_count && capture_count == next_count) {
			*capture = (u64)high << 32 | low;
			*count = capture_count;
			return 0;
		}
	}
	return -EAGAIN;
}

static int pps_tio_capture_time(ktime_t *device,
				struct system_counterval_t *system, void *ctx)
{
	u64 cycles = *(u64 *)ctx;

	*device = cycles;
	system->cycles = cycles;
	system->cs_id = CSID_X86_ART;
	return 0;
}

static enum hrtimer_restart pps_tio_capture_timer(struct hrtimer *timer)
{
	struct pps_tio_client *client = container_of(timer, struct pps_tio_client, timer);
	struct system_device_crosststamp xts = { .clock_id = CLOCK_REALTIME };
	struct pps_tio *tio = client->tio;
	struct system_time_snapshot snapshot;
	struct pps_event_time event;
	u64 capture, count;
	int ret;

	spin_lock(&tio->lock);
	if (tio->state != TIO_CAPTURING) {
		spin_unlock(&tio->lock);
		return HRTIMER_NORESTART;
	}
	ktime_get_snapshot_id(CLOCK_REALTIME, &snapshot);
	ret = pps_tio_read_capture(tio, &capture, &count);
	if (ret) {
		dev_warn_ratelimited(tio->dev, "capture changed while reading\n");
		goto restart;
	}
	if (count != client->capture_count) {
		if (count - client->capture_count > 1)
			dev_warn_ratelimited(tio->dev, "PPS capture events lost\n");
		ret = get_device_system_crosststamp(pps_tio_capture_time, &capture,
						    &client->prev_snapshot, &xts);
		if (!ret) {
			event.ts_real = ktime_to_timespec64(xts.sys_systime);
#ifdef CONFIG_NTP_PPS
			event.ts_raw = ktime_to_timespec64(xts.sys_monoraw);
#endif
			pps_event(client->pps, &event, tio->capture_falling ?
				  PPS_CAPTURECLEAR : PPS_CAPTUREASSERT, NULL);
		} else {
			dev_warn_ratelimited(tio->dev, "capture timestamp conversion failed: %d\n",
					     ret);
		}
	}
	client->capture_count = count;
	if (snapshot.valid)
		client->prev_snapshot = snapshot;
restart:
	hrtimer_forward_now(timer, ns_to_ktime(CAPTURE_INTERVAL_NS));
	spin_unlock(&tio->lock);
	return HRTIMER_RESTART;
}

static ssize_t capture_enable_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct pps_tio *tio = dev_get_drvdata(dev);
	unsigned long flags;
	bool enabled;

	spin_lock_irqsave(&tio->lock, flags);
	enabled = tio->state == TIO_CAPTURING;
	spin_unlock_irqrestore(&tio->lock, flags);
	return sysfs_emit(buf, "%d\n", enabled);
}

static ssize_t capture_enable_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct pps_tio *tio = dev_get_drvdata(dev);
	struct pps_tio_client *client = tio->client;
	unsigned long flags;
	u64 capture;
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;
	mutex_lock(&tio->mutex);
	if (tio->removing || client->removing) {
		ret = -ENODEV;
		goto out;
	}
	if (enable && !timekeeping_clocksource_has_base(CSID_X86_ART)) {
		ret = -ENODEV;
		goto out;
	}
	if (!enable)
		hrtimer_cancel(&client->timer);
	spin_lock_irqsave(&tio->lock, flags);
	if (enable && tio->state == TIO_GENERATING) {
		ret = -EBUSY;
	} else if (enable && tio->state == TIO_IDLE) {
		ktime_get_snapshot_id(CLOCK_REALTIME, &client->prev_snapshot);
		if (!client->prev_snapshot.valid) {
			ret = -EAGAIN;
		} else {
			ret = pps_tio_read_capture(tio, &capture, &client->capture_count);
			if (!ret) {
				pps_tio_configure(tio, TIO_CAPTURING);
				hrtimer_start(&client->timer,
					      ns_to_ktime(CAPTURE_INTERVAL_NS),
					      HRTIMER_MODE_REL);
			}
		}
	} else if (!enable && tio->state == TIO_CAPTURING) {
		pps_tio_disable(tio);
	}
	spin_unlock_irqrestore(&tio->lock, flags);
out:
	mutex_unlock(&tio->mutex);
	if (ret)
		return ret;
	return count;
}
static DEVICE_ATTR_RW(capture_enable);

static ssize_t capture_edge_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct pps_tio *tio = dev_get_drvdata(dev);
	unsigned long flags;
	bool falling;

	spin_lock_irqsave(&tio->lock, flags);
	falling = tio->capture_falling;
	spin_unlock_irqrestore(&tio->lock, flags);
	return sysfs_emit(buf, "%s\n", falling ? "falling" : "rising");
}

static ssize_t capture_edge_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct pps_tio *tio = dev_get_drvdata(dev);
	unsigned long flags;
	bool falling;
	int ret = 0;

	if (sysfs_streq(buf, "rising"))
		falling = false;
	else if (sysfs_streq(buf, "falling"))
		falling = true;
	else
		return -EINVAL;
	mutex_lock(&tio->mutex);
	spin_lock_irqsave(&tio->lock, flags);
	if (tio->removing)
		ret = -ENODEV;
	else if (tio->state != TIO_IDLE)
		ret = -EBUSY;
	else
		tio->capture_falling = falling;
	spin_unlock_irqrestore(&tio->lock, flags);
	mutex_unlock(&tio->mutex);
	if (ret)
		return ret;
	return count;
}
static DEVICE_ATTR_RW(capture_edge);

static struct attribute *pps_tio_attrs[] = {
	&dev_attr_capture_enable.attr,
	&dev_attr_capture_edge.attr,
	NULL,
};

static const struct attribute_group pps_tio_group = {
	.attrs = pps_tio_attrs,
};

static int pps_tio_client_probe(struct auxiliary_device *aux,
				const struct auxiliary_device_id *id)
{
	struct pps_tio *tio = dev_get_platdata(&aux->dev);
	struct pps_source_info info = {
		.name = "intel_tio",
		.mode = PPS_CAPTUREBOTH | PPS_CANWAIT | PPS_TSFMT_TSPEC,
		.owner = THIS_MODULE,
		.dev = tio->dev,
	};
	struct pps_tio_client *client;
	int ret;

	client = devm_kzalloc(&aux->dev, sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;
	client->tio = tio;
	hrtimer_setup(&client->timer, pps_tio_capture_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	dev_set_drvdata(&aux->dev, client);
	client->pps = pps_register_source(&info, info.mode);
	if (IS_ERR(client->pps))
		return PTR_ERR(client->pps);

	tio->client = client;
	ret = device_add_group(tio->dev, &pps_tio_group);
	if (ret) {
		tio->client = NULL;
		pps_unregister_source(client->pps);
		return ret;
	}
	return 0;
}

static void pps_tio_client_remove(struct auxiliary_device *aux)
{
	struct pps_tio_client *client = dev_get_drvdata(&aux->dev);
	struct pps_tio *tio = client->tio;
	unsigned long flags;

	device_remove_group(tio->dev, &pps_tio_group);
	mutex_lock(&tio->mutex);
	client->removing = true;
	hrtimer_cancel(&client->timer);
	spin_lock_irqsave(&tio->lock, flags);
	if (tio->state == TIO_CAPTURING)
		pps_tio_disable(tio);
	spin_unlock_irqrestore(&tio->lock, flags);
	tio->client = NULL;
	mutex_unlock(&tio->mutex);
	pps_unregister_source(client->pps);
}

static const struct auxiliary_device_id pps_tio_client_ids[] = {
	{ .name = "pps_tio.client" },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, pps_tio_client_ids);

static struct auxiliary_driver pps_tio_client_driver = {
	.name = "client",
	.probe = pps_tio_client_probe,
	.remove = pps_tio_client_remove,
	.id_table = pps_tio_client_ids,
};
module_auxiliary_driver(pps_tio_client_driver);

MODULE_AUTHOR("Christopher Hall <christopher.s.hall@intel.com>");
MODULE_AUTHOR("Voon Weifeng <weifeng.voon@intel.com>");
MODULE_DESCRIPTION("Intel Timed I/O PPS client");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("PPS_TIO");
