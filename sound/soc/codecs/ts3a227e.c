// SPDX-License-Identifier: GPL-2.0-only
/*
 * TS3A227E Autonomous Audio Accessory Detection and Configuration Switch
 *
 * Copyright (C) 2014 Google, Inc.
 */

#include <linux/devm-helpers.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/regmap.h>
#include <linux/acpi.h>
#include <linux/workqueue.h>

#include <sound/core.h>
#include <sound/jack.h>
#include <sound/soc.h>

#include "ts3a227e.h"

struct ts3a227e {
	struct device *dev;
	struct regmap *regmap;
	struct snd_soc_jack *jack;
	bool plugged;
	bool mic_present;
	struct mutex lock; /* Serializes IRQ, work, PM and jack registration. */
	enum {
		TS3A227E_IDLE,
		TS3A227E_WAIT_CARD,
		TS3A227E_WAIT_BIAS,
		TS3A227E_SETTLING,
		TS3A227E_ARMED,
		TS3A227E_RETRY,
	} phase;
	unsigned int retries;
	bool paused;
	bool suspended;
	struct snd_soc_jack_detector detector;
	const struct ts3a227e_bias *bias;
	struct notifier_block bias_nb;
	struct work_struct bias_work;
	/* A dequeued worker may still be waiting for the lock. */
	enum {
		TS3A227E_RETRY_NONE,
		TS3A227E_RETRY_RESERVED,
		TS3A227E_RETRY_QUEUED,
	} retry;
	/* plugged and mic_present hold the sample awaiting key disable. */
	bool pending_report;
	bool resampled;
	int reported;
	bool online;
	struct delayed_work key_work;
	unsigned int buttons_held;
	int irq;
};

/* Button values to be reported on the jack */
static const int ts3a227e_buttons[] = {
	SND_JACK_BTN_0,
	SND_JACK_BTN_1,
	SND_JACK_BTN_2,
	SND_JACK_BTN_3,
};

#define TS3A227E_MAX_RETRIES 3
#define TS3A227E_NUM_BUTTONS 4
#define TS3A227E_BUTTON_MASK (SND_JACK_BTN_0 | SND_JACK_BTN_1 | \
			      SND_JACK_BTN_2 | SND_JACK_BTN_3)
#define TS3A227E_JACK_MASK (SND_JACK_HEADPHONE | SND_JACK_MICROPHONE | \
			    TS3A227E_BUTTON_MASK)

/* TS3A227E registers */
#define TS3A227E_REG_DEVICE_ID		0x00
#define TS3A227E_REG_INTERRUPT		0x01
#define TS3A227E_REG_KP_INTERRUPT	0x02
#define TS3A227E_REG_INTERRUPT_DISABLE	0x03
#define TS3A227E_REG_SETTING_1		0x04
#define TS3A227E_REG_SETTING_2		0x05
#define TS3A227E_REG_SETTING_3		0x06
#define TS3A227E_REG_SWITCH_CONTROL_1	0x07
#define TS3A227E_REG_SWITCH_CONTROL_2	0x08
#define TS3A227E_REG_SWITCH_STATUS_1	0x09
#define TS3A227E_REG_SWITCH_STATUS_2	0x0a
#define TS3A227E_REG_ACCESSORY_STATUS	0x0b
#define TS3A227E_REG_ADC_OUTPUT		0x0c
#define TS3A227E_REG_KP_THRESHOLD_1	0x0d
#define TS3A227E_REG_KP_THRESHOLD_2	0x0e
#define TS3A227E_REG_KP_THRESHOLD_3	0x0f

/* TS3A227E_REG_INTERRUPT 0x01 */
#define INS_REM_EVENT 0x01
#define DETECTION_COMPLETE_EVENT 0x02

/* TS3A227E_REG_KP_INTERRUPT 0x02 */
#define PRESS_MASK(idx) (0x01 << (2 * (idx)))
#define RELEASE_MASK(idx) (0x02 << (2 * (idx)))

/* TS3A227E_REG_INTERRUPT_DISABLE 0x03 */
#define INS_REM_INT_DISABLE 0x01
#define DETECTION_COMPLETE_INT_DISABLE 0x02
#define ADC_COMPLETE_INT_DISABLE 0x04
#define INTB_DISABLE 0x08

/* TS3A227E_REG_SETTING_1 0x4 */
#define DEBOUNCE_INSERTION_SETTING_SFT (0)
#define DEBOUNCE_INSERTION_SETTING_MASK (0x7 << DEBOUNCE_PRESS_SETTING_SFT)

/* TS3A227E_REG_SETTING_2 0x05 */
#define KP_ENABLE 0x04

