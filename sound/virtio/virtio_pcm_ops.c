// SPDX-License-Identifier: GPL-2.0+
/*
 * virtio-snd: Virtio sound device
 * Copyright (C) 2021 OpenSynergy GmbH
 */
#include <linux/freezer.h>
#include <linux/jiffies.h>
#include <linux/moduleparam.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <sound/pcm_params.h>

#include "virtio_card.h"

bool virtsnd_capture_packed_status;
module_param_named(capture_packed_status, virtsnd_capture_packed_status,
		   bool, 0444);
MODULE_PARM_DESC(capture_packed_status,
		 "Read an explicitly opted-in packed PCM status trailer");

static bool virtsnd_capture_pause_restart;
module_param_named(capture_pause_restart, virtsnd_capture_pause_restart,
		   bool, 0444);
MODULE_PARM_DESC(capture_pause_restart,
		 "Use release/reprepare pause compatibility instead of native pause");

/*
 * I/O messages lifetime
 * ---------------------
 *
 * Allocation:
 *   Messages are initially allocated in the ops->hw_params() after the size and
 *   number of periods have been successfully negotiated.
 *
 * Freeing:
 *   Messages can be safely freed after the queue has been successfully flushed
 *   (RELEASE command in the ops->sync_stop()) and the ops->hw_free() has been
 *   called.
 *
 *   When the substream stops, ops->sync_stop() stops and releases the device
 *   as required, then waits for pending messages. A failed control request or
 *   timed-out flush can leave the device able to access messages after
 *   ops->hw_free(). It can also issue an interrupt, and the interrupt handler
 *   will also try to access message structures.
 *   The messages retain references to the PCM buffer pages until they are
 *   freed, so late DMA does not target pages released by ALSA.
 *
 *   Therefore, freeing of already allocated messages occurs:
 *
 *   - in ops->hw_params(), if this operator was called several times in a row,
 *     or if ops->hw_free() failed to free messages previously;
 *
 *   - in ops->hw_free(), if the queue has been successfully flushed;
 *
 *   - in dev->release().
 */

/* Map for converting ALSA format to VirtIO format. */
struct virtsnd_a2v_format {
	snd_pcm_format_t alsa_bit;
	unsigned int vio_bit;
};

static const struct virtsnd_a2v_format g_a2v_format_map[] = {
	{ SNDRV_PCM_FORMAT_IMA_ADPCM, VIRTIO_SND_PCM_FMT_IMA_ADPCM },
	{ SNDRV_PCM_FORMAT_MU_LAW, VIRTIO_SND_PCM_FMT_MU_LAW },
	{ SNDRV_PCM_FORMAT_A_LAW, VIRTIO_SND_PCM_FMT_A_LAW },
	{ SNDRV_PCM_FORMAT_S8, VIRTIO_SND_PCM_FMT_S8 },
	{ SNDRV_PCM_FORMAT_U8, VIRTIO_SND_PCM_FMT_U8 },
	{ SNDRV_PCM_FORMAT_S16_LE, VIRTIO_SND_PCM_FMT_S16 },
	{ SNDRV_PCM_FORMAT_U16_LE, VIRTIO_SND_PCM_FMT_U16 },
	{ SNDRV_PCM_FORMAT_S18_3LE, VIRTIO_SND_PCM_FMT_S18_3 },
	{ SNDRV_PCM_FORMAT_U18_3LE, VIRTIO_SND_PCM_FMT_U18_3 },
	{ SNDRV_PCM_FORMAT_S20_3LE, VIRTIO_SND_PCM_FMT_S20_3 },
	{ SNDRV_PCM_FORMAT_U20_3LE, VIRTIO_SND_PCM_FMT_U20_3 },
	{ SNDRV_PCM_FORMAT_S24_3LE, VIRTIO_SND_PCM_FMT_S24_3 },
	{ SNDRV_PCM_FORMAT_U24_3LE, VIRTIO_SND_PCM_FMT_U24_3 },
	{ SNDRV_PCM_FORMAT_S20_LE, VIRTIO_SND_PCM_FMT_S20 },
	{ SNDRV_PCM_FORMAT_U20_LE, VIRTIO_SND_PCM_FMT_U20 },
	{ SNDRV_PCM_FORMAT_S24_LE, VIRTIO_SND_PCM_FMT_S24 },
	{ SNDRV_PCM_FORMAT_U24_LE, VIRTIO_SND_PCM_FMT_U24 },
	{ SNDRV_PCM_FORMAT_S32_LE, VIRTIO_SND_PCM_FMT_S32 },
	{ SNDRV_PCM_FORMAT_U32_LE, VIRTIO_SND_PCM_FMT_U32 },
	{ SNDRV_PCM_FORMAT_FLOAT_LE, VIRTIO_SND_PCM_FMT_FLOAT },
	{ SNDRV_PCM_FORMAT_FLOAT64_LE, VIRTIO_SND_PCM_FMT_FLOAT64 },
	{ SNDRV_PCM_FORMAT_DSD_U8, VIRTIO_SND_PCM_FMT_DSD_U8 },
	{ SNDRV_PCM_FORMAT_DSD_U16_LE, VIRTIO_SND_PCM_FMT_DSD_U16 },
	{ SNDRV_PCM_FORMAT_DSD_U32_LE, VIRTIO_SND_PCM_FMT_DSD_U32 },
	{ SNDRV_PCM_FORMAT_IEC958_SUBFRAME_LE,
	  VIRTIO_SND_PCM_FMT_IEC958_SUBFRAME }
};

/* Map for converting ALSA frame rate to VirtIO frame rate. */
struct virtsnd_a2v_rate {
	unsigned int rate;
	unsigned int vio_bit;
};

static const struct virtsnd_a2v_rate g_a2v_rate_map[] = {
	{ 5512, VIRTIO_SND_PCM_RATE_5512 },
	{ 8000, VIRTIO_SND_PCM_RATE_8000 },
	{ 11025, VIRTIO_SND_PCM_RATE_11025 },
	{ 16000, VIRTIO_SND_PCM_RATE_16000 },
	{ 22050, VIRTIO_SND_PCM_RATE_22050 },
	{ 32000, VIRTIO_SND_PCM_RATE_32000 },
	{ 44100, VIRTIO_SND_PCM_RATE_44100 },
	{ 48000, VIRTIO_SND_PCM_RATE_48000 },
	{ 64000, VIRTIO_SND_PCM_RATE_64000 },
	{ 88200, VIRTIO_SND_PCM_RATE_88200 },
	{ 96000, VIRTIO_SND_PCM_RATE_96000 },
	{ 176400, VIRTIO_SND_PCM_RATE_176400 },
	{ 192000, VIRTIO_SND_PCM_RATE_192000 },
	{ 384000, VIRTIO_SND_PCM_RATE_384000 }
};

static int virtsnd_pcm_sync_stop(struct snd_pcm_substream *substream);
static int virtsnd_pcm_sync_stop_locked(struct snd_pcm_substream *substream);
static int virtsnd_pcm_pause_restart_sync_stop(struct snd_pcm_substream *substream);

static void virtsnd_pcm_trigger_failed(struct virtio_pcm_substream *vss,
				       u64 epoch)
{
	bool notify;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch)
			return;
		vss->xfer_enabled = false;
		vss->stopped = vss->release_required || vss->msg_count;
		vss->xfer_xrun = true;
		notify = vss->direction != SNDRV_PCM_STREAM_CAPTURE ||
			 vss->runtime_active;
	}
	snd_pcm_request_sync_stop(vss->substream);
	if (notify)
		virtsnd_pcm_schedule_period_elapsed(vss);
}

static bool
virtsnd_pcm_pause_restart_enabled(struct virtio_pcm_substream *vss)
{
	return virtsnd_capture_pause_restart &&
	       vss->direction == SNDRV_PCM_STREAM_CAPTURE;
}

static bool virtsnd_pcm_pause_restart_transitioning(enum virtio_pcm_pause_restart_state state)
{
	switch (state) {
	case VIRTSND_PCM_PAUSE_RESTART_SET_PARAMS_SUBMITTED:
	case VIRTSND_PCM_PAUSE_RESTART_PREPARE_SUBMITTED:
	case VIRTSND_PCM_PAUSE_RESTART_START_SUBMITTED:
	case VIRTSND_PCM_PAUSE_RESTART_STOP_SUBMITTED:
	case VIRTSND_PCM_PAUSE_RESTART_RELEASE_SUBMITTED:
		return true;
	default:
		return false;
	}
}

/* A late control reply gets one shared wait window across PCM callbacks. */
#define VIRTSND_PCM_SETTLE_TIMEOUTS	4

static unsigned long virtsnd_pcm_settle_jiffies(void)
{
	u64 ms = (u64)max(READ_ONCE(virtsnd_msg_timeout_ms), 1U) *
		 VIRTSND_PCM_SETTLE_TIMEOUTS;

	return msecs_to_jiffies(min_t(u64, ms, INT_MAX));
}

/**
 * virtsnd_pcm_ctl_defer_locked() - Record a native control request whose
 *                                  sender timed out.
 * @vss: VirtIO PCM substream.
 * @epoch: Generation of the request.
 *
 * Context: Control queue lock held with interrupts disabled.
 * Return: false if the generation was reset, true otherwise.
 */
bool virtsnd_pcm_ctl_defer_locked(struct virtio_pcm_substream *vss, u64 epoch)
{
	guard(spinlock)(&vss->lock);
	if (vss->resetting || vss->reset_epoch != epoch)
		return false;
	if (!vss->control_uncertain)
		vss->control_deadline = get_jiffies_64() + virtsnd_pcm_settle_jiffies();
	vss->control_late++;
	vss->control_uncertain = true;
	return true;
}

/**
 * virtsnd_pcm_ctl_settle_locked() - Apply a late native control reply.
 * @vss: VirtIO PCM substream.
 * @epoch: Generation of the request.
 * @command: Control request code (VIRTIO_SND_R_PCM_XXX).
 * @status: Reply status converted to an errno value.
 *
 * No other native control request is sent while one is outstanding, so the
 * reply determines the device state. A failed request leaves it unchanged.
 *
 * Context: Control queue lock held with interrupts disabled.
 */
void virtsnd_pcm_ctl_settle_locked(struct virtio_pcm_substream *vss, u64 epoch,
				   u32 command, int status)
{
	scoped_guard(spinlock, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch ||
		    !vss->control_late)
			return;
		if (!status) {
			switch (command) {
			case VIRTIO_SND_R_PCM_PREPARE:
				vss->release_required = true;
				break;
			case VIRTIO_SND_R_PCM_START:
				vss->device_running = true;
				break;
			case VIRTIO_SND_R_PCM_STOP:
				vss->device_running = false;
				break;
			case VIRTIO_SND_R_PCM_RELEASE:
				vss->release_required = false;
				vss->device_running = false;
				break;
			}
		}
		if (--vss->control_late)
			return;
		vss->control_uncertain = false;
		vss->control_deadline = 0;
		wake_up_all(&vss->control_wait);
	}

	dev_info_ratelimited(&vss->snd->vdev->dev,
			     "SID %u: late PCM control 0x%08x reply settled (%d)\n",
			     vss->sid, command, status);
}

