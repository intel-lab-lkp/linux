// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *   ALSA driver for Reloop Jockey 3 devices
 *
 *   Copyright (c) 2026 by Frank van de Pol <fvdpol@gmail.com>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/types.h>
#include <linux/atomic.h>
#include <linux/module.h>
#include <linux/usb.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/bitops.h>
#include <linux/log2.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/cleanup.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/rawmidi.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include "ploytec_proto.h"
#include "ploytec_codec.h"
#include "ploytec_midi.h"

#define RELOOP_VENDOR_ID         0x200c
#define RELOOP_JOCKEY3_ME_PID    0x1019
#define RELOOP_JOCKEY3_REMIX_PID 0x1037

enum { JOCKEY3_ME, JOCKEY3_REMIX };
#define CARD_NAME "Reloop Jockey 3"

/* Human-readable edition name for a usb_device_id.driver_info value. */
static const char *jockey3_model_name(int model)
{
	switch (model) {
	case JOCKEY3_ME:
		return "Master Edition";
	case JOCKEY3_REMIX:
		return "Remix";
	default:
		return "Unknown";
	}
}

static int index[SNDRV_CARDS] = SNDRV_DEFAULT_IDX;
static char *id[SNDRV_CARDS] = SNDRV_DEFAULT_STR;
static bool enable[SNDRV_CARDS] = SNDRV_DEFAULT_ENABLE_PNP;

module_param_array(index, int, NULL, 0444);
MODULE_PARM_DESC(index, "Index value for " CARD_NAME " soundcard.");
module_param_array(id, charp, NULL, 0444);
MODULE_PARM_DESC(id, "ID string for " CARD_NAME " soundcard.");
module_param_array(enable, bool, NULL, 0444);
MODULE_PARM_DESC(enable, "Enable " CARD_NAME " soundcard.");

/**
 * DOC: Reverse-engineering references
 *
 * Comments below cite documents by paths beginning "re/". Those are the
 * reverse-engineering notes this driver was derived from -- USB protocol
 * analysis, vendor trace comparisons and the experiments behind several of the
 * timing constants. They are not part of the kernel tree: they live in the
 * driver's development repository, linked from its MAINTAINERS entry.
 */

/**
 * DOC: Device model
 *
 * The Reloop Jockey 3 presents two USB interfaces and speaks a proprietary
 * Ploytec protocol rather than USB Audio Class. Interface 0 is claimed by
 * probe(); interface 1 is claimed explicitly, as it owns the capture endpoint.
 * Three bulk endpoints carry everything:
 *
 * - EP 0x05 OUT: PCM playback, with the MIDI OUT byte stream multiplexed into
 *   a reserved slot of every packet (see PLOYTEC_MIDI_OUT_OFFSET)
 * - EP 0x86 IN:  PCM capture
 * - EP 0x83 IN:  MIDI input
 *
 * Audio is not sample-interleaved but bit-plane interleaved; see
 * ploytec_codec.c for the wire format and the encode/decode implementations.
 *
 * URBs run free for the lifetime of the device rather than being started and
 * stopped around PCM use: the playback stream must keep flowing because it
 * carries MIDI OUT, and the device expects a continuous packet stream. The PCM
 * callbacks therefore only toggle whether a URB's payload is filled from (or
 * copied to) an ALSA buffer.
 *
 * A sample-rate change requires tearing the URBs down, reprogramming the
 * device over EP0, and starting them again; see jockey3_pcm_apply_params().
 *
 * For the same reason a direction that stops completing URBs is a fault
 * whenever it happens. jockey3_stall_work() looks for that once a second and
 * reports it. It does not try to bring the device back.
 */

/**
 * DOC: Resource lifetime
 *
 * The card is created with snd_card_new(), not snd_devm_card_new(), and
 * released by jockey3_disconnect() with snd_card_free_when_closed(). A managed
 * card would instead be freed from the devres unwind inside
 * usb_unbind_interface(), where snd_card_free() blocks until userspace has
 * closed every file descriptor on the card -- on an unplug that unwind runs on
 * the USB hub work queue, so a single process sitting on a PCM fd would stall
 * hotplug for the whole hub. Every other USB sound driver in the tree avoids
 * that the same way.
 *
 * That splits teardown in two, and the split is the thing to keep straight:
 *
 * - jockey3_disconnect(), for whichever interface goes first, does everything
 *   that must happen while the device is still there: latch
 *   JOCKEY3_FLAG_DISCONNECTED, kill the URBs, release the other interface, and
 *   hand the card to snd_card_free_when_closed().
 *
 * - jockey3_card_free(), reached through card->private_free once the last file
 *   descriptor is closed, frees the buffers and URBs, destroys rate_mutex and
 *   gives the card slot back. It runs arbitrarily long after the disconnect
 *   and must attempt no USB operation, though the objects themselves stay
 *   referenced until it returns; see jockey3_free_resources().
 *
 * struct jockey3_chip lives in card->private_data, so it is freed with the
 * card and outlives the USB binding -- which is what makes it safe for an ALSA
 * callback that is still in flight during an unplug to keep dereferencing it.
 * Such a callback finds JOCKEY3_FLAG_DISCONNECTED set and returns -ENODEV.
 *
 * probe's error path performs the disconnect half by hand and ends the same
 * way, with snd_card_free_when_closed(): a failing snd_card_register() may
 * already have created the device nodes, so userspace can be holding the card
 * open even there.
 */

/**
 * DOC: Locking
 *
 * The lock hierarchy is::
 *
 *     rate_mutex                     process context only, outermost
 *       |- playback.lock             IRQ-safe
 *       |- capture.lock              IRQ-safe
 *       `- midi_lock                 IRQ-safe
 *
 * The three spinlocks are never nested inside one another; anything that needs
 * more than one takes them in sequence, not nested. They are the innermost
 * locks of this driver, but not leaves: URBs are submitted under them, which
 * takes locks of the host controller driver, and midi_lock is held across calls
 * into the rawmidi core. rate_mutex is never taken from atomic context.
 *
 * rate_mutex covers the hardware rate and every stop and start of the URB
 * rings once the card is registered. jockey3_pcm_hw_params() takes the USB
 * device lock outside it, but only by polling for it; see there.
 *
 * jockey3_stall_work() takes the stream spinlocks and the ALSA stream lock but
 * never rate_mutex, which is what lets jockey3_stop_urbs() wait for it with
 * the mutex held.
 *
 * Against the ALSA core the order is::
 *
 *     snd_pcm_stream_lock  ->  playback.lock / capture.lock
 *
 * which is why the URB completion handlers drop their stream spinlock before
 * calling snd_pcm_period_elapsed() or snd_pcm_stop_xrun(); both take the
 * stream lock, and taking it while holding ours would invert the order.
 *
 * .trigger and .pointer are called by the core with the stream lock held and
 * interrupts disabled, so neither may sleep.
 */

#define JOCKEY3_N_URBS 8

/*
 * Maximum Ploytec packets per URB ("N"), per direction. Several packets are
 * coalesced into one USB bulk transfer to cut the completion-interrupt rate
 * (rationale and measurements in re/streaming_overhead.md).
 *
 * The live N is not fixed: jockey3_pcm_hw_params() picks it per stream open,
 * per direction, as the largest power of two that fits the requested period
 * size, and stores it in struct jockey3_pcm_urb_stream's @n_pkts.
 * These two values are only the *ceiling* on that choice, and the width the
 * URB transfer buffers are allocated at (JOCKEY3_*_XFER_SIZE) -- which is why
 * the ceiling has to be a compile-time constant. Two separate constants, not
 * one, so the ceiling can be tuned per direction if the firmware ever turns
 * out to accept coalescing on one direction but not the other.
 *
 * Changing the live N never reallocates or tears down the URB ring: only
 * urb->transfer_buffer_length varies. PLOYTEC_PKT_SIZE (512) is exactly the
 * USB high-speed bulk max-packet size, so an N x 512 B transfer is
 * indistinguishable on the wire from N separate 512 B ones; the firmware
 * cannot tell the two apart. The buffers stay allocated JOCKEY3_*_XFER_SIZE
 * wide regardless of the N in use.
 *
 * A live N of 1 in both directions is the plain stream of one packet per URB:
 * every packet loop below is keyed off the live @n_pkts.
 */
#define JOCKEY3_PLAYBACK_N	8
#define JOCKEY3_CAPTURE_N	8

#define JOCKEY3_PLAYBACK_XFER_SIZE	(JOCKEY3_PLAYBACK_N * PLOYTEC_PKT_SIZE)
#define JOCKEY3_CAPTURE_XFER_SIZE	(JOCKEY3_CAPTURE_N * PLOYTEC_PKT_SIZE)

/* Consecutive URB transport errors tolerated before a direction is given up on */
#define JOCKEY3_MAX_URB_ERRORS 8

/* How often jockey3_stall_work() checks that each direction completed URBs */
#define JOCKEY3_STALL_POLL_MS 1000

/**
 * struct jockey3_pcm_urb_stream - per-direction PCM streaming state
 * @substream: the open ALSA substream, or NULL; @lock
 * @anchor: anchor holding the submitted URBs, for stop/kill
 * @urbs: the URB ring
 * @bufs: transfer buffer for each URB, allocated at the maximum N; @n_pkts,
 *	not this width, governs how many bytes an URB actually transfers
 * @urbs_in_flight: number of submitted URBs; diagnostic, must reach 0 after a stop
 * @lock: protects the fields marked "@lock" below; IRQ-safe
 * @dma_off: byte offset into runtime->dma_area, i.e. the hardware pointer; @lock
 * @period_off: bytes accumulated towards the current period; @lock
 * @running: stream is triggered and its payload should be filled; @lock
 * @rate_committed: this direction has had a rate accepted by
 *	jockey3_pcm_hw_params() and not yet released by jockey3_pcm_hw_free();
 *	@lock. See jockey3_peer_holds_rate() for why the rate interlock
 *	keys off this rather than off @running or off @substream.
 * @callbacks_active: number of URB completions currently inside the "safe zone"
 *	where they may still touch @substream or runtime->dma_area; @lock. The
 *	last one out wakes @drain_wait. A count rather than a flag because there
 *	are JOCKEY3_N_URBS URBs per direction and their completions can overlap
 *	on SMP.
 * @drain_wait: waited on by jockey3_pcm_sync_stop() until @callbacks_active is 0
 * @stopping: set by jockey3_stop_urbs() before the anchor is killed, cleared by
 *	jockey3_start_urbs(); @lock. Tested by the completion handler inside the
 *	same critical section that anchors and resubmits, so a callback can never
 *	re-anchor a URB after the kill has drained the anchor.
 * @consec_errors: consecutive URB transport errors; @lock. Reset by a
 *	successful completion while below JOCKEY3_MAX_URB_ERRORS, and by
 *	jockey3_start_urbs(). Once it reaches the limit the direction has given
 *	up: no URB of it is resubmitted, successful or not, until the next start.
 * @completions: URBs completed with data; @lock. Wraps, and is only ever
 *	compared with @completions_seen.
 * @completions_seen: @completions at the last jockey3_stall_work() tick, or at
 *	the last jockey3_start_urbs(); @lock
 * @stalled: no data is moving; @lock. Set when the last tick found no
 *	completion since the one before, or when @consec_errors reaches its
 *	limit. Cleared by a tick that finds one, and by jockey3_start_urbs().
 *	jockey3_pcm_prepare() and TRIGGER_START fail while it is set.
 * @n_pkts: Ploytec packets per URB ("N") the next resubmission will carry, a
 *	power of two up to 8; @lock. Set by jockey3_pcm_hw_params() from the
 *	period size and reset to the default by jockey3_pcm_close(), so an idle
 *	direction never runs at a stale N. Each URB picks the value up at its
 *	next resubmission; see JOCKEY3_PLAYBACK_N.
 */
struct jockey3_pcm_urb_stream {
	struct snd_pcm_substream *substream;
	struct usb_anchor anchor;
	struct urb *urbs[JOCKEY3_N_URBS];
	unsigned char *bufs[JOCKEY3_N_URBS];
	atomic_t urbs_in_flight;
	spinlock_t lock;	/* protects this stream's state; IRQ-safe */
	unsigned int dma_off;
	unsigned int period_off;
	bool running;
	bool rate_committed;
	unsigned int callbacks_active;
	wait_queue_head_t drain_wait;
	bool stopping;
	unsigned int consec_errors;
	unsigned int completions;
	unsigned int completions_seen;
	bool stalled;
	u8 n_pkts;
};

/**
 * struct jockey3_chip - per-device driver state
 * @card: the ALSA card; read-only after probe
 * @dev: the USB device; read-only after probe. Referenced for the chip's
 *	lifetime, as @intf0 and @intf1 are, because the card can outlive the
 *	unbind and usb_disconnect() would otherwise free them underneath an ALSA
 *	entry point. Released by jockey3_free_resources().
 * @intf0: interface 0, which the driver is bound to; read-only after probe
 * @intf1: interface 1, claimed explicitly because it owns EP 0x86
 * @pcm: the PCM device; read-only after probe
 * @rmidi: the rawmidi device; read-only after probe
 * @rate_mutex: serializes sample-rate changes and the URB stop/start that goes
 *	with them; process context only, outermost lock
 * @flags: JOCKEY3_FLAG_* bits, atomic bitops
 * @current_rate: sample rate the hardware is programmed to, or is to be
 *	programmed to while @rate_valid is clear; @rate_mutex
 * @rate_valid: the hardware was programmed to @current_rate and the URBs were
 *	started after it, with no error in either; @rate_mutex. While clear, the
 *	next jockey3_pcm_hw_params() programs the rate even if it matches.
 * @dev_idx: card slot held in jockey3_devices_used
 * @stall_work: checks once a second that both directions complete URBs; see
 *	jockey3_stall_work(). Scheduled by jockey3_start_urbs() and cancelled by
 *	jockey3_stop_urbs(), so it runs exactly while the URBs are meant to flow.
 * @midi_in_substream: open MIDI IN substream, or NULL; @midi_lock
 * @midi_out_substream: open MIDI OUT substream, or NULL; @midi_lock
 * @midi_in_urb: the single MIDI IN URB; not anchored, killed directly
 * @midi_in_buf: transfer buffer for @midi_in_urb
 * @midi_lock: protects the MIDI fields; IRQ-safe
 * @midi_out_acc: accumulator for the MIDI OUT rate limiter; @midi_lock
 * @midi_rate_divisor: current_rate / PLOYTEC_PLAYBACK_FRAMES; @midi_lock. See
 *	jockey3_set_current_rate().
 * @midi_state: Running Status expander state; @midi_lock
 * @midi_stopping: see jockey3_pcm_urb_stream.stopping; @midi_lock
 * @midi_consec_errors: consecutive MIDI IN URB errors; @midi_lock
 * @playback: playback streaming state
 * @capture: capture streaming state
 */