/* TS3A227E_REG_SETTING_3 0x06 */
#define MICBIAS_SETTING_SFT 3
#define MICBIAS_SETTING_MASK (0x7 << MICBIAS_SETTING_SFT)
#define DEBOUNCE_RELEASE_SETTING_SFT 2
#define DEBOUNCE_RELEASE_SETTING_MASK (0x1 << DEBOUNCE_RELEASE_SETTING_SFT)
#define DEBOUNCE_PRESS_SETTING_SFT 0
#define DEBOUNCE_PRESS_SETTING_MASK (0x3 << DEBOUNCE_PRESS_SETTING_SFT)

/* TS3A227E_REG_ACCESSORY_STATUS  0x0b */
#define TYPE_3_POLE 0x01
#define TYPE_4_POLE_OMTP 0x02
#define TYPE_4_POLE_STANDARD 0x04
#define JACK_INSERTED 0x08
#define EITHER_MIC_MASK (TYPE_4_POLE_OMTP | TYPE_4_POLE_STANDARD)

static const struct reg_default ts3a227e_reg_defaults[] = {
	{ TS3A227E_REG_DEVICE_ID, 0x10 },
	{ TS3A227E_REG_INTERRUPT, 0x00 },
	{ TS3A227E_REG_KP_INTERRUPT, 0x00 },
	{ TS3A227E_REG_INTERRUPT_DISABLE, 0x08 },
	{ TS3A227E_REG_SETTING_1, 0x23 },
	{ TS3A227E_REG_SETTING_2, 0x00 },
	{ TS3A227E_REG_SETTING_3, 0x0e },
	{ TS3A227E_REG_SWITCH_CONTROL_1, 0x00 },
	{ TS3A227E_REG_SWITCH_CONTROL_2, 0x00 },
	{ TS3A227E_REG_SWITCH_STATUS_1, 0x0c },
	{ TS3A227E_REG_SWITCH_STATUS_2, 0x00 },
	{ TS3A227E_REG_ACCESSORY_STATUS, 0x00 },
	{ TS3A227E_REG_ADC_OUTPUT, 0x00 },
	{ TS3A227E_REG_KP_THRESHOLD_1, 0x20 },
	{ TS3A227E_REG_KP_THRESHOLD_2, 0x40 },
	{ TS3A227E_REG_KP_THRESHOLD_3, 0x68 },
};

static bool ts3a227e_readable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case TS3A227E_REG_DEVICE_ID ... TS3A227E_REG_KP_THRESHOLD_3:
		return true;
	default:
		return false;
	}
}

static bool ts3a227e_writeable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case TS3A227E_REG_INTERRUPT_DISABLE ... TS3A227E_REG_SWITCH_CONTROL_2:
	case TS3A227E_REG_KP_THRESHOLD_1 ... TS3A227E_REG_KP_THRESHOLD_3:
		return true;
	default:
		return false;
	}
}

static bool ts3a227e_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case TS3A227E_REG_INTERRUPT ... TS3A227E_REG_INTERRUPT_DISABLE:
	case TS3A227E_REG_SETTING_1 ... TS3A227E_REG_SETTING_2:
	case TS3A227E_REG_SWITCH_STATUS_1 ... TS3A227E_REG_ADC_OUTPUT:
		return true;
	default:
		return false;
	}
}

/* Only retry non-destructive reads after acknowledging a jack interrupt. */
static int ts3a227e_read_state(struct ts3a227e *ts, unsigned int reg,
			       unsigned int *val)
{
	int ret;

	ret = regmap_read(ts->regmap, reg, val);
	if (ret)
		ret = regmap_read(ts->regmap, reg, val);

	return ret;
}

/* Serialize jack reports, PM and all switch transactions with ts->lock. */
static void ts3a227e_queue(struct ts3a227e *ts, unsigned int delay_ms)
{
	if (ts->phase == TS3A227E_RETRY)
		ts->retry = TS3A227E_RETRY_QUEUED;
	else if (ts->retries == TS3A227E_MAX_RETRIES && ts->retry != TS3A227E_RETRY_NONE)
		/* Settling can replace a timer without spending its last sample. */
		ts->retry = TS3A227E_RETRY_RESERVED;
	else
		ts->retry = TS3A227E_RETRY_NONE;

	mod_delayed_work(system_freezable_wq, &ts->key_work,
			 msecs_to_jiffies(delay_ms) + 1);
}

static int ts3a227e_disable_keys(struct ts3a227e *ts)
{
	ts->phase = TS3A227E_IDLE;
	return regmap_update_bits(ts->regmap, TS3A227E_REG_SETTING_2, KP_ENABLE, 0);
}

static bool ts3a227e_card_ready(struct ts3a227e *ts)
{
	struct snd_soc_card *card = ts->jack->card;

	return snd_soc_card_is_bound(card) &&
	       snd_power_get_state(card->snd_card) == SNDRV_CTL_POWER_D0;
}