static int virtsnd_pcm_send_sync(struct virtio_pcm_substream *vss,
				 struct virtio_snd_msg *msg)
{
	struct virtio_snd_hdr *request = virtsnd_ctl_msg_request(msg);
	u64 epoch = virtsnd_ctl_msg_pcm_epoch(msg);
	u32 command = le32_to_cpu(request->code);
	bool deferred = false;
	bool uncertain;
	int rc;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch ||
		    vss->control_uncertain) {
			rc = vss->control_uncertain ? -EIO : -ECANCELED;
			virtsnd_ctl_msg_unref(msg);
			return rc;
		}
	}
	virtsnd_ctl_msg_ref(msg);
	rc = virtsnd_ctl_msg_send_sync(vss->snd, msg);
	if (rc == -ETIMEDOUT || rc == -ERESTARTSYS) {
		int wait_rc = rc;

		/* The device still owns the request; its reply settles the state. */
		rc = virtsnd_ctl_msg_defer(vss->snd, msg);
		deferred = rc == -ETIMEDOUT;
		if (deferred && wait_rc == -ERESTARTSYS)
			rc = wait_rc;
	}
	uncertain = !deferred && virtsnd_ctl_msg_uncertain(msg, rc);
	virtsnd_ctl_msg_unref(msg);
	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (epoch != vss->reset_epoch || vss->resetting)
			return -ECANCELED;
		if (rc && uncertain && !vss->control_uncertain) {
			vss->control_deadline =
				get_jiffies_64() + virtsnd_pcm_settle_jiffies();
			vss->control_uncertain = true;
		}
	}
	if (deferred)
		dev_warn_ratelimited(&vss->snd->vdev->dev,
				     "SID %u: PCM control 0x%08x reply is pending; holding PCM commands\n",
				     vss->sid, command);
	return rc;
}

static bool virtsnd_pcm_control_settled(struct virtio_pcm_substream *vss)
{
	guard(spinlock_irqsave)(&vss->lock);
	return vss->resetting || !vss->control_uncertain;
}

/**
 * virtsnd_pcm_control_settle() - Wait for a late native control reply.
 * @vss: VirtIO PCM substream.
 *
 * Trigger fails while a native control result is unknown. Sleepable
 * operations wait a bounded time for the reply, then continue from the
 * device state it reports.
 *
 * Context: Process context with @vss->lifecycle_lock held.
 * Return: 0 if the state is known or a device reset is in progress, -EIO if
 *         the reply is still outstanding, or -ERESTARTSYS on a fatal signal
 *         or a freezer request.
 */
static int virtsnd_pcm_control_settle(struct virtio_pcm_substream *vss)
{
	unsigned long timeout;
	u64 now;
	u64 deadline;
	long rc;

	lockdep_assert_held(&vss->lifecycle_lock);
	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || !vss->control_uncertain)
			return 0;
		deadline = vss->control_deadline;
		now = get_jiffies_64();
	}
	timeout = time_before64(now, deadline) ? deadline - now : 0;

	if (!IS_ENABLED(CONFIG_FREEZER)) {
		rc = wait_event_killable_timeout(vss->control_wait,
				virtsnd_pcm_control_settled(vss), timeout);
	} else {
		for (;;) {
			rc = wait_event_killable_timeout(vss->control_wait,
					virtsnd_pcm_control_settled(vss),
					min_t(unsigned long, timeout, HZ));
			if (rc)
				break;
			if (freezing(current))
				return -ERESTARTSYS;
			now = get_jiffies_64();
			timeout = time_before64(now, deadline) ? deadline - now : 0;
			if (!timeout)
				break;
		}
	}
	if (rc < 0)
		return rc;
	if (virtsnd_pcm_control_settled(vss))
		return 0;

	dev_err_ratelimited(&vss->snd->vdev->dev,
			    "SID %u: PCM control reply is still outstanding\n",
			    vss->sid);
	return -EIO;
}

static int
virtsnd_pcm_pause_restart_send(struct virtio_pcm_substream *vss,
			       struct virtio_snd_msg *msg,
			       unsigned long allowed_states,
			       enum virtio_pcm_pause_restart_state submitted_state,
			       enum virtio_pcm_pause_restart_state success_state)
{
	enum virtio_pcm_pause_restart_state state;
	bool uncertain;
	u64 epoch = virtsnd_ctl_msg_pcm_epoch(msg);
	int rc;

	if (!virtsnd_pcm_pause_restart_enabled(vss))
		return virtsnd_pcm_send_sync(vss, msg);

	scoped_guard(spinlock_irqsave, &vss->lock) {
		state = vss->pause_restart_state;
		if (vss->resetting || vss->reset_epoch != epoch) {
			rc = -ECANCELED;
		} else if (state == VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED) {
			rc = -EIO;
		} else if (virtsnd_pcm_pause_restart_transitioning(state)) {
			vss->pause_restart_state =
				VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED;
			rc = -EIO;
		} else if (!(allowed_states & BIT(state))) {
			rc = -EBADFD;
		} else {
			vss->pause_restart_state = submitted_state;
			rc = 0;
		}
	}

	if (rc) {
		virtsnd_ctl_msg_unref(msg);
		return rc;
	}

	virtsnd_ctl_msg_ref(msg);
	rc = virtsnd_ctl_msg_send_sync(vss->snd, msg);
	uncertain = virtsnd_ctl_msg_uncertain(msg, rc);
	virtsnd_ctl_msg_unref(msg);
	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->reset_epoch != epoch || vss->resetting)
			return -ECANCELED;
		if ((rc && uncertain) || vss->pause_restart_state != submitted_state) {
			vss->pause_restart_state =
				VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED;
			if (!rc)
				rc = -EIO;
		} else if (rc) {
			vss->pause_restart_state = state;
		} else {
			vss->pause_restart_state = success_state;
		}
	}

	if (rc && uncertain)
		dev_err(&vss->snd->vdev->dev,
			"SID %u: PCM control state is unknown; device reprobe required\n",
			vss->sid);

	return rc;
}

static void
virtsnd_pcm_pause_restart_fail(struct virtio_pcm_substream *vss,
			       bool reset_required, u64 epoch)
{
	bool notify_xrun;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch)
			return;
		notify_xrun = vss->runtime_active;
		vss->xfer_enabled = false;
		vss->stopped = true;
		vss->xfer_xrun = true;
		if (reset_required)
			vss->pause_restart_state =
				VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED;
	}
	if (notify_xrun)
		virtsnd_pcm_schedule_period_elapsed(vss);
	snd_pcm_request_sync_stop(vss->substream);
}

static void virtsnd_pcm_quiesce_period_work(struct virtio_pcm_substream *vss)
{
	lockdep_assert_held(&vss->lifecycle_lock);
	if (vss->period_work_quiesced)
		return;
	disable_work_sync(&vss->elapsed_period);
	vss->period_work_quiesced = true;
}

static int virtsnd_pcm_dev_prepare(struct virtio_pcm_substream *vss, u64 epoch)
{
	struct virtio_snd_msg *msg;

	msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_PREPARE,
					GFP_KERNEL, epoch);
	if (!msg)
		return -ENOMEM;

	return virtsnd_pcm_pause_restart_send(vss, msg,
		BIT(VIRTSND_PCM_PAUSE_RESTART_CONFIGURED) |
		BIT(VIRTSND_PCM_PAUSE_RESTART_RELEASED) |
		BIT(VIRTSND_PCM_PAUSE_RESTART_STOPPED) |
		BIT(VIRTSND_PCM_PAUSE_RESTART_PREPARED),
		VIRTSND_PCM_PAUSE_RESTART_PREPARE_SUBMITTED,
		VIRTSND_PCM_PAUSE_RESTART_PREPARED);
}

static int virtsnd_pcm_pause_prepare(struct virtio_pcm_substream *vss, u64 epoch)
{
	struct virtio_snd_msg *msg;

	msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_PREPARE,
					GFP_KERNEL, epoch);
	if (!msg)
		return -ENOMEM;

	return virtsnd_pcm_pause_restart_send(vss, msg,
		BIT(VIRTSND_PCM_PAUSE_RESTART_RELEASED),
		VIRTSND_PCM_PAUSE_RESTART_PREPARE_SUBMITTED,
		VIRTSND_PCM_PAUSE_RESTART_PREPARED);
}

static int virtsnd_pcm_release_wait(struct virtio_pcm_substream *vss, u64 epoch)
{
	unsigned long js = virtsnd_control_timeout();
	long waited;

	waited = wait_event_timeout(vss->msg_empty,
				   !virtsnd_pcm_msg_pending_num(vss), js);
	guard(spinlock_irqsave)(&vss->lock);
	if (vss->resetting || vss->reset_epoch != epoch)
		return -ECANCELED;
	if (!waited || vss->msg_count ||
	    vss->pause_restart_state != VIRTSND_PCM_PAUSE_RESTART_RELEASE_SENT)
		return -ETIMEDOUT;
	vss->prepared = false;
	vss->release_required = false;
	vss->pause_restart_state = VIRTSND_PCM_PAUSE_RESTART_RELEASED;
	return 0;
}

static int
virtsnd_pcm_pause_release_flush(struct virtio_pcm_substream *vss,
				unsigned long allowed_states, u64 epoch)
{
	struct virtio_snd_msg *msg;
	int rc;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch)
			return -ECANCELED;
	}
	msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_RELEASE,
					GFP_KERNEL, epoch);
	if (!msg)
		return -ENOMEM;
	rc = virtsnd_pcm_pause_restart_send(vss, msg, allowed_states,
			VIRTSND_PCM_PAUSE_RESTART_RELEASE_SUBMITTED,
			VIRTSND_PCM_PAUSE_RESTART_RELEASE_SENT);
	if (rc)
		return rc;
	return virtsnd_pcm_release_wait(vss, epoch);
}

static void virtsnd_pcm_pause_restart_failed(struct virtio_pcm_substream *vss,
					     u64 epoch)
{
	virtsnd_pcm_pause_restart_fail(vss, false, epoch);
}

/* The PCM stream lock is held; defer a paused XRUN until resume commits. */
static bool virtsnd_pcm_defer_resume_xrun(struct virtio_pcm_substream *vss,
					 u64 epoch)
{
	struct snd_pcm_runtime *runtime = vss->substream->runtime;
	bool defer = false;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (!vss->resetting && vss->reset_epoch == epoch && runtime &&
		    runtime->state == SNDRV_PCM_STATE_PAUSED &&
		    vss->xfer_xrun) {
			vss->xfer_enabled = false;
			snd_pcm_request_sync_stop(vss->substream);
			defer = true;
		}
	}
	if (defer)
		virtsnd_pcm_schedule_period_elapsed(vss);

	return defer;
}

/**
 * virtsnd_pcm_open() - Open the PCM substream.
 * @substream: Kernel ALSA substream.
 *
 * Context: Process context.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_pcm_open(struct snd_pcm_substream *substream)
{
	struct virtio_pcm *vpcm = snd_pcm_substream_chip(substream);
	struct virtio_pcm_stream *vs = &vpcm->streams[substream->stream];
	struct virtio_pcm_substream *vss = vs->substreams[substream->number];
	int rc;

	substream->runtime->hw = vss->hw;
	substream->private_data = vss;
	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
			vss->runtime_active = false;
			vss->xfer_enabled = false;
		}
	}

	snd_pcm_hw_constraint_integer(substream->runtime,
				      SNDRV_PCM_HW_PARAM_PERIODS);

	scoped_guard(spinlock_irqsave, &vss->lock)
		vss->stopped |= !!vss->msg_count;

	/*
	 * If the substream has already been used, then the I/O queue may be in
	 * an invalid state. Just in case, we do a check and try to return the
	 * queue to its original state, if necessary.
	 */
	rc = virtsnd_pcm_sync_stop(substream);
	if (!rc)
		enable_work(&vss->elapsed_period);
	return rc;
}

/**
 * virtsnd_pcm_close() - Close the PCM substream.
 * @substream: Kernel ALSA substream.
 *
 * Context: Process context.
 * Return: 0.
 */