struct jockey3_chip {
	struct snd_card *card;
	struct usb_device *dev;
	struct usb_interface *intf0;
	struct usb_interface *intf1;
	struct snd_pcm *pcm;
	struct snd_rawmidi *rmidi;
	struct mutex rate_mutex;	/* serializes rate changes; outermost lock */
	unsigned long flags;
	unsigned int current_rate;
	bool rate_valid;
	unsigned int dev_idx;
	struct delayed_work stall_work;

	/* MIDI Path */
	struct snd_rawmidi_substream *midi_in_substream;
	struct snd_rawmidi_substream *midi_out_substream;
	struct urb *midi_in_urb;
	unsigned char *midi_in_buf;
	spinlock_t midi_lock;	/* protects the MIDI fields; IRQ-safe */
	unsigned int midi_out_acc;
	unsigned int midi_rate_divisor;
	struct ploytec_midi_running_status midi_state;
	bool midi_stopping;
	unsigned int midi_consec_errors;

	/* PCM urb streams */
	struct jockey3_pcm_urb_stream playback;
	struct jockey3_pcm_urb_stream capture;
};

static struct usb_driver jockey3_driver;

/*
 * Card index allocation. A plain incrementing counter would both race between
 * concurrent probes and never reuse a slot, so after SNDRV_CARDS successful
 * probes no further device could attach even if all of them had been unplugged.
 */
static DEFINE_MUTEX(jockey3_devices_mutex);
static DECLARE_BITMAP(jockey3_devices_used, SNDRV_CARDS);

/*
 * jockey3_claim_slot() and jockey3_release_slot() are separate functions so
 * that jockey3_probe(), which unwinds with goto, holds no scope-based cleanup
 * of its own: the cleanup helpers and goto are not to be mixed in one function.
 */

/**
 * jockey3_claim_slot - take the first enabled, unused card slot
 *
 * Return: the slot index, or -ENODEV if every enabled slot is in use.
 */
static int jockey3_claim_slot(void)
{
	unsigned int dev_idx;

	guard(mutex)(&jockey3_devices_mutex);

	for (dev_idx = 0; dev_idx < SNDRV_CARDS; dev_idx++) {
		if (enable[dev_idx] && !test_bit(dev_idx, jockey3_devices_used)) {
			__set_bit(dev_idx, jockey3_devices_used);
			return dev_idx;
		}
	}
	return -ENODEV;
}

static void jockey3_release_slot(unsigned int dev_idx)
{
	guard(mutex)(&jockey3_devices_mutex);
	__clear_bit(dev_idx, jockey3_devices_used);
}

/* Chip flags */
#define JOCKEY3_FLAG_DISCONNECTED	0

static inline bool jockey3_is_disconnected(const struct jockey3_chip *chip)
{
	return test_bit(JOCKEY3_FLAG_DISCONNECTED, &chip->flags);
}

static inline struct jockey3_pcm_urb_stream *jockey3_get_pcm_urb_stream(struct jockey3_chip *chip,
									const int direction)
{
	if (direction == SNDRV_PCM_STREAM_PLAYBACK)
		return &chip->playback;
	else
		return &chip->capture;
}

/*
 * Publish a new sample rate.
 *
 * chip->current_rate is protected by rate_mutex, but the MIDI OUT rate limiter
 * runs in URB completion (atomic) context and cannot take it. Rather than have
 * that path read current_rate unlocked, the value it actually needs is derived
 * here and published under midi_lock -- which also gets the division off the
 * per-URB hot path.
 */
static void jockey3_set_current_rate(struct jockey3_chip *chip, unsigned int rate)
{
	lockdep_assert_held(&chip->rate_mutex);

	chip->current_rate = rate;
	scoped_guard(spinlock_irqsave, &chip->midi_lock) {
		chip->midi_rate_divisor = rate / PLOYTEC_PLAYBACK_FRAMES;
		/*
		 * Restart the limiter: a credit built up under a larger divisor
		 * would let several bytes through back to back at the new rate.
		 */
		chip->midi_out_acc = 0;
	}
}

/*
 * Rate changes are serialized by chip->rate_mutex alone: jockey3_pcm_hw_params()
 * performs the whole stop/set-rate/start sequence while holding it, so any other
 * sleepable callback that takes the mutex is automatically excluded for the
 * duration. There is deliberately no separate "rate changing" flag to poll:
 * .trigger, the one callback that cannot take the mutex, runs in atomic context
 * and must not wait for a rate change at all.
 */

static void jockey3_set_rate_committed(struct jockey3_chip *chip, const int direction,
				       bool committed)
{
	struct jockey3_pcm_urb_stream *urb_stream = jockey3_get_pcm_urb_stream(chip, direction);

	guard(spinlock_irqsave)(&urb_stream->lock);
	urb_stream->rate_committed = committed;
}

/*
 * Whether the direction other than @direction holds the hardware rate, i.e. has
 * had a rate accepted by jockey3_pcm_hw_params() and not yet released it by
 * jockey3_pcm_hw_free(). The device has a single rate for both directions, so
 * this is what jockey3_hw_rule_rate() and the hw_params interlock key off.
 *
 * Deliberately not whether that stream is *running*: .trigger is what sets
 * @running, so a stream that is open, has its rate fixed and is merely waiting
 * to be started would not count, and this direction could reprogram the
 * hardware underneath it -- it would then play or record at the wrong speed.
 *
 * Equally deliberately not whether it is *open*: a full-duplex application
 * opens both directions before calling hw_params on either, and counting opens
 * would pin the second one to whatever rate the device happens to be sitting
 * at, refusing an otherwise legal rate change.
 */
static bool jockey3_peer_holds_rate(struct jockey3_chip *chip, const int direction)
{
	struct jockey3_pcm_urb_stream *peer = direction == SNDRV_PCM_STREAM_PLAYBACK ?
					      &chip->capture : &chip->playback;

	guard(spinlock_irqsave)(&peer->lock);
	return peer->rate_committed;
}

static bool jockey3_process_out_packet(struct jockey3_chip *chip, u8 *urb_buf)
{
	struct snd_pcm_substream *substream = chip->playback.substream;
	struct jockey3_pcm_urb_stream *urb_stream = &chip->playback;
	struct snd_pcm_runtime *runtime;
	unsigned int pcm_buffer_size;
	unsigned int alsa_frame_size;
	unsigned int frames_in_batch;
	unsigned int bytes_avail;
	int f = 0;

	if (unlikely(!substream || !substream->runtime))
		return false;

	runtime = substream->runtime;
	if (unlikely(!runtime->dma_area))
		return false;

	pcm_buffer_size = snd_pcm_lib_buffer_bytes(substream);
	alsa_frame_size = runtime->channels * 3;  // 4 * 3 = 12 bytes

	while (f < PLOYTEC_PLAYBACK_FRAMES) {
		/* calculate how many samples we can process in one batch */
		frames_in_batch = PLOYTEC_PLAYBACK_FRAMES - f;
		bytes_avail = pcm_buffer_size - urb_stream->dma_off;

		/* Respect circular buffer wrap-around */
		if (bytes_avail < frames_in_batch * alsa_frame_size)
			frames_in_batch = bytes_avail / alsa_frame_size;

		if (frames_in_batch == 0)
			break;

		ploytec_encode_batch(urb_buf + f * PLOYTEC_PLAYBACK_FRAME_SIZE,
				     runtime->dma_area + urb_stream->dma_off,
				     frames_in_batch);

		urb_stream->dma_off += frames_in_batch * alsa_frame_size;
		if (urb_stream->dma_off >= pcm_buffer_size)
			urb_stream->dma_off -= pcm_buffer_size;

		urb_stream->period_off += frames_in_batch * alsa_frame_size;

		f += frames_in_batch;
	}

	if (urb_stream->period_off >= runtime->period_size * alsa_frame_size) {
		urb_stream->period_off %= runtime->period_size * alsa_frame_size;
		return true;
	}

	return false;
}

static bool jockey3_process_in_packet(struct jockey3_chip *chip, const u8 *urb_buf)
{
	struct snd_pcm_substream *substream = chip->capture.substream;
	struct jockey3_pcm_urb_stream *urb_stream = &chip->capture;
	struct snd_pcm_runtime *runtime;
	unsigned int pcm_buffer_size;
	unsigned int alsa_frame_size;
	unsigned int frames_in_batch;
	unsigned int bytes_left;
	int f = 0;

	if (unlikely(!substream || !substream->runtime))
		return false;

	runtime = substream->runtime;
	if (unlikely(!runtime->dma_area))
		return false;

	pcm_buffer_size = snd_pcm_lib_buffer_bytes(substream);
	alsa_frame_size = runtime->channels * 3; // 6 * 3 = 18 bytes

	while (f < PLOYTEC_CAPTURE_FRAMES) {
		frames_in_batch = PLOYTEC_CAPTURE_FRAMES - f;
		bytes_left = pcm_buffer_size - urb_stream->dma_off;

		/* Respect circular buffer wrap-around */
		if (bytes_left < frames_in_batch * alsa_frame_size)
			frames_in_batch = bytes_left / alsa_frame_size;

		if (frames_in_batch == 0)
			break;

		ploytec_decode_batch(runtime->dma_area + urb_stream->dma_off,
				     urb_buf + f * PLOYTEC_CAPTURE_FRAME_SIZE,
				     frames_in_batch);

		/* Advance pointers */
		urb_stream->dma_off += frames_in_batch * alsa_frame_size;
		if (urb_stream->dma_off >= pcm_buffer_size)
			urb_stream->dma_off -= pcm_buffer_size;

		urb_stream->period_off += frames_in_batch * alsa_frame_size;

		f += frames_in_batch;
	}

	if (urb_stream->period_off >= runtime->period_size * alsa_frame_size) {
		urb_stream->period_off %= runtime->period_size * alsa_frame_size;
		return true;
	}

	return false;
}

enum jockey3_urb_state {
	JOCKEY3_URB_OK,		/* completed normally */
	JOCKEY3_URB_STOPPED,	/* teardown in progress; return without resubmitting */
	JOCKEY3_URB_ERROR,	/* transport error, potentially transient */
};

static inline enum jockey3_urb_state jockey3_urb_check(const struct urb *urb)
{
	if (likely(urb->status == 0))
		return JOCKEY3_URB_OK;

	if (urb->status == -ENOENT || urb->status == -ECONNRESET || urb->status == -ESHUTDOWN)
		return JOCKEY3_URB_STOPPED;

	return JOCKEY3_URB_ERROR;
}

/**
 * jockey3_warn_unexpected_stop() - report a URB that someone else cancelled
 * @chip: driver state
 * @stopping: whether this direction's teardown fence was set
 * @status: the urb->status that retired the URB
 * @type: direction name, for the log message
 *
 * -ENOENT, -ECONNRESET and -ESHUTDOWN normally mean the driver killed the URB
 * itself, and jockey3_urb_check() maps them to JOCKEY3_URB_STOPPED on that
 * assumption. Nothing verifies it: the USB core flushes an endpoint's URBs from
 * usb_disable_endpoint(), so an alt-setting change or an endpoint teardown
 * started anywhere else retires the whole ring by the same route, and every URB
 * of the direction would return here without a word.
 *
 * A physical unplug arrives here too and is not worth reporting.
 * usb_disconnect() moves the device to USB_STATE_NOTATTACHED before unbinding
 * the interfaces, so URBs that complete ahead of jockey3_disconnect() are
 * recognized by that rather than mistaken for an unexplained teardown.
 *
 * This is defensive. No failure observed so far has been traced to this path.
 */
static void jockey3_warn_unexpected_stop(struct jockey3_chip *chip, bool stopping,
					 int status, const char *type)
{
	if (stopping || jockey3_is_disconnected(chip))
		return;

	if (chip->dev->state == USB_STATE_NOTATTACHED)
		return;

	/* Ratelimited: a whole ring of URBs retires together */
	dev_warn_ratelimited(&chip->intf0->dev,
			     "%s URB cancelled without a driver-initiated stop: %d\n",
			     type, status);
}

/**
 * jockey3_report_xrun() - tell userspace this direction lost its data
 * @urb_stream: the affected direction
 *
 * Reports an xrun on the open substream, if there is one. Nothing else in the
 * driver can do this safely by hand: snd_pcm_stop_xrun() takes the stream lock,
 * and the documented order is snd_pcm_stream_lock -> urb_stream->lock, so the
 * call has to be made with our spinlock dropped. Between dropping it and taking
 * it again the substream could be freed underneath us, which is what the
 * callbacks_active "safe zone" prevents -- jockey3_pcm_sync_stop() waits for
 * that count to reach zero before the ALSA core releases the buffer.
 *
 * Callers must hold neither @urb_stream->lock nor any driver mutex.
 */
static void jockey3_report_xrun(struct jockey3_pcm_urb_stream *urb_stream)
{
	struct snd_pcm_substream *substream = NULL;

	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		if (urb_stream->running && urb_stream->substream) {
			/* Join the safe zone so the substream cannot be freed below */
			urb_stream->callbacks_active++;
			substream = urb_stream->substream;
		}
	}

	if (!substream)
		return;

	snd_pcm_stop_xrun(substream);

	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		if (!--urb_stream->callbacks_active)
			wake_up(&urb_stream->drain_wait);
	}
}

/**
 * jockey3_err_device_gone() - did the device simply leave?
 * @err: a transfer's return value
 *
 * Keyed on the error code, not on jockey3_is_disconnected(): a failed reset
 * also leaves the device %USB_STATE_NOTATTACHED and sets that flag on its way
 * to unbinding, and that one is a fault worth logging.
 *
 * Return: true if @err means the device is gone rather than misbehaving.
 */
static bool jockey3_err_device_gone(int err)
{
	return err == -ENODEV || err == -ESHUTDOWN;
}

/*
 * An unplug fails every in-flight URB's resubmit at once, so demote that case
 * as the submit and rate paths do. Log level only: @consec_errors comes from
 * jockey3_urb_error_give_up() and the completion status, not from here.
 */
static void jockey3_resubmit_failed(struct jockey3_chip *chip, int err, const char *what)
{
	if (jockey3_err_device_gone(err)) {
		dev_dbg(&chip->intf0->dev,
			"Not resubmitting the %s URB: device is gone (%d)\n", what, err);
		return;
	}

	dev_err(&chip->intf0->dev, "Failed to resubmit %s URB: %d\n", what, err);
}

