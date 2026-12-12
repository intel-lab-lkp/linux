/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * virtio-snd: Virtio sound device
 * Copyright (C) 2021 OpenSynergy GmbH
 */
#ifndef VIRTIO_SND_PCM_H
#define VIRTIO_SND_PCM_H

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/math64.h>
#include <linux/virtio_config.h>
#include <linux/workqueue.h>
#include <sound/pcm.h>
#include <sound/pcm-indirect.h>

struct virtio_pcm;
struct virtio_pcm_msg;
struct page;
struct task_struct;

enum virtio_pcm_pause_restart_state {
	VIRTSND_PCM_PAUSE_RESTART_NONE,
	VIRTSND_PCM_PAUSE_RESTART_CONFIGURED,
	VIRTSND_PCM_PAUSE_RESTART_SET_PARAMS_SUBMITTED,
	VIRTSND_PCM_PAUSE_RESTART_PREPARE_SUBMITTED,
	VIRTSND_PCM_PAUSE_RESTART_PREPARED,
	VIRTSND_PCM_PAUSE_RESTART_START_SUBMITTED,
	VIRTSND_PCM_PAUSE_RESTART_RUNNING,
	VIRTSND_PCM_PAUSE_RESTART_STOP_SUBMITTED,
	VIRTSND_PCM_PAUSE_RESTART_STOPPED,
	VIRTSND_PCM_PAUSE_RESTART_RELEASE_SUBMITTED,
	VIRTSND_PCM_PAUSE_RESTART_RELEASE_SENT,
	VIRTSND_PCM_PAUSE_RESTART_RELEASED,
	VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED,
};

/**
 * struct virtio_pcm_substream - VirtIO PCM substream.
 * @snd: VirtIO sound device.
 * @nid: Function group node identifier.
 * @sid: Stream identifier.
 * @direction: Stream data flow direction (SNDRV_PCM_STREAM_XXX).
 * @features: Stream VirtIO feature bit map (1 << VIRTIO_SND_PCM_F_XXX).
 * @substream: Kernel ALSA substream.
 * @pcm_indirect: Kernel indirect pcm structure.
 * @hw: Kernel ALSA substream hardware descriptor.
 * @elapsed_period: Kernel work to handle the elapsed period state.
 * @lifecycle_lock: Serializes prepare with synchronous release, outside trigger.
 * @period_work_quiesced: Teardown owns a work disable, protected by @lifecycle_lock.
 * @resetting: Device queues are unavailable until restore completes.
 * @reset_epoch: Invalidates control replies from before device reset.
 * @lock: Spinlock that protects fields shared by interrupt handlers and
 *        substream operators, including @stopped.
 * @buffer_bytes: Current buffer size in bytes.
 * @hw_ptr: Capture hardware pointer in bytes [0 ... buffer_bytes).
 * @playback_period_pending: A TX completion still needs a period notification.
 * @playback_pending_bytes: Completed playback bytes not yet reported to ALSA.
 * @playback_latency_bytes: Device delay cached independently of the ALSA runtime.
 * @capture_ready: Managed-mode bytes copied but not yet acknowledged by ALSA;
 *                 always zero in free-running mode.
 * @capture_boundary: ALSA boundary captured for this prepared epoch.
 * @capture_copied_total: Monotonic bytes copied into the capture ring.
 * @capture_acked_total: Monotonic bytes acknowledged by the capture client.
 * @capture_pointer_seen_total: Last capture position sampled by ALSA.
 * @capture_submit_sequence: Next sequence assigned to a capture RX request.
 * @capture_commit_sequence: Next capture request sequence allowed to append.
 * @capture_refill_entry: Pending refill entry on the shared RX queue.
 * @capture_quiet_sequence: Requests below this sequence were queued before a
 *                          STOP or PAUSE and may complete without audio.
 * @capture_notified_periods: Highest full-period boundary reserved for notify.
 * @capture_callback_snapshot: Capture position fixed for the period callback.
 * @capture_callback_snapshot_active: The callback must use its fixed position.
 * @runtime_active: ALSA capture runtime buffer may be accessed by completions.
 * @capture_stopping: A STOP or PAUSE is draining requests already in flight.
 * @capture_started: Non-empty data arrived from the current START generation.
 * @capture_empty: Consecutive empty startup completions.
 * @capture_free_running: Cached staged-capture policy, protected by @lock.
 * @xfer_enabled: Data transfer state (0 - off, 1 - on).
 * @xfer_xrun: Data underflow/overflow state (0 - no xrun, 1 - xrun).
 * @stopped: True if the substream is stopped and must be released on the device
 *           side; protected by @lock.
 * @prepared: Device PREPARE succeeded; protected by @lock.
 * @preparing: ACK gate during driver prepare and teardown; protected by @lock.
 * @device_running: Native START succeeded without a subsequent successful STOP.
 * @release_required: Successful PREPARE still needs a successful RELEASE.
 * @control_uncertain: A native control result is not yet known; no further
 *                     PCM control request is sent until it is.
 * @control_late: Timed-out native control requests still owned by the device.
 *                Their replies settle the device state.
 * @control_deadline: End of the shared late-reply wait window; protected by
 *                    @lock.
 * @capture_reset_observing: Reclaim staged samples during RESET pointer capture.
 * @indirect_reset_owner: Task observing the playback pointer during RESET.
 *                        Protected by the PCM stream lock; RESET may briefly
 *                        release that lock during linked XRUN handling.
 * @playback_pointer_active: Internal playback ACK context; protected by the
 *                           PCM stream lock.
 * @suspended: True if the substream is suspended and must be reconfigured on
 *             the device side at resume.
 * @pause_restart_state: Device-side state for opt-in pause compatibility.
 * @msgs: Allocated I/O messages.
 * @nmsgs: Number of allocated I/O messages.
 * @msg_count: Number of pending I/O messages in the virtqueue.
 * @dma_pages: Pages backing DMA messages, retained until messages are freed.
 * @ndma_pages: Number of retained pages.
 * @msg_empty: Notify when msg_count is zero.
 * @control_wait: Notify when native control state becomes known.
 */