static int virtsnd_pcm_close(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);

	scoped_guard(spinlock_irqsave, &vss->lock) {
		vss->runtime_active = false;
		vss->xfer_enabled = false;
	}
	/* Block late producers as well as drain already queued notifications. */
	disable_work_sync(&vss->elapsed_period);

	return 0;
}

/**
 * virtsnd_pcm_dev_set_params() - Set the parameters of the PCM substream on
 *                                the device side.
 * @vss: VirtIO PCM substream.
 * @buffer_bytes: Size of the hardware buffer.
 * @period_bytes: Size of the hardware period.
 * @channels: Selected number of channels.
 * @format: Selected sample format (SNDRV_PCM_FORMAT_XXX).
 * @rate: Selected frame rate.
 * @epoch: Operation generation captured before preparing the request.
 *
 * Context: Any context that permits to sleep.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_pcm_dev_set_params(struct virtio_pcm_substream *vss,
				      unsigned int buffer_bytes,
				      unsigned int period_bytes,
				      unsigned int channels,
				      snd_pcm_format_t format,
				      unsigned int rate, u64 epoch)
{
	struct virtio_snd_msg *msg;
	struct virtio_snd_pcm_set_params *request;
	unsigned int i;
	int vformat = -1;
	int vrate = -1;

	for (i = 0; i < ARRAY_SIZE(g_a2v_format_map); ++i)
		if (g_a2v_format_map[i].alsa_bit == format) {
			vformat = g_a2v_format_map[i].vio_bit;

			break;
		}

	for (i = 0; i < ARRAY_SIZE(g_a2v_rate_map); ++i)
		if (g_a2v_rate_map[i].rate == rate) {
			vrate = g_a2v_rate_map[i].vio_bit;

			break;
		}

	if (vformat == -1 || vrate == -1)
		return -EINVAL;

	msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_SET_PARAMS,
					GFP_KERNEL, epoch);
	if (!msg)
		return -ENOMEM;

	request = virtsnd_ctl_msg_request(msg);
	request->buffer_bytes = cpu_to_le32(buffer_bytes);
	request->period_bytes = cpu_to_le32(period_bytes);
	request->channels = channels;
	request->format = vformat;
	request->rate = vrate;

	if (vss->features & (1U << VIRTIO_SND_PCM_F_MSG_POLLING))
		request->features |=
			cpu_to_le32(1U << VIRTIO_SND_PCM_F_MSG_POLLING);

	if (vss->features & (1U << VIRTIO_SND_PCM_F_EVT_XRUNS))
		request->features |=
			cpu_to_le32(1U << VIRTIO_SND_PCM_F_EVT_XRUNS);

	return virtsnd_pcm_pause_restart_send(vss, msg,
		BIT(VIRTSND_PCM_PAUSE_RESTART_NONE) |
		BIT(VIRTSND_PCM_PAUSE_RESTART_CONFIGURED) |
		BIT(VIRTSND_PCM_PAUSE_RESTART_PREPARED) |
		BIT(VIRTSND_PCM_PAUSE_RESTART_STOPPED) |
		BIT(VIRTSND_PCM_PAUSE_RESTART_RELEASED),
		VIRTSND_PCM_PAUSE_RESTART_SET_PARAMS_SUBMITTED,
		VIRTSND_PCM_PAUSE_RESTART_CONFIGURED);
}

/**
 * virtsnd_pcm_hw_params() - Set the parameters of the PCM substream.
 * @substream: Kernel ALSA substream.
 * @hw_params: Hardware parameters.
 *
 * Context: Process context.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_pcm_hw_params(struct snd_pcm_substream *substream,
				 struct snd_pcm_hw_params *hw_params)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct virtio_device *vdev = vss->snd->vdev;
	unsigned int msg_count;
	size_t period_buffer_bytes;
	bool stopped;
	u64 epoch;
	int rc;

	guard(mutex)(&vss->lifecycle_lock);
	/* Fixed descriptors require whole-byte periods covering the buffer. */
	if (params_periods(hw_params) < 2 ||
	    check_mul_overflow((size_t)params_periods(hw_params),
			       (size_t)params_period_bytes(hw_params),
			       &period_buffer_bytes) ||
	    period_buffer_bytes != params_buffer_bytes(hw_params) ||
	    (params_period_size(hw_params) *
	     (u64)snd_pcm_format_physical_width(params_format(hw_params)) *
	     params_channels(hw_params)) % 8)
		return -EINVAL;
	scoped_guard(spinlock_irqsave, &vss->lock)
		epoch = vss->reset_epoch;
	/* Drain the previous buffer before ALSA can replace its mapping. */
	rc = virtsnd_pcm_control_settle(vss);
	if (rc)
		return rc;
	rc = virtsnd_pcm_sync_stop_locked(substream);
	if (rc)
		return rc;
	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch)
			return -ECANCELED;
		vss->prepared = false;
	}

	if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
		scoped_guard(spinlock_irqsave, &vss->lock) {
			vss->runtime_active = false;
			vss->xfer_enabled = false;
		}
		cancel_work_sync(&vss->elapsed_period);
	}

	scoped_guard(spinlock_irqsave, &vss->lock) {
		msg_count = vss->msg_count;
		stopped = vss->stopped;
	}
	if (msg_count) {
		dev_err(&vdev->dev, "SID %u: invalid I/O queue state\n",
			vss->sid);
		return -EBADFD;
	}
	if (stopped) {
		dev_err(&vdev->dev, "SID %u: stream release failed\n",
			vss->sid);
		snd_pcm_request_sync_stop(substream);
		return -EBADFD;
	}

	rc = snd_pcm_lib_malloc_pages(substream, params_buffer_bytes(hw_params));
	if (rc < 0)
		return rc;
	substream->runtime->buffer_changed = rc > 0;

	rc = virtsnd_pcm_dev_set_params(vss, params_buffer_bytes(hw_params),
					params_period_bytes(hw_params),
					params_channels(hw_params),
					params_format(hw_params),
					params_rate(hw_params), epoch);
	if (rc)
		return rc;

	/*
	 * Free previously allocated messages if ops->hw_params() is called
	 * several times in a row, or if ops->hw_free() failed to free messages.
	 */
	virtsnd_pcm_msg_free(vss);

	rc = virtsnd_pcm_msg_alloc(vss, params_periods(hw_params),
				   params_period_bytes(hw_params));
	if (!rc) {
		guard(spinlock_irqsave)(&vss->lock);
		if (vss->resetting || vss->reset_epoch != epoch)
			return -ECANCELED;
		vss->suspended = false;
		if (vss->direction == SNDRV_PCM_STREAM_CAPTURE)
			vss->runtime_active = true;
	}

	return rc;
}

/**
 * virtsnd_pcm_hw_free() - Reset the parameters of the PCM substream.
 * @substream: Kernel ALSA substream.
 *
 * Context: Process context.
 * Return: 0
 */
static int virtsnd_pcm_hw_free(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	int rc;

	guard(mutex)(&vss->lifecycle_lock);
	scoped_guard(spinlock_irqsave, &vss->lock) {
		vss->stopped |= vss->prepared;
		vss->prepared = false;
		vss->runtime_active = false;
		vss->xfer_enabled = false;
	}
	rc = virtsnd_pcm_sync_stop_locked(substream);
	virtsnd_pcm_quiesce_period_work(vss);

	if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
		scoped_guard(spinlock_irqsave, &vss->lock) {
			vss->hw_ptr = 0;
			vss->capture_ready = 0;
			vss->capture_copied_total = 0;
			vss->capture_acked_total = 0;
			vss->capture_pointer_seen_total = 0;
			vss->capture_notified_periods = 0;
			vss->capture_callback_snapshot = 0;
			vss->capture_callback_snapshot_active = false;
			vss->capture_boundary = 0;
			vss->capture_free_running = false;
		}
	}

	/* If the queue is flushed, we can safely free the messages here. */
	if (!virtsnd_pcm_msg_pending_num(vss))
		virtsnd_pcm_msg_free(vss);

	snd_pcm_lib_free_pages(substream);
	return rc;
}

/**
 * virtsnd_pcm_prepare_locked() - Prepare the PCM substream.
 * @substream: Kernel ALSA substream.
 *
 * Context: Process context.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_pcm_prepare_locked(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct virtio_device *vdev = vss->snd->vdev;
	bool pause_restart = virtsnd_pcm_pause_restart_enabled(vss);
	bool free_running;
	int rc;
	bool stopped;
	bool suspended;
	u64 epoch;

	scoped_guard(pcm_stream_lock_irqsave, substream) {
		guard(spinlock_irqsave)(&vss->lock);
		if (vss->resetting)
			return -ECANCELED;
		epoch = vss->reset_epoch;
		vss->prepared = false;
		vss->preparing = true;
		vss->xfer_enabled = false;
	}
	virtsnd_pcm_quiesce_period_work(vss);
	/* Teardown decisions below depend on the settled device state. */
	rc = virtsnd_pcm_control_settle(vss);
	if (rc) {
		snd_pcm_request_sync_stop(substream);
		return rc;
	}
	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch)
			return -ECANCELED;
		stopped = vss->stopped || vss->release_required || vss->msg_count;
	}
	if (stopped) {
		rc = virtsnd_pcm_sync_stop_locked(substream);
		if (rc)
			return rc;
	}
	scoped_guard(pcm_stream_lock_irqsave, substream) {
		guard(spinlock_irqsave)(&vss->lock);
		if (vss->resetting || vss->reset_epoch != epoch)
			return -ECANCELED;
		suspended = vss->suspended;
	}

	if (pause_restart) {
		enum virtio_pcm_pause_restart_state state;

		scoped_guard(spinlock_irqsave, &vss->lock)
			state = vss->pause_restart_state;
		if (state == VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED ||
		    virtsnd_pcm_pause_restart_transitioning(state)) {
			virtsnd_pcm_pause_restart_fail(vss, true, epoch);
			return -EIO;
		}
	}

	scoped_guard(spinlock_irqsave, &vss->lock)
		stopped = vss->stopped;
	if (stopped) {
		dev_err(&vdev->dev, "SID %u: stream release failed\n",
			vss->sid);
		snd_pcm_request_sync_stop(substream);
		return -EBADFD;
	}

	if (!suspended) {
		if (virtsnd_pcm_msg_pending_num(vss)) {
			dev_err(&vdev->dev, "SID %u: invalid I/O queue state\n",
				vss->sid);
			return -EBADFD;
		}

	} else {
		struct snd_pcm_runtime *runtime = substream->runtime;
		unsigned int buffer_bytes = snd_pcm_lib_buffer_bytes(substream);
		unsigned int period_bytes = snd_pcm_lib_period_bytes(substream);

		rc = virtsnd_pcm_dev_set_params(vss, buffer_bytes, period_bytes,
						runtime->channels,
						runtime->format, runtime->rate, epoch);
		if (rc) {
			if (pause_restart && rc != -ECANCELED)
				virtsnd_pcm_pause_restart_fail(vss, false, epoch);
			return rc;
		}
	}

	rc = virtsnd_pcm_dev_prepare(vss, epoch);
	if (rc) {
		if (pause_restart && rc != -ECANCELED)
			virtsnd_pcm_pause_restart_fail(vss, false, epoch);
		scoped_guard(spinlock_irqsave, &vss->lock) {
			if (vss->reset_epoch == epoch && !vss->resetting) {
				vss->xfer_xrun = true;
				vss->stopped = true;
			}
		}
		return rc;
	}

	scoped_guard(pcm_stream_lock_irqsave, substream) {
		guard(spinlock_irqsave)(&vss->lock);
		if (epoch != vss->reset_epoch || vss->resetting)
			return -ECANCELED;
		vss->release_required = true;
		vss->buffer_bytes = snd_pcm_lib_buffer_bytes(substream);
		vss->hw_ptr = 0;
		vss->suspended = false;
		vss->msg_count = 0;
		virtsnd_pcm_msg_reset(vss);
		memset(&vss->pcm_indirect, 0, sizeof(vss->pcm_indirect));
		vss->pcm_indirect.sw_buffer_size = vss->buffer_bytes;
		vss->pcm_indirect.hw_buffer_size = vss->buffer_bytes;
		if (vss->direction == SNDRV_PCM_STREAM_PLAYBACK) {
			vss->playback_pending_bytes = 0;
			vss->playback_period_pending = false;
			vss->playback_latency_bytes = 0;
			substream->runtime->delay = 0;
		}
		if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
			vss->capture_boundary = substream->runtime->boundary;
			rc = virtsnd_pcm_capture_refresh_mode_locked(vss,
							     &free_running);
			if (rc) {
				vss->xfer_xrun = true;
				vss->stopped = true;
				return rc;
			}
		}
		vss->prepared = true;
		vss->stopped = false;
		vss->xfer_xrun = false;
	}

	return rc;
}