static void ts3a227e_release_buttons(struct ts3a227e *ts)
{
	/* A release sampled just as the card left D0 may not have reached ALSA. */
	ts->buttons_held = 0;
	if (ts->reported == -1 || !(ts->reported & TS3A227E_BUTTON_MASK))
		return;

	ts->reported &= ~TS3A227E_BUTTON_MASK;
	snd_soc_jack_release_buttons(ts->jack, TS3A227E_BUTTON_MASK);
}

static void ts3a227e_wait_card(struct ts3a227e *ts)
{
	ts3a227e_release_buttons(ts);
	ts->pending_report = false;
	ts->phase = TS3A227E_WAIT_CARD;
	/* Card bind and D0 completion schedule the next sample. */
}

static void ts3a227e_reset_retries(struct ts3a227e *ts)
{
	if (ts->retry == TS3A227E_RETRY_RESERVED)
		ts->retry = TS3A227E_RETRY_NONE;
	ts->retries = 0;
	ts->resampled = false;
}

static bool ts3a227e_jack_report(struct ts3a227e *ts3a227e)
{
	unsigned int i;
	int report = 0;

	if (ts3a227e->plugged)
		report = SND_JACK_HEADPHONE;
	if (ts3a227e->mic_present)
		report |= SND_JACK_MICROPHONE;
	for (i = 0; i < TS3A227E_NUM_BUTTONS; i++) {
		if (ts3a227e->buttons_held & (1 << i))
			report |= ts3a227e_buttons[i];
	}
	if (report == ts3a227e->reported)
		return true;

	if (!snd_soc_jack_report_if_active(ts3a227e->jack, report, TS3A227E_JACK_MASK)) {
		/* The read succeeded but the card left D0 before the report. */
		ts3a227e_reset_retries(ts3a227e);
		ts3a227e_wait_card(ts3a227e);
		return false;
	}

	ts3a227e->reported = report;
	return true;
}

/*
 * Allow one last sample after a destructive read or a settling failure.
 * An IRQ is a new external event and can reserve its own sample. Neither
 * path restarts the backoff or postpones an already queued retry.
 */
static void ts3a227e_reserve_retry(struct ts3a227e *ts, bool irq)
{
	if (ts->retries < TS3A227E_MAX_RETRIES || ts->retry != TS3A227E_RETRY_NONE)
		return;
	if (!irq && ts->resampled)
		return;

	ts->retry = TS3A227E_RETRY_RESERVED;
	if (!irq)
		ts->resampled = true;
}

static void ts3a227e_done(struct ts3a227e *ts)
{
	cancel_delayed_work(&ts->key_work);
	ts->retry = TS3A227E_RETRY_NONE;
	ts3a227e_reset_retries(ts);
}

/* No subsequent interrupt is guaranteed after a read-to-clear access. */
static void ts3a227e_retry(struct ts3a227e *ts)
{
	if (!ts->jack || !ts->online || ts->paused || ts->suspended)
		return;

	ts3a227e_release_buttons(ts);
	if (ts->phase == TS3A227E_SETTLING)
		ts3a227e_reserve_retry(ts, false);
	ts->phase = TS3A227E_RETRY;
	if (ts->retry == TS3A227E_RETRY_QUEUED)
		return;
	if (ts->retries < TS3A227E_MAX_RETRIES) {
		ts3a227e_queue(ts, 20 << ts->retries);
		return;
	}
	if (ts->retry == TS3A227E_RETRY_RESERVED) {
		ts3a227e_queue(ts, 20 << (TS3A227E_MAX_RETRIES - 1));
		return;
	}

	/* Preserve bias while retrying, even on the first sample after wake. */
	if (ts->pending_report) {
		ts->pending_report = false;
		ts3a227e_jack_report(ts);
	}
}

static void ts3a227e_recover(struct ts3a227e *ts, int err)
{
	if (err != -EAGAIN)
		dev_err_ratelimited(ts->dev, "jack I/O failed: %d\n", err);
	ts3a227e_retry(ts);
}

static int ts3a227e_enable_keys(struct ts3a227e *ts)
{
	unsigned int events;
	int ret;

	/* Jack notification and bias checks may sleep across a swap. */
	ret = regmap_read(ts->regmap, TS3A227E_REG_INTERRUPT, &events);
	if (ret) {
		ts3a227e_reserve_retry(ts, false);
		return ret;
	}
	if (events & (INS_REM_EVENT | DETECTION_COMPLETE_EVENT))
		goto resample;

	/* Discard a press whose release could be lost while keys were off. */
	ret = regmap_read(ts->regmap, TS3A227E_REG_KP_INTERRUPT, &events);
	if (ret) {
		ts3a227e_reserve_retry(ts, false);
		return ret;
	}

	ret = regmap_update_bits(ts->regmap, TS3A227E_REG_SETTING_2,
				 KP_ENABLE, KP_ENABLE);
	if (ret)
		return ret;

	/* A replacement may have arrived after we sampled the accessory. */
	ret = regmap_read(ts->regmap, TS3A227E_REG_INTERRUPT, &events);
	if (ret || (events & (INS_REM_EVENT | DETECTION_COMPLETE_EVENT))) {
		int disable = ts3a227e_disable_keys(ts);

		if (ret) {
			ts3a227e_reserve_retry(ts, false);
			return ret;
		}
		ts3a227e_reset_retries(ts);
		if (disable)
			return disable;
		goto resample;
	}

	ts->phase = TS3A227E_ARMED;
	ts3a227e_done(ts);
	return 0;

resample:
	ts3a227e_reset_retries(ts);
	ts->phase = TS3A227E_WAIT_CARD;
	ts3a227e_queue(ts, 0);
	return 0;
}