struct virtio_pcm_substream {
	struct virtio_snd *snd;
	u32 nid;
	u32 sid;
	u32 direction;
	u32 features;
	struct snd_pcm_substream *substream;
	struct snd_pcm_indirect pcm_indirect;
	struct snd_pcm_hardware hw;
	struct work_struct elapsed_period;
	spinlock_t lock;
	struct mutex lifecycle_lock;
	bool period_work_quiesced;
	u64 reset_epoch;
	bool resetting;
	size_t buffer_bytes;
	size_t hw_ptr;
	size_t playback_pending_bytes;
	bool playback_period_pending;
	u32 playback_latency_bytes;
	size_t capture_ready;
	snd_pcm_uframes_t capture_boundary;
	u64 capture_copied_total;
	u64 capture_acked_total;
	u64 capture_pointer_seen_total;
	u64 capture_submit_sequence;
	u64 capture_commit_sequence;
	struct list_head capture_refill_entry;
	u64 capture_quiet_sequence;
	u64 capture_notified_periods;
	u64 capture_callback_snapshot;
	bool capture_callback_snapshot_active;
	bool runtime_active;
	bool capture_stopping;
	bool capture_started;
	bool capture_free_running;
	unsigned int capture_empty;
	bool xfer_enabled;
	bool xfer_xrun;
	bool stopped;
	bool prepared;
	bool preparing;
	/* Native control state, protected by lock. */
	bool device_running;
	bool release_required;
	bool control_uncertain;
	unsigned int control_late;
	u64 control_deadline;
	bool capture_reset_observing;
	struct task_struct *indirect_reset_owner;
	bool playback_pointer_active;
	bool suspended;
	enum virtio_pcm_pause_restart_state pause_restart_state;
	struct virtio_pcm_msg **msgs;
	unsigned int nmsgs;
	unsigned int msg_count;
	struct page **dma_pages;
	unsigned int ndma_pages;
	wait_queue_head_t msg_empty;
	wait_queue_head_t control_wait;
};

/* Caller holds the PCM stream lock and vss->lock. */
static inline void
virtsnd_pcm_defer_paused_xrun(struct virtio_pcm_substream *vss)
{
	struct snd_pcm_runtime *runtime = vss->substream->runtime;

	lockdep_assert_held(&vss->lock);
	if (!runtime || runtime->state != SNDRV_PCM_STATE_PAUSED)
		return;

	/* Publish the XRUN after resume, when ALSA can stop the whole group. */
	vss->xfer_enabled = false;
	snd_pcm_request_sync_stop(vss->substream);
}

/* Queue capture notifications on the high-priority workqueue. */
static inline bool
virtsnd_pcm_schedule_period_elapsed(struct virtio_pcm_substream *vss)
{
	return schedule_work(&vss->elapsed_period);
}

/* Caller holds the PCM stream lock so RESET cannot rebase these cursors. */
static inline bool
virtsnd_pcm_playback_progress_pending(struct virtio_pcm_substream *vss)
{
	guard(spinlock_irqsave)(&vss->lock);
	return vss->xfer_xrun || vss->playback_period_pending ||
	       vss->playback_pending_bytes;
}