static int virtsnd_pcm_prepare(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);

	int rc;

	guard(mutex)(&vss->lifecycle_lock);
	rc = virtsnd_pcm_prepare_locked(substream);
	/* The core holds the group buffer-access gates through prepare. */
	scoped_guard(spinlock_irqsave, &vss->lock) {
		vss->preparing = false;
		if (rc) {
			vss->prepared = false;
			vss->xfer_enabled = false;
		}
	}
	if (!rc && vss->period_work_quiesced) {
		enable_work(&vss->elapsed_period);
		vss->period_work_quiesced = false;
	}
	return rc;
}

static int virtsnd_pcm_pause_restart_start(struct virtio_pcm_substream *vss,
					   bool resume)
{
	struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);
	struct virtio_snd_msg *msg;
	enum virtio_pcm_pause_restart_state state;
	bool reset_required;
	bool invalid_state;
	bool xrun;
	int rc = 0;
	u64 epoch;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting)
			return -ECANCELED;
		if (vss->preparing)
			return -EBADFD;
		epoch = vss->reset_epoch;
		state = vss->pause_restart_state;
		xrun = vss->xfer_xrun;
		vss->capture_stopping = false;
		reset_required =
			state == VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED ||
			virtsnd_pcm_pause_restart_transitioning(state);
		invalid_state =
			(resume &&
			 (state != VIRTSND_PCM_PAUSE_RESTART_RELEASED ||
			  !vss->stopped || vss->msg_count ||
			  !vss->runtime_active)) ||
			(!resume &&
			 (state != VIRTSND_PCM_PAUSE_RESTART_PREPARED ||
			  vss->stopped));
	}
	if (reset_required) {
		virtsnd_pcm_pause_restart_fail(vss, true, epoch);
		return -EIO;
	}
	if (xrun) {
		virtsnd_pcm_pause_restart_failed(vss, epoch);
		return -EPIPE;
	}
	if (invalid_state) {
		virtsnd_pcm_pause_restart_fail(vss, false, epoch);
		return -EBADFD;
	}

	if (resume) {
		rc = virtsnd_pcm_pause_prepare(vss, epoch);
		if (rc) {
			if (rc == -ECANCELED)
				return rc;
			virtsnd_pcm_pause_restart_failed(vss, epoch);
			return rc;
		}

		scoped_guard(spinlock_irqsave, &vss->lock) {
			if (vss->resetting || vss->reset_epoch != epoch) {
				rc = -ECANCELED;
			} else {
				vss->release_required = true;
				if (vss->pause_restart_state !=
				    VIRTSND_PCM_PAUSE_RESTART_PREPARED ||
				    vss->msg_count || !vss->runtime_active) {
					rc = -EBADFD;
				} else {
					/* RX may complete before START responds to this PREPARE. */
					vss->prepared = true;
					vss->stopped = false;
					vss->capture_started = false;
					vss->capture_empty = 0;
				}
			}
		}
		if (rc) {
			if (rc == -ECANCELED)
				return rc;
			virtsnd_pcm_pause_restart_failed(vss, epoch);
			return rc;
		}
	}

	scoped_guard(spinlock_irqsave, &queue->lock) {
		guard(spinlock)(&vss->lock);
		if (vss->resetting || vss->reset_epoch != epoch) {
			rc = -ECANCELED;
		} else if (vss->xfer_xrun) {
			rc = -EPIPE;
		} else if (vss->pause_restart_state !=
			    VIRTSND_PCM_PAUSE_RESTART_PREPARED ||
		    vss->msg_count || !vss->runtime_active) {
			rc = -EBADFD;
		} else {
			rc = virtsnd_pcm_capture_send(vss);
			if (!rc)
				vss->xfer_enabled = true;
		}
	}
	if (rc) {
		if (rc == -ECANCELED)
			return rc;
		virtsnd_pcm_pause_restart_failed(vss, epoch);
		return rc;
	}

	msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_START, GFP_KERNEL, epoch);
	if (!msg) {
		virtsnd_pcm_pause_restart_failed(vss, epoch);
		return -ENOMEM;
	}

	rc = virtsnd_pcm_pause_restart_send(vss, msg,
					    BIT(VIRTSND_PCM_PAUSE_RESTART_PREPARED),
					    VIRTSND_PCM_PAUSE_RESTART_START_SUBMITTED,
					    VIRTSND_PCM_PAUSE_RESTART_RUNNING);
	if (rc) {
		if (rc == -ECANCELED)
			return rc;
		virtsnd_pcm_pause_restart_failed(vss, epoch);
		return rc;
	}

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch)
			return -ECANCELED;
		vss->stopped = false;
	}
	virtsnd_pcm_schedule_period_elapsed(vss);

	return 0;
}

static int virtsnd_pcm_pause_restart_pause(struct virtio_pcm_substream *vss)
{
	struct virtio_snd_msg *msg;
	enum virtio_pcm_pause_restart_state state;
	bool xrun;
	int rc;
	u64 epoch;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting)
			return -ECANCELED;
		epoch = vss->reset_epoch;
		state = vss->pause_restart_state;
		xrun = vss->xfer_xrun;
		if (state != VIRTSND_PCM_PAUSE_RESTART_RELEASED) {
			vss->xfer_enabled = false;
			vss->stopped = true;
			vss->capture_stopping = true;
			vss->capture_quiet_sequence =
				vss->capture_submit_sequence;
		}
	}
	if (state == VIRTSND_PCM_PAUSE_RESTART_RELEASED) {
		if (xrun) {
			virtsnd_pcm_pause_restart_failed(vss, epoch);
			return -EPIPE;
		}
		return 0;
	}

	if (state == VIRTSND_PCM_PAUSE_RESTART_RELEASE_SENT) {
		/* Trigger holds the PCM lock; this helper never cancels work. */
		rc = virtsnd_pcm_release_wait(vss, epoch);
		if (!rc) {
			guard(spinlock_irqsave)(&vss->lock);
			rc = vss->xfer_xrun ? -EPIPE : 0;
		}
		if (rc && rc != -ECANCELED)
			virtsnd_pcm_pause_restart_failed(vss, epoch);
		return rc;
	}

	if (state == VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED ||
	    virtsnd_pcm_pause_restart_transitioning(state)) {
		virtsnd_pcm_pause_restart_fail(vss, true, epoch);
		return -EIO;
	}

	if (state == VIRTSND_PCM_PAUSE_RESTART_RUNNING) {
		msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_STOP,
						GFP_KERNEL, epoch);
		if (!msg) {
			virtsnd_pcm_pause_restart_failed(vss, epoch);
			return -ENOMEM;
		}

		rc = virtsnd_pcm_pause_restart_send(vss, msg,
						    BIT(VIRTSND_PCM_PAUSE_RESTART_RUNNING),
						    VIRTSND_PCM_PAUSE_RESTART_STOP_SUBMITTED,
					    VIRTSND_PCM_PAUSE_RESTART_STOPPED);
		if (rc) {
			if (rc == -ECANCELED)
				return rc;
			virtsnd_pcm_pause_restart_failed(vss, epoch);
			return rc;
		}
		state = VIRTSND_PCM_PAUSE_RESTART_STOPPED;
	} else if (state != VIRTSND_PCM_PAUSE_RESTART_STOPPED &&
		   state != VIRTSND_PCM_PAUSE_RESTART_PREPARED) {
		virtsnd_pcm_pause_restart_failed(vss, epoch);
		return -EBADFD;
	}

	rc = virtsnd_pcm_pause_release_flush(vss,
					     BIT(VIRTSND_PCM_PAUSE_RESTART_STOPPED) |
					     BIT(VIRTSND_PCM_PAUSE_RESTART_PREPARED), epoch);
	if (rc) {
		if (rc == -ECANCELED)
			return rc;
		virtsnd_pcm_pause_restart_failed(vss, epoch);
		return rc;
	}

	return 0;
}

static int virtsnd_pcm_pause_restart_stop(struct virtio_pcm_substream *vss,
					  bool suspend)
{
	struct virtio_snd_msg *msg;
	enum virtio_pcm_pause_restart_state state;
	int rc;
	u64 epoch;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting)
			return -ECANCELED;
		epoch = vss->reset_epoch;
		if (suspend)
			vss->suspended = true;
		if (!vss->prepared && !vss->msg_count)
			return 0;
		vss->xfer_enabled = false;
		vss->stopped = true;
		vss->capture_stopping = true;
		vss->capture_quiet_sequence = vss->capture_submit_sequence;
		state = vss->pause_restart_state;
	}

	if (state == VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED ||
	    virtsnd_pcm_pause_restart_transitioning(state)) {
		virtsnd_pcm_pause_restart_fail(vss, true, epoch);
		return -EIO;
	}
	if (state != VIRTSND_PCM_PAUSE_RESTART_RUNNING)
		return 0;

	msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_STOP, GFP_KERNEL, epoch);
	if (!msg) {
		virtsnd_pcm_pause_restart_failed(vss, epoch);
		return -ENOMEM;
	}

	rc = virtsnd_pcm_pause_restart_send(vss, msg,
					    BIT(VIRTSND_PCM_PAUSE_RESTART_RUNNING),
					    VIRTSND_PCM_PAUSE_RESTART_STOP_SUBMITTED,
					    VIRTSND_PCM_PAUSE_RESTART_STOPPED);
	if (rc && rc != -ECANCELED)
		virtsnd_pcm_pause_restart_failed(vss, epoch);

	return rc;
}

static int virtsnd_pcm_stop_device(struct virtio_pcm_substream *vss, u64 epoch)
{
	struct virtio_snd_msg *msg;
	int rc;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch)
			return -ECANCELED;
		if (vss->control_uncertain)
			return -EIO;
		if (!vss->device_running)
			return 0;
	}
	msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_STOP,
					GFP_KERNEL, epoch);
	if (!msg)
		return -ENOMEM;
	rc = virtsnd_pcm_send_sync(vss, msg);
	if (rc)
		return rc;
	guard(spinlock_irqsave)(&vss->lock);
	if (vss->resetting || vss->reset_epoch != epoch)
		return -ECANCELED;
	vss->device_running = false;
	return 0;
}