/**
 * jockey3_urb_error_give_up() - account for a URB transport error
 * @chip: driver state
 * @urb_stream: the affected direction
 * @status: the urb->status that was seen
 * @type: direction name, for log messages
 *
 * Accounts for a transport error (-EPROTO, -EPIPE, -EOVERFLOW, -ETIME, ...).
 *
 * These are frequently transient -- marginal cabling and some host controllers
 * produce them routinely -- so a single one must not disable the card. Keep
 * resubmitting while the consecutive count stays below JOCKEY3_MAX_URB_ERRORS;
 * at the limit, stop the whole direction.
 *
 * The stop is for the whole ring, not just the URB that crossed the limit:
 * the completion handlers resubmit nothing while the count is at the limit,
 * and a success does not reset it. Otherwise each burst would cost the URBs
 * it hit, one success would let the rest carry on, and the ring would run on
 * short until the device's FIFO underran, with nothing logged but a
 * "stopped" that was not true.
 *
 * Return: true if the caller should give up and not resubmit.
 */
static bool jockey3_urb_error_give_up(struct jockey3_chip *chip,
				      struct jockey3_pcm_urb_stream *urb_stream,
				      int status, const char *type)
{
	unsigned int errors;
	bool crossed_limit;

	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		errors = ++urb_stream->consec_errors;
		/*
		 * The increment and this test share one critical section, so
		 * exactly one caller observes the transition even though up to
		 * JOCKEY3_N_URBS completions arrive together.
		 */
		crossed_limit = errors == JOCKEY3_MAX_URB_ERRORS;
		/*
		 * Here rather than at the next jockey3_stall_work() tick, so
		 * that no stream starts after the xrun reported below.
		 */
		if (crossed_limit)
			urb_stream->stalled = true;
	}

	/*
	 * Already given up. When the device goes away every one of the
	 * JOCKEY3_N_URBS in-flight URBs completes with an error, so without this
	 * the limit would be re-reported once per URB (and the stream stopped
	 * repeatedly). Report the transition only.
	 */
	if (errors > JOCKEY3_MAX_URB_ERRORS)
		return true;

	dev_err_ratelimited(&chip->intf0->dev, "%s URB error: %d (%u consecutive)\n",
			    type, status, errors);

	if (!crossed_limit)
		return false;

	dev_err(&chip->intf0->dev, "%s stopped after %u consecutive URB errors\n", type, errors);

	jockey3_report_xrun(urb_stream);

	return true;
}

/**
 * jockey3_urb_at_current_n() - was this URB submitted at the N now in use?
 * @urb: the completed URB, before it is resubmitted
 * @urb_stream: the direction it belongs to; its lock is held
 *
 * jockey3_pcm_set_n() changes N while URBs of the old length are still queued.
 * Those must not move PCM data. They complete at the pace of the old N, so
 * transferring the new N's worth for each would run the hardware pointer ahead
 * of the device when N went up and behind it when N went down, and a capture
 * URB longer than the new N can hold more than a period or even a buffer.
 *
 * So a stream started within that window begins once the URBs queued before it
 * have drained, at most JOCKEY3_N_URBS transfers later. Until then playback
 * sends silence and capture is dropped, as for an idle direction.
 *
 * Return: true if @urb may move PCM data.
 */
static bool jockey3_urb_at_current_n(const struct urb *urb,
				     const struct jockey3_pcm_urb_stream *urb_stream)
{
	return urb->transfer_buffer_length == urb_stream->n_pkts * PLOYTEC_PKT_SIZE;
}

static void jockey3_capture_callback(struct urb *urb)
{
	struct jockey3_chip *chip = urb->context;
	struct jockey3_pcm_urb_stream *urb_stream = &chip->capture;
	struct snd_pcm_substream *substream = NULL;
	int n_pkts = 0;
	bool period_elapsed = false;
	bool data_valid = true;
	bool active = false;
	bool stopping;
	int sp, ret;

	atomic_dec(&urb_stream->urbs_in_flight);

	switch (jockey3_urb_check(urb)) {
	case JOCKEY3_URB_STOPPED:
		scoped_guard(spinlock_irqsave, &urb_stream->lock)
			stopping = urb_stream->stopping;
		jockey3_warn_unexpected_stop(chip, stopping, urb->status, "Capture");
		return;
	case JOCKEY3_URB_ERROR:
		if (jockey3_urb_error_give_up(chip, urb_stream, urb->status, "Capture"))
			return;
		/* Transient: resubmit, but this buffer holds no usable data */
		data_valid = false;
		break;
	case JOCKEY3_URB_OK:
		break;
	}

	if (unlikely(jockey3_is_disconnected(chip)))
		return;

	/*
	 * The firmware fills a multi-packet capture URB completely rather than
	 * terminating at one 512 B packet, so the expected case is
	 * actual_length == JOCKEY3_CAPTURE_XFER_SIZE. Derive the count from
	 * what actually came back rather than assuming N, in case that
	 * changes under load or on other firmware revisions.
	 */
	if (data_valid) {
		n_pkts = urb->actual_length / PLOYTEC_PKT_SIZE;
		if (unlikely(n_pkts == 0)) {
			dev_err_ratelimited(&chip->intf0->dev,
					    "Capture URB too small: %u; required at least %d\n",
					    urb->actual_length, PLOYTEC_PKT_SIZE);
			data_valid = false;
		} else if (unlikely(urb->actual_length % PLOYTEC_PKT_SIZE)) {
			/*
			 * A short trailing partial packet: use the
			 * complete ones and drop the rest, but this should
			 * not happen on firmware behaving as described above
			 * -- log it once so a change in device behavior is
			 * visible instead of silently discarded audio.
			 */
			dev_warn_once(&chip->intf0->dev,
				      "Capture URB length %u not a multiple of %d, using %d packet(s)\n",
				      urb->actual_length, PLOYTEC_PKT_SIZE, n_pkts);
		}
	}

	/* Step 1: Safely fetch the pointer and join the safe zone */
	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		if (data_valid && urb_stream->consec_errors < JOCKEY3_MAX_URB_ERRORS) {
			urb_stream->consec_errors = 0;
			urb_stream->completions++;
		}

		if (data_valid && !urb_stream->consec_errors &&
		    !urb_stream->stopping &&
		    urb_stream->running && urb_stream->substream &&
		    jockey3_urb_at_current_n(urb, urb_stream)) {
			urb_stream->callbacks_active++;
			active = true;
			substream = urb_stream->substream;

			for (sp = 0; sp < n_pkts; sp++)
				period_elapsed |= jockey3_process_in_packet(chip,
					urb->transfer_buffer + sp * PLOYTEC_PKT_SIZE);
		}
	}

	/* Step 2: the safe zone, as in jockey3_playback_callback() */
	if (period_elapsed && substream)
		snd_pcm_period_elapsed(substream);

	ret = 0;
	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		/* Leave the safe zone; last one out wakes any waiter */
		if (active && !--urb_stream->callbacks_active)
			wake_up(&urb_stream->drain_wait);

		/* Resubmit or stop, as in jockey3_playback_callback() */
		if (!urb_stream->stopping && !jockey3_is_disconnected(chip) &&
		    urb_stream->consec_errors < JOCKEY3_MAX_URB_ERRORS) {
			urb->transfer_buffer_length = urb_stream->n_pkts * PLOYTEC_PKT_SIZE;
			atomic_inc(&urb_stream->urbs_in_flight);
			usb_anchor_urb(urb, &urb_stream->anchor);
			ret = usb_submit_urb(urb, GFP_ATOMIC);
			if (ret < 0) {
				atomic_dec(&urb_stream->urbs_in_flight);
				usb_unanchor_urb(urb);
			}
		}
	}
	if (ret < 0)
		jockey3_resubmit_failed(chip, ret, "capture");
}

/**
 * jockey3_get_next_midi_out_byte() - pick the MIDI byte for one playback packet
 * @chip: driver state
 *
 * Every outgoing playback packet reserves one slot for MIDI. This returns the
 * byte for it, through a leaky-bucket limiter holding the stream to roughly
 * 2500 bytes/sec. The hardware carries the full MIDI line rate of 3125
 * bytes/sec, but sustained traffic at it makes the control surface stop
 * responding to updates, so the limit sits below that. The idle byte is
 * returned when there is nothing to send or no budget.
 *
 * The caller holds midi_lock, once for all the packets of a URB. It is held
 * across snd_rawmidi_transmit() so chip->midi_out_substream cannot change
 * under us. The order is safe because the rawmidi core calls
 * snd_rawmidi_output_trigger() without substream->lock, and holding a driver
 * lock there is the established idiom (sound/usb/midi.c does it under
 * ep->buffer_lock).
 *
 * Called from the playback URB completion handler, so this runs in atomic
 * context.
 *
 * Return: the byte to place in the packet's MIDI slot.
 */
static u8 jockey3_get_next_midi_out_byte(struct jockey3_chip *chip)
{
	u8 b;

	lockdep_assert_held(&chip->midi_lock);

	/* The leaky bucket; see the kernel-doc above for the rate */
	chip->midi_out_acc += 2500;
	if (chip->midi_out_acc < chip->midi_rate_divisor)
		return PLOYTEC_MIDI_IDLE_BYTE;
	chip->midi_out_acc -= chip->midi_rate_divisor;

	/* Handle queued byte from Running Status expansion first before consuming from ALSA */
	if (chip->midi_state.has_queued_byte) {
		chip->midi_state.has_queued_byte = false;
		return chip->midi_state.queued_byte;
	}

	if (!chip->midi_out_substream)
		return PLOYTEC_MIDI_IDLE_BYTE;

	if (snd_rawmidi_transmit(chip->midi_out_substream, &b, 1) != 1)
		return PLOYTEC_MIDI_IDLE_BYTE;

	return ploytec_midi_running_status_expand(&chip->midi_state, b);
}

/*
 * Fill the sample area of a playback packet with silence, for when there is
 * no PCM data to send.
 *
 * Only the sample area is touched: everything from PLOYTEC_MIDI_OUT_OFFSET
 * onwards -- the MIDI slot, the sync byte and the trailing gap -- is rewritten
 * unconditionally by jockey3_playback_callback() immediately afterwards.
 */
static void jockey3_silence_out_packet(u8 *buf)
{
	memset(buf, 0, PLOYTEC_MIDI_OUT_OFFSET);
}

/*
 * Fill a playback buffer, at its full allocated width, with idle packets:
 * silent samples, the MIDI idle byte, the sync byte and a zero gap. The URBs
 * jockey3_start_urbs() submits carry their buffer as it stands, before any
 * completion handler has refilled it, so it primes every buffer with this
 * before each start -- the first one, and every restart after a stop that
 * killed the ring mid-stream. Otherwise a restart would resend what the
 * buffers last held: audio of the previous stream, and MIDI bytes already
 * taken from rawmidi, which would go out a second time or out of order. MIDI
 * bytes in flight at a stop are lost instead, which is the lesser evil.
 */
static void jockey3_init_out_buf(u8 *buf)
{
	int sp;

	memset(buf, 0, JOCKEY3_PLAYBACK_XFER_SIZE);
	for (sp = 0; sp < JOCKEY3_PLAYBACK_N; sp++) {
		u8 *sub = buf + sp * PLOYTEC_PKT_SIZE;

		sub[PLOYTEC_MIDI_OUT_OFFSET] = PLOYTEC_MIDI_IDLE_BYTE;
		sub[PLOYTEC_SYNC_BYTE_OFFSET] = PLOYTEC_SYNC_BYTE_VALUE;
	}
}

static void jockey3_playback_callback(struct urb *urb)
{
	struct jockey3_chip *chip = urb->context;
	struct jockey3_pcm_urb_stream *urb_stream = &chip->playback;
	unsigned char *buf = (unsigned char *)urb->transfer_buffer;
	struct snd_pcm_substream *substream = NULL;
	unsigned int submit_pkts;
	bool period_elapsed = false;
	bool data_valid = true;
	bool resubmit;
	bool active = false;
	bool stopping;
	unsigned long flags;
	int i, sp, ret;

	atomic_dec(&urb_stream->urbs_in_flight);

	switch (jockey3_urb_check(urb)) {
	case JOCKEY3_URB_STOPPED:
		scoped_guard(spinlock_irqsave, &urb_stream->lock)
			stopping = urb_stream->stopping;
		jockey3_warn_unexpected_stop(chip, stopping, urb->status, "Playback");
		return;
	case JOCKEY3_URB_ERROR:
		if (jockey3_urb_error_give_up(chip, urb_stream, urb->status, "Playback"))
			return;
		data_valid = false;
		break;
	case JOCKEY3_URB_OK:
		break;
	}

	if (unlikely(jockey3_is_disconnected(chip)))
		return;

	/*
	 * Step 1: Safely fetch the pointer and join the safe zone.
	 *
	 * @n_pkts is captured once here and reused below for the MIDI/sync
	 * loop and the resubmit's transfer_buffer_length, rather than re-read
	 * at each site: jockey3_pcm_hw_params() can change it concurrently
	 * (under the same lock), and this URB's buffer must only ever claim
	 * to carry as many freshly written packets as it actually filled
	 * this callback. Reading a larger value at resubmit than was used to
	 * fill would send stale packets left over from an earlier, larger N
	 * instead of tearing the ring down.
	 */
	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		submit_pkts = urb_stream->n_pkts;
		/*
		 * Whether this URB will go out again, as far as can be told
		 * now; the resubmit below tests it again. A URB that will not
		 * must not take MIDI bytes from rawmidi that it never sends.
		 */
		resubmit = !urb_stream->stopping &&
			   urb_stream->consec_errors < JOCKEY3_MAX_URB_ERRORS;

		if (data_valid && urb_stream->consec_errors < JOCKEY3_MAX_URB_ERRORS) {
			urb_stream->consec_errors = 0;
			urb_stream->completions++;
		}

		if (data_valid && !urb_stream->consec_errors &&
		    !urb_stream->stopping &&
		    urb_stream->running && urb_stream->substream &&
		    jockey3_urb_at_current_n(urb, urb_stream)) {
			urb_stream->callbacks_active++;
			active = true;
			substream = urb_stream->substream;

			for (sp = 0; sp < submit_pkts; sp++)
				period_elapsed |= jockey3_process_out_packet(chip,
					buf + sp * PLOYTEC_PKT_SIZE);
		}
	}

	/* Outside the lock: the buffer belongs to this URB alone */
	for (sp = 0; !active && sp < submit_pkts; sp++)
		jockey3_silence_out_packet(buf + sp * PLOYTEC_PKT_SIZE);

	/*
	 * The outgoing MIDI data is encapsulated in the playback stream, one
	 * real (rate-limited) byte per packet: jockey3_get_next_midi_out_byte()'s
	 * leaky-bucket limiter is calibrated on @midi_rate_divisor, which
	 * assumes exactly one call per packet interval. Calling it once
	 * per URB instead of once per packet would silently divide MIDI
	 * OUT throughput by the chosen N. The lock it needs is taken once for
	 * the whole URB, though.
	 */
	spin_lock_irqsave(&chip->midi_lock, flags);
	for (sp = 0; resubmit && sp < submit_pkts; sp++) {
		u8 *sub = buf + sp * PLOYTEC_PKT_SIZE;

		sub[PLOYTEC_MIDI_OUT_OFFSET] = jockey3_get_next_midi_out_byte(chip);

		/* Ploytec Sync byte and gap padding */
		sub[PLOYTEC_SYNC_BYTE_OFFSET] = PLOYTEC_SYNC_BYTE_VALUE;
		for (i = PLOYTEC_SYNC_BYTE_OFFSET + 1; i < PLOYTEC_PKT_SIZE; i++)
			sub[i] = 0x00;
	}
	spin_unlock_irqrestore(&chip->midi_lock, flags);

	/*
	 * Step 2: Safe Zone. ALSA core can't free 'substream' because
	 * jockey3_pcm_sync_stop() waits for 'callbacks_active' to drain before
	 * the core releases the buffer. Our lock is released here to avoid an
	 * ABBA deadlock with ALSA's internal locking: snd_pcm_period_elapsed()
	 * takes the stream lock, and the order is stream lock -> urb_stream->lock.
	 */
	if (period_elapsed && substream)
		snd_pcm_period_elapsed(substream);

	ret = 0;
	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		/* Leave the safe zone; last one out wakes any waiter */
		if (active && !--urb_stream->callbacks_active)
			wake_up(&urb_stream->drain_wait);

		/*
		 * Keep resubmitting the URB while the interface is alive and
		 * this direction has not given up (see
		 * jockey3_urb_error_give_up()). The 'stopping' test and the
		 * anchor+submit below must stay in this one critical section:
		 * that is what stops a URB being re-added to an anchor
		 * jockey3_stop_urbs() has already drained.
		 */
		if (!urb_stream->stopping && !jockey3_is_disconnected(chip) &&
		    urb_stream->consec_errors < JOCKEY3_MAX_URB_ERRORS) {
			urb->transfer_buffer_length = submit_pkts * PLOYTEC_PKT_SIZE;
			atomic_inc(&urb_stream->urbs_in_flight);
			usb_anchor_urb(urb, &urb_stream->anchor);
			ret = usb_submit_urb(urb, GFP_ATOMIC);
			if (ret < 0) {
				atomic_dec(&urb_stream->urbs_in_flight);
				usb_unanchor_urb(urb);
			}
		}
	}
	if (ret < 0)
		jockey3_resubmit_failed(chip, ret, "playback");
}