static int ts3a227e_arm(struct ts3a227e *ts, bool settled)
{
	int ret;

	if (ts->bias) {
		ret = ts->bias->check(ts->bias->component, !settled);
		if (ret > 0) {
			/* Only the supplier should restart a bias wait. */
			cancel_delayed_work(&ts->key_work);
			ts->retry = TS3A227E_RETRY_NONE;
			ts3a227e_reset_retries(ts);
			ts->phase = TS3A227E_WAIT_BIAS;
			return 0;
		}
		if (ret)
			return ret;
		if (!settled) {
			ts->phase = TS3A227E_SETTLING;
			ts3a227e_queue(ts, ts->bias->settle_ms);
			return 0;
		}
	}

	return ts3a227e_enable_keys(ts);
}

/* A positive result means the latched keys belong to this accessory. */
static int ts3a227e_update_state(struct ts3a227e *ts, unsigned int acc, bool settled)
{
	bool plugged = acc & JACK_INSERTED;
	bool mic = plugged && (acc & EITHER_MIC_MASK);
	unsigned int setting;
	int ret;

	if (mic && ts->mic_present && ts->phase == TS3A227E_ARMED) {
		/* Removal clears KP_ENABLE even for a four-pole to four-pole swap. */
		ret = ts3a227e_read_state(ts, TS3A227E_REG_SETTING_2, &setting);
		if (ret)
			return ret;
		if (setting & KP_ENABLE)
			return 1;
	}

	/* Cover every failure through the final bias and enable checks. */
	if (settled)
		ts3a227e_reserve_retry(ts, false);
	ret = ts3a227e_disable_keys(ts);

	/* Run bias notifiers even if the subsequent key enable fails. */
	ts->plugged = plugged;
	ts->mic_present = mic;
	ts->buttons_held = 0;
	ts->pending_report = !!ret;
	if (ret)
		return ret;
	if (!ts3a227e_jack_report(ts))
		return 0;
	if (!mic) {
		ts3a227e_done(ts);
		return 0;
	}

	return ts3a227e_arm(ts, settled);
}

/* Both latches are read-to-clear. Never replay a partial key sample. */
static int ts3a227e_read_latches(struct ts3a227e *ts, bool *changed, unsigned int *keys)
{
	unsigned int events;
	int ret;

	ret = regmap_read(ts->regmap, TS3A227E_REG_INTERRUPT, &events);
	if (ret)
		return ret;

	*changed = events & (DETECTION_COMPLETE_EVENT | INS_REM_EVENT);
	if (*changed) {
		ts->pending_report = false;
		ts3a227e_reset_retries(ts);
	}

	return regmap_read(ts->regmap, TS3A227E_REG_KP_INTERRUPT, keys);
}

/* A same-type replacement clears key detection without changing the report. */
static void ts3a227e_check_replacement(struct ts3a227e *ts)
{
	unsigned int setting;

	if (ts->resampled || ts->phase != TS3A227E_RETRY)
		return;

	if (!ts3a227e_read_state(ts, TS3A227E_REG_SETTING_2, &setting) &&
	    !(setting & KP_ENABLE))
		ts3a227e_reserve_retry(ts, false);
}

/* Reconcile a final failed latch read with a non-destructive sample. */
static bool ts3a227e_reconcile(struct ts3a227e *ts, unsigned int acc)
{
	bool plugged = acc & JACK_INSERTED;
	bool mic = plugged && (acc & EITHER_MIC_MASK);
	int report = plugged ? SND_JACK_HEADPHONE : 0;

	if (plugged != ts->plugged || mic != ts->mic_present) {
		ts3a227e_reset_retries(ts);
		return true;
	}

	if (mic)
		report |= SND_JACK_MICROPHONE;
	if (ts->reported != report && !ts->pending_report) {
		if (mic)
			ts3a227e_reserve_retry(ts, false);
		return true;
	}

	if (mic)
		ts3a227e_check_replacement(ts);
	return false;
}