static int virtsnd_pcm_start_queue_check_locked(struct virtio_pcm_substream *vss,
						u64 epoch)
{
	lockdep_assert_held(&vss->lock);
	if (vss->resetting || vss->reset_epoch != epoch)
		return -ECANCELED;
	if (vss->preparing)
		return -EBADFD;
	if (vss->stopped || !vss->prepared || vss->xfer_xrun)
		return vss->xfer_xrun ? -EPIPE : -EBADFD;
	if (vss->control_uncertain)
		return -EIO;
	return 0;
}

static int virtsnd_pcm_start_queue_activate_locked(
	struct virtio_pcm_substream *vss)
{
	int rc = 0;

	lockdep_assert_held(&vss->lock);
	if (vss->direction == SNDRV_PCM_STREAM_CAPTURE)
		rc = vss->runtime_active ? virtsnd_pcm_capture_send(vss) : -EBADFD;
	if (!rc)
		vss->xfer_enabled = true;
	return rc;
}

static int virtsnd_pcm_start_queue(struct virtio_pcm_substream *vss, u64 epoch)
{
	struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);
	int rc;

	guard(spinlock_irqsave)(&queue->lock);
	guard(spinlock)(&vss->lock);
	rc = virtsnd_pcm_start_queue_check_locked(vss, epoch);
	return rc ? rc : virtsnd_pcm_start_queue_activate_locked(vss);
}

static int virtsnd_pcm_start_queue_rollback(struct virtio_pcm_substream *vss,
					    u64 epoch,
					    bool capture_stopping,
					    u64 capture_quiet_sequence)
{
	struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);
	int rc;

	guard(spinlock_irqsave)(&queue->lock);
	guard(spinlock)(&vss->lock);
	if (!vss->device_running)
		return -EIO;
	rc = virtsnd_pcm_start_queue_check_locked(vss, epoch);
	if (rc)
		return rc;
	if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
		vss->capture_stopping = capture_stopping;
		vss->capture_quiet_sequence = capture_quiet_sequence;
	}
	return virtsnd_pcm_start_queue_activate_locked(vss);
}

/**
 * virtsnd_pcm_trigger_inner() - Process command for the PCM substream.
 * @substream: Kernel ALSA substream.
 * @command: Substream command (SNDRV_PCM_TRIGGER_XXX).
 *
 * Context: Any context. Takes and releases the VirtIO substream spinlock.
 *          May take and release the tx/rx queue spinlock.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_pcm_trigger_inner(struct snd_pcm_substream *substream,
				     int command)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct virtio_snd_msg *msg;
	int rc = 0;
	bool running;
	bool capture_stopping = false;
	u64 capture_quiet_sequence = 0;

	u64 epoch;

	scoped_guard(spinlock_irqsave, &vss->lock)
		epoch = vss->reset_epoch;

	if (virtsnd_pcm_pause_restart_enabled(vss)) {
		switch (command) {
		case SNDRV_PCM_TRIGGER_START:
			return virtsnd_pcm_pause_restart_start(vss, false);
		case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
			return virtsnd_pcm_pause_restart_start(vss, true);
		case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
			return virtsnd_pcm_pause_restart_pause(vss);
		case SNDRV_PCM_TRIGGER_STOP:
			return virtsnd_pcm_pause_restart_stop(vss, false);
		case SNDRV_PCM_TRIGGER_SUSPEND:
			return virtsnd_pcm_pause_restart_stop(vss, true);
		default:
			return -EINVAL;
		}
	}

	switch (command) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		scoped_guard(spinlock_irqsave, &vss->lock) {
			running = vss->device_running;
			if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
				vss->capture_stopping = false;
				if (command == SNDRV_PCM_TRIGGER_PAUSE_RELEASE &&
				    !running) {
					vss->capture_started = false;
					vss->capture_empty = 0;
				}
			}
		}
		/* Preserve queued requests and unread RX data across native pause. */
		rc = virtsnd_pcm_start_queue(vss, epoch);
		if (rc) {
			virtsnd_pcm_trigger_failed(vss, epoch);
			return rc;
		}

		if (running) {
			if (vss->direction == SNDRV_PCM_STREAM_CAPTURE ||
			    virtsnd_pcm_playback_progress_pending(vss))
				virtsnd_pcm_schedule_period_elapsed(vss);
			return 0;
		}

		msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_START,
						GFP_KERNEL, epoch);
		if (!msg) {
			virtsnd_pcm_trigger_failed(vss, epoch);
			return -ENOMEM;
		}

		rc = virtsnd_pcm_send_sync(vss, msg);
		if (rc && rc != -ECANCELED)
			virtsnd_pcm_trigger_failed(vss, epoch);

		if (!rc) {
			guard(spinlock_irqsave)(&vss->lock);
			if (vss->resetting || vss->reset_epoch != epoch)
				return -ECANCELED;
			vss->device_running = true;
		}
		if (!rc && (vss->direction == SNDRV_PCM_STREAM_CAPTURE ||
			    virtsnd_pcm_playback_progress_pending(vss)))
			virtsnd_pcm_schedule_period_elapsed(vss);
		return rc;
	case SNDRV_PCM_TRIGGER_SUSPEND:
		scoped_guard(spinlock_irqsave, &vss->lock)
			vss->suspended = true;
		fallthrough;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		scoped_guard(spinlock_irqsave, &vss->lock) {
			if (!vss->prepared)
				return 0;
			if (command != SNDRV_PCM_TRIGGER_PAUSE_PUSH)
				vss->stopped = true;
			if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
				capture_stopping = vss->capture_stopping;
				capture_quiet_sequence = vss->capture_quiet_sequence;
				vss->capture_stopping = true;
				vss->capture_quiet_sequence =
					vss->capture_submit_sequence;
			}
			vss->xfer_enabled = false;
			if (!vss->device_running)
				return 0;
		}

		rc = virtsnd_pcm_stop_device(vss, epoch);
		if (rc && command != SNDRV_PCM_TRIGGER_PAUSE_PUSH) {
			guard(spinlock_irqsave)(&vss->lock);

			if (vss->reset_epoch == epoch && !vss->resetting) {
				vss->xfer_xrun = true;
				snd_pcm_request_sync_stop(substream);
				if (vss->direction == SNDRV_PCM_STREAM_CAPTURE)
					virtsnd_pcm_schedule_period_elapsed(vss);
			}
		}
		if (rc && command == SNDRV_PCM_TRIGGER_PAUSE_PUSH) {
			if (substream->runtime->state != SNDRV_PCM_STATE_RUNNING) {
				/* Failed resume rollback must leave a paused queue closed. */
				virtsnd_pcm_trigger_failed(vss, epoch);
			} else if (virtsnd_pcm_start_queue_rollback(vss, epoch,
									capture_stopping,
									capture_quiet_sequence)) {
				virtsnd_pcm_trigger_failed(vss, epoch);
			} else if (vss->direction == SNDRV_PCM_STREAM_CAPTURE ||
				   virtsnd_pcm_playback_progress_pending(vss)) {
				virtsnd_pcm_schedule_period_elapsed(vss);
			}
		}
		return rc;
	default:
		return -EINVAL;
	}
}

static int virtsnd_pcm_start_admission(struct virtio_pcm_substream *vss)
{
	int rc = 0;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting)
			rc = -ECANCELED;
		else if (vss->preparing)
			rc = -EBADFD;
	}

	return rc;
}

/**
 * virtsnd_pcm_trigger() - Defer a paused XRUN until linked resume completes.
 * @substream: Kernel ALSA substream.
 * @command: Substream command (SNDRV_PCM_TRIGGER_XXX).
 *
 * Context: Called with the PCM stream and linked-group locks held.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_pcm_trigger(struct snd_pcm_substream *substream, int command)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	u64 epoch;
	int rc;

	scoped_guard(spinlock_irqsave, &vss->lock)
		epoch = vss->reset_epoch;
	if (command == SNDRV_PCM_TRIGGER_START ||
	    command == SNDRV_PCM_TRIGGER_PAUSE_RELEASE) {
		rc = virtsnd_pcm_start_admission(vss);
		if (rc) {
			return rc;
		}
	}

	if (command == SNDRV_PCM_TRIGGER_PAUSE_RELEASE &&
	    virtsnd_pcm_defer_resume_xrun(vss, epoch)) {
		return 0;
	}

	rc = virtsnd_pcm_trigger_inner(substream, command);
	if (!rc && command == SNDRV_PCM_TRIGGER_PAUSE_PUSH)
		snd_pcm_request_sync_stop(substream);
	if (command == SNDRV_PCM_TRIGGER_PAUSE_RELEASE &&
	    (rc == 0 || rc == -EPIPE) &&
	    virtsnd_pcm_defer_resume_xrun(vss, epoch))
		rc = 0;

	return rc;
}

static int
virtsnd_pcm_pause_restart_sync_stop(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	unsigned long js = virtsnd_control_timeout();
	enum virtio_pcm_pause_restart_state state;
	struct virtio_snd_msg *msg;
	long waited;
	int rc;
	u64 epoch;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting)
			return -ECANCELED;
		epoch = vss->reset_epoch;
		vss->xfer_enabled = false;
		vss->stopped = true;
		if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
			vss->capture_stopping = true;
			vss->capture_quiet_sequence =
				vss->capture_submit_sequence;
		}
		state = vss->pause_restart_state;
	}
	cancel_work_sync(&vss->elapsed_period);

	if (state == VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED ||
	    virtsnd_pcm_pause_restart_transitioning(state)) {
		virtsnd_pcm_pause_restart_fail(vss, true, epoch);
		dev_err(&vss->snd->vdev->dev,
			"SID %u: PCM state is unknown; device reprobe required\n",
			vss->sid);
		return -EIO;
	}

	if (state == VIRTSND_PCM_PAUSE_RESTART_NONE ||
	    state == VIRTSND_PCM_PAUSE_RESTART_CONFIGURED) {
		if (virtsnd_pcm_msg_pending_num(vss)) {
			virtsnd_pcm_pause_restart_fail(vss, true, epoch);
			return -EIO;
		}
		scoped_guard(spinlock_irqsave, &vss->lock) {
			if (vss->resetting || vss->reset_epoch != epoch)
				return -ECANCELED;
			vss->stopped = false;
		}
		return 0;
	}

	if (state == VIRTSND_PCM_PAUSE_RESTART_RUNNING) {
		msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_STOP,
						GFP_KERNEL, epoch);
		if (!msg) {
			virtsnd_pcm_pause_restart_fail(vss, false, epoch);
			return -ENOMEM;
		}

		rc = virtsnd_pcm_pause_restart_send(vss, msg,
						    BIT(VIRTSND_PCM_PAUSE_RESTART_RUNNING),
						    VIRTSND_PCM_PAUSE_RESTART_STOP_SUBMITTED,
						    VIRTSND_PCM_PAUSE_RESTART_STOPPED);
		if (rc) {
			if (rc == -ECANCELED)
				return rc;
			virtsnd_pcm_pause_restart_fail(vss, false, epoch);
			return rc;
		}
		state = VIRTSND_PCM_PAUSE_RESTART_STOPPED;
	}

	if (state == VIRTSND_PCM_PAUSE_RESTART_RELEASE_SENT ||
	    state == VIRTSND_PCM_PAUSE_RESTART_RELEASED) {
		waited = wait_event_timeout(vss->msg_empty,
					    !virtsnd_pcm_msg_pending_num(vss), js);
		if (waited <= 0) {
			rc = waited ? (int)waited : -ETIMEDOUT;
			virtsnd_pcm_pause_restart_fail(vss, false, epoch);
			return rc;
		}
		scoped_guard(spinlock_irqsave, &vss->lock) {
			if (vss->resetting || vss->reset_epoch != epoch)
				return -ECANCELED;
			if (vss->msg_count) {
				rc = -ETIMEDOUT;
			} else {
				vss->pause_restart_state =
					VIRTSND_PCM_PAUSE_RESTART_RELEASED;
				vss->prepared = false;
				vss->release_required = false;
				vss->stopped = false;
				rc = 0;
			}
		}
		if (rc)
			virtsnd_pcm_pause_restart_fail(vss, false, epoch);
		return rc;
	}

	if (state != VIRTSND_PCM_PAUSE_RESTART_PREPARED &&
	    state != VIRTSND_PCM_PAUSE_RESTART_STOPPED) {
		virtsnd_pcm_pause_restart_fail(vss, true, epoch);
		return -EIO;
	}

	rc = virtsnd_pcm_pause_release_flush(vss,
					     BIT(VIRTSND_PCM_PAUSE_RESTART_PREPARED) |
					     BIT(VIRTSND_PCM_PAUSE_RESTART_STOPPED), epoch);
	if (rc) {
		if (rc == -ECANCELED)
			return rc;
		virtsnd_pcm_pause_restart_fail(vss, false, epoch);
		return rc;
	}

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch)
			return -ECANCELED;
		vss->prepared = false;
		vss->stopped = false;
	}

	return 0;
}

/**
 * virtsnd_pcm_release_locked() - Retire the closed PCM generation.
 * @substream: Kernel ALSA substream.
 *
 * The function can be called both from the upper level or from the driver
 * itself.
 *
 * Context: Process context. Takes and releases the VirtIO substream spinlock.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_pcm_release_locked(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct virtio_snd *snd = vss->snd;
	struct virtio_snd_msg *msg;
	unsigned long js = virtsnd_control_timeout();
	bool need_release;
	long waited;
	int rc;
	u64 epoch;

	lockdep_assert_held(&vss->lifecycle_lock);
	/* Keep late RX completions from requeuing work after cancellation. */
	virtsnd_pcm_quiesce_period_work(vss);
	if (virtsnd_pcm_pause_restart_enabled(vss))
		return virtsnd_pcm_pause_restart_sync_stop(substream);

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting)
			return -ECANCELED;
		epoch = vss->reset_epoch;
		vss->xfer_enabled = false;
		need_release = vss->release_required;
		if (need_release)
			vss->stopped = true;
		if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
			vss->capture_stopping = true;
			vss->capture_quiet_sequence =
				vss->capture_submit_sequence;
		}
	}
	/* A rejected STOP leaves the device running and must precede RELEASE. */
	rc = virtsnd_pcm_stop_device(vss, epoch);
	if (rc) {
		snd_pcm_request_sync_stop(substream);
		return rc;
	}

	if (need_release) {
		msg = virtsnd_pcm_ctl_msg_alloc(vss, VIRTIO_SND_R_PCM_RELEASE,
						GFP_KERNEL, epoch);
		if (!msg) {
			snd_pcm_request_sync_stop(substream);
			return -ENOMEM;
		}

		rc = virtsnd_pcm_send_sync(vss, msg);
		if (rc) {
			snd_pcm_request_sync_stop(substream);
			return rc;
		}

		scoped_guard(spinlock_irqsave, &vss->lock) {
			if (vss->resetting || vss->reset_epoch != epoch)
				return -ECANCELED;
			vss->release_required = false;
			vss->device_running = false;
			vss->prepared = false;
		}
	}

	/*
	 * The spec states that upon receipt of the RELEASE command "the device
	 * MUST complete all pending I/O messages for the specified stream ID".
	 * Thus, we consider the absence of I/O messages in the queue as an
	 * indication that the substream has been released.
	 */
	waited = wait_event_timeout(vss->msg_empty,
				    !virtsnd_pcm_msg_pending_num(vss),
				    js);
	if (waited <= 0) {
		dev_warn(&snd->vdev->dev, "SID %u: failed to flush I/O queue\n",
			 vss->sid);
		snd_pcm_request_sync_stop(substream);

		return waited ? (int)waited : -ETIMEDOUT;
	}

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (vss->resetting || vss->reset_epoch != epoch)
			return -ECANCELED;
		vss->prepared = false;
		vss->stopped = false;
	}

	return 0;
}

