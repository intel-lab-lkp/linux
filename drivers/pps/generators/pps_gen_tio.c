// SPDX-License-Identifier: GPL-2.0-only
/*
 * Intel PPS signal Generator Driver
 *
 * Copyright (C) 2024 Intel Corporation
 */

#include <linux/auxiliary_bus.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/hrtimer.h>
#include <linux/module.h>
#include <linux/pps_gen_kernel.h>
#include <linux/timekeeping.h>
#include <linux/types.h>

#include "../pps_tio.h"

/* Safety time to set hrtimer early */
#define SAFE_TIME_NS		(10 * NSEC_PER_MSEC)

#define MAGIC_CONST		(NSEC_PER_SEC - SAFE_TIME_NS)
#define ART_HW_DELAY_CYCLES	2

struct pps_tio_generator {
	struct pps_tio *tio;
	struct pps_gen_source_info gen_info;
	struct pps_gen_device *pps_gen;
	struct hrtimer timer;
	u32 prev_count;
	bool removing;
};

static inline ktime_t first_event(struct pps_tio_generator *gen)
{
	return ktime_set(ktime_get_real_seconds() + 1, MAGIC_CONST);
}

static bool pps_generate_next_pulse(ktime_t expires,
				    struct pps_tio_generator *gen)
{
	u64 art;

	if (!ktime_real_to_base_clock(expires, CSID_X86_ART, &art)) {
		pps_tio_disable(gen->tio);
		WRITE_ONCE(gen->pps_gen->enabled, false);
		gen->prev_count = 0;
		return false;
	}

	/* Write the COMPV upper 32 bits before the lower 32 bits. */
	hi_lo_writeq(art - ART_HW_DELAY_CYCLES, gen->tio->base + TIOCOMPV);
	return true;
}

static enum hrtimer_restart pps_tio_gen_timer(struct hrtimer *timer)
{
	struct pps_tio_generator *gen = container_of(timer,
						     struct pps_tio_generator, timer);
	struct pps_tio *tio = gen->tio;
	ktime_t expires, now;
	u32 event_count;

	spin_lock(&tio->lock);
	if (tio->state != TIO_GENERATING)
		goto stop;

	/* Disable TIO if the event count indicates a missed pulse. */
	event_count = readl(tio->base + TIOEC);
	if (gen->prev_count && gen->prev_count == event_count)
		goto err;
	gen->prev_count = event_count;

	expires = hrtimer_get_expires(timer);
	now = ktime_get_real();
	if (now - expires >= SAFE_TIME_NS)
		goto err;

	if (!pps_generate_next_pulse(expires + SAFE_TIME_NS, gen)) {
		spin_unlock(&tio->lock);
		return HRTIMER_NORESTART;
	}

	hrtimer_forward(timer, now, NSEC_PER_SEC / 2);
	spin_unlock(&tio->lock);
	return HRTIMER_RESTART;

err:
	dev_err(tio->dev, "Event missed, Disabling Timed I/O");
	pps_tio_disable(tio);
	gen->prev_count = 0;
	WRITE_ONCE(gen->pps_gen->enabled, false);
	pps_gen_event(gen->pps_gen, PPS_GEN_EVENT_MISSEDPULSE, NULL);
stop:
	spin_unlock(&tio->lock);
	return HRTIMER_NORESTART;
}