static int ts3a227e_process_events(struct ts3a227e *ts, bool work, bool *handled)
{
	unsigned int keys, acc, i;
	bool changed = false;
	int latch_err;
	int ret;

	/* Do not poll read-to-clear latches while waiting for the card. */
	if (work && !ts3a227e_card_ready(ts))
		goto wait_card;

	/*
	 * Leave the counter untouched in D3. The first D0 sample starts
	 * a new recovery window even if suspend was aborted before PM
	 * could restart this switch.
	 */
	if (work && ts->phase == TS3A227E_WAIT_CARD)
		ts3a227e_reset_retries(ts);

	if (work && ts->phase == TS3A227E_RETRY && ts->retries < TS3A227E_MAX_RETRIES)
		ts->retries++;

	latch_err = ts3a227e_read_latches(ts, &changed, &keys);
	if (latch_err) {
		*handled = changed;
		if (!work || ts->retries != TS3A227E_MAX_RETRIES ||
		    ts->retry == TS3A227E_RETRY_RESERVED)
			return latch_err;

		/* Either read may have failed after acknowledging an event. */
		changed = true;
		keys = 0;
		goto sample;
	}

	*handled = true;
	if (!ts->online || !ts->jack || ts->paused)
		return 0;

	if (!ts3a227e_card_ready(ts)) {
		/* Both latches were read. Give the D0 resample a fresh budget. */
		ts3a227e_reset_retries(ts);
		goto wait_card;
	}

sample:
	if (work || changed || ts->phase == TS3A227E_RETRY ||
	    ts->phase == TS3A227E_WAIT_CARD) {
		ret = ts3a227e_read_state(ts, TS3A227E_REG_ACCESSORY_STATUS, &acc);
		if (!ret && latch_err && !ts3a227e_reconcile(ts, acc))
			return latch_err;
		if (ret)
			return ret;

		ret = ts3a227e_update_state(ts, acc, work && !changed &&
					    ts->phase == TS3A227E_SETTLING);
		if (ret <= 0)
			return ret;
	}

	if (ts->phase != TS3A227E_ARMED || !keys)
		return 0;

	for (i = 0; i < TS3A227E_NUM_BUTTONS; i++) {
		if (keys & PRESS_MASK(i))
			ts->buttons_held |= BIT(i);
		if (keys & RELEASE_MASK(i))
			ts->buttons_held &= ~BIT(i);
	}
	ts3a227e_jack_report(ts);
	return 0;

wait_card:
	ts3a227e_wait_card(ts);
	return 0;
}

static irqreturn_t ts3a227e_interrupt(int irq, void *data)
{
	struct ts3a227e *ts = data;
	bool handled = false;
	int ret;

	guard(mutex)(&ts->lock);
	if (ts->suspended)
		return IRQ_NONE;

	ret = ts3a227e_process_events(ts, false, &handled);
	if (ret) {
		/*
		 * Either latch may have cleared before this IRQ failed.
		 * After exhaustion allow one resample at maximum backoff.
		 * Retriggers share the pending timer.
		 */
		ts3a227e_reserve_retry(ts, true);
		ts3a227e_recover(ts, ret);
	}

	return handled ? IRQ_HANDLED : IRQ_NONE;
}

static void ts3a227e_key_work(struct work_struct *work)
{
	struct ts3a227e *ts = container_of(work, struct ts3a227e, key_work.work);
	bool handled;
	int ret;

	guard(mutex)(&ts->lock);
	/* A newer IRQ can replace a timer while this worker waits for the lock. */
	if (delayed_work_pending(&ts->key_work))
		return;
	if (ts->retry == TS3A227E_RETRY_QUEUED)
		ts->retry = TS3A227E_RETRY_NONE;
	if (!ts->online || !ts->jack || ts->paused || ts->suspended ||
	    ts->phase == TS3A227E_IDLE || ts->phase == TS3A227E_ARMED ||
	    ts->phase == TS3A227E_WAIT_BIAS)
		return;

	ret = ts3a227e_process_events(ts, true, &handled);
	if (ret)
		ts3a227e_recover(ts, ret);
}

static void ts3a227e_restart(struct ts3a227e *ts)
{
	bool handled;
	int ret;

	if (!ts->online || !ts->jack || ts->paused || ts->suspended)
		return;

	ts->pending_report = false;
	ts->reported = -1;
	ts3a227e_reset_retries(ts);
	ret = ts3a227e_process_events(ts, true, &handled);
	if (ret)
		ts3a227e_recover(ts, ret);
}

/* Suspend and disconnect cannot rely on another IRQ or on freezable work. */
static int ts3a227e_stop(struct ts3a227e *ts)
{
	int i, ret;

	ts->retry = TS3A227E_RETRY_NONE;
	cancel_delayed_work(&ts->key_work);
	if (ts->suspended)
		return 0;

	for (i = 0; i < 3; i++) {
		ret = ts3a227e_disable_keys(ts);
		if (!ret)
			return 0;
		usleep_range(1000, 2000);
	}

	dev_err_ratelimited(ts->dev, "cannot disable keys: %d\n", ret);
	return ret;
}