/* Keep ACK closed while settling control and releasing the device. */
static int virtsnd_pcm_sync_stop_locked(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	bool preparing;
	int rc;

	lockdep_assert_held(&vss->lifecycle_lock);
	scoped_guard(pcm_stream_lock_irqsave, substream) {
		guard(spinlock_irqsave)(&vss->lock);
		if (vss->resetting)
			return -ECANCELED;
		/* Close and disconnect can hold the PCM open mutex here. */
		if (vss->control_uncertain) {
			snd_pcm_request_sync_stop(substream);
			/* -EAGAIN would put a blocking open on pcm->open_wait. */
			return time_before64(get_jiffies_64(), vss->control_deadline) ?
				-EBUSY : -EIO;
		}
		preparing = vss->preparing;
		vss->preparing = true;
		vss->prepared = false;
		vss->xfer_enabled = false;
	}
	virtsnd_pcm_quiesce_period_work(vss);
	rc = virtsnd_pcm_release_locked(substream);
	if (rc)
		snd_pcm_request_sync_stop(substream);
	scoped_guard(pcm_stream_lock_irqsave, substream) {
		guard(spinlock_irqsave)(&vss->lock);
		vss->preparing = preparing;
	}
	return rc;
}

static snd_pcm_uframes_t
virtsnd_pcm_cached_pointer(struct snd_pcm_runtime *runtime)
{
	if (!runtime->buffer_size)
		return 0;
	return runtime->status->hw_ptr % runtime->buffer_size;
}

/**
 * virtsnd_pcm_pb_pointer() - Get the current hardware position for the PCM
 *                         substream for playback.
 * @substream: Kernel ALSA substream.
 *
 * Context: Any context. Takes and releases the VirtIO substream spinlock.
 * Return: Hardware position in frames inside [0 ... buffer_size) range, or
 *         SNDRV_PCM_POS_XRUN if the device reported an xrun.
 */
static snd_pcm_uframes_t
virtsnd_pcm_pb_pointer(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	snd_pcm_uframes_t position;
	size_t hw_ptr;
	bool paused_pointer = false;
	bool defer_work = false;
	bool full_ring = false;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (runtime->state == SNDRV_PCM_STATE_PAUSED) {
			if (vss->xfer_xrun) {
				virtsnd_pcm_defer_paused_xrun(vss);
				defer_work = true;
			}
			paused_pointer = !vss->prepared || vss->preparing ||
					 vss->xfer_xrun;
		} else if (!vss->prepared || vss->preparing || vss->xfer_xrun) {
			return SNDRV_PCM_POS_XRUN;
		}
		if (!paused_pointer) {
			struct snd_pcm_indirect *rec = &vss->pcm_indirect;
			size_t bytes = vss->playback_pending_bytes;

			if (rec->hw_ready < 0 || bytes > (size_t)rec->hw_ready)
				return SNDRV_PCM_POS_XRUN;
			/*
			 * A ring offset cannot represent one full lap. Publish
			 * all but the last period now and report that period at
			 * the next observation, without limiting the TX queue.
			 */
			full_ring = bytes == vss->buffer_bytes;
			/* RESET discards pending progress and retains the ring offset. */
			if (full_ring &&
			    READ_ONCE(vss->indirect_reset_owner) == current)
				return bytes_to_frames(runtime, rec->sw_io);
			if (full_ring)
				bytes -= snd_pcm_lib_period_bytes(substream);
			vss->playback_pending_bytes -= bytes;
			hw_ptr = rec->hw_io + bytes;
			if (hw_ptr >= vss->buffer_bytes)
				hw_ptr -= vss->buffer_bytes;
		}
		runtime->delay = bytes_to_frames(runtime, vss->playback_latency_bytes);
	}
	if (paused_pointer) {
		if (defer_work)
			virtsnd_pcm_schedule_period_elapsed(vss);
		return virtsnd_pcm_cached_pointer(runtime);
	}

	vss->playback_pointer_active = true;
	position = snd_pcm_indirect_playback_pointer(substream,
						     &vss->pcm_indirect, hw_ptr);
	vss->playback_pointer_active = false;
	if (full_ring && position != SNDRV_PCM_POS_XRUN)
		virtsnd_pcm_schedule_period_elapsed(vss);
	return position;
}

/* Caller holds vss->lock. */
static void virtsnd_pcm_capture_reset_pointer_locked(
	struct virtio_pcm_substream *vss, struct snd_pcm_substream *substream,
	u64 total)
{
	size_t period;

	if (!vss->capture_reset_observing)
		return;

	virtsnd_pcm_capture_discard_completed(vss);

	period = snd_pcm_lib_period_bytes(substream);
	vss->capture_acked_total = total;
	vss->capture_ready = 0;
	vss->capture_notified_periods = period ? div64_ul(total, period) : 0;
}

/**
 * virtsnd_pcm_cp_pointer() - Get the current hardware position for the PCM
 *                         substream for capture.
 * @substream: Kernel ALSA substream.
 *
 * Context: Any context. Takes and releases the VirtIO substream spinlock.
 * Return: Hardware position in frames inside [0 ... buffer_size) range, or
 *         SNDRV_PCM_POS_XRUN if the device reported an xrun.
 */
static snd_pcm_uframes_t
virtsnd_pcm_cp_pointer(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	size_t hw_ptr = 0;
	u64 total;
	bool free_running;
	bool xrun = false;
	bool paused = runtime->state == SNDRV_PCM_STATE_PAUSED;
	bool paused_pointer = false;
	bool defer_work = false;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		if (paused) {
			if (vss->xfer_xrun) {
				virtsnd_pcm_defer_paused_xrun(vss);
				defer_work = true;
			}
			paused_pointer = !vss->runtime_active || vss->preparing ||
				vss->suspended ||
				(!vss->prepared &&
				 !(virtsnd_pcm_pause_restart_enabled(vss) &&
				   vss->pause_restart_state ==
					VIRTSND_PCM_PAUSE_RESTART_RELEASED)) ||
				vss->xfer_xrun;
		} else {
			if (!vss->runtime_active || vss->preparing || vss->suspended ||
			    (!vss->prepared &&
			     !(virtsnd_pcm_pause_restart_enabled(vss) &&
			       vss->pause_restart_state ==
				VIRTSND_PCM_PAUSE_RESTART_RELEASED)))
				return SNDRV_PCM_POS_XRUN;
		}
		if (!paused_pointer) {
			xrun = vss->xfer_xrun;
			if (!xrun &&
			    virtsnd_pcm_capture_refresh_mode_locked(vss, &free_running))
				xrun = true;
			if (!xrun && !virtsnd_pcm_capture_counters_valid(vss))
				xrun = true;
			if (!xrun) {
				total = vss->capture_callback_snapshot_active ?
					vss->capture_callback_snapshot :
					vss->capture_copied_total;
				if (total < vss->capture_pointer_seen_total ||
				    total - vss->capture_pointer_seen_total >
					vss->buffer_bytes) {
					xrun = true;
				} else {
					/*
					 * A full ring has the old offset. Report its last
					 * period on the next observation, unless RESET owns
					 * this snapshot and will discard it.
					 */
					if (total - vss->capture_pointer_seen_total ==
					    vss->buffer_bytes && !vss->capture_reset_observing) {
						total -= snd_pcm_lib_period_bytes(substream);
						defer_work = true;
					}
					vss->capture_pointer_seen_total = total;
					hw_ptr = virtsnd_pcm_ring_offset(
						total, vss->buffer_bytes);
					virtsnd_pcm_capture_reset_pointer_locked(
						vss, substream, total);
				}
			}
			if (xrun) {
				vss->xfer_xrun = true;
				if (paused) {
					virtsnd_pcm_defer_paused_xrun(vss);
					paused_pointer = true;
					defer_work = true;
				} else {
					return SNDRV_PCM_POS_XRUN;
				}
			}
		}
	}
	if (defer_work)
		virtsnd_pcm_schedule_period_elapsed(vss);
	if (paused_pointer)
		return virtsnd_pcm_cached_pointer(runtime);
	return bytes_to_frames(runtime, hw_ptr);
}