static void jockey3_midi_in_callback(struct urb *urb)
{
	struct jockey3_chip *chip = urb->context;
	unsigned char *buf = (unsigned char *)urb->transfer_buffer;
	unsigned int errors;
	bool stopping;
	int i, n = 0, ret;

	switch (jockey3_urb_check(urb)) {
	case JOCKEY3_URB_STOPPED:
		scoped_guard(spinlock_irqsave, &chip->midi_lock)
			stopping = chip->midi_stopping;
		jockey3_warn_unexpected_stop(chip, stopping, urb->status, "MIDI IN");
		return;
	case JOCKEY3_URB_ERROR:
		scoped_guard(spinlock_irqsave, &chip->midi_lock)
			errors = ++chip->midi_consec_errors;

		/* Already given up; see jockey3_urb_error_give_up() */
		if (errors > JOCKEY3_MAX_URB_ERRORS)
			return;

		dev_err_ratelimited(&chip->intf0->dev,
				    "MIDI IN URB error: %d (%u consecutive)\n",
				    urb->status, errors);
		if (errors == JOCKEY3_MAX_URB_ERRORS) {
			dev_err(&chip->intf0->dev,
				"MIDI IN stopped after %u consecutive URB errors\n", errors);
			return;
		}
		/* Transient: resubmit, but there is no usable data in this buffer */
		urb->actual_length = 0;
		break;
	case JOCKEY3_URB_OK:
		break;
	}

	if (unlikely(jockey3_is_disconnected(chip)))
		return;

	/*
	 * Compact the payload in place, dropping the padding the device emits
	 * between real MIDI bytes. The transfer buffer is ours, so this needs no
	 * lock; doing it up front turns the delivery below into a single locked
	 * call instead of one per byte.
	 *
	 * For different devices (firmware revision) different padding bytes have
	 * been observed: 0xF9, 0xFB, 0xFD, 0xFF. Since the device is not sending
	 * any MIDI system or real-time messages, we can safely ignore any byte
	 * 0xF0..0xFF received from the device.
	 */
	for (i = 0; i < urb->actual_length; i++)
		if (buf[i] < 0xF0)
			buf[n++] = buf[i];

	ret = 0;
	scoped_guard(spinlock_irqsave, &chip->midi_lock) {
		if (!urb->status)
			chip->midi_consec_errors = 0;

		/*
		 * Deliver under midi_lock so the substream cannot be cleared by
		 * jockey3_midi_in_close() while we are dereferencing it.
		 */
		if (n && !chip->midi_stopping && chip->midi_in_substream)
			snd_rawmidi_receive(chip->midi_in_substream, buf, n);

		if (!chip->midi_stopping && !jockey3_is_disconnected(chip))
			ret = usb_submit_urb(urb, GFP_ATOMIC);
	}
	if (ret < 0)
		jockey3_resubmit_failed(chip, ret, "MIDI IN");
}

/**
 * jockey3_stall_check() - one direction's share of a jockey3_stall_work() tick
 * @chip: driver state
 * @urb_stream: the direction to check
 * @type: direction name, for the log messages
 *
 * A direction is stalled when a whole tick has passed without one URB
 * completing with data. A URB that failed, or a capture URB too short to hold
 * a packet, does not count: a device that fails every transfer still completes
 * URBs.
 *
 * The stall is logged once and a running substream gets an xrun.
 * jockey3_pcm_prepare() and TRIGGER_START then fail for as long as the stall
 * lasts, because nothing in the driver brings the device back and a stream
 * must not be started into it.
 *
 * A direction that gave up after JOCKEY3_MAX_URB_ERRORS stays stalled whatever
 * the completions say. jockey3_urb_error_give_up() has marked, logged and
 * reported that already, so it is no transition here. It is also what an
 * unplug looks like until the hub notices it.
 */
static void jockey3_stall_check(struct jockey3_chip *chip,
				struct jockey3_pcm_urb_stream *urb_stream, const char *type)
{
	bool stalled, was_stalled;

	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		was_stalled = urb_stream->stalled;
		stalled = urb_stream->completions == urb_stream->completions_seen ||
			  urb_stream->consec_errors >= JOCKEY3_MAX_URB_ERRORS;
		urb_stream->completions_seen = urb_stream->completions;
		urb_stream->stalled = stalled;
	}

	if (stalled == was_stalled)
		return;

	if (!stalled) {
		dev_info(&chip->intf0->dev, "%s stream is completing URBs again\n", type);
		return;
	}

	dev_err(&chip->intf0->dev,
		"%s stream stalled: no URB completed for at least %u ms\n",
		type, JOCKEY3_STALL_POLL_MS);
	jockey3_report_xrun(urb_stream);
}

/**
 * jockey3_stall_work() - look for a direction that stopped completing URBs
 * @work: the chip's stall_work
 *
 * Every error path in this driver hangs off a URB completion, so a device
 * that simply stops completing URBs is invisible to all of them. A playback
 * stream in that state does not even produce an xrun, because the hardware
 * pointer stops advancing. The URBs run for as long as the device is bound,
 * so this does too: there is no state in which "no completions" is
 * legitimate.
 *
 * Detection only. See jockey3_stall_check() for what a stall leads to.
 */
static void jockey3_stall_work(struct work_struct *work)
{
	struct jockey3_chip *chip = container_of(to_delayed_work(work),
						 struct jockey3_chip, stall_work);

	/*
	 * usb_disconnect() marks the device before it unbinds the interfaces.
	 * In that window a stall is the device leaving, and
	 * jockey3_disconnect() is on its way.
	 */
	if (chip->dev->state == USB_STATE_NOTATTACHED)
		return;

	jockey3_stall_check(chip, &chip->playback, "Playback");
	jockey3_stall_check(chip, &chip->capture, "Capture");

	schedule_delayed_work(&chip->stall_work, msecs_to_jiffies(JOCKEY3_STALL_POLL_MS));
}

/**
 * jockey3_stop_urbs() - stop all PCM and MIDI URBs
 * @chip: driver state
 *
 * Fences the completion handlers, then kills every URB. Sleeps, so it must not
 * be called from atomic context. On return no completion handler is running and
 * none can resubmit.
 */
static void jockey3_stop_urbs(struct jockey3_chip *chip)
{
	dev_dbg(&chip->intf0->dev, "Stopping all URBs\n");

	/*
	 * First, so that no tick reads a ring stopped on purpose as stalled.
	 * Waiting for a running tick is safe here: it takes the stream
	 * spinlocks and the ALSA stream lock, and no caller holds either. It
	 * never takes rate_mutex, which most callers do hold.
	 */
	cancel_delayed_work_sync(&chip->stall_work);

	/*
	 * Fence the completion handlers before killing anything. Each 'stopping'
	 * store pairs with the test the matching handler makes while holding the
	 * same lock it uses to anchor and resubmit, so once these guards are
	 * released no handler can add a URB back to an anchor we are about to
	 * drain. The spinlocks provide the required ordering; no explicit barrier
	 * is needed.
	 */
	scoped_guard(spinlock_irqsave, &chip->playback.lock)
		chip->playback.stopping = true;
	scoped_guard(spinlock_irqsave, &chip->capture.lock)
		chip->capture.stopping = true;
	scoped_guard(spinlock_irqsave, &chip->midi_lock)
		chip->midi_stopping = true;

	/*
	 * usb_kill_urb()/usb_kill_anchored_urbs() do not return until the
	 * completion handler of each URB has finished, so no callback can still
	 * be in its safe zone once these return -- no separate drain is needed
	 * here (jockey3_pcm_sync_stop() covers the ALSA buffer-teardown path).
	 *
	 * That holds for the anchored form too, although it reads like a
	 * use-after-free: __usb_hcd_giveback_urb() does unanchor before
	 * urb->complete(), so the kill loop cannot find a running handler on the
	 * list. anchor->suspend_wakeups covers it -- raised before the unanchor
	 * and dropped after complete() returns, and usb_kill_anchored_urbs()
	 * drains until usb_anchor_check_wakeup() sees it zero.
	 */
	usb_kill_urb(chip->midi_in_urb);
	usb_kill_anchored_urbs(&chip->playback.anchor);
	usb_kill_anchored_urbs(&chip->capture.anchor);

	/*
	 * Every completion handler has run, so no URB is in flight. Log it if
	 * the counts disagree.
	 */
	if (atomic_read(&chip->playback.urbs_in_flight) != 0)
		dev_err(&chip->intf0->dev, "Inconsistent URB in-flight count: playback=%d != 0\n",
			atomic_read(&chip->playback.urbs_in_flight));
	if (atomic_read(&chip->capture.urbs_in_flight) != 0)
		dev_err(&chip->intf0->dev, "Inconsistent URB in-flight count: capture=%d != 0\n",
			atomic_read(&chip->capture.urbs_in_flight));
}

/*
 * Demote an unplug. -%ENOENT stays loud: the endpoints were disabled while the
 * driver is still bound, which takes a device reset to undo.
 *
 * @slot is the ring slot, or -1 for the single MIDI IN URB.
 */
static void jockey3_submit_failed(struct jockey3_chip *chip, int err,
				  const char *what, int slot)
{
	if (jockey3_err_device_gone(err)) {
		if (slot < 0)
			dev_dbg(&chip->intf0->dev,
				"Not submitting the %s URB: device is gone (%d)\n", what, err);
		else
			dev_dbg(&chip->intf0->dev,
				"Not submitting %s URB %d: device is gone (%d)\n",
				what, slot, err);
		return;
	}

	if (slot < 0)
		dev_err(&chip->intf0->dev, "Failed to submit the %s URB: %d\n", what, err);
	else
		dev_err(&chip->intf0->dev, "Failed to submit %s URB %d: %d\n",
			what, slot, err);
}

/**
 * jockey3_start_urbs() - submit all PCM and MIDI URBs
 * @chip: driver state
 *
 * Clears the stop fences and error budgets, then submits the full URB ring for
 * both directions plus the MIDI IN URB. Uses GFP_KERNEL, so process context
 * only. A failure to submit one URB does not prevent the others being tried.
 *
 * The return value must be checked. Only a completion handler resubmits a URB,
 * so a ring that comes up short stays short: nothing retries the URBs that
 * failed here, and the direction runs at reduced depth for as long as the
 * device stays bound, with no bookkeeping that would ever notice.
 *
 * Return: 0 on success, or the first submit error encountered.
 */