/*
 * ALSA may observe a subperiod tail before its period callback. Keep actual
 * unread occupancy separate from pointer observations and notification state;
 * free-running streams account occupancy from monotonic totals instead.
 */
static inline size_t virtsnd_pcm_ring_offset(u64 total, size_t size)
{
	u64 remainder;

	div64_u64_rem(total, size, &remainder);
	return remainder;
}

static inline bool
virtsnd_pcm_capture_counters_valid(const struct virtio_pcm_substream *vss)
{
	u64 outstanding;

	if (!vss->buffer_bytes ||
	    vss->capture_copied_total < vss->capture_acked_total ||
	    vss->capture_pointer_seen_total > vss->capture_copied_total ||
	    vss->hw_ptr != virtsnd_pcm_ring_offset(vss->capture_copied_total, vss->buffer_bytes) ||
	    (vss->capture_callback_snapshot_active &&
	     (vss->capture_callback_snapshot < vss->capture_pointer_seen_total ||
	      vss->capture_callback_snapshot > vss->capture_copied_total)))
		return false;

	if (vss->capture_free_running)
		return !vss->capture_ready;

	outstanding = vss->capture_copied_total - vss->capture_acked_total;
	return outstanding == (u64)vss->capture_ready &&
	       vss->capture_ready <= vss->buffer_bytes;
}

/**
 * struct virtio_pcm_stream - VirtIO PCM stream.
 * @substreams: VirtIO substreams belonging to the stream.
 * @nsubstreams: Number of substreams.
 * @chmaps: Kernel channel maps belonging to the stream.
 * @nchmaps: Number of channel maps.
 */
struct virtio_pcm_stream {
	struct virtio_pcm_substream **substreams;
	u32 nsubstreams;
	struct snd_pcm_chmap_elem *chmaps;
	u32 nchmaps;
};

/**
 * struct virtio_pcm - VirtIO PCM device.
 * @list: VirtIO PCM list entry.
 * @nid: Function group node identifier.
 * @pcm: Kernel PCM device.
 * @streams: VirtIO PCM streams (playback and capture).
 */
struct virtio_pcm {
	struct list_head list;
	u32 nid;
	struct snd_pcm *pcm;
	struct virtio_pcm_stream streams[SNDRV_PCM_STREAM_LAST + 1];
};

extern const struct snd_pcm_ops virtsnd_pcm_ops[];

extern bool virtsnd_capture_packed_status;

int virtsnd_pcm_validate(struct virtio_device *vdev);

int virtsnd_pcm_parse_cfg(struct virtio_snd *snd);

int virtsnd_pcm_build_devs(struct virtio_snd *snd);

void virtsnd_pcm_event(struct virtio_snd *snd, struct virtio_snd_event *event);

void virtsnd_pcm_tx_notify_cb(struct virtqueue *vqueue);

void virtsnd_pcm_rx_notify_cb(struct virtqueue *vqueue);

struct virtio_pcm *virtsnd_pcm_find(struct virtio_snd *snd, u32 nid);

struct virtio_pcm *virtsnd_pcm_find_or_create(struct virtio_snd *snd, u32 nid);

struct virtio_snd_msg *
virtsnd_pcm_ctl_msg_alloc(struct virtio_pcm_substream *vss,
			  unsigned int command, gfp_t gfp, u64 epoch);

bool virtsnd_pcm_ctl_defer_locked(struct virtio_pcm_substream *vss, u64 epoch);

void virtsnd_pcm_ctl_settle_locked(struct virtio_pcm_substream *vss, u64 epoch,
				   u32 command, int status);

int virtsnd_pcm_msg_alloc(struct virtio_pcm_substream *vss,
			  unsigned int periods, unsigned int period_bytes);

int virtsnd_pcm_capture_send(struct virtio_pcm_substream *vss);
void virtsnd_pcm_capture_refill(struct virtio_pcm_substream *vss);

void virtsnd_pcm_capture_discard_completed(struct virtio_pcm_substream *vss);

int virtsnd_pcm_capture_refresh_mode_locked(struct virtio_pcm_substream *vss,
					    bool *free_running);

void virtsnd_pcm_msg_free(struct virtio_pcm_substream *vss);

void virtsnd_pcm_msg_reset(struct virtio_pcm_substream *vss);

void virtsnd_pcm_msg_cancel(struct virtio_pcm_msg *msg);

int virtsnd_pcm_msg_send(struct virtio_pcm_substream *vss, unsigned long offset,
			 unsigned long bytes);

unsigned int virtsnd_pcm_msg_pending_num(struct virtio_pcm_substream *vss);

#endif /* VIRTIO_SND_PCM_H */