struct virtsnd_pcm_transfer {
	struct snd_pcm_indirect indirect;
	int error;
};

/* Caller holds @vss->lock and the PCM stream lock. */
static int virtsnd_pcm_playback_ack_validate(struct virtio_pcm_substream *vss,
					     struct snd_pcm_runtime *runtime,
					     const struct snd_pcm_indirect *rec,
					     snd_pcm_uframes_t appl_ptr)
{
	snd_pcm_uframes_t appl_diff;
	snd_pcm_uframes_t signed_max;
	snd_pcm_uframes_t back;
	u64 buffer_bits;
	u64 appl_bits;
	size_t appl_bytes;
	s64 queued_bytes;
	s64 sw_ready_total;
	s64 total_bytes;
	s64 int_max;
	unsigned int hw_queue_size;

	if (!runtime->control || !runtime->boundary ||
	    appl_ptr >= runtime->boundary ||
	    rec->appl_ptr >= runtime->boundary)
		return -EPIPE;

	/* Keep the signed frame conversion used by frames_to_bytes() in range. */
	signed_max = (~(snd_pcm_uframes_t)0) >> 1;
	if (runtime->boundary > signed_max ||
	    runtime->buffer_size > signed_max || !runtime->frame_bits ||
	    check_mul_overflow((u64)runtime->buffer_size,
			       (u64)runtime->frame_bits, &buffer_bits) ||
	    buffer_bits > signed_max || buffer_bits % 8 ||
	    buffer_bits / 8 != vss->buffer_bytes)
		return -EPIPE;

	/* Match the indirect helper's appl_ptr boundary-wrap calculation. */
	if (appl_ptr >= rec->appl_ptr) {
		appl_diff = appl_ptr - rec->appl_ptr;
	} else {
		back = rec->appl_ptr - appl_ptr;
		if (back <= runtime->boundary / 2)
			return -EPIPE;
		appl_diff = runtime->boundary - back;
	}

	if (appl_diff > runtime->buffer_size)
		return -EPIPE;
	/* The indirect helper advances appl_ptr even if frames_to_bytes truncates. */
	if (!runtime->min_align || appl_diff % runtime->min_align)
		return -EBADFD;
	if (check_mul_overflow((u64)appl_diff,
			       (u64)runtime->frame_bits, &appl_bits) ||
	    appl_bits % 8)
		return -EPIPE;

	if (!rec->hw_buffer_size || !rec->sw_buffer_size ||
	    rec->hw_buffer_size != vss->buffer_bytes ||
	    rec->sw_buffer_size != vss->buffer_bytes || rec->hw_ready < 0 ||
	    rec->sw_ready < 0 || rec->hw_data >= rec->hw_buffer_size ||
	    rec->hw_io >= rec->hw_buffer_size ||
	    rec->sw_data >= rec->sw_buffer_size ||
	    rec->sw_io >= rec->sw_buffer_size ||
	    (unsigned int)rec->sw_ready > rec->sw_buffer_size)
		return -EPIPE;

	hw_queue_size = rec->hw_queue_size ? rec->hw_queue_size :
			rec->hw_buffer_size;
	if (!hw_queue_size || hw_queue_size > rec->hw_buffer_size ||
	    (unsigned int)rec->hw_ready > hw_queue_size)
		return -EPIPE;

	int_max = (int)(~0U >> 1);
	if (hw_queue_size > int_max || appl_bits / 8 > int_max)
		return -EPIPE;
	appl_bytes = frames_to_bytes(runtime, (snd_pcm_sframes_t)appl_diff);
	if (appl_bytes != (size_t)(appl_bits / 8) ||
	    check_add_overflow((s64)rec->sw_ready, (s64)appl_bytes,
			       &sw_ready_total) ||
	    sw_ready_total > int_max)
		return -EPIPE;

	/* hw_ready already excludes device completions accounted by the pointer. */
	if (check_add_overflow((s64)rec->hw_ready, (s64)rec->sw_ready,
			       &queued_bytes) ||
	    check_add_overflow(queued_bytes, (s64)appl_bytes, &total_bytes) ||
	    total_bytes > (s64)vss->buffer_bytes)
		return -EPIPE;

	return 0;
}

static void virtsnd_pcm_trans_copy(struct snd_pcm_substream *substream,
				   struct snd_pcm_indirect *rec, size_t bytes)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct virtsnd_pcm_transfer *transfer =
		container_of(rec, struct virtsnd_pcm_transfer, indirect);

	if (transfer->error)
		return;

	transfer->error = virtsnd_pcm_msg_send(vss, rec->sw_data, bytes);
}

/* Caller holds vss->lock. */
static void virtsnd_pcm_transfer_failed(struct virtio_pcm_substream *vss)
{
	vss->xfer_enabled = false;
	vss->stopped = true;
	vss->xfer_xrun = true;
	snd_pcm_request_sync_stop(vss->substream);
}

/* Caller holds vss->lock; a paused ACK must not trigger linked XRUN. */
static int virtsnd_pcm_ack_xrun_locked(struct virtio_pcm_substream *vss,
				       struct snd_pcm_runtime *runtime)
{
	vss->xfer_xrun = true;
	if (runtime->state == SNDRV_PCM_STATE_PAUSED) {
		vss->xfer_enabled = false;
		snd_pcm_request_sync_stop(vss->substream);
		virtsnd_pcm_schedule_period_elapsed(vss);
		return -EBADFD;
	}
	return -EPIPE;
}

static int virtsnd_pcm_pb_ack_locked(struct snd_pcm_substream *substream,
				     snd_pcm_uframes_t appl_ptr)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);
	struct virtsnd_pcm_transfer transfer = {};
	bool paused;
	int rc;

	scoped_guard(spinlock_irqsave, &queue->lock) {
		guard(spinlock)(&vss->lock);
		paused = runtime->state == SNDRV_PCM_STATE_PAUSED;
		if (vss->preparing)
			return -EBADFD;
		/* A latched XRUN must not re-arm sync_stop once teardown began. */
		if (vss->stopped && vss->xfer_xrun)
			return -EBADFD;
		if (vss->xfer_xrun) {
			rc = virtsnd_pcm_ack_xrun_locked(vss, runtime);
		} else {
			if (!vss->prepared || vss->stopped)
				return -EBADFD;
			transfer.indirect = vss->pcm_indirect;
			rc = virtsnd_pcm_playback_ack_validate(vss, runtime,
							       &transfer.indirect, appl_ptr);
			if (rc == -EBADFD)
				return -EBADFD;
			if (!rc)
				rc = snd_pcm_indirect_playback_transfer_appl_ptr(
					substream, &transfer.indirect,
					virtsnd_pcm_trans_copy, appl_ptr);
		}
		if (!rc)
			rc = transfer.error;
		if (rc) {
			if (paused)
				rc = virtsnd_pcm_ack_xrun_locked(vss, runtime);
			else
				virtsnd_pcm_transfer_failed(vss);
		} else {
			vss->pcm_indirect = transfer.indirect;
		}
	}
	if (rc) {
		dev_err(&vss->snd->vdev->dev,
			"SID %u: playback ACK transfer failed: %d\n",
			vss->sid, rc);
		/* ALSA treats -EPIPE as an XRUN in ACK and pointer paths. */
		return paused ? -EBADFD : -EPIPE;
	}

	return 0;
}

/* The caller holds the PCM lock, also used by DROP and state transitions. */
static int virtsnd_pcm_ack_state(struct snd_pcm_substream *substream)
{
	switch (substream->runtime->state) {
	case SNDRV_PCM_STATE_XRUN:
		return -EPIPE;
	case SNDRV_PCM_STATE_SUSPENDED:
		return -ESTRPIPE;
	case SNDRV_PCM_STATE_PREPARED:
	case SNDRV_PCM_STATE_RUNNING:
	case SNDRV_PCM_STATE_PAUSED:
	case SNDRV_PCM_STATE_DRAINING:
		return 0;
	default:
		return -EBADFD;
	}
}

/* The PCM lock serializes ACK with prepare's accounting reset. */
static int virtsnd_pcm_pb_ack(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	snd_pcm_uframes_t appl_ptr;
	int rc;

	rc = virtsnd_pcm_ack_state(substream);
	if (rc)
		return rc;
	if (snd_pcm_buffer_access_blocked(runtime)) {
		struct task_struct *reset_owner =
			READ_ONCE(vss->indirect_reset_owner);

		/* A linked XRUN can briefly release the RESET thread's PCM lock. */
		if (reset_owner)
			return reset_owner == current &&
				vss->playback_pointer_active ? 0 : -EBADFD;
		if (!vss->playback_pointer_active)
			return -EBADFD;
		/*
		 * Pointer accounting already consumed completed hardware bytes.
		 * Refill committed data without admitting a new application
		 * pointer while a buffer operation has closed ACK admission.
		 */
		appl_ptr = vss->pcm_indirect.appl_ptr;
	} else if (runtime->control) {
		appl_ptr = READ_ONCE(runtime->control->appl_ptr);
	} else {
		appl_ptr = 0;
	}
	return virtsnd_pcm_pb_ack_locked(substream, appl_ptr);
}