static int jockey3_start_urbs(struct jockey3_chip *chip)
{
	int i, ret, first_err = 0;
	int n_playback = 0, n_capture = 0;
	u8 playback_n_pkts, capture_n_pkts;

	if (jockey3_is_disconnected(chip))
		return -ENODEV;

	dev_dbg(&chip->intf0->dev, "Starting all URBs\n");

	/*
	 * Clear the error budget as well: a stream that was given up on must get
	 * a fresh JOCKEY3_MAX_URB_ERRORS allowance, otherwise the first error
	 * after a restart would immediately exceed the stale count and give up
	 * again with no retries.
	 */
	scoped_guard(spinlock_irqsave, &chip->playback.lock) {
		chip->playback.stopping = false;
		chip->playback.consec_errors = 0;
		chip->playback.completions_seen = chip->playback.completions;
		chip->playback.stalled = false;
	}
	scoped_guard(spinlock_irqsave, &chip->capture.lock) {
		chip->capture.stopping = false;
		chip->capture.consec_errors = 0;
		chip->capture.completions_seen = chip->capture.completions;
		chip->capture.stalled = false;
	}
	scoped_guard(spinlock_irqsave, &chip->midi_lock) {
		chip->midi_stopping = false;
		chip->midi_consec_errors = 0;
	}

	/*
	 * Each direction's ring is armed at its own current N, which at probe is
	 * the JOCKEY3_PLAYBACK_N/JOCKEY3_CAPTURE_N default.
	 *
	 * Both are read once here rather than per iteration: they are written
	 * under the stream lock, which is not held here, so a re-load could
	 * leave URBs in the same ring armed at different lengths.
	 */
	playback_n_pkts = READ_ONCE(chip->playback.n_pkts);
	capture_n_pkts = READ_ONCE(chip->capture.n_pkts);

	/* Every URB of the ring is idle here, so its buffer is ours to rewrite */
	for (i = 0; i < JOCKEY3_N_URBS; i++)
		jockey3_init_out_buf(chip->playback.bufs[i]);

	for (i = 0; i < JOCKEY3_N_URBS; i++) {
		chip->playback.urbs[i]->transfer_buffer_length =
			playback_n_pkts * PLOYTEC_PKT_SIZE;
		chip->capture.urbs[i]->transfer_buffer_length =
			capture_n_pkts * PLOYTEC_PKT_SIZE;

		atomic_inc(&chip->playback.urbs_in_flight);
		usb_anchor_urb(chip->playback.urbs[i], &chip->playback.anchor);
		ret = usb_submit_urb(chip->playback.urbs[i], GFP_KERNEL);
		if (ret < 0) {
			atomic_dec(&chip->playback.urbs_in_flight);
			usb_unanchor_urb(chip->playback.urbs[i]);
			jockey3_submit_failed(chip, ret, "playback", i);
			if (!first_err)
				first_err = ret;
		} else {
			n_playback++;
		}

		atomic_inc(&chip->capture.urbs_in_flight);
		usb_anchor_urb(chip->capture.urbs[i], &chip->capture.anchor);
		ret = usb_submit_urb(chip->capture.urbs[i], GFP_KERNEL);
		if (ret < 0) {
			atomic_dec(&chip->capture.urbs_in_flight);
			usb_unanchor_urb(chip->capture.urbs[i]);
			jockey3_submit_failed(chip, ret, "capture", i);
			if (!first_err)
				first_err = ret;
		} else {
			n_capture++;
		}
	}
	ret = usb_submit_urb(chip->midi_in_urb, GFP_KERNEL);
	if (ret < 0) {
		jockey3_submit_failed(chip, ret, "MIDI IN", -1);
		if (!first_err)
			first_err = ret;
	}

	if (n_playback < JOCKEY3_N_URBS || n_capture < JOCKEY3_N_URBS) {
		if (jockey3_err_device_gone(first_err))
			dev_dbg(&chip->intf0->dev,
				"Started only %d/%d playback and %d/%d capture URBs; device is gone\n",
				n_playback, JOCKEY3_N_URBS, n_capture, JOCKEY3_N_URBS);
		else
			dev_err(&chip->intf0->dev,
				"Started only %d/%d playback and %d/%d capture URBs; ring will not refill\n",
				n_playback, JOCKEY3_N_URBS, n_capture, JOCKEY3_N_URBS);
	}

	/*
	 * Whatever first_err is. A ring that did not come up at all completes
	 * nothing, and that is the state the check exists to report.
	 */
	schedule_delayed_work(&chip->stall_work, msecs_to_jiffies(JOCKEY3_STALL_POLL_MS));

	return first_err;
}

/*
 * Log a failed rate-programming step at the severity it deserves: an unplug
 * is not an error.
 */
static void jockey3_rate_step_failed(struct jockey3_chip *chip, int err, const char *what)
{
	if (jockey3_err_device_gone(err)) {
		dev_dbg(&chip->intf0->dev, "%s: device is gone (%d)\n", what, err);
		return;
	}

	dev_err(&chip->intf0->dev, "%s: %d\n", what, err);
}

static int jockey3_set_rate(struct jockey3_chip *chip, unsigned int rate, bool cold_init)
{
	int ret;
	u32 current_hw_rate;

	if (jockey3_is_disconnected(chip))
		return -ENODEV;

	dev_dbg(&chip->intf0->dev, "Setting rate to %u Hz\n", rate);

	ret = ploytec_initialize_device(chip->intf0, !cold_init, NULL);
	if (ret < 0) {
		jockey3_rate_step_failed(chip, ret, "Failed to initialize device to change rate");
		return ret;
	}

	ret = ploytec_get_rate(chip->intf0, PLOYTEC_RATE_IDX_DEVICE, &current_hw_rate);
	if (ret < 0) {
		jockey3_rate_step_failed(chip, ret, "Failed to read current hardware rate");
		return ret;
	}
	dev_dbg(&chip->intf0->dev, "Current hardware rate: %u Hz\n", current_hw_rate);

	/*
	 * Program the rate even when the device already reports it. Skipping the
	 * write on a match would silently elide it during probe every time,
	 * since initialization always asks for 44100 Hz and that is also the
	 * device's power-on default. The write evidently does more than set a
	 * frequency; no vendor initialization omits it. See
	 * re/usb/init_timing_comparison.md.
	 *
	 * Callers that want to avoid a redundant rate change already check
	 * against chip->current_rate before getting here.
	 */
	dev_dbg(&chip->intf0->dev, "Setting hardware rate: %u Hz\n", rate);
	ret = ploytec_set_rate(chip->intf0, rate, cold_init);
	if (ret < 0) {
		jockey3_rate_step_failed(chip, ret, "Failed to set rate");
		return ret;
	}
	ret = ploytec_start_streaming(chip->intf0);
	if (ret < 0) {
		jockey3_rate_step_failed(chip, ret, "Failed to start streaming after rate change");
		return ret;
	}

	dev_dbg(&chip->intf0->dev, "Rate set OK\n");
	return 0;
}

/*
 * SNDRV_PCM_INFO_BATCH: the hardware pointer only advances once per completed
 * bulk URB (a whole Ploytec frame group), never per sample, so userspace must
 * not assume a sample-accurate position.
 *
 * SNDRV_PCM_INFO_JOINT_DUPLEX: both directions share the one hardware rate.
 *
 * SNDRV_PCM_INFO_RESUME is deliberately absent: the device loses stream
 * synchronization across a suspend, so the ALSA core should return -ESTRPIPE
 * and have userspace re-prepare rather than issue TRIGGER_RESUME.
 */
#define JOCKEY3_PCM_INFO	(SNDRV_PCM_INFO_MMAP |		\
				 SNDRV_PCM_INFO_INTERLEAVED |	\
				 SNDRV_PCM_INFO_BLOCK_TRANSFER |\
				 SNDRV_PCM_INFO_BATCH |		\
				 SNDRV_PCM_INFO_JOINT_DUPLEX |	\
				 SNDRV_PCM_INFO_MMAP_VALID)

#define JOCKEY3_PCM_RATES	(SNDRV_PCM_RATE_44100 |	\
				 SNDRV_PCM_RATE_48000 |	\
				 SNDRV_PCM_RATE_88200 |	\
				 SNDRV_PCM_RATE_96000)

static const struct snd_pcm_hardware jockey3_pcm_hw_playback = {
	.info			= JOCKEY3_PCM_INFO,
	.formats		= SNDRV_PCM_FMTBIT_S24_3LE,
	.rates			= JOCKEY3_PCM_RATES,
	.rate_min		= 44100,
	.rate_max		= 96000,
	.channels_min		= 4,
	.channels_max		= 4,
	.buffer_bytes_max	= 1024 * 1024,
	/*
	 * One playback URB carries a packet count chosen per open by
	 * jockey3_pcm_hw_params(), of 10 frames * 4 channels * 3 bytes = 120
	 * bytes each. period_elapsed is OR'd across the packet loop in
	 * jockey3_playback_callback(), so the minimum must cover at least one
	 * packet, the smallest a URB can ever carry (N=1), or a period boundary
	 * inside a URB could be missed entirely.
	 */
	.period_bytes_min	= PLOYTEC_PLAYBACK_FRAMES * PLOYTEC_PLAYBACK_PCM_FRAME_SIZE,
	.period_bytes_max	= 512 * 1024,
	.periods_min		= 2,
	.periods_max		= 1024,
};

static const struct snd_pcm_hardware jockey3_pcm_hw_capture = {
	.info			= JOCKEY3_PCM_INFO,
	.formats		= SNDRV_PCM_FMTBIT_S24_3LE,
	.rates			= JOCKEY3_PCM_RATES,
	.rate_min		= 44100,
	.rate_max		= 96000,
	.channels_min		= 6,
	.channels_max		= 6,
	.buffer_bytes_max	= 1024 * 1024,
	/*
	 * One capture URB carries a packet count chosen per open (see
	 * jockey3_pcm_hw_params()) of up to 8 frames * 6 channels * 3 bytes =
	 * 144 bytes each; see the playback .period_bytes_min comment above for
	 * why the minimum must cover at least one packet.
	 */
	.period_bytes_min	= PLOYTEC_CAPTURE_FRAMES * PLOYTEC_CAPTURE_PCM_FRAME_SIZE,
	.period_bytes_max	= 512 * 1024,
	.periods_min		= 2,
	.periods_max		= 1024,
};

/*
 * Offer only the rate the other direction holds, if it holds one. A rule rather
 * than a constraint set at open, because the claim comes and goes while this
 * stream is open: the rule is evaluated at every refinement and follows it.
 */
static int jockey3_hw_rule_rate(struct snd_pcm_hw_params *params,
				struct snd_pcm_hw_rule *rule)
{
	struct snd_pcm_substream *substream = rule->private;
	struct jockey3_chip *chip = snd_pcm_substream_chip(substream);
	struct snd_interval held = { .integer = 1 };

	/* Also waits out a rate change in progress on the other direction */
	guard(mutex)(&chip->rate_mutex);

	if (!jockey3_peer_holds_rate(chip, substream->stream))
		return 0;

	held.min = chip->current_rate;
	held.max = chip->current_rate;
	return snd_interval_refine(hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE), &held);
}

static int jockey3_pcm_open(struct snd_pcm_substream *substream)
{
	struct jockey3_chip *chip = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct jockey3_pcm_urb_stream *urb_stream =
		jockey3_get_pcm_urb_stream(chip, substream->stream);
	int ret;

	dev_dbg(&chip->intf0->dev, "PCM open stream %d\n", substream->stream);

	if (jockey3_is_disconnected(chip))
		return -ENODEV;

	runtime->hw = substream->stream == SNDRV_PCM_STREAM_PLAYBACK ?
		      jockey3_pcm_hw_playback : jockey3_pcm_hw_capture;

	/* The period accounting assumes a whole number of periods per buffer */
	ret = snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;

	ret = snd_pcm_hw_rule_add(runtime, 0, SNDRV_PCM_HW_PARAM_RATE,
				  jockey3_hw_rule_rate, substream,
				  SNDRV_PCM_HW_PARAM_RATE, -1);
	if (ret < 0)
		return ret;

	/* Substream registration under spinlock to ensure memory consistency to the ISR*/
	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		urb_stream->substream = substream;
	}

	return 0;
}

static int jockey3_pcm_close(struct snd_pcm_substream *substream)
{
	struct jockey3_chip *chip = snd_pcm_substream_chip(substream);
	struct jockey3_pcm_urb_stream *urb_stream =
		jockey3_get_pcm_urb_stream(chip, substream->stream);
	unsigned int default_n = substream->stream == SNDRV_PCM_STREAM_PLAYBACK ?
				 JOCKEY3_PLAYBACK_N : JOCKEY3_CAPTURE_N;

	dev_dbg(&chip->intf0->dev, "PCM close stream %d\n", substream->stream);

	/*
	 * No drain is needed here: the ALSA core has already run .sync_stop via
	 * snd_pcm_release_substream() -> snd_pcm_drop() -> do_hw_free(), which is
	 * also where runtime->dma_area is released.
	 */
	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		urb_stream->substream = NULL;
		urb_stream->running = false;
		urb_stream->rate_committed = false;

		/*
		 * A closed direction is not covered by jockey3_pcm_hw_params()
		 * any more, so its N would otherwise sit at whatever the last
		 * open left it at -- possibly a small, period-tuned value that
		 * has nothing to do with the next stream to open it, or with
		 * this direction's own idle ring being re-armed by a rate
		 * change on the *other* direction (jockey3_start_urbs() re-arms
		 * both unconditionally). Reset to the default here so an idle
		 * direction always re-arms at a safe N.
		 */
		WRITE_ONCE(urb_stream->n_pkts, default_n);
	}

	return 0;
}

/**
 * jockey3_pcm_sync_stop() - wait for in-flight URB callbacks to drain
 * @substream: the substream being stopped
 *
 * Waits for every URB completion that could still touch this stream's substream
 * or runtime->dma_area to leave its safe zone.
 *
 * The ALSA core calls this from snd_pcm_do_prepare() and from do_hw_free()
 * *before* snd_pcm_lib_free_pages() releases the buffer, and only when the
 * stream actually ran (runtime->stop_operating). It runs in process context
 * with no stream lock held, so sleeping here is safe: a callback in its safe
 * zone has dropped urb_stream->lock and may freely take the stream lock, so the
 * stream lock -> urb_stream->lock order is never inverted.
 *
 * There is no timeout: going on while a callback is in its safe zone would be
 * a use-after-free. The wait is short. Nothing in the safe zone sleeps or takes
 * a mutex, such as the pcm->open_mutex the core holds when it calls this from
 * snd_pcm_dev_disconnect(), though jockey3_stall_work() can be preempted there.
 *
 * Return: 0 always.
 */
static int jockey3_pcm_sync_stop(struct snd_pcm_substream *substream)
{
	struct jockey3_chip *chip = snd_pcm_substream_chip(substream);
	struct jockey3_pcm_urb_stream *urb_stream =
		jockey3_get_pcm_urb_stream(chip, substream->stream);

	spin_lock_irq(&urb_stream->lock);
	wait_event_lock_irq(urb_stream->drain_wait,
			    urb_stream->callbacks_active == 0,
			    urb_stream->lock);
	spin_unlock_irq(&urb_stream->lock);

	return 0;
}

static int jockey3_pcm_prepare(struct snd_pcm_substream *substream)
{
	struct jockey3_chip *chip = snd_pcm_substream_chip(substream);
	struct jockey3_pcm_urb_stream *urb_stream =
		jockey3_get_pcm_urb_stream(chip, substream->stream);

	dev_dbg(&chip->intf0->dev, "PCM prepare stream %d\n", substream->stream);
	if (jockey3_is_disconnected(chip))
		return -ENODEV;

	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		/* Nothing would move its data; see jockey3_stall_check() */
		if (urb_stream->stalled)
			return -EIO;

		urb_stream->dma_off = 0;
		urb_stream->period_off = 0;
	}
	return 0;
}