static int ts3a227e_pause(struct ts3a227e *ts)
{
	int ret = ts3a227e_stop(ts);

	if (ts->online && ts->jack)
		ts3a227e_release_buttons(ts);
	if (ret) {
		/* No resume callback follows a failed suspend. */
		ts3a227e_reset_retries(ts);
		ts3a227e_recover(ts, ret);
	}

	return ret;
}

static void ts3a227e_ready(struct snd_soc_jack_detector *detector)
{
	struct ts3a227e *ts = container_of(detector, struct ts3a227e, detector);

	guard(mutex)(&ts->lock);
	if (ts->online && ts->phase != TS3A227E_WAIT_CARD)
		return;
	ts->online = true;
	if (ts->jack && !ts->suspended) {
		ts->phase = TS3A227E_WAIT_CARD;
		ts3a227e_queue(ts, 0);
	}
}

static void ts3a227e_bias_work(struct work_struct *work)
{
	struct ts3a227e *ts = container_of(work, struct ts3a227e, bias_work);

	guard(mutex)(&ts->lock);
	if (ts->phase == TS3A227E_WAIT_BIAS && ts->online && ts->jack &&
	    !ts->paused && !ts->suspended) {
		ts->phase = TS3A227E_WAIT_CARD;
		ts3a227e_queue(ts, 0);
	}
}

static int ts3a227e_bias_ready(struct notifier_block *nb,
			       unsigned long event, void *data)
{
	struct ts3a227e *ts = container_of(nb, struct ts3a227e, bias_nb);

	/* The supplier may be completing work awaited by DAPM. */
	queue_work(system_freezable_wq, &ts->bias_work);
	return NOTIFY_OK;
}

static void ts3a227e_unsubscribe(struct ts3a227e *ts)
{
	if (!ts->bias)
		return;

	blocking_notifier_chain_unregister(ts->bias->ready, &ts->bias_nb);
	ts->bias = NULL;
}

/* ALSA disconnect precedes DAPM shutdown, link exit and widget removal. */
static int ts3a227e_disconnect(struct snd_soc_jack_detector *detector)
{
	struct ts3a227e *ts = container_of(detector, struct ts3a227e, detector);

	guard(mutex)(&ts->lock);
	ts->online = false;
	ts->jack = NULL;
	ts3a227e_unsubscribe(ts);
	ts->buttons_held = 0;
	return ts3a227e_stop(ts);
}

static int ts3a227e_bind_locked(struct ts3a227e *ts, struct snd_soc_jack *jack,
				const struct ts3a227e_bias *bias)
{
	int ret;

	lockdep_assert_held(&ts->lock);

	if (jack) {
		static const unsigned int keys[] = {
			KEY_PLAYPAUSE, KEY_VOICECOMMAND, KEY_VOLUMEUP, KEY_VOLUMEDOWN,
		};

		ret = snd_soc_jack_add_detector(jack, &ts->detector, keys, ARRAY_SIZE(keys));
		if (ret)
			return ret;
	}

	if (ts->online && ts->jack)
		ts3a227e_release_buttons(ts);

	ts3a227e_unsubscribe(ts);
	if (bias) {
		ts->bias_nb.notifier_call = ts3a227e_bias_ready;
		ret = blocking_notifier_chain_register(bias->ready, &ts->bias_nb);
		if (ret) {
			ts->jack = NULL;
			ts3a227e_stop(ts);
			return ret;
		}
		ts->bias = bias;
	}
	ts->jack = jack;
	ts->pending_report = false;
	ts->paused = false;
	ts->buttons_held = 0;
	ts->reported = -1;
	ts3a227e_reset_retries(ts);
	ret = ts3a227e_stop(ts);
	if (!jack)
		return ret;

	/* A transient transfer failure must not prevent card registration. */
	if (ret)
		ts3a227e_recover(ts, ret);
	else
		ts3a227e_restart(ts);
	return 0;
}

static int ts3a227e_bind(struct ts3a227e *ts, struct snd_soc_jack *jack,
			 const struct ts3a227e_bias *bias)
{
	guard(mutex)(&ts->lock);
	return ts3a227e_bind_locked(ts, jack, bias);
}

/**
 * ts3a227e_set_bias_jack - register a jack controlling its microphone bias
 * @component: headset switch
 * @jack: jack, or NULL to detach
 * @bias: machine-owned configuration valid until detach
 *
 * Return: zero on success or a negative error code.
 */
int ts3a227e_set_bias_jack(struct snd_soc_component *component,
			   struct snd_soc_jack *jack, const struct ts3a227e_bias *bias)
{
	if (jack && (!bias || !bias->check || !bias->component ||
		     !bias->ready || !bias->settle_ms))
		return -EINVAL;