static int virtsnd_pcm_capture_ack(struct virtio_pcm_substream *vss,
					  struct snd_pcm_runtime *runtime)
{
	struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);
	int rc = 0;

	/*
	 * The RX callback holds the queue lock while draining completions.
	 * Account ALSA's read under the substream lock alone so completions later
	 * in that drain observe the newly released ring space.
	 */
	scoped_guard(spinlock_irqsave, &vss->lock) {
		snd_pcm_uframes_t appl_ptr;
		snd_pcm_uframes_t appl_diff;
		snd_pcm_sframes_t diff;
		size_t bytes;
		u64 outstanding;
		u64 next_acked_total;
		bool free_running;

		if (!vss->runtime_active || vss->preparing || !runtime || !runtime->control ||
		    !runtime->dma_area || vss->suspended)
			return -EBADFD;
		/* Preserve DRAINING tails only when no transfer XRUN is latched. */
		if (vss->stopped && vss->xfer_xrun)
			return -EBADFD;
		if (vss->xfer_xrun)
			return virtsnd_pcm_ack_xrun_locked(vss, runtime);
		if (!vss->prepared &&
		    !(runtime->state == SNDRV_PCM_STATE_PAUSED &&
		      virtsnd_pcm_pause_restart_enabled(vss) &&
		      vss->pause_restart_state == VIRTSND_PCM_PAUSE_RESTART_RELEASED))
			return -EBADFD;
		if (vss->stopped && runtime->state != SNDRV_PCM_STATE_DRAINING &&
		    !(runtime->state == SNDRV_PCM_STATE_PAUSED &&
		      virtsnd_pcm_pause_restart_enabled(vss) &&
		      vss->pause_restart_state == VIRTSND_PCM_PAUSE_RESTART_RELEASED))
			return -EBADFD;
		appl_ptr = runtime->control->appl_ptr;
		diff = appl_ptr - vss->pcm_indirect.appl_ptr;
		if (diff < -(snd_pcm_sframes_t)(runtime->boundary / 2))
			diff += runtime->boundary;
		if (diff < 0)
			return virtsnd_pcm_ack_xrun_locked(vss, runtime);
		appl_diff = diff;

		if (!runtime->min_align) {
			return -EBADFD;
		}
		if (appl_diff > runtime->buffer_size)
			return virtsnd_pcm_ack_xrun_locked(vss, runtime);
		if (appl_diff % runtime->min_align) {
			return -EBADFD;
		}
		rc = virtsnd_pcm_capture_refresh_mode_locked(vss,
							     &free_running);
		if (rc || !virtsnd_pcm_capture_counters_valid(vss))
			return virtsnd_pcm_ack_xrun_locked(vss, runtime);

		/* ACK includes any subperiod tail already copied to the ring. */
		bytes = frames_to_bytes(runtime, appl_diff);
		outstanding = vss->capture_copied_total -
			      vss->capture_acked_total;
		if ((!free_running && bytes > vss->capture_ready) ||
		    (free_running &&
		     (bytes > vss->buffer_bytes || bytes > outstanding)) ||
		    check_add_overflow(vss->capture_acked_total, (u64)bytes,
				       &next_acked_total) ||
		    next_acked_total > vss->capture_pointer_seen_total) {
			return virtsnd_pcm_ack_xrun_locked(vss, runtime);
		}

		vss->capture_acked_total = next_acked_total;
		if (!free_running)
			vss->capture_ready -= bytes;
		vss->pcm_indirect.appl_ptr += appl_diff;
		if (vss->pcm_indirect.appl_ptr >= runtime->boundary)
			vss->pcm_indirect.appl_ptr -= runtime->boundary;
	}

	/* Preserve the queue -> substream lock order while refilling requests. */
	scoped_guard(spinlock_irqsave, &queue->lock) {
		guard(spinlock)(&vss->lock);
		if (vss->runtime_active && vss->xfer_enabled &&
		    !vss->xfer_xrun) {
			rc = virtsnd_pcm_capture_send(vss);
			if (rc) {
				vss->xfer_xrun = true;
				if (runtime->state == SNDRV_PCM_STATE_PAUSED)
					virtsnd_pcm_ack_xrun_locked(vss, runtime);
				virtsnd_pcm_schedule_period_elapsed(vss);
			}
		}
	}

	if (rc)
		dev_warn_ratelimited(&vss->snd->vdev->dev,
				     "SID %u: failed to refill capture queue after ACK: %d\n",
				     vss->sid, rc);

	/* The ACK is committed; a refill failure is reported by the next XRUN. */
	return 0;
}

static int virtsnd_pcm_cp_ack_locked(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	int rc = virtsnd_pcm_capture_ack(vss, substream->runtime);

	if (rc == -EPIPE) {
		guard(spinlock_irqsave)(&vss->lock);
		virtsnd_pcm_transfer_failed(vss);
	}
	return rc;
}

/* The core buffer-access gate covers every member during linked prepare. */
static int virtsnd_pcm_cp_ack(struct snd_pcm_substream *substream)
{
	int rc;

	rc = virtsnd_pcm_ack_state(substream);
	if (rc)
		return rc;
	if (snd_pcm_buffer_access_blocked(substream->runtime))
		return -EBADFD;
	return virtsnd_pcm_cp_ack_locked(substream);
}

static int virtsnd_pcm_sync_stop(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	bool teardown_pending;

	guard(mutex)(&vss->lifecycle_lock);
	scoped_guard(pcm_stream_lock_irqsave, substream) {
		snd_pcm_state_t state = substream->runtime->state;

		/*
		 * Trigger holds the PCM lock through its control requests. Wait
		 * for it, then leave a replacement active generation alone.
		 * lifecycle_lock keeps prepare from replacing an inactive one
		 * until sync_stop_locked has finished its teardown.
		 */
		guard(spinlock_irqsave)(&vss->lock);
		teardown_pending = vss->prepared || vss->release_required ||
			vss->msg_count || vss->device_running || vss->stopped;
		if (state == SNDRV_PCM_STATE_RUNNING ||
		    state == SNDRV_PCM_STATE_PAUSED ||
		    state == SNDRV_PCM_STATE_PREPARED ||
		    state == SNDRV_PCM_STATE_DRAINING) {
			/* Core may consume this marker before a later inactive teardown. */
			if (teardown_pending)
				snd_pcm_request_sync_stop(substream);
			return 0;
		}
		if (vss->resetting) {
			snd_pcm_request_sync_stop(substream);
			return -ECANCELED;
		}

		/*
		 * A DROP can claim sync_stop before PREPARE and reach this
		 * lock after the new device PREPARE. The core still shows
		 * the old state until its prepare action commits. A healthy
		 * prepared device has no pending stop to synchronize.
		 * OPEN and DISCONNECTED still clean up any remaining device
		 * state during reopen and removal.
		 */
		if (state != SNDRV_PCM_STATE_OPEN &&
		    state != SNDRV_PCM_STATE_DISCONNECTED &&
		    vss->prepared && !vss->stopped && !vss->suspended &&
		    !vss->device_running && !vss->control_uncertain &&
		    !vss->xfer_xrun)
			return 0;
	}
	return virtsnd_pcm_sync_stop_locked(substream);
}

static void virtsnd_pcm_capture_reset_error(struct virtio_pcm_substream *vss,
					    struct snd_pcm_runtime *runtime)
{
	size_t position = frames_to_bytes(runtime, runtime->status->hw_ptr);
	size_t period = snd_pcm_lib_period_bytes(vss->substream);

	vss->pcm_indirect.appl_ptr = runtime->status->hw_ptr;
	vss->pcm_indirect.sw_ready = 0;
	vss->hw_ptr = position;
	vss->capture_copied_total = position;
	vss->capture_acked_total = position;
	vss->capture_pointer_seen_total = position;
	vss->capture_ready = 0;
	vss->capture_notified_periods = period ? position / period : 0;
	vss->capture_callback_snapshot_active = false;
	if (vss->xfer_xrun) {
		virtsnd_pcm_transfer_failed(vss);
		virtsnd_pcm_schedule_period_elapsed(vss);
	}
}

/* The core holds the stream lock through the matching appl_ptr reset. */
static int virtsnd_pcm_reset(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);
	size_t position;
	size_t period;
	int rc;

	/* Reclaim RX space atomically with the pointer observation. */
	scoped_guard(spinlock_irqsave, &vss->lock)
		vss->capture_reset_observing = true;
	rc = snd_pcm_lib_reset(substream);
	scoped_guard(spinlock_irqsave, &vss->lock)
		vss->capture_reset_observing = false;
	if (rc)
		return rc;

	guard(spinlock_irqsave)(&queue->lock);
	guard(spinlock)(&vss->lock);
	if (vss->resetting || vss->xfer_xrun) {
		virtsnd_pcm_capture_reset_error(vss, runtime);
		return 0;
	}
	if (snd_pcm_running(substream)) {
		/* Keep completions arriving after the core's pointer observation. */
		vss->capture_acked_total = vss->capture_pointer_seen_total;
		vss->capture_ready = vss->capture_free_running ? 0 :
			vss->capture_copied_total - vss->capture_acked_total;
	} else if (runtime->state == SNDRV_PCM_STATE_PAUSED) {
		virtsnd_pcm_capture_discard_completed(vss);
		/* Rebase paused RESET at the last sample actually committed. */
		position = virtsnd_pcm_ring_offset(vss->capture_copied_total,
						 vss->buffer_bytes);
		runtime->status->hw_ptr = bytes_to_frames(runtime, position);
		vss->hw_ptr = position;
		vss->capture_acked_total = vss->capture_copied_total;
		vss->capture_pointer_seen_total = vss->capture_copied_total;
		vss->capture_ready = 0;
		period = snd_pcm_lib_period_bytes(substream);
		vss->capture_notified_periods = period ?
			div64_ul(vss->capture_copied_total, period) : 0;
	} else {
		virtsnd_pcm_capture_discard_completed(vss);
		position = frames_to_bytes(runtime, runtime->status->hw_ptr);
		vss->hw_ptr = position;
		period = snd_pcm_lib_period_bytes(substream);
		vss->capture_copied_total = position;
		vss->capture_acked_total = position;
		vss->capture_pointer_seen_total = position;
		vss->capture_ready = 0;
		vss->capture_notified_periods = period ? position / period : 0;
	}
	vss->capture_callback_snapshot = 0;
	vss->capture_callback_snapshot_active = false;
	vss->pcm_indirect.appl_ptr = runtime->status->hw_ptr;
	if (snd_pcm_running(substream) && vss->xfer_enabled && vss->prepared) {
		rc = virtsnd_pcm_capture_send(vss);
		if (rc) {
			vss->xfer_xrun = true;
			virtsnd_pcm_schedule_period_elapsed(vss);
		}
	}
	/* Complete the matching core pointer rebase before reporting XRUN. */
	return 0;
}

/* RESET can discard partial fills only after the transport returns ownership. */
static int virtsnd_pcm_playback_reset(struct snd_pcm_substream *substream)
{
	struct virtio_pcm_substream *vss = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);
	size_t position;
	int rc;

	/* The PCM lock excludes new ACK submissions through the entire reset. */
	scoped_guard(spinlock_irqsave, &queue->lock) {
		guard(spinlock)(&vss->lock);
		if (vss->msg_count)
			return -EBUSY;
		vss->playback_latency_bytes = 0;
		runtime->delay = 0;
	}
	WRITE_ONCE(vss->indirect_reset_owner, current);
	rc = snd_pcm_lib_reset(substream);
	WRITE_ONCE(vss->indirect_reset_owner, NULL);
	if (rc)
		return rc;
	guard(spinlock_irqsave)(&queue->lock);
	guard(spinlock)(&vss->lock);
	position = frames_to_bytes(runtime, runtime->status->hw_ptr) %
		   vss->buffer_bytes;
	vss->playback_pending_bytes = 0;
	vss->playback_period_pending = false;
	vss->pcm_indirect.hw_io = position;
	vss->pcm_indirect.hw_data = position;
	vss->pcm_indirect.sw_io = position;
	vss->pcm_indirect.sw_data = position;
	vss->pcm_indirect.hw_ready = 0;
	vss->pcm_indirect.sw_ready = 0;
	vss->pcm_indirect.appl_ptr = runtime->status->hw_ptr;
	virtsnd_pcm_msg_reset(vss);
	return 0;
}

/* PCM substream operators map. */
const struct snd_pcm_ops virtsnd_pcm_ops[] = {
	{
		.open = virtsnd_pcm_open,
		.close = virtsnd_pcm_close,
		.ioctl = snd_pcm_lib_ioctl,
		.hw_params = virtsnd_pcm_hw_params,
		.hw_free = virtsnd_pcm_hw_free,
		.prepare = virtsnd_pcm_prepare,
		.trigger = virtsnd_pcm_trigger,
		.sync_stop = virtsnd_pcm_sync_stop,
		.pointer = virtsnd_pcm_pb_pointer,
		.ack = virtsnd_pcm_pb_ack,
		.reset = virtsnd_pcm_playback_reset,
	},
	{
		.open = virtsnd_pcm_open,
		.close = virtsnd_pcm_close,
		.ioctl = snd_pcm_lib_ioctl,
		.hw_params = virtsnd_pcm_hw_params,
		.hw_free = virtsnd_pcm_hw_free,
		.prepare = virtsnd_pcm_prepare,
		.trigger = virtsnd_pcm_trigger,
		.sync_stop = virtsnd_pcm_sync_stop,
		.pointer = virtsnd_pcm_cp_pointer,
		.ack = virtsnd_pcm_cp_ack,
		.reset = virtsnd_pcm_reset,
	},
};