/*
 * Called by the ALSA core with the substream stream lock held and interrupts
 * disabled, so this callback must never sleep. In particular it must not wait
 * for a rate change or a device reset: a URB completion can re-enter here via
 * snd_pcm_period_elapsed() -> snd_pcm_stop_xrun(), and blocking would then
 * stall the very rate change it is waiting on.
 *
 * It does not need to: a stream that can be started holds a claim on the rate
 * from its hw_params(), and jockey3_pcm_apply_params() changes no rate while the
 * other direction holds one.
 *
 * Lock order here is snd_pcm_stream_lock -> urb_stream->lock, which is why the
 * URB callbacks drop urb_stream->lock before calling snd_pcm_period_elapsed().
 */
static int jockey3_pcm_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct jockey3_chip *chip = snd_pcm_substream_chip(substream);
	struct jockey3_pcm_urb_stream *urb_stream =
		jockey3_get_pcm_urb_stream(chip, substream->stream);

	dev_dbg(&chip->intf0->dev, "PCM trigger stream %d, cmd %d\n", substream->stream, cmd);

	/*
	 * Refuse only START, once disconnected or stalled. STOP must still clear
	 * @running: the ALSA core ignores the error, and jockey3_pcm_sync_stop()
	 * relies on @running being false so that no URB completion can join the
	 * safe zone after it has drained.
	 */
	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		switch (cmd) {
		case SNDRV_PCM_TRIGGER_START:
			if (jockey3_is_disconnected(chip))
				return -ENODEV;
			/* It may have stalled since .prepare, which tests it too */
			if (urb_stream->stalled)
				return -EIO;
			urb_stream->running = true;
			break;
		case SNDRV_PCM_TRIGGER_STOP:
		case SNDRV_PCM_TRIGGER_SUSPEND:
			urb_stream->running = false;
			break;
		default:
			return -EINVAL;
		}
	}
	return 0;
}

static snd_pcm_uframes_t jockey3_pcm_pointer(struct snd_pcm_substream *substream)
{
	struct jockey3_chip *chip = snd_pcm_substream_chip(substream);
	struct jockey3_pcm_urb_stream *urb_stream =
		jockey3_get_pcm_urb_stream(chip, substream->stream);
	unsigned int dma_off;

	scoped_guard(spinlock_irqsave, &urb_stream->lock) {
		dma_off = urb_stream->dma_off;
	}
	return bytes_to_frames(substream->runtime, dma_off);
}

static int jockey3_initialize_ploytec(struct jockey3_chip *chip, u32 *fw_version)
{
	int ret;

	if (jockey3_is_disconnected(chip))
		return -ENODEV;

	ret = ploytec_initialize_device(chip->intf0, false, fw_version);
	if (ret < 0) {
		dev_err(&chip->intf0->dev, "Ploytec failed to initialize: %d\n", ret);
		return ret;
	}

	ret = ploytec_start_streaming(chip->intf0);
	if (ret < 0) {
		dev_err(&chip->intf0->dev, "Ploytec failed to start streaming: %d\n", ret);
		return ret;
	}

	dev_dbg(&chip->intf0->dev, "Ploytec initialized successfully\n");
	return 0;
}

/**
 * jockey3_pcm_set_n() - choose and arm this direction's packets per URB
 * @chip: driver state
 * @substream: the substream hw_params was just called for
 * @hw_params: the negotiated parameters
 *
 * Chooses how many Ploytec packets each USB bulk URB on this direction
 * carries, called "N" below for brevity: the largest power of two with
 * N * pkt_bytes <= period_bytes. A big period gets the full coalescing
 * saving, a tiny one falls back to N=1 automatically via .period_bytes_min.
 * Takes effect without tearing the URB ring down (see JOCKEY3_PLAYBACK_N for
 * why that is possible): each URB on this direction picks up the new N at its
 * own next resubmission, so the ring turns over onto it within at most
 * JOCKEY3_N_URBS completions. Until it has, the URBs of the old length move no
 * PCM data; see jockey3_urb_at_current_n().
 *
 * Called unconditionally on every hw_params(), including when the rate is
 * unchanged and the URB ring is never touched: N is a per-open, per-period
 * property, independent of whether a rate change happens to be in progress.
 */
static void jockey3_pcm_set_n(struct jockey3_chip *chip, struct snd_pcm_substream *substream,
			      struct snd_pcm_hw_params *hw_params)
{
	struct jockey3_pcm_urb_stream *urb_stream =
		jockey3_get_pcm_urb_stream(chip, substream->stream);
	unsigned int period_bytes = params_period_bytes(hw_params);
	bool is_playback = substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
	unsigned int pkt_bytes = is_playback ?
		PLOYTEC_PLAYBACK_FRAMES * PLOYTEC_PLAYBACK_PCM_FRAME_SIZE :
		PLOYTEC_CAPTURE_FRAMES * PLOYTEC_CAPTURE_PCM_FRAME_SIZE;
	unsigned int max_n = is_playback ? JOCKEY3_PLAYBACK_N : JOCKEY3_CAPTURE_N;
	unsigned int n = max(period_bytes / pkt_bytes, 1U);

	n = min(rounddown_pow_of_two(n), max_n);
	scoped_guard(spinlock_irqsave, &urb_stream->lock)
		WRITE_ONCE(urb_stream->n_pkts, n);

	dev_dbg(&chip->intf0->dev, "hw_params: %s using %u packet(s)/URB (period_bytes=%u)\n",
		is_playback ? "playback" : "capture", n, period_bytes);
}

/**
 * jockey3_pcm_apply_params() - bring the hardware to what hw_params() asks for
 * @chip: driver state
 * @substream: the substream hw_params was called for
 * @hw_params: the negotiated parameters
 *
 * Sets this direction's packets per URB. Then stops the URBs, programs the rate
 * and starts them again, unless the hardware runs at that rate already. Nothing
 * here waits for the streams to come back: a ring that stays silent afterwards
 * is reported by jockey3_stall_work().
 *
 * Call with the USB device lock held; see the call site for why.
 *
 * Return: 0 on success or if the rate already matched, %-EBUSY if the other
 * direction holds a different rate, %-ENODEV if the device is gone, or the
 * error from programming the rate or from restarting the URBs.
 */
static int jockey3_pcm_apply_params(struct jockey3_chip *chip,
				    struct snd_pcm_substream *substream,
				    struct snd_pcm_hw_params *hw_params)
{
	unsigned int rate = params_rate(hw_params);
	int ret;

	/* Held across the whole stop/set-rate/start sequence; see DOC: Locking */
	guard(mutex)(&chip->rate_mutex);

	if (jockey3_is_disconnected(chip))
		return -ENODEV;

	/*
	 * The other direction already holds the rate. jockey3_hw_rule_rate()
	 * refuses that earlier, unless the other direction claimed the rate
	 * after this stream's parameters were refined.
	 *
	 * This direction's own claim does not count: an application may run
	 * hw_params again at a different rate.
	 */
	if (chip->current_rate != rate &&
	    jockey3_peer_holds_rate(chip, substream->stream)) {
		dev_dbg(&chip->intf0->dev,
			"Cannot change rate to %u while the other stream holds %u\n",
			rate, chip->current_rate);
		return -EBUSY;
	}

	/* Independent of rate and of whether it changes */
	jockey3_pcm_set_n(chip, substream, hw_params);

	if (chip->current_rate == rate && chip->rate_valid) {
		dev_dbg(&chip->intf0->dev, "Rate already set to %u, skipping change\n",
			rate);
		jockey3_set_rate_committed(chip, substream->stream, true);
		return 0;
	}

	chip->rate_valid = false;
	jockey3_stop_urbs(chip);

	ret = jockey3_set_rate(chip, rate, false);
	if (ret != 0) {
		if (jockey3_err_device_gone(ret))
			dev_dbg(&chip->intf0->dev,
				"Rate change to %u abandoned; device is gone (%d)\n",
				rate, ret);
		else
			dev_err(&chip->intf0->dev,
				"Rate change to %u failed: %d\n", rate, ret);
		/*
		 * Best effort, at whatever rate the device is left at;
		 * jockey3_start_urbs() logs what it could not submit.
		 */
		jockey3_start_urbs(chip);
		return ret;
	}

	jockey3_set_current_rate(chip, rate);

	ret = jockey3_start_urbs(chip);
	if (ret < 0)
		return ret;

	chip->rate_valid = true;
	jockey3_set_rate_committed(chip, substream->stream, true);
	return 0;
}

static int jockey3_pcm_hw_params(struct snd_pcm_substream *substream,
				 struct snd_pcm_hw_params *hw_params)
{
	struct jockey3_chip *chip = snd_pcm_substream_chip(substream);
	int ret;

	dev_dbg(&chip->intf0->dev, "PCM hw_params rate %u\n", params_rate(hw_params));

	if (jockey3_is_disconnected(chip))
		return -ENODEV;

	/*
	 * Programming a rate calls usb_set_interface(), which the USB core
	 * serializes against usb_disconnect() with the device lock and nothing
	 * else; both reach remove_intf_ep_devs(), whose only guard is the
	 * unlocked bitfield intf->ep_devs_created.
	 *
	 * Not a plain usb_lock_device(): the ALSA core holds
	 * runtime->buffer_mutex here, and an unplug holds the device lock while
	 * it waits for pcm->open_mutex, which a concurrent close and prepare
	 * can make depend on buffer_mutex. Lockdep does not see that cycle, as
	 * it does not validate device locks. The helper below polls instead,
	 * and gives up once the device or the interface is going away, or after
	 * a second. A rate change on the other direction holds the lock for
	 * about a quarter of that.
	 *
	 * The lock cannot move down into ploytec_initialize_device(): that also
	 * runs from callbacks the USB core makes with the lock already held,
	 * and it is not recursive. It goes outside rate_mutex, which is the
	 * order those callbacks take the two in.
	 */
	ret = usb_lock_device_for_reset(chip->dev, chip->intf0);
	if (ret < 0) {
		dev_dbg(&chip->intf0->dev, "hw_params: no device lock: %d\n", ret);
		return ret == -EINTR ? -ENODEV : ret;
	}

	ret = jockey3_pcm_apply_params(chip, substream, hw_params);
	usb_unlock_device(chip->dev);
	return ret;
}

/*
 * Release this direction's claim on the hardware rate. The URB ring is
 * deliberately left running (see the top-of-file DOC); all this hands back is
 * the right of the other direction -- or of this one, on a re-run of
 * hw_params -- to program a different rate.
 */
static int jockey3_pcm_hw_free(struct snd_pcm_substream *substream)
{
	struct jockey3_chip *chip = snd_pcm_substream_chip(substream);

	jockey3_set_rate_committed(chip, substream->stream, false);
	return 0;
}

static const struct snd_pcm_ops jockey3_pcm_ops = {
	.open = jockey3_pcm_open,
	.close = jockey3_pcm_close,
	.hw_params = jockey3_pcm_hw_params,
	.hw_free = jockey3_pcm_hw_free,
	.prepare = jockey3_pcm_prepare,
	.trigger = jockey3_pcm_trigger,
	.sync_stop = jockey3_pcm_sync_stop,
	.pointer = jockey3_pcm_pointer,
};

static int jockey3_midi_in_open(struct snd_rawmidi_substream *substream)
{
	struct jockey3_chip *chip = substream->rmidi->private_data;

	if (jockey3_is_disconnected(chip))
		return -ENODEV;

	return 0;
}

/*
 * Normally trigger(0) has already cleared the pointer, but the rawmidi core can
 * reach close without it (an interrupted drain, or close_substream() with
 * cleanup suppressed), so drop it here too rather than leave a dangling
 * reference for the URB callback.
 */
static int jockey3_midi_in_close(struct snd_rawmidi_substream *substream)
{
	struct jockey3_chip *chip = substream->rmidi->private_data;

	guard(spinlock_irqsave)(&chip->midi_lock);
	if (chip->midi_in_substream == substream)
		chip->midi_in_substream = NULL;

	return 0;
}

static void jockey3_midi_in_trigger(struct snd_rawmidi_substream *substream, int up)
{
	struct jockey3_chip *chip = substream->rmidi->private_data;

	guard(spinlock_irqsave)(&chip->midi_lock);
	chip->midi_in_substream = up ? substream : NULL;
}

static int jockey3_midi_out_open(struct snd_rawmidi_substream *substream)
{
	struct jockey3_chip *chip = substream->rmidi->private_data;

	if (jockey3_is_disconnected(chip))
		return -ENODEV;

	/*
	 * Start every session from a clean Running Status state: a writer that
	 * closed mid-message would otherwise have the next one's bytes expanded
	 * against its stale status.
	 */
	scoped_guard(spinlock_irqsave, &chip->midi_lock)
		memset(&chip->midi_state, 0, sizeof(chip->midi_state));
	return 0;
}

/* See jockey3_midi_in_close() for why the pointer is cleared here as well. */
static int jockey3_midi_out_close(struct snd_rawmidi_substream *substream)
{
	struct jockey3_chip *chip = substream->rmidi->private_data;

	guard(spinlock_irqsave)(&chip->midi_lock);
	if (chip->midi_out_substream == substream)
		chip->midi_out_substream = NULL;

	return 0;
}

static void jockey3_midi_out_trigger(struct snd_rawmidi_substream *substream, int up)
{
	struct jockey3_chip *chip = substream->rmidi->private_data;

	guard(spinlock_irqsave)(&chip->midi_lock);
	chip->midi_out_substream = up ? substream : NULL;
}

static const struct snd_rawmidi_ops jockey3_midi_in_ops = {
	.open = jockey3_midi_in_open,
	.close = jockey3_midi_in_close,
	.trigger = jockey3_midi_in_trigger
};

static const struct snd_rawmidi_ops jockey3_midi_out_ops = {
	.open = jockey3_midi_out_open,
	.close = jockey3_midi_out_close,
	.trigger = jockey3_midi_out_trigger
};