	return ts3a227e_bind(snd_soc_component_get_drvdata(component), jack, jack ? bias : NULL);
}
EXPORT_SYMBOL_GPL(ts3a227e_set_bias_jack);

/**
 * ts3a227e_pause_jack - stop jack reporting while the bias supplier sleeps
 * @component: headset switch
 * @pause: true before card suspend, false on card resume
 *
 * Return: zero on success or a negative error if the switch cannot stop.
 */
int ts3a227e_pause_jack(struct snd_soc_component *component, bool pause)
{
	struct ts3a227e *ts = snd_soc_component_get_drvdata(component);
	int ret = 0;

	guard(mutex)(&ts->lock);
	if (!ts->jack || ts->paused == pause)
		return 0;

	if (pause) {
		ret = ts3a227e_pause(ts);
		if (!ret)
			ts->paused = true;
	} else {
		ts->paused = false;
		ts3a227e_restart(ts);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(ts3a227e_pause_jack);

/**
 * ts3a227e_enable_jack_detect - Specify a jack for event reporting
 *
 * @component:  component to register the jack with
 * @jack: jack to use to report headset and button events on
 *
 * After this function has been called the headset insert/remove and button
 * events 0-3 will be routed to the given jack.  Jack can be null to stop
 * reporting.
 */
int ts3a227e_enable_jack_detect(struct snd_soc_component *component,
				struct snd_soc_jack *jack)
{
	return ts3a227e_bind(snd_soc_component_get_drvdata(component), jack, NULL);
}
EXPORT_SYMBOL_GPL(ts3a227e_enable_jack_detect);

static int ts3a227e_set_jack(struct snd_soc_component *component,
			     struct snd_soc_jack *jack, void *data)
{
	return ts3a227e_enable_jack_detect(component, jack);
}

static int ts3a227e_get_jack_type(struct snd_soc_component *component)
{
	return SND_JACK_HEADSET;
}

static void ts3a227e_component_remove(struct snd_soc_component *component)
{
	struct ts3a227e *ts = snd_soc_component_get_drvdata(component);

	snd_soc_jack_remove_detector(&ts->detector);
}

static const struct snd_soc_component_driver ts3a227e_soc_driver = {
	.remove = ts3a227e_component_remove,
	.name = "ti,ts3a227e",
	.set_jack = ts3a227e_set_jack,
	.get_jack_type = ts3a227e_get_jack_type,
};

static const struct regmap_config ts3a227e_regmap_config = {
	.val_bits = 8,
	.reg_bits = 8,

	.max_register = TS3A227E_REG_KP_THRESHOLD_3,
	.readable_reg = ts3a227e_readable_reg,
	.writeable_reg = ts3a227e_writeable_reg,
	.volatile_reg = ts3a227e_volatile_reg,

	.cache_type = REGCACHE_RBTREE,
	.reg_defaults = ts3a227e_reg_defaults,
	.num_reg_defaults = ARRAY_SIZE(ts3a227e_reg_defaults),
};

static int ts3a227e_parse_device_property(struct ts3a227e *ts3a227e,
				struct device *dev)
{
	u32 value;
	u32 value_ms;
	u32 setting3_value = 0;
	u32 setting3_mask = 0;
	int err;

	err = device_property_read_u32(dev, "ti,micbias", &value);
	if (!err) {
		setting3_mask = MICBIAS_SETTING_MASK;
		setting3_value = (value << MICBIAS_SETTING_SFT) &
				 MICBIAS_SETTING_MASK;
	}

	err = device_property_read_u32(dev, "ti,debounce-release-ms",
				       &value_ms);
	if (!err) {
		value = (value_ms > 10);
		setting3_mask |= DEBOUNCE_RELEASE_SETTING_MASK;
		setting3_value |= (value << DEBOUNCE_RELEASE_SETTING_SFT) &
				  DEBOUNCE_RELEASE_SETTING_MASK;
	}

	err = device_property_read_u32(dev, "ti,debounce-press-ms", &value_ms);
	if (!err) {
		value = (value_ms + 20) / 40;
		if (value > 3)
			value = 3;
		setting3_mask |= DEBOUNCE_PRESS_SETTING_MASK;
		setting3_value |= (value << DEBOUNCE_PRESS_SETTING_SFT) &
				  DEBOUNCE_PRESS_SETTING_MASK;
	}

	if (setting3_mask)
		regmap_update_bits(ts3a227e->regmap, TS3A227E_REG_SETTING_3,
				   setting3_mask, setting3_value);

	err = device_property_read_u32(dev, "ti,debounce-insertion-ms",
				       &value_ms);
	if (!err) {
		if (value_ms < 165)
			value = (value_ms + 15) / 30;
		else if (value_ms < 1500)
			value = 6;
		else
			value = 7;
		regmap_update_bits(ts3a227e->regmap, TS3A227E_REG_SETTING_1,
				   DEBOUNCE_INSERTION_SETTING_MASK,
				   (value << DEBOUNCE_INSERTION_SETTING_SFT) &
					   DEBOUNCE_INSERTION_SETTING_MASK);
	}

	return 0;
}

static int ts3a227e_i2c_probe(struct i2c_client *i2c)
{
	struct ts3a227e *ts3a227e;
	struct device *dev = &i2c->dev;
	int ret;

	ts3a227e = devm_kzalloc_obj(&i2c->dev, *ts3a227e);
	if (ts3a227e == NULL)
		return -ENOMEM;

	i2c_set_clientdata(i2c, ts3a227e);
	ts3a227e->dev = dev;
	ts3a227e->irq = i2c->irq;
	mutex_init(&ts3a227e->lock);
	ts3a227e->detector.ready = ts3a227e_ready;
	ts3a227e->detector.stop = ts3a227e_disconnect;

	ts3a227e->regmap = devm_regmap_init_i2c(i2c, &ts3a227e_regmap_config);
	if (IS_ERR(ts3a227e->regmap))
		return PTR_ERR(ts3a227e->regmap);

	ret = ts3a227e_parse_device_property(ts3a227e, dev);
	if (ret) {
		dev_err(dev, "Failed to parse device property: %d\n", ret);
		return ret;
	}

	/* Wait for the sound card to select its bias policy. */
	ret = regmap_update_bits(ts3a227e->regmap, TS3A227E_REG_SETTING_2, KP_ENABLE, 0);
	if (ret)
		return ret;

	/* The detector samples the accessory on bind even without an IRQ. */
	ret = devm_delayed_work_autocancel(dev, &ts3a227e->key_work, ts3a227e_key_work);
	if (ret)
		return ret;

	ret = devm_work_autocancel(dev, &ts3a227e->bias_work, ts3a227e_bias_work);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, i2c->irq, NULL, ts3a227e_interrupt,
					IRQF_TRIGGER_LOW | IRQF_ONESHOT,
					"TS3A227E", ts3a227e);
	if (ret) {
		dev_err(dev, "Cannot request irq %d (%d)\n", i2c->irq, ret);
		return ret;
	}

	ret = devm_snd_soc_register_component(&i2c->dev, &ts3a227e_soc_driver,
					      NULL, 0);
	if (ret)
		return ret;

	/* Enable interrupts except for ADC complete. */
	return regmap_update_bits(ts3a227e->regmap, TS3A227E_REG_INTERRUPT_DISABLE,
				  INTB_DISABLE | ADC_COMPLETE_INT_DISABLE,
				  ADC_COMPLETE_INT_DISABLE);
}

static int ts3a227e_suspend(struct device *dev)
{
	struct ts3a227e *ts = dev_get_drvdata(dev);
	int ret;

	disable_irq(ts->irq);
	scoped_guard(mutex, &ts->lock) {
		ret = ts3a227e_pause(ts);
		if (!ret)
			ts->suspended = true;
	}
	if (ret) {
		enable_irq(ts->irq);
		return ret;
	}

	cancel_delayed_work_sync(&ts->key_work);
	return 0;
}

static int ts3a227e_resume(struct device *dev)
{
	struct ts3a227e *ts = dev_get_drvdata(dev);

	scoped_guard(mutex, &ts->lock) {
		ts->suspended = false;
		ts3a227e_restart(ts);
	}
	enable_irq(ts->irq);
	return 0;
}

static const struct dev_pm_ops ts3a227e_pm = {
	SYSTEM_SLEEP_PM_OPS(ts3a227e_suspend, ts3a227e_resume)
};

static const struct i2c_device_id ts3a227e_i2c_ids[] = {
	{ .name = "ts3a227e" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ts3a227e_i2c_ids);

#ifdef CONFIG_OF
static const struct of_device_id ts3a227e_of_match[] = {
	{ .compatible = "ti,ts3a227e", },
	{ }
};
MODULE_DEVICE_TABLE(of, ts3a227e_of_match);
#endif

#ifdef CONFIG_ACPI
static struct acpi_device_id ts3a227e_acpi_match[] = {
	{ "104C227E", 0 },
	{},
};
MODULE_DEVICE_TABLE(acpi, ts3a227e_acpi_match);
#endif

static struct i2c_driver ts3a227e_driver = {
	.driver = {
		.name = "ts3a227e",
		.pm = pm_ptr(&ts3a227e_pm),
		.of_match_table = of_match_ptr(ts3a227e_of_match),
		.acpi_match_table = ACPI_PTR(ts3a227e_acpi_match),
	},
	.probe = ts3a227e_i2c_probe,
	.id_table = ts3a227e_i2c_ids,
};
module_i2c_driver(ts3a227e_driver);

MODULE_DESCRIPTION("ASoC ts3a227e driver");
MODULE_AUTHOR("Dylan Reid <dgreid@chromium.org>");
MODULE_LICENSE("GPL v2");