static int pps_tio_gen_enable(struct pps_gen_device *pps_gen, bool enable)
{
	struct pps_tio_generator *gen = container_of(pps_gen->info,
						      struct pps_tio_generator,
						      gen_info);
	struct pps_tio *tio = gen->tio;
	unsigned long flags;
	int ret = 0;

	mutex_lock(&tio->mutex);
	if (tio->removing || gen->removing) {
		ret = -ENODEV;
		goto out;
	}
	if (!timekeeping_clocksource_has_base(CSID_X86_ART)) {
		dev_err_once(tio->dev,
			     "PPS cannot be used as clock is not related to ART");
		ret = -ENODEV;
		goto out;
	}
	if (!enable)
		hrtimer_cancel(&gen->timer);

	spin_lock_irqsave(&tio->lock, flags);
	if (enable && tio->state == TIO_CAPTURING) {
		ret = -EBUSY;
	} else if (enable && tio->state == TIO_IDLE) {
		gen->pps_gen = pps_gen;
		gen->prev_count = 0;
		pps_tio_configure(tio, TIO_GENERATING);
		WRITE_ONCE(pps_gen->enabled, true);
		hrtimer_start(&gen->timer, first_event(gen), HRTIMER_MODE_ABS);
	} else if (!enable && tio->state == TIO_GENERATING) {
		pps_tio_disable(tio);
		gen->prev_count = 0;
		WRITE_ONCE(pps_gen->enabled, false);
	}
	spin_unlock_irqrestore(&tio->lock, flags);
out:
	mutex_unlock(&tio->mutex);
	return ret;
}

static int pps_tio_get_time(struct pps_gen_device *pps_gen,
			    struct timespec64 *time)
{
	ktime_get_real_ts64(time);
	return 0;
}

static int pps_gen_tio_probe(struct auxiliary_device *aux,
			     const struct auxiliary_device_id *id)
{
	struct pps_tio_generator *gen;

	gen = devm_kzalloc_obj(&aux->dev, *gen);
	if (!gen)
		return -ENOMEM;
	gen->tio = dev_get_platdata(&aux->dev);
	gen->gen_info.use_system_clock = true;
	gen->gen_info.driver_manages_enabled = true;
	gen->gen_info.enable = pps_tio_gen_enable;
	gen->gen_info.get_time = pps_tio_get_time;
	gen->gen_info.owner = THIS_MODULE;
	gen->gen_info.parent = gen->tio->dev;
	hrtimer_setup(&gen->timer, pps_tio_gen_timer, CLOCK_REALTIME,
		      HRTIMER_MODE_ABS);
	dev_set_drvdata(&aux->dev, gen);

	gen->pps_gen = pps_gen_register_source(&gen->gen_info);
	if (IS_ERR(gen->pps_gen))
		return PTR_ERR(gen->pps_gen);
	return 0;
}

static void pps_gen_tio_remove(struct auxiliary_device *aux)
{
	struct pps_tio_generator *gen = dev_get_drvdata(&aux->dev);
	struct pps_tio *tio = gen->tio;
	unsigned long flags;

	mutex_lock(&tio->mutex);
	gen->removing = true;
	hrtimer_cancel(&gen->timer);
	spin_lock_irqsave(&tio->lock, flags);
	if (tio->state == TIO_GENERATING) {
		pps_tio_disable(tio);
		WRITE_ONCE(gen->pps_gen->enabled, false);
	}
	spin_unlock_irqrestore(&tio->lock, flags);
	mutex_unlock(&tio->mutex);
	pps_gen_unregister_source(gen->pps_gen);
}

static const struct auxiliary_device_id pps_gen_tio_id[] = {
	{ .name = "pps_tio.generator" },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, pps_gen_tio_id);

static struct auxiliary_driver pps_gen_tio_driver = {
	.name = "generator",
	.probe = pps_gen_tio_probe,
	.remove = pps_gen_tio_remove,
	.id_table = pps_gen_tio_id,
};
module_auxiliary_driver(pps_gen_tio_driver);

MODULE_AUTHOR("Christopher Hall <christopher.s.hall@intel.com>");
MODULE_AUTHOR("Lakshmi Sowjanya D <lakshmi.sowjanya.d@intel.com>");
MODULE_AUTHOR("Pandith N <pandith.n@intel.com>");
MODULE_AUTHOR("Thejesh Reddy T R <thejesh.reddy.t.r@intel.com>");
MODULE_AUTHOR("Subramanian Mohan <subramanian.mohan@intel.com>");
MODULE_DESCRIPTION("Intel PMC Time-Aware IO Generator Driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("PPS_TIO");