static int jockey3_initialize(struct jockey3_chip *chip, int model)
{
	int ret;
	int rate;
	u32 fw_version = 0;

	/*
	 * Let the device finish booting before speaking to it.
	 *
	 * After a mains power cycle the Jockey 3 enumerates and answers control
	 * transfers while its audio engine is still coming up. Initialize it in
	 * that window and the engine never starts: every control transfer
	 * succeeds, the rate reads back correctly, ALSA accepts playback, and the
	 * device is silent -- capture returns bit-exact zero and nothing is
	 * logged. A USB re-enumeration does not provoke it; only a real
	 * power-off does, because the device is self-powered and a VBUS cut is
	 * merely a cable unplug to it.
	 *
	 * The threshold is sharp: the device needs between 144 and 156 ms after
	 * enumeration, below which the engine fails to start every time. 250 ms
	 * rather than the smallest passing value, because the time this driver
	 * otherwise takes to reach its first transfer is host-dependent, so a
	 * value that only topped that up would erode on a faster machine.
	 *
	 * Placed here rather than in ploytec_initialize_device() because that
	 * runs twice per probe -- once below, once via jockey3_set_rate() -- and
	 * again on every rate change. This point runs once, and is the last
	 * before the driver's first EP0 transfer; everything above it in probe()
	 * is ALSA and USB core bookkeeping.
	 *
	 * See re/usb/init_timing_comparison.md for the measurements.
	 */
	msleep(250);

	/*
	 * Retry a device that refuses, not one that has stopped answering:
	 * ploytec_initialize_device() gives up after the first EP0 timeout, and
	 * retrying here would spend that timeout ten times over in probe.
	 */
	for (int retry = 10; retry > 0; retry--) {
		ret = jockey3_initialize_ploytec(chip, &fw_version);
		if (ret == 0 || ploytec_ctrl_ep_unresponsive(ret))
			break;
		usleep_range(50000, 100000); /* Wait 50-100 ms before retrying */
	}
	if (ret < 0) {
		dev_err(&chip->intf0->dev, "Failed to initialize Ploytec: %d\n", ret);
		return ret;
	}

	/*
	 * See ploytec_get_firmware() for the packing. 0 if the device refused the
	 * request, which is not fatal and has been logged.
	 */
	if (fw_version)
		dev_info(&chip->intf0->dev, CARD_NAME " %s Firmware 0x%02x v%d.%d.%d\n",
			 jockey3_model_name(model),
			 (fw_version >> 16) & 0xFF, (fw_version >> 8) & 0xFF,
			 (fw_version >> 4) & 0x0F, fw_version & 0x0F);

	dev_dbg(&chip->intf0->dev, "Using the %s codec\n", ploytec_codec_name);

	rate = 44100;	// default sample rate at power-on
	scoped_guard(mutex, &chip->rate_mutex)
		jockey3_set_current_rate(chip, rate);

	ret = jockey3_set_rate(chip, rate, true);
	if (ret < 0)
		return ret;

	/*
	 * Fail the probe: a device that cannot accept its URBs has no working
	 * audio and no MIDI OUT.
	 */
	ret = jockey3_start_urbs(chip);
	if (ret < 0) {
		dev_err(&chip->intf0->dev, "Failed to start URBs during initialization: %d\n",
			ret);
		return ret;
	}
	scoped_guard(mutex, &chip->rate_mutex)
		chip->rate_valid = true;

	dev_dbg(&chip->intf0->dev, "Initialization complete.\n");

	return 0;
}

/*
 * Free everything jockey3_probe() allocated into @chip, and give the card slot
 * back. NULL-safe throughout, so it is correct at any point of a half-built
 * probe as well as at the end of the device's life.
 *
 * Two rules govern what may go in here, both stemming from where it runs:
 * card->private_free, i.e. after the last file descriptor on the card is
 * closed, which on an unplug is arbitrarily long after jockey3_disconnect().
 *
 *  - No USB *operation* may be attempted. The objects are still allocated,
 *    since jockey3_probe() references each and this function drops them, but
 *    they are unbound by now and the hardware may be gone. Reading is safe,
 *    talking is not. The dev_dbg(&chip->intf0->dev, ...) idiom is avoided too:
 *    the interface is no longer ours, so the attribution would be wrong.
 *  - The URBs must already be dead. jockey3_disconnect() kills them, and so
 *    does probe's error path, both before the card is released.
 */
static void jockey3_free_resources(struct jockey3_chip *chip)
{
	int i;

	for (i = 0; i < JOCKEY3_N_URBS; i++) {
		usb_free_urb(chip->playback.urbs[i]);
		kfree(chip->playback.bufs[i]);
		usb_free_urb(chip->capture.urbs[i]);
		kfree(chip->capture.bufs[i]);
	}
	usb_free_urb(chip->midi_in_urb);
	kfree(chip->midi_in_buf);

	mutex_destroy(&chip->rate_mutex);

	jockey3_release_slot(chip->dev_idx);

	/* Last, reversing jockey3_probe(): everything above may read these. */
	usb_put_intf(chip->intf1);
	usb_put_intf(chip->intf0);
	usb_put_dev(chip->dev);
}

static void jockey3_card_free(struct snd_card *card)
{
	jockey3_free_resources(card->private_data);
}

static int jockey3_init_midi_urb(struct jockey3_chip *chip)
{
	struct usb_device *dev = chip->dev;

	memset(&chip->midi_state, 0, sizeof(chip->midi_state));
	chip->midi_out_acc = 0;

	chip->midi_in_buf = kmalloc(PLOYTEC_PKT_SIZE, GFP_KERNEL);
	if (!chip->midi_in_buf)
		return -ENOMEM;

	chip->midi_in_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!chip->midi_in_urb)
		return -ENOMEM;

	usb_fill_bulk_urb(chip->midi_in_urb, dev,
			  usb_rcvbulkpipe(dev, PLOYTEC_EP_NUM_MIDI_IN),
			  chip->midi_in_buf, PLOYTEC_PKT_SIZE,
			  jockey3_midi_in_callback, chip);

	return 0;
}

static int jockey3_init_playback_urbs(struct jockey3_chip *chip)
{
	struct usb_device *dev = chip->dev;
	int i;

	for (i = 0; i < JOCKEY3_N_URBS; i++) {
		chip->playback.bufs[i] = kzalloc(JOCKEY3_PLAYBACK_XFER_SIZE, GFP_KERNEL);
		if (!chip->playback.bufs[i])
			return -ENOMEM;

		chip->playback.urbs[i] = usb_alloc_urb(0, GFP_KERNEL);
		if (!chip->playback.urbs[i])
			return -ENOMEM;

		usb_fill_bulk_urb(chip->playback.urbs[i], dev,
				  usb_sndbulkpipe(dev, PLOYTEC_EP_NUM_PCM_OUT),
				  chip->playback.bufs[i], JOCKEY3_PLAYBACK_XFER_SIZE,
				  jockey3_playback_callback, chip);
	}

	return 0;
}

static int jockey3_init_capture_urbs(struct jockey3_chip *chip)
{
	struct usb_device *dev = chip->dev;
	int i;

	for (i = 0; i < JOCKEY3_N_URBS; i++) {
		chip->capture.bufs[i] = kzalloc(JOCKEY3_CAPTURE_XFER_SIZE, GFP_KERNEL);
		if (!chip->capture.bufs[i])
			return -ENOMEM;

		chip->capture.urbs[i] = usb_alloc_urb(0, GFP_KERNEL);
		if (!chip->capture.urbs[i])
			return -ENOMEM;

		usb_fill_bulk_urb(chip->capture.urbs[i], dev,
				  usb_rcvbulkpipe(dev, PLOYTEC_EP_NUM_PCM_IN),
				  chip->capture.bufs[i], JOCKEY3_CAPTURE_XFER_SIZE,
				  jockey3_capture_callback, chip);
	}

	return 0;
}

static bool jockey3_has_bulk_endpoint(struct usb_interface *intf, u8 ep_num, bool out)
{
	struct usb_host_interface *alts;
	int i;

	/*
	 * Alt 1 only: it is the setting ploytec_initialize_device() selects
	 * and the one the URBs run on. Alt 0 has no endpoints on this device,
	 * so an endpoint found only there would pass a check over every
	 * altsetting and then fail at URB submission.
	 */
	alts = usb_altnum_to_altsetting(intf, 1);
	if (!alts)
		return false;

	for (i = 0; i < alts->desc.bNumEndpoints; i++) {
		struct usb_endpoint_descriptor *epd = &alts->endpoint[i].desc;

		if (out) {
			if (usb_endpoint_is_bulk_out(epd) &&
			    usb_endpoint_num(epd) == ep_num)
				return true;
		} else {
			if (usb_endpoint_is_bulk_in(epd) &&
			    usb_endpoint_num(epd) == ep_num)
				return true;
		}
	}
	return false;
}

static int jockey3_validate_endpoints(struct usb_interface *intf0, struct usb_interface *intf1)
{
	if (!jockey3_has_bulk_endpoint(intf0, PLOYTEC_EP_NUM_PCM_OUT, true) ||
	    !jockey3_has_bulk_endpoint(intf0, PLOYTEC_EP_NUM_MIDI_IN, false)) {
		dev_err(&intf0->dev, "Required bulk endpoints not found on Interface 0 (OUT: 0x%02x, IN: 0x%02x)\n",
			PLOYTEC_EP_NUM_PCM_OUT, PLOYTEC_EP_NUM_MIDI_IN);
		return -ENODEV;
	}

	if (!jockey3_has_bulk_endpoint(intf1, PLOYTEC_EP_NUM_PCM_IN, false)) {
		dev_err(&intf0->dev, "Required bulk IN endpoint not found on Interface 1 (IN: 0x%02x)\n",
			PLOYTEC_EP_NUM_PCM_IN);
		return -ENODEV;
	}
	return 0;
}

/*
 * Channel maps.
 *
 * This device exposes several independent stereo pairs, which is a different
 * thing from a multichannel speaker arrangement -- and speaker positions are
 * all the chmap enum can express. Claiming, say, RL/RR for the headphone pair
 * would invite an audio server to treat a cue output as rear speakers, so the
 * discrete pairs are reported as SNDRV_CHMAP_UNKNOWN.
 *
 * The one exception is the playback Master pair, which is marked FL/FR so that
 * userspace (PipeWire and friends) can identify the device's primary output.
 * There is no equivalent notion for the inputs, so capture is left entirely
 * unpositioned.
 *
 * Physical layout (see Documentation/sound/cards/jockey3.rst):
 *   Playback: 1-2 Master Out L/R, 3-4 Headphone L/R
 *   Capture:  1-2 Input 1 L/R, 3-4 Input 2 L/R, 5-6 Microphone
 *
 * The microphone is mono: the balanced input stage feeds the same analog
 * signal to both converters, so channels 5 and 6 carry identical content.
 */
static const struct snd_pcm_chmap_elem jockey3_playback_chmap[] = {
	{ .channels = 4,
	  .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR,
		   SNDRV_CHMAP_UNKNOWN, SNDRV_CHMAP_UNKNOWN } },
	{ }
};

static const struct snd_pcm_chmap_elem jockey3_capture_chmap[] = {
	{ .channels = 6,
	  .map = { SNDRV_CHMAP_UNKNOWN, SNDRV_CHMAP_UNKNOWN,
		   SNDRV_CHMAP_UNKNOWN, SNDRV_CHMAP_UNKNOWN,
		   SNDRV_CHMAP_UNKNOWN, SNDRV_CHMAP_UNKNOWN } },
	{ }
};

static int jockey3_init_pcm(struct jockey3_chip *chip)
{
	int ret = snd_pcm_new(chip->card, CARD_NAME " Audio", 0, 1, 1, &chip->pcm);

	if (ret < 0)
		return ret;

	strscpy(chip->pcm->name, CARD_NAME " Audio", sizeof(chip->pcm->name));
	chip->pcm->private_data = chip;
	snd_pcm_set_ops(chip->pcm, SNDRV_PCM_STREAM_PLAYBACK, &jockey3_pcm_ops);
	snd_pcm_set_ops(chip->pcm, SNDRV_PCM_STREAM_CAPTURE, &jockey3_pcm_ops);
	snd_pcm_set_managed_buffer_all(chip->pcm, SNDRV_DMA_TYPE_VMALLOC, NULL, 0, 0);

	ret = snd_pcm_add_chmap_ctls(chip->pcm, SNDRV_PCM_STREAM_PLAYBACK,
				     jockey3_playback_chmap, 4, 0, NULL);
	if (ret < 0)
		return ret;

	return snd_pcm_add_chmap_ctls(chip->pcm, SNDRV_PCM_STREAM_CAPTURE,
				      jockey3_capture_chmap, 6, 0, NULL);
}

static int jockey3_init_midi(struct jockey3_chip *chip)
{
	int ret = snd_rawmidi_new(chip->card, CARD_NAME " MIDI", 0, 1, 1, &chip->rmidi);

	if (ret < 0)
		return ret;

	chip->rmidi->private_data = chip;
	strscpy(chip->rmidi->name, CARD_NAME " MIDI", sizeof(chip->rmidi->name));
	snd_rawmidi_set_ops(chip->rmidi, SNDRV_RAWMIDI_STREAM_INPUT, &jockey3_midi_in_ops);
	snd_rawmidi_set_ops(chip->rmidi, SNDRV_RAWMIDI_STREAM_OUTPUT, &jockey3_midi_out_ops);
	chip->rmidi->info_flags = SNDRV_RAWMIDI_INFO_INPUT |
				  SNDRV_RAWMIDI_INFO_OUTPUT |
				  SNDRV_RAWMIDI_INFO_DUPLEX;
	return 0;
}

static void jockey3_setup_card_names(struct jockey3_chip *chip, int driver_info)
{
	/*
	 * card->driver is only char[16] and is what shows up as the card ID in
	 * /proc/asound, so it holds a short model identifier rather than the
	 * module name (which would be silently truncated).
	 */
	strscpy(chip->card->driver, "Jockey3", sizeof(chip->card->driver));
	strscpy(chip->card->shortname, CARD_NAME, sizeof(chip->card->shortname));
	strscpy(chip->card->mixername, CARD_NAME, sizeof(chip->card->mixername));

	snprintf(chip->card->longname, sizeof(chip->card->longname),
		 "%s %s at USB %s", CARD_NAME, jockey3_model_name(driver_info),
		 dev_name(&chip->dev->dev));
}

static int jockey3_probe(struct usb_interface *intf, const struct usb_device_id *usb_id)
{
	struct usb_device *dev = interface_to_usbdev(intf);
	struct usb_interface *intf1;
	struct snd_card *card;
	struct jockey3_chip *chip;
	unsigned int dev_idx;
	int ret;

	if (intf->cur_altsetting->desc.bInterfaceNumber != 0)
		return -ENODEV;

	intf1 = usb_ifnum_to_if(dev, 1);
	if (!intf1)
		return -ENODEV;

	ret = jockey3_validate_endpoints(intf, intf1);
	if (ret < 0)
		return ret;

	ret = jockey3_claim_slot();
	if (ret < 0)
		return ret;
	dev_idx = ret;

	/*
	 * Deliberately not snd_devm_card_new(); see DOC: Resource lifetime. What
	 * the card needs until its last user is gone is freed from
	 * card->private_free, set below.
	 */
	ret = snd_card_new(&intf->dev, index[dev_idx], id[dev_idx], THIS_MODULE,
			   sizeof(struct jockey3_chip), &card);
	if (ret < 0)
		goto err_free_idx;

	chip = card->private_data;
	chip->dev_idx = dev_idx;

	chip->card = card;
	/*
	 * The card outlives the unbind, so these pointers must too:
	 * snd_card_free_when_closed() defers the release until userspace closes
	 * the card, while usb_disconnect() device_unregister()s the interfaces
	 * as soon as the device leaves.
	 *
	 * This keeps the memory valid, not the device usable -- the interfaces
	 * are still unbound and every transfer through them fails.
	 * JOCKEY3_FLAG_DISCONNECTED remains the thing to test.
	 */
	chip->dev = usb_get_dev(dev);
	chip->intf0 = usb_get_intf(intf);
	chip->intf1 = usb_get_intf(intf1);
	chip->flags = 0;

	spin_lock_init(&chip->midi_lock);
	spin_lock_init(&chip->playback.lock);
	spin_lock_init(&chip->capture.lock);
	mutex_init(&chip->rate_mutex);

	init_usb_anchor(&chip->playback.anchor);
	init_usb_anchor(&chip->capture.anchor);
	init_waitqueue_head(&chip->playback.drain_wait);
	init_waitqueue_head(&chip->capture.drain_wait);

	/*
	 * Arm the release path only now that everything it touches exists --
	 * jockey3_free_resources() calls mutex_destroy() on rate_mutex, so it
	 * must not become reachable before mutex_init() above. From here on
	 * every failure goes to err_free_card, and the card slot is given back
	 * by jockey3_free_resources() rather than by err_free_idx. Keep this
	 * assignment below the initialization block: nothing fallible may be
	 * inserted between them.
	 */
	card->private_free = jockey3_card_free;
	/*
	 * card->private_data is zeroed by snd_card_new(), but be explicit:
	 * this one is load-bearing for the stop bookkeeping.
	 */
	atomic_set(&chip->playback.urbs_in_flight, 0);
	atomic_set(&chip->capture.urbs_in_flight, 0);
	/*
	 * Default N until the first hw_params() picks a period-tuned value
	 * (jockey3_pcm_set_n()); matches the width the URB buffers below are
	 * actually allocated at, and jockey3_init_out_buf() primes.
	 */
	chip->playback.n_pkts = JOCKEY3_PLAYBACK_N;
	chip->capture.n_pkts = JOCKEY3_CAPTURE_N;
	INIT_DELAYED_WORK(&chip->stall_work, jockey3_stall_work);

	ret = jockey3_init_midi_urb(chip);
	if (ret < 0)
		goto err_free_card;

	ret = jockey3_init_playback_urbs(chip);
	if (ret < 0)
		goto err_free_card;

	ret = jockey3_init_capture_urbs(chip);
	if (ret < 0)
		goto err_free_card;

	/* Interface 1 owns the capture endpoint (0x86) */
	ret = usb_driver_claim_interface(&jockey3_driver, intf1, chip);
	if (ret < 0)
		goto err_free_card;

	ret = jockey3_init_pcm(chip);
	if (ret < 0)
		goto err_free_card;

	ret = jockey3_init_midi(chip);
	if (ret < 0)
		goto err_free_card;

	jockey3_setup_card_names(chip, usb_id->driver_info);

	if (card->id[0] == '\0')
		snd_card_set_id(card, "RJ3");

	usb_set_intfdata(intf, chip);
	ret = jockey3_initialize(chip, usb_id->driver_info);
	if (ret < 0)
		goto err_free_card;

	ret = snd_card_register(card);
	if (ret < 0)
		goto err_free_card;

	return 0;

err_free_card:
	/*
	 * Same order as jockey3_disconnect(): latch DISCONNECTED, kill the URBs,
	 * and only then let go of interface 1 and the card. All of it is safe on
	 * a half-built chip -- the locks, anchors and work item are initialized
	 * above with no failure point between, and everything
	 * jockey3_free_resources() touches is NULL until it is allocated.
	 *
	 * snd_card_free_when_closed() rather than snd_card_free(), as in
	 * jockey3_disconnect(); see DOC: Resource lifetime.
	 *
	 * probe() owns the usb_device lock, as usb_driver_claim_interface()
	 * requires, and every unbind takes the same lock (see
	 * jockey3_disconnect()), so interface 1 cannot be unbound from sysfs
	 * while this unwinds.
	 */
	usb_set_intfdata(intf, NULL);
	set_bit(JOCKEY3_FLAG_DISCONNECTED, &chip->flags);
	scoped_guard(mutex, &chip->rate_mutex)
		jockey3_stop_urbs(chip);
	usb_driver_release_interface(&jockey3_driver, intf1);
	snd_card_free_when_closed(card);
	return ret;

err_free_idx:
	/* Only reached before the card exists */
	jockey3_release_slot(dev_idx);
	return ret;
}

static void jockey3_disconnect(struct usb_interface *intf)
{
	struct jockey3_chip *chip = usb_get_intfdata(intf);
	struct usb_interface *other;

	/*
	 * Latch DISCONNECTED first. Every ALSA entry point tests it on the way
	 * in, so setting it before anything else is torn down closes the window
	 * where e.g. jockey3_pcm_hw_params() had already passed its check and
	 * would go on to resubmit URBs we just killed.
	 *
	 * The driver is bound to both interfaces, and either can be unbound
	 * first: interface 1 goes alone on a sysfs unbind or a usbfs
	 * DISCONNECT_CLAIM, and goes first when the driver is detached. Losing
	 * either means the card is going away -- interface 1 owns the capture
	 * endpoint -- so whichever disconnects first tears everything down and
	 * releases the other. test_and_set_bit() picks it: the other's
	 * disconnect, recursing from the release below, finds the bit set and
	 * only clears its intfdata. probe's error path sets the bit itself
	 * before it releases interface 1, for the same reason.
	 */
	if (chip && !test_and_set_bit(JOCKEY3_FLAG_DISCONNECTED, &chip->flags)) {
		other = intf == chip->intf0 ? chip->intf1 : chip->intf0;

		/*
		 * Under rate_mutex, like every other stop and start of the
		 * rings once the card is registered. Only a PCM parameter
		 * refinement can hold it here, and only for a moment: a rate
		 * change runs under the device lock this unbind holds.
		 */
		scoped_guard(mutex, &chip->rate_mutex)
			jockey3_stop_urbs(chip);

		/*
		 * Release the other interface here, not from card->private_free:
		 * that runs when the last file descriptor is closed, by which time
		 * usb_disconnect() may already have freed the interface.
		 *
		 * The two disconnects never overlap: every unbind of either
		 * interface holds the usb_device lock. usb_disconnect() holds it
		 * throughout, and a sysfs unbind or driver detach takes it first
		 * because usb_bus_type sets need_parent_lock. So the other
		 * interface's disconnect runs inside this call, and the chip is not
		 * freed under it.
		 */
		usb_driver_release_interface(&jockey3_driver, other);

		/*
		 * snd_card_free_when_closed() disconnects the card now and frees
		 * it once userspace has closed it, without blocking; see DOC:
		 * Resource lifetime. It runs snd_pcm_stop(DISCONNECTED) under the
		 * stream lock on the way, which drives our .trigger and clears
		 * 'running' with the proper locking, so there is nothing to clear
		 * here by hand. @chip lives in card->private_data and may be gone
		 * the moment this returns, so nothing below may touch it.
		 */
		snd_card_free_when_closed(chip->card);
	}
	usb_set_intfdata(intf, NULL);
}

/*
 * Bring the device back up after a suspend or a reset: the initialization
 * handshake if @init, then the rate, then the URBs. Caller holds rate_mutex.
 *
 * Stops at the first EP0 step that fails, since on a device that does not
 * answer each one waits out a full control timeout. The URBs are started
 * regardless: that also schedules jockey3_stall_work(), which reports a
 * device that stayed silent. A device that did not come back at all is
 * NOTATTACHED and on its way to jockey3_disconnect(), so it gets nothing.
 *
 * A failure leaves @rate_valid clear, so the next jockey3_pcm_hw_params()
 * programs the device again.
 *
 * Return: the first error, or 0.
 */
static int jockey3_bring_up(struct jockey3_chip *chip, bool init)
{
	int ret = 0;
	int err;

	lockdep_assert_held(&chip->rate_mutex);

	chip->rate_valid = false;

	if (chip->dev->state == USB_STATE_NOTATTACHED)
		return -ENODEV;

	if (init)
		ret = jockey3_initialize_ploytec(chip, NULL);

	/* Unconditionally, as the vendor sequence does */
	if (!ret)
		ret = jockey3_set_rate(chip, chip->current_rate, true);

	err = jockey3_start_urbs(chip);
	if (!ret)
		ret = err;

	chip->rate_valid = !ret;
	return ret;
}

static int jockey3_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct jockey3_chip *chip = usb_get_intfdata(intf);

	if (chip && intf == chip->intf0) {
		dev_dbg(&intf->dev, "USB suspend, stopping URBs\n");

		/*
		 * Holds every PCM ioctl from here on in the ALSA core's
		 * snd_power_wait() until jockey3_restore_device() sets D0, so
		 * none of them reaches the hardware while it is down. This
		 * driver does no autosuspend, so every suspend here is a system
		 * one.
		 */
		snd_power_change_state(chip->card, SNDRV_CTL_POWER_D3hot);

		/* Notify ALSA core to transition state and unblock userspace */
		snd_pcm_suspend_all(chip->pcm);

		scoped_guard(mutex, &chip->rate_mutex)
			jockey3_stop_urbs(chip);
	}
	return 0;
}

static int jockey3_restore_device(struct jockey3_chip *chip, bool reset)
{
	int ret;

	/*
	 * The URBs are started even when a step fails. The USB core only logs
	 * a failed resume and keeps the driver bound, and a ring that then
	 * stays silent is what jockey3_stall_work() reports. The first error
	 * is still returned.
	 */
	scoped_guard(mutex, &chip->rate_mutex)
		ret = jockey3_bring_up(chip, reset);

	/*
	 * Releases the PCM ioctls jockey3_suspend() held, once the ring is
	 * back. Whatever the bring-up returned: left in D3hot, every PCM ioctl
	 * on the card would block until it is unplugged.
	 */
	snd_power_change_state(chip->card, SNDRV_CTL_POWER_D0);
	return ret;
}

static int jockey3_resume(struct usb_interface *intf)
{
	struct jockey3_chip *chip = usb_get_intfdata(intf);

	if (chip && intf == chip->intf0) {
		dev_dbg(&intf->dev, "USB resume, restoring device\n");
		return jockey3_restore_device(chip, false);
	}
	return 0;
}

static int jockey3_reset_resume(struct usb_interface *intf)
{
	struct jockey3_chip *chip = usb_get_intfdata(intf);

	if (chip && intf == chip->intf0) {
		dev_dbg(&intf->dev, "USB reset resume, restoring device\n");
		return jockey3_restore_device(chip, true);
	}
	return 0;
}

/*
 * A reset of the device, which this driver never starts itself: usbfs
 * USBDEVFS_RESET, say, or another driver on the same device. With these two
 * callbacks the USB core keeps the driver bound across it; without them it
 * would unbind and probe again, and the card would go away under its users.
 *
 * rate_mutex is taken and released within each callback rather than held
 * across the reset. The USB core calls post_reset() only for an interface
 * that is still bound, so a lock handed over from pre_reset() could be left
 * held for good. In between, the resetting thread holds the USB device lock,
 * which keeps jockey3_pcm_hw_params() off the hardware.
 */
static int jockey3_pre_reset(struct usb_interface *intf)
{
	struct jockey3_chip *chip = usb_get_intfdata(intf);

	if (chip && intf == chip->intf0) {
		scoped_guard(mutex, &chip->rate_mutex)
			jockey3_stop_urbs(chip);

		/*
		 * Running streams lost their place. Told only now: a stream
		 * that restarted before the stop would lose its data as well,
		 * without a second xrun. One that starts from here on gets the
		 * ring post_reset() starts.
		 */
		jockey3_report_xrun(&chip->playback);
		jockey3_report_xrun(&chip->capture);
	}
	return 0;
}

static int jockey3_post_reset(struct usb_interface *intf)
{
	struct jockey3_chip *chip = usb_get_intfdata(intf);
	int ret;

	if (chip && intf == chip->intf0) {
		scoped_guard(mutex, &chip->rate_mutex)
			ret = jockey3_bring_up(chip, true);
		if (ret && !jockey3_err_device_gone(ret))
			dev_err(&intf->dev, "Could not bring the device up after a reset: %d\n",
				ret);
	}

	/* Never non-zero: that would have the USB core rebind the interface */
	return 0;
}

static const struct usb_device_id jockey3_ids[] = {
	{ USB_DEVICE(RELOOP_VENDOR_ID, RELOOP_JOCKEY3_ME_PID), .driver_info = JOCKEY3_ME },
	{ USB_DEVICE(RELOOP_VENDOR_ID, RELOOP_JOCKEY3_REMIX_PID), .driver_info = JOCKEY3_REMIX },
	{}
};
MODULE_DEVICE_TABLE(usb, jockey3_ids);

static struct usb_driver jockey3_driver = {
	.name = "snd-reloop-jockey3",
	/*
	 * Tear our own URBs down rather than having the core do it first.
	 *
	 * Without this, usb_unbind_interface() calls usb_disable_interface()
	 * before jockey3_disconnect(), so on an ordinary module unload the whole
	 * ring retires with -ESHUTDOWN while the driver still believes it is
	 * running -- indistinguishable, from inside the completion handler, from
	 * an endpoint torn down behind our back. jockey3_disconnect() already
	 * kills every URB, which is exactly the contract this flag asks for.
	 *
	 * It applies only while the device is still attached; on a physical
	 * unplug the core kills the URBs first regardless, which is why the
	 * completion path also tests USB_STATE_NOTATTACHED.
	 */
	.soft_unbind = 1,
	.probe = jockey3_probe,
	.disconnect = jockey3_disconnect,
	.pre_reset = jockey3_pre_reset,
	.post_reset = jockey3_post_reset,
	.suspend = jockey3_suspend,
	.resume = jockey3_resume,
	.reset_resume = jockey3_reset_resume,
	.id_table = jockey3_ids
};

module_usb_driver(jockey3_driver);

MODULE_AUTHOR("Frank van de Pol <fvdpol@gmail.com>");
MODULE_DESCRIPTION(CARD_NAME " ALSA Driver");
MODULE_LICENSE("GPL");
