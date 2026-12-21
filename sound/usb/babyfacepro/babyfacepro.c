// SPDX-License-Identifier: GPL-2.0-only
/*
 * RME Babyface Pro / Pro FS - proprietary-mode USB audio driver
 *
 * Core driver: USB vendor requests + cold init, interrupt-URB PCM
 * streaming, the mixer-state replay after a resume, and
 * the card lifecycle (probe/disconnect/PM/module entry).
 *
 * See babyfacepro.h for the shared device state and register map,
 * and babyfacepro-ctl.c for the ALSA control surface.
 */
#include <linux/delay.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/workqueue.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>

#include "babyfacepro.h"

/* rate = family_base << (alt - 1): three rate families (32k / 44.1k /
 * 48k), three interface speeds.  Measured on hardware, all nine rates,
 * through the family register alone (2026-09-16).
 *
 * 64 kHz is the 32 kHz family at x2, not a 64 kHz base at x1.  Both clock
 * 64 kHz at pitch 0, but a 64 kHz base on alt 1 needs 64000 x 56 B =
 * 3584 kB/s, which is exactly alt 1's 448-byte packet ceiling: any
 * positive varispeed then runs off the end of the bus, and the device
 * delivers the mirrored rate instead (asked +5 %, got -5 %).  At x2 the
 * frame is 40 B, so the same 64 kHz costs 2560 kB/s against a 5120 kB/s
 * ceiling.  Same reasoning puts 128 kHz on alt 3 rather than alt 2.
 */
static const struct bf_rate bf_rates[] = {
	{  32000, BF_ALT_1, 56,  8 },
	{  44100, BF_ALT_1, 56,  8 },
	{  48000, BF_ALT_1, 56,  8 },
	{  64000, BF_ALT_2, 40, 16 },
	{  88200, BF_ALT_2, 40, 16 },
	{  96000, BF_ALT_2, 40, 16 },
	{ 128000, BF_ALT_3, 32, 32 },
	{ 176400, BF_ALT_3, 32, 32 },
	{ 192000, BF_ALT_3, 32, 32 },
};

static const unsigned int bf_rate_list[ARRAY_SIZE(bf_rates)] = {
	32000, 44100, 48000, 64000, 88200,
	96000, 128000, 176400, 192000,
};

const struct snd_pcm_hw_constraint_list bf_rates_constraint = {
	.count = ARRAY_SIZE(bf_rate_list),
	.list = bf_rate_list,
	.mask = 0,
};

const struct bf_rate *bf_rate_lookup(unsigned int rate)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(bf_rates); i++)
		if (bf_rates[i].rate == rate)
			return &bf_rates[i];
	return NULL;
}

unsigned int bf_rate_family(const struct bf_rate *r)
{
	switch (r->rate >> (r->alt - 1)) {
	case 32000:
		return 0;
	case 44100:
		return 1;
	default:
		return 2;
	}
}

/* Timeout for every vendor control transfer (ms). */
#define BF_CTL_TIMEOUT		1000

int bf_vendor_write(struct snd_usb_babyface *chip, u8 req, u16 val, u16 idx)
{
	return usb_control_msg_send(chip->dev, 0, req,
				    USB_DIR_OUT | USB_TYPE_VENDOR |
				    USB_RECIP_DEVICE,
				    val, idx, NULL, 0, BF_CTL_TIMEOUT, GFP_KERNEL);
}

int bf_vendor_read(struct snd_usb_babyface *chip, u8 req, u16 idx, u8 *buf)
{
	return usb_control_msg_recv(chip->dev, 0, req,
				    USB_DIR_IN | USB_TYPE_VENDOR |
				    USB_RECIP_DEVICE,
				    0, idx, buf, 4, BF_CTL_TIMEOUT, GFP_KERNEL);
}

/* Composes and sends the BF_REG_KEEPALIVE_SETTINGS word from every
 * currently-tracked flag together (PROTOCOL.md: "keepalive 0x10 0x05CF
 * wVal = host settings-state register" - a single shared word, not
 * independent per-setting writes).  Clock source and Optical Out format
 * are tracked today; the single call site this replaces (which used to
 * hardcode 0x0001, i.e. "always Internal") is why this exists as its own
 * function rather than an inline write at each call site - the next
 * flag added to this word (EQ for Record, this driver's own upstream
 * follow-up list) just OR's in here too, instead of every caller needing
 * to remember every other bit.
 */
int bf_settings_write(struct snd_usb_babyface *chip)
{
	u16 w = chip->clock_optical ? BF_SETTINGS_CLOCK_OPTICAL :
				       BF_SETTINGS_CLOCK_INTERNAL;

	if (chip->optical_spdif)
		w |= BF_SETTINGS_OPTICAL_SPDIF;

	return bf_vendor_write(chip, BF_REQ_KEEPALIVE, w,
			       BF_REG_KEEPALIVE_SETTINGS);
}

/* Set the sample rate: the family register.  The firmware derives its
 * own DDS word from it; SET_INTERFACE(5, alt) (done in hw_params) is the
 * x1/x2/x4 speed.  This is exactly what the RME Windows driver sends on
 * a rate change (USBPcap, 2026-09-14, all fourteen changes): the family,
 * then the settings word, nothing else.  Measured on this driver's
 * target hardware for all nine rates with no quad in play (2026-09-16),
 * and to -1 ppm at 44.1 kHz against an NTP-disciplined clock.
 *
 * An earlier version of this branch had this register and measured it as
 * dead.  It was not: bf_cold_init()'s 0x0021 -> 0x05ff write is this
 * same register (0x05ff = 0x05cf | 0x0030) hardcoded to the 48 kHz
 * family, and it followed the write.  See bf_cold_init().
 */
int bf_clock_write(struct snd_usb_babyface *chip)
{
	const struct bf_rate *r = bf_rate_lookup(chip->rate);
	int ret;

	if (!r)
		return -EINVAL;
	ret = bf_vendor_write(chip, BF_REQ_KEEPALIVE,
			      bf_rate_family(r) << 4, BF_REG_RATE_FAMILY);
	if (ret < 0)
		return ret;
	return bf_settings_write(chip);
}

/* Varispeed: the 0x1B DDS quad.  It is a pitch RATIO applied on top of
 * the family rate, not a clock, so it carries no base rate and is the
 * same four words at every sample rate (measured 2026-09-16: a 48 kHz
 * quad over the 44.1 kHz family gives 44.1 kHz; the same quad at +5 %
 * gives 46305).  It is sticky: the device keeps the last ratio across
 * family writes, so pitch 0 must send the x1.0 quad rather than nothing.
 *
 * Only bank 2 is read on the Babyface Pro (one bank at a time swapped
 * between two quads: only bank 2 moved the clock).  It is the ratio's
 * period as a 24-bit word, 1.0 = 2^14 x 25 MHz / 48000 = 8533333.33, and
 * the firmware's constant is exact: sent exact it measures -1 ppm, sent
 * as RME's own Q16-truncated word (0x8234d3) it measures +14 ppm.  So
 * bank 2 is computed exactly.  Banks 0, 1 and 3 are sent as the RME
 * host software computes them - bank 0 the x1.0 period 12800000 scaled
 * by the pitch, banks 1 and 3 that value times fixed Q16 constants
 * (0xb9c2, 0xa3d7), truncated - so that a unit which reads a different
 * bank (the FS is not measured) sees exactly what Windows gives it.
 * Together this reproduces the cold-plug capture's quad at pitch 0 in
 * banks 0, 1 and 3, and improves on it in bank 2.
 *
 * Every quad must be followed by the settings keepalive or it does not
 * apply.  pitch is in 0.1 % steps, -50..50.
 */
int bf_pitch_write(struct snd_usb_babyface *chip, int pitch)
{
	const u64 num0 = 12800000ULL * 1000;		/* bank 0: 12800000 / (1 + p) */
	const u64 num2 = 409600000000000ULL;		/* bank 2: 4.096e11 * 1000 */
	u32 den0 = 1000 + pitch;
	u32 den2 = 48000 * den0;
	u64 b0 = div_u64(num0 + den0 / 2, den0);
	u64 b[4];
	int k, ret;

	b[0] = b0;
	b[1] = (b0 * 47554) >> 16;
	b[2] = div_u64(num2 + den2 / 2, den2);
	b[3] = (b0 * 41943) >> 16;

	for (k = 0; k < 4; k++) {
		ret = bf_vendor_write(chip, BF_REQ_DDS, (b[k] >> 8) & 0xffff,
				      ((b[k] & 0xff) << 8) | k);
		if (ret < 0)
			return ret;
	}
	return bf_settings_write(chip);
}

/* The cold-start init (cap_coldplug.pcap), verbatim from the user-space
 * reference (protocol::streaming_init).  Run at probe and after resume,
 * where the device state is unknown; a session start does not need it
 * (see babyface_stream_start()).
 */
int bf_cold_init(struct snd_usb_babyface *chip)
{
	const struct bf_rate *r;
	u16 w;
	int ret, i;

	for (i = 0; i <= 0x3d; i++) {
		if (i == 0x1e || i == 0x1f)
			continue;
		ret = bf_vendor_write(chip, BF_REQ_REG_CLEAR, 0x0000, i);
		if (ret < 0)
			return ret;
	}
	/* The varispeed quad, where the coldplug capture sends its x1.0
	 * quad.  At pitch 0 banks 0, 1 and 3 match the capture; bank 2 is
	 * the exact ratio (see bf_pitch_write).
	 */
	ret = bf_pitch_write(chip, chip->pitch);
	if (ret < 0)
		return ret;
	/* 0x1C status - the hardware-validated reference (protocol::
	 * streaming_init) sends it as an OUT write; Windows reads it.
	 * Both are tolerated; match the validated path.
	 */
	ret = bf_vendor_write(chip, BF_REQ_STATUS_2, 0x0000, 0x0000);
	if (ret < 0)
		return ret;
	/* The settings word and the family register in one write (0x05ff =
	 * 0x05cf | 0x0030).  The coldplug capture hardcodes 0x0021 here:
	 * family 48 kHz, clock internal.  Sent for the rate actually in use,
	 * this IS the rate write; hardcoded, it was the thing that reset every
	 * earlier family write to 48 kHz.
	 */
	r = bf_rate_lookup(chip->rate);
	if (!r)
		return -EINVAL;
	w = (bf_rate_family(r) << 4) |
	    (chip->clock_optical ? BF_SETTINGS_CLOCK_OPTICAL :
				   BF_SETTINGS_CLOCK_INTERNAL);
	if (chip->optical_spdif)
		w |= BF_SETTINGS_OPTICAL_SPDIF;
	ret = bf_vendor_write(chip, BF_REQ_KEEPALIVE, w,
			      BF_REG_KEEPALIVE_INIT);
	if (ret < 0)
		return ret;
	/* 0x17 wIdx=0x0000 does NOT touch the preamp state (0x003F). */
	ret = bf_vendor_write(chip, BF_REQ_PREAMP, 0x000c, 0x0000);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_PREAMP_COMMIT, 0x0000, 0x0000);
	if (ret < 0)
		return ret;
	for (i = 0; i < 2; i++) {
		ret = bf_vendor_write(chip, BF_REQ_KEEPALIVE, 0x0000, 0x3000);
		if (ret < 0)
			return ret;
	}
	for (i = 0; i < 3; i++) {
		ret = bf_vendor_write(chip, BF_REQ_KEEPALIVE, 0x0800, 0x0800);
		if (ret < 0)
			return ret;
	}
	return 0;
}

/* The last few units probed since the module was loaded.
 * The SELECT selection is not in the readback, and the values alsactl
 * restores right after a probe are the ones of the last alsactl store.
 * After a boot that is the last shutdown, the newest there is.  A later
 * probe of the same unit (a usbfs claim released, an unbind, a replug)
 * may follow SELECT presses made since, so bf_panel_select_put() needs
 * to tell the two apart.  The table is fixed, so it cannot grow with the
 * number of units seen: one that has been pushed out by BF_SEEN_MAX newer
 * ones is taken for a first probe again.
 */
#define BF_SEEN_MAX	8
#define BF_SEEN_KEYLEN	64

static char bf_seen_keys[BF_SEEN_MAX][BF_SEEN_KEYLEN];
static unsigned int bf_seen_next;
static DEFINE_MUTEX(bf_seen_mutex);

/* Record the unit and return whether it was probed before. */
static bool bf_seen_before(struct usb_device *dev)
{
	const char *key = dev->serial && *dev->serial ? dev->serial :
			  dev_name(&dev->dev);
	unsigned int i;

	guard(mutex)(&bf_seen_mutex);
	for (i = 0; i < BF_SEEN_MAX; i++) {
		if (!strncmp(bf_seen_keys[i], key, BF_SEEN_KEYLEN - 1))
			return true;
	}
	strscpy(bf_seen_keys[bf_seen_next], key, BF_SEEN_KEYLEN);
	bf_seen_next = (bf_seen_next + 1) % BF_SEEN_MAX;
	return false;
}

/* Re-apply the whole cached mixer state after a resume (the device
 * lost its registers across a system suspend - TotalMix does the same
 * re-apply).  Caller holds chip->mutex.
 */
int babyface_restore_state(struct snd_usb_babyface *chip)
{
	int out, src, mic, ret;

	/* Preamp state + commit. */
	ret = bf_preamp_state_write(chip);
	if (ret < 0)
		return ret;

	/* The four input gains. */
	for (mic = 0; mic < 4; mic++) {
		ret = bf_vendor_write(chip, BF_REQ_GAIN,
				      (u16)bf_gain_raw(mic, chip->gain[mic]),
				      BF_REG_GAIN + mic);
		if (ret < 0)
			return ret;
	}

	/* Masters (8-bit = the real volume) + mutes. */
	ret = bf_apply_masters(chip);
	if (ret < 0)
		return ret;

	/* Crosspoints: one block per output pair, see BF_REG_XPOINT_BASE_L. */
	for (out = 0; out < 6; out++) {
		for (src = 0; src < 14; src++) {
			ret = bf_xpoint_write(chip, out, src,
					      chip->xpoint[out][src][0],
					      chip->xpoint[out][src][1]);
			if (ret < 0)
				return ret;
		}
	}

	/* The rate (family register), then the varispeed ratio, which is
	 * sticky in the device and so must be re-sent even at pitch 0 in
	 * case something else wrote it while we were detached.
	 */
	ret = bf_clock_write(chip);
	if (ret < 0)
		return ret;
	return bf_pitch_write(chip, chip->pitch);
}

/* Re-apply the state that sits on top of the masters and crosspoints
 * (the routing flags, DIM) after a state restore.  MS,
 * Trim and phase invert ride on the crosspoints themselves.  The write
 * patterns mirror the corresponding _put() handlers.  Caller holds
 * chip->mutex.
 */
int bf_state_apply_flags(struct snd_usb_babyface *chip)
{
	int out, ret, on_out = -1;

	/* Loopback: the full 30-channel map from the cached state (the
	 * single-active invariant keeps at most one pair at 0x0001).
	 */
	for (out = 0; out < 6; out++) {
		if (chip->loopback[out]) {
			on_out = out;
			break;
		}
	}
	ret = bf_loopback_write_map(chip, on_out, on_out >= 0);
	if (ret < 0)
		return ret;

	ret = bf_vendor_write(chip, BF_REQ_PREAMP,
			      (chip->linked ? 0x0400 : 0x0000) |
			      (chip->an12 ? 0x1000 : 0x0000), 0x1000);
	if (ret < 0)
		return ret;
	ret = bf_preamp_commit(chip);
	if (ret < 0)
		return ret;

	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, chip->fx_send, 0x0138);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, chip->fx_send, 0x0153);
	if (ret < 0)
		return ret;

	/* An engaged MS processor, Trim and phase invert come back with
	 * babyface_restore_state()'s crosspoint loop (bf_mono_cell), and at
	 * probe all three are off: nothing is written behind the cache.
	 */

	/* Re-apply an engaged DIM.  bf_dim_apply() rebuilds dim_saved
	 * from the Phones master, which is still zero on a fresh chip,
	 * and keeps the mute state on top of the -20 dB step.
	 */
	if (chip->dim) {
		ret = bf_dim_apply(chip, true);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static bool babyface_capture_copy(struct snd_usb_babyface *chip,
				  struct snd_pcm_substream *subs,
				  const u8 *data, unsigned int frames)
{
	struct snd_pcm_runtime *rt = subs->runtime;
	unsigned int buf_frames = rt->buffer_size;
	unsigned int words = chip->frame_bytes / 4;
	unsigned int chans = rt->channels;
	unsigned int copy = min(chans, words) * 4;
	unsigned int pos, f;
	unsigned long new_period;
	bool crossed = false;
	u8 *dst;

	guard(spinlock)(&chip->lock);
	pos = chip->hw_ptr[SNDRV_PCM_STREAM_CAPTURE] % buf_frames;
	for (f = 0; f < frames; f++) {
		dst = rt->dma_area + frames_to_bytes(rt, pos);
		/* The frame carries the device's own order: AN1-4, AS1/2,
		 * then ADAT3-8 (AS1/2 is the first optical pair, so it is
		 * ADAT 1/2 when the input receives ADAT and S/PDIF when it
		 * receives S/PDIF).  The PCM follows it one-to-one, so a
		 * channel is word i and the device order is what an
		 * application sees.  Confirmed live on 2026-10-17 with the
		 * device's own loopback: a tone on the AS1/2 output bus
		 * appeared on words 4/5.  Each word is a 24-bit sample in
		 * bits 31-8, which is S32_LE with 24 msbits, so the words go
		 * over as they are.  At 96/192 kHz the frame has fewer words
		 * (10/8); the channels past them read as zero.
		 */
		memcpy(dst, data + f * chip->frame_bytes, copy);
		if (chans > words)
			memset(dst + copy, 0, (chans - words) * 4);
		pos++;
		if (pos >= buf_frames)
			pos = 0;
	}
	chip->hw_ptr[SNDRV_PCM_STREAM_CAPTURE] += frames;
	new_period = chip->hw_ptr[SNDRV_PCM_STREAM_CAPTURE] / rt->period_size;
	if (new_period != chip->prev_period[SNDRV_PCM_STREAM_CAPTURE]) {
		chip->prev_period[SNDRV_PCM_STREAM_CAPTURE] = new_period;
		crossed = true;
	}

	return crossed;
}

static bool babyface_playback_copy(struct snd_usb_babyface *chip,
				   struct snd_pcm_substream *subs,
				   u8 *data, unsigned int frames)
{
	struct snd_pcm_runtime *rt = subs->runtime;
	unsigned int buf_frames = rt->buffer_size;
	unsigned int words = chip->frame_bytes / 4;
	unsigned int chans = rt->channels;
	unsigned int copy = min(chans, words) * 4;
	unsigned int pos, f;
	unsigned long new_period;
	bool crossed = false;
	const u8 *src;

	guard(spinlock)(&chip->lock);
	/* Copy the ring as it is and move the pointer on by the whole URB,
	 * as a DMA engine reading the buffer would: the device plays every
	 * frame of the URB.  Whether the application has written them is
	 * the PCM core's business.  It stops the stream on an underrun when
	 * the pointer passes appl_ptr, and an application that lets the
	 * stream run free (a stop threshold at the boundary, as dmix sets
	 * on the hardware PCM it opens) relies on the pointer moving with
	 * the device.
	 */
	pos = chip->hw_ptr[SNDRV_PCM_STREAM_PLAYBACK] % buf_frames;
	for (f = 0; f < frames; f++) {
		u8 *frame = data + f * chip->frame_bytes;

		src = rt->dma_area + frames_to_bytes(rt, pos);
		/* App ch n feeds the device word n (PB1-6 = words 0-11);
		 * words 12/13 stay zero.  The app's 24 valid bits are already
		 * left-justified (bits 31-8), so the words go over as they
		 * are.  At 96/192 kHz the frame is shorter - the extra app
		 * channels are dropped.
		 */
		memcpy(frame, src, copy);
		memset(frame + copy, 0, words * 4 - copy);
		pos++;
		if (pos >= buf_frames)
			pos = 0;
	}
	chip->hw_ptr[SNDRV_PCM_STREAM_PLAYBACK] += frames;
	new_period = chip->hw_ptr[SNDRV_PCM_STREAM_PLAYBACK] / rt->period_size;
	if (new_period != chip->prev_period[SNDRV_PCM_STREAM_PLAYBACK]) {
		chip->prev_period[SNDRV_PCM_STREAM_PLAYBACK] = new_period;
		crossed = true;
	}

	return crossed;
}

/* Count a bad URB.  Once BF_URB_ERR_STOP of them are in a row, queue
 * stream_work to stop the session and return true: the URB must not be
 * resubmitted.  Some host controllers fail a URB on a broken endpoint
 * at once, without waiting for the bus, and a handler that resubmits
 * regardless can then spin in interrupt context until the work runs.
 */
static bool babyface_urb_error(struct snd_usb_babyface *chip)
{
	if (atomic_inc_return(&chip->urb_err) < BF_URB_ERR_STOP)
		return false;
	schedule_work(&chip->stream_work);
	return true;
}

/* A good URB ends a run of errors - unless the run has already reached
 * BF_URB_ERR_STOP.  The URBs that got it there were not resubmitted, so
 * the count has to stand until stream_work has seen it; clearing it
 * here would leave the session running on fewer and fewer URBs.
 */
static void babyface_urb_ok(struct snd_usb_babyface *chip)
{
	int err = atomic_read(&chip->urb_err);

	while (err && err < BF_URB_ERR_STOP &&
	       !atomic_try_cmpxchg(&chip->urb_err, &err, 0))
		;
}

/* A URB that cannot be resubmitted leaves the queue for good.  Later
 * good completions clear chip->urb_err, so waiting for a run of errors
 * can leave the session running on fewer and fewer URBs, or on none at
 * all when urbs_active is 2.  Treat it as fatal at once.
 */
static void babyface_urb_resubmit_failed(struct snd_usb_babyface *chip)
{
	atomic_set(&chip->urb_err, BF_URB_ERR_STOP);
	schedule_work(&chip->stream_work);
}

/* An OUT URB that is not resubmitted leaves the queue. */
static void bf_out_lost(struct snd_usb_babyface *chip)
{
	guard(spinlock_irqsave)(&chip->lock);
	if (chip->out_inflight)
		chip->out_inflight--;
}

/* The frames of a completed IN URB go to the capture substream if it
 * runs; true when that crossed a period boundary.
 */
static bool babyface_capture_urb(struct snd_usb_babyface *chip,
				 struct snd_pcm_substream *subs,
				 struct urb *urb)
{
	unsigned int frames;

	guard(pcm_stream_lock_irqsave)(subs);
	if (!snd_pcm_running(subs))
		return false;
	frames = urb->actual_length / chip->frame_bytes;
	if (!frames)
		return false;
	return babyface_capture_copy(chip, subs, urb->transfer_buffer, frames);
}

/* The playback substream, if it runs, fills a completed OUT URB: *fed
 * says whether it did, and the return value whether that crossed a
 * period boundary.
 */
static bool babyface_playback_urb(struct snd_usb_babyface *chip,
				  struct snd_pcm_substream *subs,
				  struct urb *urb, bool *fed)
{
	guard(pcm_stream_lock_irqsave)(subs);
	if (!snd_pcm_running(subs))
		return false;
	*fed = true;
	return babyface_playback_copy(chip, subs, urb->transfer_buffer,
				      urb->transfer_buffer_length /
				      chip->frame_bytes);
}

static void babyface_complete_in(struct urb *urb)
{
	struct snd_usb_babyface *chip = urb->context;
	struct snd_pcm_substream *subs;
	int ret;

	if (urb->status < 0) {
		if (urb->status == -ESHUTDOWN || urb->status == -ENOENT ||
		    urb->status == -ECONNRESET || urb->status == -ENODEV)
			return;		/* killed, or the device is gone */
		dev_dbg_ratelimited(&chip->dev->dev, "IN urb status %d\n",
				    urb->status);
		if (babyface_urb_error(chip))
			return;
		goto resubmit;
	}
	babyface_urb_ok(chip);
	scoped_guard(spinlock_irqsave, &chip->lock)
		chip->in_done = ktime_get();

	/* The session outlives a substream that is closed while the other
	 * direction still runs: close() waits out this RCU section.
	 */
	scoped_guard(rcu) {
		subs = rcu_dereference(chip->subs[SNDRV_PCM_STREAM_CAPTURE]);
		if (subs && babyface_capture_urb(chip, subs, urb))
			snd_pcm_period_elapsed(subs);
	}
resubmit:
	/* The session is being stopped: babyface_stream_kill() clears
	 * ->streaming before it kills the URBs.  A resubmit now would only
	 * fail against the kill and be counted as a stream error.
	 */
	if (!READ_ONCE(chip->streaming))
		return;
	ret = usb_submit_urb(urb, GFP_ATOMIC);
	/* The kill can start between the test above and the submit: the
	 * URB is then refused with -EPERM, which is the stop, not an error.
	 */
	if (ret == -EPERM && !READ_ONCE(chip->streaming))
		return;
	if (ret < 0) {
		dev_err_ratelimited(&chip->dev->dev,
				    "IN resubmit failed: %d\n", ret);
		babyface_urb_resubmit_failed(chip);
	}
}

static void babyface_complete_out(struct urb *urb)
{
	struct snd_usb_babyface *chip = urb->context;
	struct snd_pcm_substream *subs;
	bool fed = false;
	int ret;

	if (urb->status < 0) {
		if (urb->status == -ESHUTDOWN || urb->status == -ENOENT ||
		    urb->status == -ECONNRESET || urb->status == -ENODEV)
			return;		/* killed, or the device is gone */
		dev_dbg_ratelimited(&chip->dev->dev, "OUT urb status %d\n",
				    urb->status);
		if (babyface_urb_error(chip)) {
			bf_out_lost(chip);
			return;
		}
		goto resubmit;
	}
	babyface_urb_ok(chip);

	scoped_guard(rcu) {
		subs = rcu_dereference(chip->subs[SNDRV_PCM_STREAM_PLAYBACK]);
		if (subs && babyface_playback_urb(chip, subs, urb, &fed))
			snd_pcm_period_elapsed(subs);
	}
	/* Nothing playing (no substream, or one that is set up but stopped,
	 * e.g. between an xrun and the restart): send silence, not the
	 * audio this URB carried last time round.
	 */
	if (!fed)
		memset(urb->transfer_buffer, 0, urb->transfer_buffer_length);
resubmit:
	/* The session is being stopped: babyface_stream_kill() clears
	 * ->streaming before it kills the URBs.  A resubmit now would only
	 * fail against the kill and be counted as a stream error.
	 */
	if (!READ_ONCE(chip->streaming))
		return;
	ret = usb_submit_urb(urb, GFP_ATOMIC);
	/* The kill can start between the test above and the submit: the
	 * URB is then refused with -EPERM, which is the stop, not an error.
	 */
	if (ret == -EPERM && !READ_ONCE(chip->streaming)) {
		bf_out_lost(chip);
		return;
	}
	if (ret < 0) {
		dev_err_ratelimited(&chip->dev->dev,
				    "OUT resubmit failed: %d\n", ret);
		bf_out_lost(chip);
		babyface_urb_resubmit_failed(chip);
	}
}

void babyface_stream_kill(struct snd_usb_babyface *chip)
{
	int i;

	/* Clear the flag before the kills, not after.  The completion
	 * handlers test it before resubmitting, so a URB that completes
	 * while this loop runs retires instead of resubmitting into its
	 * own kill, which fails with -EPERM and counts towards
	 * stream_work.
	 */
	WRITE_ONCE(chip->streaming, false);
	for (i = 0; i < chip->nurbs; i++) {
		usb_kill_urb(chip->urbs_in[i]);
		usb_kill_urb(chip->urbs_out[i]);
	}
	/* Errors of the session that is gone, such as one counted by a
	 * handler that raced the kill, must not stop the next one.
	 */
	atomic_set(&chip->urb_err, 0);
	chip->stream_stopped = ktime_get();
}

/* Stop both PCM substreams (if running) so apps blocked in read/write
 * wake with a clean error: XRUN for a recoverable stream error, or
 * DISCONNECTED when the card is going away.
 *
 * Call this after babyface_stream_kill(), not before: trigger START tests
 * ->streaming under the stream lock taken here, so with the flag already
 * clear a START either fails with -EPIPE or has finished and is stopped
 * below.  The other way round it can slip in between and leave a substream
 * running on a session that is gone.
 */
void babyface_pcm_stop_both(struct snd_usb_babyface *chip, snd_pcm_state_t state)
{
	int s;

	/* close() waits out this RCU section, as for the URB handlers. */
	guard(rcu)();
	for (s = 0; s < 2; s++) {
		struct snd_pcm_substream *subs = rcu_dereference(chip->subs[s]);

		if (!subs)
			continue;
		guard(pcm_stream_lock_irqsave)(subs);
		if (snd_pcm_running(subs))
			snd_pcm_stop(subs, state);
	}
}

/* Stream model (big picture):
 *
 * The device has one USB session, shared by both directions.  Its
 * lifetime follows the substreams' setup, not their triggers - the
 * same pattern as the FireWire audio drivers:
 *
 *  - hw_params counts a substream as a user of the session;
 *  - prepare starts the session if it is not running: the rate write
 *    and the session trigger pair, then the interrupt URBs (nurbs in
 *    each direction) are submitted and the session is armed;
 *  - trigger START/STOP only decides whether the URB handlers move that
 *    substream's audio.  The URBs keep running either way, carrying
 *    silence while nothing plays;
 *  - hw_free drops the user, and the last one stops the session.
 *
 * A sound server restarts its streams with prepare + START after every
 * xrun.  That must not restart the session: PipeWire does not ride
 * through it, and an already connected client stays silent afterwards.
 */

/* Start the session.  Caller holds chip->mutex. */
static int babyface_stream_start(struct snd_usb_babyface *chip)
{
	unsigned int urbsize = chip->frame_bytes * chip->urb_frames;
	s64 since;
	int i, ret;

	/* A session triggered right after the previous one stopped starts
	 * with the outputs silent: give the device BF_SESSION_GAP_MS.
	 * Only a stop followed at once by a new setup waits (an application
	 * restarting, a probe opening the device repeatedly).
	 */
	since = ktime_ms_delta(ktime_get(), chip->stream_stopped);
	if (since < BF_SESSION_GAP_MS)
		msleep(BF_SESSION_GAP_MS - since);

	/* A session start is what the RME Windows driver sends
	 * (cap_audio): the trigger pair, the URBs, the arm.  The device
	 * keeps its mixer state between sessions, so nothing is cleared
	 * or re-applied here; the cold init runs at probe and resume
	 * only.  The rate is written first: hw_params only re-points the
	 * speed multiplier.
	 */
	ret = bf_clock_write(chip);
	if (ret < 0)
		goto err;

	/* Stream trigger pair (cap_audio): 0x10 0x8000 + 0x1D. */
	ret = bf_vendor_write(chip, BF_REQ_KEEPALIVE, 0x0000, 0x8000);
	if (ret < 0)
		goto err;
	ret = bf_vendor_write(chip, BF_REQ_SESSION_START, 0x0000, 0x0000);
	if (ret < 0)
		goto err;

	for (i = 0; i < chip->urbs_active; i++) {
		/* Do not replay data from the previous stream/format. */
		memset(chip->buf_out[i], 0, urbsize);
		usb_fill_int_urb(chip->urbs_in[i], chip->dev,
				 usb_rcvintpipe(chip->dev, BF_EP_IN),
				 chip->buf_in[i], urbsize,
				 babyface_complete_in, chip, 1);
		usb_fill_int_urb(chip->urbs_out[i], chip->dev,
				 usb_sndintpipe(chip->dev, BF_EP_OUT),
				 chip->buf_out[i], urbsize,
				 babyface_complete_out, chip, 1);
		/* The buffers come from usb_alloc_coherent(), so
		 * they are already DMA-mapped: hand the HCD the
		 * mapping instead of letting it map them again.
		 * Without this, usb_hcd_map_urb_for_dma() calls
		 * dma_map_single() on a coherent allocation, which
		 * fails with -EAGAIN on any host where that
		 * allocation is a vmap (IOMMU-backed dma-iommu,
		 * e.g. amd_iommu in its default translated mode).
		 */
		chip->urbs_in[i]->transfer_dma = chip->dma_in[i];
		chip->urbs_in[i]->transfer_flags |=
			URB_NO_TRANSFER_DMA_MAP;
		chip->urbs_out[i]->transfer_dma = chip->dma_out[i];
		chip->urbs_out[i]->transfer_flags |=
			URB_NO_TRANSFER_DMA_MAP;
	}
	/* A count left over from the previous session would stop this one
	 * as soon as a URB errors, or through a stream_work still queued.
	 */
	atomic_set(&chip->urb_err, 0);
	/* Mark the session live before the first URB goes out, not once the
	 * state is restored: the URBs complete while the vendor writes below
	 * are still running, and ->streaming is what says the session is
	 * theirs to keep going.  The error path clears it again.
	 */
	scoped_guard(spinlock_irq, &chip->lock) {
		chip->out_inflight = chip->urbs_active;
		chip->in_done = ktime_get();
	}
	WRITE_ONCE(chip->streaming, true);
	for (i = 0; i < chip->urbs_active; i++) {
		ret = usb_submit_urb(chip->urbs_in[i], GFP_KERNEL);
		if (ret < 0)
			goto err;
		ret = usb_submit_urb(chip->urbs_out[i], GFP_KERNEL);
		if (ret < 0)
			goto err;
	}
	/* Session arm (cap_audio frame 5829, after the URBs). */
	ret = bf_vendor_write(chip, BF_REQ_SESSION_ARM, 0x0000, 0xc000);
	if (ret < 0)
		goto err;

	dev_dbg(&chip->dev->dev, "stream started (%u frames/URB, %u URBs)\n",
		chip->urb_frames, chip->urbs_active);
	return 0;

err:
	dev_err_ratelimited(&chip->dev->dev, "failed to start stream: %d\n",
			    ret);
	babyface_stream_kill(chip);
	/* ->streaming was set before the URBs went out, so the other
	 * direction may have started meanwhile: it has no URBs now, stop it
	 * with an xrun rather than leave it running on nothing.
	 */
	babyface_pcm_stop_both(chip, SNDRV_PCM_STATE_XRUN);
	return ret;
}

/* Persistent URB errors (bad link, device wedged): stop the session and
 * wake the apps with -EPIPE.  Their recovery (prepare + START) starts a
 * new session from a clean slate.  Runs in process context because
 * killing the URBs sleeps.
 */
void babyface_stream_work(struct work_struct *work)
{
	struct snd_usb_babyface *chip =
		container_of(work, struct snd_usb_babyface, stream_work);

	guard(mutex)(&chip->mutex);
	if (!chip->shutdown &&
	    atomic_read(&chip->urb_err) >= BF_URB_ERR_STOP) {
		dev_err(&chip->dev->dev,
			"stream error: %d consecutive bad URBs, stopping (apps re-arm)\n",
			BF_URB_ERR_STOP);
		if (chip->streaming)
			babyface_stream_kill(chip);
		babyface_pcm_stop_both(chip, SNDRV_PCM_STATE_XRUN);
		atomic_set(&chip->urb_err, 0);
	}
}

static const struct snd_pcm_hardware babyface_pcm_hw = {
	/* The URB handlers copy to and from the vmalloc'ed ring the core
	 * allocates (rt->dma_area) at the hardware pointer, never through
	 * the application, so the ring can be mapped by the application as
	 * well - which JACK and other mmap-only clients need.
	 */
	.info = SNDRV_PCM_INFO_MMAP |
		SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED |
		SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S32_LE,
	.rate_min = 32000,
	.rate_max = 192000,
	.channels_min = 2,
	.channels_max = 12,
	.buffer_bytes_max = 1 << 20,
	.period_bytes_max = 1 << 18,
	.periods_min = 2,
	.periods_max = 16,
};

/* The period of the direction that set the session up, in whole URBs:
 * half the URBs in flight, rounded up.  The other direction's period may
 * not be shorter.  Caller holds chip->mutex.
 */
static unsigned int bf_session_period(struct snd_usb_babyface *chip)
{
	return chip->urb_frames * DIV_ROUND_UP(chip->urbs_active, 2);
}

/* Does this session split its period into two URBs?  Then the queue is
 * three URBs, one and a half periods, instead of four URBs, two periods:
 * the round trip is half a period shorter for each of playback and
 * capture's share of it (64 frames at a 128 period, 128 at 256).  It is
 * done for the periods that were soaked for 10 minutes without an
 * xrun (128 and 256 frames at 48 kHz, 12 channels, mmap, real-time
 * priority), and for other rates only while a URB lasts at least 1.33 ms,
 * the length of those.  Below that the URB is already near its floor.
 */
static bool bf_split_period(const struct bf_rate *r, unsigned int period)
{
	return period >= 128 && period <= 256 &&
	       (period / 2) * 750 >= r->rate;
}

/* The URB size for a session, chosen from the period the application
 * asked for, as snd-usb-audio sizes its playback URBs: split the period
 * into the fewest URBs of at most frames_per_urb, and make each a whole
 * number of the device's IN packets (8/16/32 frames at alt 1/2/3; a URB
 * that ends inside a packet gets -EOVERFLOW), but not below
 * urb_frames_min.  A URB never exceeds the period, so a completion
 * crosses at most one period boundary.  Returns 0 if the rate's packet
 * does not fit.
 */
static unsigned int bf_urb_frames(struct snd_usb_babyface *chip,
				  const struct bf_rate *r,
				  unsigned int period)
{
	unsigned int pkt = r->min_fpu;
	unsigned int hi = rounddown(chip->frames_per_urb, pkt);
	unsigned int lo = roundup(max(chip->urb_frames_min, pkt), pkt);
	unsigned int urb;

	if (!hi || lo > hi || period < pkt)
		return 0;
	urb = rounddown(period / DIV_ROUND_UP(period, hi), pkt);
	if (bf_split_period(r, period))
		urb = rounddown(urb / 2, pkt);
	urb = clamp(urb, lo, hi);
	return urb <= period ? urb : 0;
}

/* Does ANOTHER application hold the clock through the other direction?
 * The session lives from the first prepare to the last hw_free, so a
 * substream that is set up but not running - between an xrun and the
 * sound server's restart, say - still owns the rate it negotiated.  Not
 * "is it open": a client that has the device open but has not called
 * hw_params must still be able to pick the rate.
 *
 * The application that set the other direction up may change the rate
 * itself, as snd-hdspm allows for the process that holds both
 * directions: a DAW switches rate from its own settings without closing
 * the device.  Processes, not threads, since an application may open
 * playback and capture from different threads.
 *
 * Caller holds chip->mutex, which is what stream_setup[] and owner[] are
 * updated under.
 */
static bool bf_other_holds_clock(struct snd_usb_babyface *chip,
				 struct snd_pcm_substream *subs)
{
	int other = !subs->stream;

	return chip->stream_setup[other] &&
	       chip->owner[other] != chip->owner[subs->stream];
}

/* While another application holds the clock, offer its rate alone.  A
 * rule, not a constraint set in open(): it is evaluated each time the
 * application asks, so it follows the other direction being set up and
 * released, and who set it up.
 */
static int bf_hw_rule_rate(struct snd_pcm_hw_params *params,
			   struct snd_pcm_hw_rule *rule)
{
	struct snd_pcm_substream *subs = rule->private;
	struct snd_usb_babyface *chip = snd_pcm_substream_chip(subs);
	struct snd_interval t = { .integer = 1 };
	bool held;

	scoped_guard(mutex, &chip->mutex) {
		held = bf_other_holds_clock(chip, subs);
		t.min = chip->rate;
		t.max = chip->rate;
	}
	if (!held)
		return 0;
	return snd_interval_refine(hw_param_interval(params,
				   SNDRV_PCM_HW_PARAM_RATE), &t);
}

/* The smallest period a rate allows: one URB, which is at least
 * urb_frames_min and a whole number of that rate's packets.  0 when the
 * module parameters leave no URB size for the rate (frames_per_urb below
 * its packet).
 */
static unsigned int bf_rate_period_floor(struct snd_usb_babyface *chip,
					 const struct bf_rate *r)
{
	unsigned int hi = rounddown(chip->frames_per_urb, r->min_fpu);
	unsigned int lo = roundup(max(chip->urb_frames_min, r->min_fpu),
				  r->min_fpu);

	return hi && lo <= hi ? lo : 0;
}

/* The period floor follows the rate: at the double and quad speeds a
 * URB is at least one 16- or 32-frame packet, more than urb_frames_min
 * may be.  Without this rule a period below the packet passes refinement
 * and only fails in hw_params().
 */
static int bf_hw_rule_period_by_rate(struct snd_pcm_hw_params *params,
				     struct snd_pcm_hw_rule *rule)
{
	struct snd_usb_babyface *chip = rule->private;
	const struct snd_interval *rate =
		hw_param_interval_c(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval t = { .integer = 1, .min = UINT_MAX,
				  .max = UINT_MAX };
	unsigned int i, floor;

	for (i = 0; i < ARRAY_SIZE(bf_rates); i++) {
		if (bf_rates[i].rate < rate->min ||
		    bf_rates[i].rate > rate->max)
			continue;
		floor = bf_rate_period_floor(chip, &bf_rates[i]);
		if (floor)
			t.min = min(t.min, floor);
	}
	if (t.min == UINT_MAX)
		return -EINVAL;
	return snd_interval_refine(hw_param_interval(params,
				   SNDRV_PCM_HW_PARAM_PERIOD_SIZE), &t);
}

/* And the other way: offer only the rates whose floor the period range
 * still reaches.
 */
static int bf_hw_rule_rate_by_period(struct snd_pcm_hw_params *params,
				     struct snd_pcm_hw_rule *rule)
{
	struct snd_usb_babyface *chip = rule->private;
	const struct snd_interval *period =
		hw_param_interval_c(params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
	unsigned int list[ARRAY_SIZE(bf_rates)];
	unsigned int i, n = 0, floor;

	for (i = 0; i < ARRAY_SIZE(bf_rates); i++) {
		floor = bf_rate_period_floor(chip, &bf_rates[i]);
		if (floor && floor <= period->max)
			list[n++] = bf_rates[i].rate;
	}
	return snd_interval_list(hw_param_interval(params,
				 SNDRV_PCM_HW_PARAM_RATE), n, list, 0);
}

/* While another application holds the session, a period must span its
 * URBs: at least the session's period, in whole URBs.  A rule for the
 * same reason as the rate.
 */
static int bf_hw_rule_period(struct snd_pcm_hw_params *params,
			     struct snd_pcm_hw_rule *rule)
{
	struct snd_pcm_substream *subs = rule->private;
	struct snd_usb_babyface *chip = snd_pcm_substream_chip(subs);
	struct snd_interval t = { .integer = 1, .max = UINT_MAX };
	bool held;

	scoped_guard(mutex, &chip->mutex) {
		held = bf_other_holds_clock(chip, subs);
		t.min = bf_session_period(chip);
	}
	if (!held)
		return 0;
	return snd_interval_refine(hw_param_interval(params,
				   SNDRV_PCM_HW_PARAM_PERIOD_SIZE), &t);
}

static int babyface_pcm_open(struct snd_pcm_substream *subs)
{
	struct snd_usb_babyface *chip = snd_pcm_substream_chip(subs);
	struct snd_pcm_runtime *rt = subs->runtime;
	int ret;

	rt->hw = babyface_pcm_hw;
	ret = snd_pcm_hw_constraint_list(rt, 0, SNDRV_PCM_HW_PARAM_RATE,
					 &bf_rates_constraint);
	if (ret < 0)
		return ret;
	/* The stream is 24-bit audio in a 32-bit container, left-justified
	 * (the device word carries the sample in bits 31-8).  Declare the
	 * valid-bit width so user-space knows to ignore the low 8 bits.
	 */
	ret = snd_pcm_hw_constraint_msbits(rt, 0, 32, 24);
	if (ret < 0)
		return ret;
	/* A period must span at least one URB, so a completion crosses at
	 * most one period boundary.  The URB size follows the period down to
	 * urb_frames_min; while another application holds the session, its
	 * period (in whole URBs) is the floor.  Constrain in frames (not
	 * bytes) so the minimum period does not balloon at low channel
	 * counts.
	 */
	ret = snd_pcm_hw_constraint_minmax(rt, SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
					   chip->urb_frames_min, 1 << 18);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_rule_add(rt, 0, SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
				  bf_hw_rule_period, subs,
				  SNDRV_PCM_HW_PARAM_PERIOD_SIZE, -1);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_rule_add(rt, 0, SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
				  bf_hw_rule_period_by_rate, chip,
				  SNDRV_PCM_HW_PARAM_RATE, -1);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_rule_add(rt, 0, SNDRV_PCM_HW_PARAM_RATE,
				  bf_hw_rule_rate_by_period, chip,
				  SNDRV_PCM_HW_PARAM_PERIOD_SIZE, -1);
	if (ret < 0)
		return ret;

	/* Both directions share one clock, so while another application's
	 * audio is set up the rate belongs to it.  Offer that rate alone: a
	 * client arriving later then negotiates down to it, and the sound
	 * server resamples, rather than the device changing rate underneath
	 * a running stream.  Advertising the rate rather than failing in
	 * hw_params() is what keeps a PipeWire sink alive - it picks the rate
	 * on offer instead of asking for one that has to be refused.
	 *
	 * This is what the vendor drivers do.  RME's settings panel greys the
	 * sample rate out during record/playback, and their manual is explicit
	 * that all active ASIO clients share one rate, with WDM (or CoreAudio)
	 * doing any conversion - never the driver.
	 */
	scoped_guard(mutex, &chip->mutex)
		chip->owner[subs->stream] = task_tgid_nr(current);
	ret = snd_pcm_hw_rule_add(rt, 0, SNDRV_PCM_HW_PARAM_RATE,
				  bf_hw_rule_rate, subs,
				  SNDRV_PCM_HW_PARAM_RATE, -1);
	if (ret < 0)
		return ret;

	scoped_guard(spinlock_irqsave, &chip->lock)
		rcu_assign_pointer(chip->subs[subs->stream], subs);
	return 0;
}

static int babyface_pcm_close(struct snd_pcm_substream *subs)
{
	struct snd_usb_babyface *chip = snd_pcm_substream_chip(subs);

	flush_work(&chip->stream_work);
	scoped_guard(mutex, &chip->mutex)
		chip->owner[subs->stream] = 0;
	scoped_guard(spinlock_irqsave, &chip->lock)
		RCU_INIT_POINTER(chip->subs[subs->stream], NULL);
	/* The session keeps running while the other direction is set up,
	 * so a URB handler may still hold this substream: wait for it
	 * before the core frees the runtime.
	 */
	synchronize_rcu();
	return 0;
}

static int babyface_pcm_hw_params(struct snd_pcm_substream *subs,
				  struct snd_pcm_hw_params *params)
{
	struct snd_usb_babyface *chip = snd_pcm_substream_chip(subs);
	const struct bf_rate *r;
	unsigned int urb, n;
	bool new_rate = false;
	int ret = 0;

	r = bf_rate_lookup(params_rate(params));
	if (!r)
		return -EINVAL;

	/* The stream URBs must be at least one alt packet wide: the device
	 * delivers its IN data in alt-sized packets (448/640/1024 B for
	 * alt 1/2/3), and a smaller URB buffer makes the host controller
	 * discard the transfer with -EOVERFLOW (babble) - seen at
	 * 176.4/192 kHz with frames_per_urb below 32.  Return a clean
	 * error instead of a silently dead capture stream.
	 */
	urb = bf_urb_frames(chip, r, params_period_size(params));
	if (!urb) {
		dev_err(&chip->dev->dev,
			"rate %u Hz, period %u: no URB size fits (packet %u frames, URBs %u..%u)\n",
			r->rate, params_period_size(params), r->min_fpu,
			chip->urb_frames_min, chip->frames_per_urb);
		return -EINVAL;
	}

	guard(mutex)(&chip->mutex);
	/* disconnect() has let go of the interface: do not re-point it. */
	if (chip->shutdown)
		return -ENODEV;
	if (r->rate != chip->rate) {
		/* The rule in open() normally means no other application
		 * asks for a rate other than the running one.  It can still
		 * happen when the other direction was set up between this
		 * one's refine and its hw_params.  Refuse rather than retune
		 * - the alternative is a running stream silently changing
		 * pitch, with no error and no xrun, because a negotiated rate
		 * is never revised for a live substream.
		 */
		if (bf_other_holds_clock(chip, subs)) {
			dev_dbg(&chip->dev->dev,
				"rate %u Hz refused: %u Hz stream set up\n",
				r->rate, chip->rate);
			return -EBUSY;
		}
		/* Nothing else holds the clock.  Stop the session and
		 * re-point the bandwidth class; prepare starts a new session
		 * at the new rate.  If this application's other direction is
		 * still running, stop it with an xrun rather than let it
		 * change pitch; prepare() then refuses it until it is set up
		 * again at the new rate.
		 */
		if (chip->streaming) {
			babyface_stream_kill(chip);
			babyface_pcm_stop_both(chip, SNDRV_PCM_STATE_XRUN);
		}
		ret = usb_set_interface(chip->dev, BF_IFACE, r->alt);
		if (ret < 0)
			return ret;
		chip->rate = r->rate;
		new_rate = true;
		chip->alt = r->alt;
		chip->frame_bytes = r->frame_bytes;
		dev_dbg(&chip->dev->dev, "rate %u Hz (alt %u)\n",
			chip->rate, chip->alt);
	}
	/* The DSP EQ coefficients depend on fs: re-upload them.  A failure
	 * does not fail the stream, which is already re-pointed: it is
	 * retried at the next hw_params.
	 */
	if (new_rate || chip->eq_stale) {
		ret = bf_eq_reupload(chip);
		chip->eq_stale = ret < 0;
		if (ret < 0)
			dev_warn(&chip->dev->dev,
				 "EQ upload at %u Hz failed: %d\n",
				 chip->rate, ret);
	}
	/* The first direction to be set up chooses the URB size and count
	 * from its period; the other one then needs a period at least as
	 * long, in whole URBs.  Another application must fit the session
	 * (open()'s rule offers no shorter period).  The application that
	 * holds it chooses again when it sets up the direction that chose,
	 * as a DAW changing its buffer does, when the other direction no
	 * longer fits, or when the rate changed (the URBs are whole packets
	 * of the rate).  A new size needs a new session: stop this one, and
	 * prepare starts the next.
	 */
	if (bf_other_holds_clock(chip, subs)) {
		if (params_period_size(params) < bf_session_period(chip))
			return -EBUSY;
	} else if (new_rate || !chip->stream_setup[!subs->stream] ||
		   chip->session_dir == subs->stream ||
		   params_period_size(params) < bf_session_period(chip)) {
		/* URBs in flight for two periods, in whole URBs, and no more:
		 * the queue is latency.  Not the whole buffer - the other
		 * direction may be set up later with a smaller one, and it
		 * shares this queue.  Every buffer holds at least two periods,
		 * and the other direction's period is at least this one (in
		 * whole URBs, see bf_session_period()), so neither direction
		 * gets more queued than its own buffer.
		 */
		n = 2 * (params_period_size(params) / urb);
		if (bf_split_period(r, params_period_size(params)))
			n--;
		n = clamp_t(unsigned int, n, 2, chip->nurbs);
		if (urb != chip->urb_frames || n != chip->urbs_active) {
			/* This application's other direction may still
			 * run: stop it with an xrun, prepare() refuses it
			 * until it fits the new session.
			 */
			if (chip->streaming) {
				babyface_stream_kill(chip);
				babyface_pcm_stop_both(chip,
						       SNDRV_PCM_STATE_XRUN);
			}
			chip->urb_frames = urb;
			chip->urbs_active = n;
			dev_dbg(&chip->dev->dev,
				"URBs: %u x %u frames for period %u, buffer %u\n",
				n, urb, params_period_size(params),
				params_buffer_size(params));
		}
		chip->session_dir = subs->stream;
	}
	/* hw_params can repeat without an hw_free in between: count the
	 * substream once.
	 */
	if (!chip->stream_setup[subs->stream]) {
		chip->stream_setup[subs->stream] = true;
		chip->stream_users++;
	}

	return 0;
}

/* The last substream to be released stops the session. */
static int babyface_pcm_hw_free(struct snd_pcm_substream *subs)
{
	struct snd_usb_babyface *chip = snd_pcm_substream_chip(subs);

	guard(mutex)(&chip->mutex);
	if (chip->stream_setup[subs->stream]) {
		chip->stream_setup[subs->stream] = false;
		if (--chip->stream_users == 0 && chip->streaming) {
			babyface_stream_kill(chip);
			dev_dbg(&chip->dev->dev, "stream stopped\n");
		}
	}
	return 0;
}

/* Start the session unless it already runs - after an xrun the app
 * prepares again and this is a no-op for the hardware.
 */
static int babyface_pcm_prepare(struct snd_pcm_substream *subs)
{
	struct snd_usb_babyface *chip = snd_pcm_substream_chip(subs);
	int ret = 0;

	scoped_guard(mutex, &chip->mutex) {
		if (chip->shutdown)
			ret = -ENODEV;
		else if (subs->runtime->rate != chip->rate ||
			 subs->runtime->period_size < bf_session_period(chip))
			/* The other direction changed the rate or the URBs since
			 * this one was set up: it has to be set up again.
			 */
			ret = -EINVAL;
		else if (!chip->streaming)
			ret = babyface_stream_start(chip);
	}
	if (ret < 0)
		return ret;

	scoped_guard(spinlock_irqsave, &chip->lock) {
		chip->hw_ptr[subs->stream] = 0;
		chip->prev_period[subs->stream] = 0;
	}
	return 0;
}

static int babyface_pcm_trigger(struct snd_pcm_substream *subs, int cmd)
{
	struct snd_usb_babyface *chip = snd_pcm_substream_chip(subs);

	switch (cmd) {
	/* The session runs from prepare to hw_free; START and STOP only
	 * decide whether the URB handlers move this substream's audio.
	 */
	case SNDRV_PCM_TRIGGER_START:
		/* A URB error may have stopped the session since prepare. */
		if (!READ_ONCE(chip->streaming))
			return -EPIPE;
		/* The other direction may have changed the rate or the
		 * URB geometry since this substream was prepared, and
		 * START bypasses prepare()'s check.  Starting with a
		 * runtime that no longer matches the session would make
		 * an URB completion wrap the ring.
		 */
		if (subs->runtime->rate != chip->rate ||
		    subs->runtime->period_size < bf_session_period(chip))
			return -EPIPE;
		scoped_guard(spinlock_irqsave, &chip->lock) {
			chip->hw_ptr[subs->stream] = 0;
			chip->prev_period[subs->stream] = 0;
		}
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
		return 0;
	}
	return -EINVAL;
}

/* The audio between hw_ptr and the converters, for runtime->delay.
 * hw_ptr moves a URB at a time: playback when a URB is refilled, capture
 * when one completes.  A refilled OUT URB goes to the back of the queue,
 * so the next frame the application writes waits behind the URBs in
 * flight, whatever they carry.
 *
 * Both directions take their time from the last IN completion, the
 * point where the device has finished a URB's worth of recording.  By
 * then it has also played one of the OUT URBs still counted in flight;
 * that URB's completion only says its data reached the device.  Since
 * the IN completion, the device has recorded, and played, the time
 * elapsed, measured with ktime and never more than one URB.
 * snd-usb-audio estimates it from the USB frame counter, which counts
 * in 1 ms steps, longer than a 32-frame URB at 48 kHz.  With one time
 * reference the estimate cancels in the sum of the two delays, the
 * round trip an application compensates a recording with.
 *
 * On top of that queue each direction adds a fixed delay inside the
 * device, per speed, in frames at the stream rate.  The values are what
 * RME's Windows driver reports for its ASIO buffer on a 2015 Babyface
 * Pro, which RTL Utility measured to within one frame.  Playback is
 * 8 + 32 x the speed: the device's OUT buffer and the DA converter,
 * the same on the FS.  Capture is lowered by 7 frames to the FS, whose
 * AD converter is 5 samples against 12 on the 2015 model, since the
 * two share VID:PID and bcdDevice.  So the 2015 model is reported a
 * little short, and neither model too long.  Caller holds chip->lock.
 */
static const struct {
	u8 playback;
	u8 capture;
} bf_device_delay[] = {
	[BF_ALT_1] = { 40, 16 },
	[BF_ALT_2] = { 72, 24 },
	[BF_ALT_3] = { 136, 38 },
};

static snd_pcm_uframes_t bf_delay(struct snd_usb_babyface *chip,
				  struct snd_pcm_substream *subs)
{
	s64 ns = ktime_to_ns(ktime_sub(ktime_get(), chip->in_done));
	unsigned int urb = chip->urb_frames;
	unsigned int moved;

	moved = ns > 0 ? min_t(u64, div_u64((u64)ns * subs->runtime->rate,
					    NSEC_PER_SEC), urb) : 0;
	if (subs->stream == SNDRV_PCM_STREAM_CAPTURE)
		return moved + bf_device_delay[chip->alt].capture;
	if (chip->out_inflight < 2)
		return 0;
	return (chip->out_inflight - 1) * urb - moved +
	       bf_device_delay[chip->alt].playback;
}

static snd_pcm_uframes_t babyface_pcm_pointer(struct snd_pcm_substream *subs)
{
	struct snd_usb_babyface *chip = snd_pcm_substream_chip(subs);
	snd_pcm_uframes_t pos;

	guard(spinlock_irqsave)(&chip->lock);
	pos = chip->hw_ptr[subs->stream] % subs->runtime->buffer_size;
	subs->runtime->delay = bf_delay(chip, subs);
	return pos;
}

static const struct snd_pcm_ops babyface_pcm_ops = {
	.open = babyface_pcm_open,
	.close = babyface_pcm_close,
	.ioctl = snd_pcm_lib_ioctl,
	.hw_params = babyface_pcm_hw_params,
	.hw_free = babyface_pcm_hw_free,
	.prepare = babyface_pcm_prepare,
	.trigger = babyface_pcm_trigger,
	.pointer = babyface_pcm_pointer,
};

static int index[SNDRV_CARDS] = SNDRV_DEFAULT_IDX;
static char *id[SNDRV_CARDS] = SNDRV_DEFAULT_STR;
/* Which index[]/id[] entries a card holds: one per unit, kept until the
 * card is freed, which can be after a re-probe of the same unit.
 */
static DEFINE_MUTEX(bf_slots_mutex);
static DECLARE_BITMAP(bf_slots, SNDRV_CARDS);
static int frames_per_urb = BF_FRAMES_PER_URB_DEFAULT;
static int urb_frames_min = 32;
static int nurbs = BF_NURBS_DEFAULT;
static int panel_poll_ms = BF_PANEL_POLL_MS_DEFAULT;

module_param_array(index, int, NULL, 0444);
MODULE_PARM_DESC(index, "Index value for the Babyface Pro sound card.");
module_param_array(id, charp, NULL, 0444);
MODULE_PARM_DESC(id, "ID string for the Babyface Pro sound card.");
module_param(frames_per_urb, int, 0444);
MODULE_PARM_DESC(frames_per_urb, "Largest URB in audio frames, 8..1024 (256 = default); the period chooses the size below it.");
module_param(urb_frames_min, int, 0444);
MODULE_PARM_DESC(urb_frames_min, "Smallest URB in audio frames, 8..1024 (32 = default, 16 = low-latency floor).");
module_param(nurbs, int, 0444);
MODULE_PARM_DESC(nurbs, "Most URBs in flight per direction, 2..16 (8 = default).");
module_param(panel_poll_ms, int, 0444);
MODULE_PARM_DESC(panel_poll_ms, "Front-panel poll interval in ms, 10..1000 (20 = default, matches Windows' ~50 Hz).");

/* Kill and free the stream URBs and their coherent buffers.  The buffers
 * come from the host controller, which can go away (an unbound or
 * hot-removed HCD) before the last application closes the card, so
 * disconnect() calls this once the session is down instead of leaving
 * it to private_free().  private_free() calls it too, for a probe that
 * failed, and then finds nothing left after a disconnect.
 */
static void bf_free_urbs(struct snd_usb_babyface *chip)
{
	unsigned int urbsize;
	int i;

	/* The URB arrays are NULL when the probe failed before allocating
	 * them (snd_card_free runs private_free on any probe error).
	 */
	if (chip->urbs_in) {
		urbsize = BF_WORDS_PER_FRAME * sizeof(u32) * chip->frames_per_urb;
		for (i = 0; i < chip->nurbs; i++) {
			if (chip->urbs_in[i]) {
				usb_kill_urb(chip->urbs_in[i]);
				usb_free_urb(chip->urbs_in[i]);
			}
			if (chip->urbs_out && chip->urbs_out[i]) {
				usb_kill_urb(chip->urbs_out[i]);
				usb_free_urb(chip->urbs_out[i]);
			}
			/* probe() allocates the six arrays separately and can
			 * fail between them, so each may be NULL here - this runs
			 * on the probe error path via snd_card_free().
			 */
			if (chip->buf_in && chip->dma_in)
				usb_free_coherent(chip->dev, urbsize,
						  chip->buf_in[i], chip->dma_in[i]);
			if (chip->buf_out && chip->dma_out)
				usb_free_coherent(chip->dev, urbsize,
						  chip->buf_out[i], chip->dma_out[i]);
		}
	}
	kfree(chip->urbs_in);
	kfree(chip->urbs_out);
	kfree(chip->buf_in);
	kfree(chip->buf_out);
	kfree(chip->dma_in);
	kfree(chip->dma_out);
	chip->urbs_in = NULL;
	chip->urbs_out = NULL;
	chip->buf_in = NULL;
	chip->buf_out = NULL;
	chip->dma_in = NULL;
	chip->dma_out = NULL;
}

static void babyface_private_free(struct snd_card *card)
{
	struct snd_usb_babyface *chip = card->private_data;

	if (!chip)
		return;

	bf_free_urbs(chip);
	scoped_guard(mutex, &bf_slots_mutex)
		__clear_bit(chip->slot, bf_slots);
	usb_put_dev(chip->dev);
}

/* The stream URBs are interrupt transfers on fixed endpoints.  Check
 * that every streaming altsetting of the interface has them, as
 * interrupt endpoints in the right direction, before anything is
 * submitted to them: a device that only claims this VID:PID must not get
 * URBs of the wrong type.
 */
static int bf_check_endpoints(struct usb_interface *intf)
{
	static const unsigned int alts[] = { BF_ALT_1, BF_ALT_2, BF_ALT_3 };
	unsigned int a, e;

	for (a = 0; a < ARRAY_SIZE(alts); a++) {
		struct usb_host_interface *alt =
			usb_altnum_to_altsetting(intf, alts[a]);
		bool in = false, out = false;

		if (!alt)
			goto bad;
		for (e = 0; e < alt->desc.bNumEndpoints; e++) {
			const struct usb_endpoint_descriptor *d =
				&alt->endpoint[e].desc;

			if (!usb_endpoint_xfer_int(d))
				continue;
			if (d->bEndpointAddress == BF_EP_IN)
				in = true;
			else if (d->bEndpointAddress == BF_EP_OUT)
				out = true;
		}
		if (!in || !out)
			goto bad;
	}
	return 0;
bad:
	dev_err(&intf->dev, "unexpected endpoints, not a Babyface Pro\n");
	return -ENODEV;
}

static int babyface_probe(struct usb_interface *intf,
			  const struct usb_device_id *usb_id)
{
	struct usb_device *dev = interface_to_usbdev(intf);
	struct snd_usb_babyface *chip;
	struct snd_card *card;
	struct snd_pcm *pcm;
	unsigned int urbsize;
	bool preamp_read, alt_set = false;
	u8 st[4];
	unsigned int slot;
	int i, err;

	if (intf->cur_altsetting->desc.bInterfaceNumber != BF_IFACE) {
		/* Only the proprietary audio interface is ours.  The MIDI
		 * interface (standard class) and the bulk ones stay
		 * unclaimed: snd-usb-audio does not bind the MIDI one in
		 * this mode, which has no AudioControl interface, so its
		 * ports are not exposed yet.
		 */
		return -ENODEV;
	}

	err = bf_check_endpoints(intf);
	if (err < 0)
		return err;

	/* Each unit takes the first index[]/id[] entry no other card holds,
	 * as the other USB audio drivers do.
	 */
	scoped_guard(mutex, &bf_slots_mutex) {
		slot = find_first_zero_bit(bf_slots, SNDRV_CARDS);
		if (slot >= SNDRV_CARDS)
			return -ENODEV;
		__set_bit(slot, bf_slots);
	}
	err = snd_card_new(&intf->dev, index[slot], id[slot], THIS_MODULE,
			   sizeof(*chip), &card);
	if (err < 0) {
		dev_err(&intf->dev, "snd_card_new failed: %d\n", err);
		scoped_guard(mutex, &bf_slots_mutex)
			__clear_bit(slot, bf_slots);
		return err;
	}
	chip = card->private_data;
	chip->card = card;
	chip->slot = slot;
	/* From here on, every error path frees the card, and private_free()
	 * gives the slot back.
	 */
	card->private_free = babyface_private_free;

	chip->dev = usb_get_dev(dev);
	/* No autosuspend while the interface is bound: the driver does not
	 * set supports_autosuspend, so the USB core holds the device awake
	 * for as long as it is claimed.  The device's power/control setting
	 * is left as it is; it belongs to the whole device, MIDI included.
	 */
	chip->iface = intf;
	chip->nurbs = clamp(nurbs, 2, 16);
	chip->frames_per_urb = clamp(frames_per_urb, 8, 1024) & ~7;
	chip->urb_frames_min = min_t(unsigned int,
				     clamp(urb_frames_min, 8, 1024) & ~7,
				     chip->frames_per_urb);
	chip->urb_frames = chip->frames_per_urb;
	chip->urbs_active = chip->nurbs;
	chip->rate = 48000;
	chip->alt = BF_ALT_1;
	chip->frame_bytes = 56;
	chip->preamp = BF_PREAMP_BASE;
	memset(chip->panel_sel, -1, sizeof(chip->panel_sel));
	chip->panel_poll_ms = clamp(panel_poll_ms, 10, 1000);
	mutex_init(&chip->mutex);
	spin_lock_init(&chip->lock);
	atomic_set(&chip->urb_err, 0);
	INIT_WORK(&chip->stream_work, babyface_stream_work);
	INIT_DELAYED_WORK(&chip->panel_work, babyface_panel_work);

	/* Model-neutral on purpose.  The FS and the original (2015)
	 * Babyface Pro share VID:PID 2a39:3fc0, report the same bcdDevice
	 * and the same iProduct shape, and neither says "FS" anywhere, so
	 * there is nothing to tell them apart at probe time - and the
	 * driver is reported to work unmodified on both.  card->driver in
	 * particular is what alsa-lib configs and UCM profiles match on,
	 * so it has to be right before this reaches a released kernel.
	 */
	strscpy(chip->card->driver, "BabyfacePro",
		sizeof(chip->card->driver));
	strscpy(chip->card->shortname, "Babyface Pro",
		sizeof(chip->card->shortname));
	snprintf(chip->card->longname, sizeof(chip->card->longname),
		 "RME Babyface Pro (proprietary mode) at %s",
		 dev_name(&dev->dev));

	/* If the id was not passed as a module option, derive it from the
	 * shortname with the whitespace removed, the way snd-usb-caiaq
	 * does.  Letting the core derive it instead yields the last word
	 * of the shortname ("Pro"), which is no use as an hw: name.
	 */
	if (*chip->card->id == '\0') {
		char cid[sizeof(chip->card->id)];
		const char *c;
		size_t len;

		memset(cid, 0, sizeof(cid));
		for (c = chip->card->shortname, len = 0;
		     *c && len < sizeof(cid) - 1; c++)
			if (*c != ' ')
				cid[len++] = *c;
		snd_card_set_id(chip->card, cid);
	}
	strscpy(chip->card->mixername, "Babyface Pro",
		sizeof(chip->card->mixername));

	/* alt 1 = the default 48-kHz bandwidth class. */
	err = usb_set_interface(dev, BF_IFACE, BF_ALT_1);
	if (err < 0) {
		dev_err(&intf->dev, "usb_set_interface failed: %d\n", err);
		goto error;
	}
	alt_set = true;

	/* Sync the preamp state from the 0x17 readback: byte 0 mirrors
	 * the 48V/PAD bits and the ref level, and the unit keeps them
	 * across power cycles.  Read it at wIndex 0, the index TotalMix
	 * polls (a read at the write index, 0x003F, returns 0), and
	 * before the cold init, whose 0x16 clears zero it; it is written
	 * back after.  Boost shares -10dBV's bits and only exists in the
	 * one-shot commit value, so it cannot be recovered here.
	 */
	err = bf_vendor_read(chip, BF_REQ_PREAMP, BF_REG_PREAMP_READ, st);
	preamp_read = err >= 0;
	if (!preamp_read) {
		dev_dbg(&intf->dev, "preamp readback failed: %d\n", err);
	} else {
		chip->preamp = st[0] & (BF_PREAMP_REF_MASK |
					BF_PREAMP_48V_MIC1 |
					BF_PREAMP_48V_MIC2 |
					BF_PREAMP_PAD_MIC1 |
					BF_PREAMP_PAD_MIC2);
		chip->ref_level[0] = chip->preamp & BF_PREAMP_REF_IN3 ?
			BF_REF_LEVEL_4DBU : BF_REF_LEVEL_MINUS10DBV;
		chip->ref_level[1] = chip->preamp & BF_PREAMP_REF_IN4 ?
			BF_REF_LEVEL_4DBU : BF_REF_LEVEL_MINUS10DBV;
	}

	err = bf_cold_init(chip);
	if (err < 0) {
		dev_err(&intf->dev, "cold init failed: %d\n", err);
		goto error;
	}
	if (preamp_read) {
		err = bf_preamp_state_write(chip);
		if (err < 0) {
			dev_err(&intf->dev, "preamp restore failed: %d\n", err);
			goto error;
		}
	}

	bf_eq_defaults(chip);

	/* The 0x16 clear zeroed the mixer registers: apply the factory
	 * default routing to keep the outputs live out of the box.  alsactl
	 * restores the user's settings once the card is registered.
	 */
	err = babyface_write_default_mixer(chip);
	if (err < 0) {
		dev_err(&intf->dev, "default mixer restore failed: %d\n", err);
		goto error;
	}
	/* The cold init cleared the flag registers as well. */
	scoped_guard(mutex, &chip->mutex)
		err = bf_state_apply_flags(chip);
	if (err < 0) {
		dev_err(&intf->dev, "flag restore failed: %d\n", err);
		goto error;
	}

	/* Keep the allocation size independent of the active USB mode. */
	urbsize = BF_WORDS_PER_FRAME * sizeof(u32) * chip->frames_per_urb;
	chip->urbs_in = kcalloc(chip->nurbs, sizeof(*chip->urbs_in), GFP_KERNEL);
	chip->urbs_out = kcalloc(chip->nurbs, sizeof(*chip->urbs_out), GFP_KERNEL);
	chip->buf_in = kcalloc(chip->nurbs, sizeof(*chip->buf_in), GFP_KERNEL);
	chip->buf_out = kcalloc(chip->nurbs, sizeof(*chip->buf_out), GFP_KERNEL);
	chip->dma_in = kcalloc(chip->nurbs, sizeof(*chip->dma_in), GFP_KERNEL);
	chip->dma_out = kcalloc(chip->nurbs, sizeof(*chip->dma_out), GFP_KERNEL);
	if (!chip->urbs_in || !chip->urbs_out || !chip->buf_in ||
	    !chip->buf_out || !chip->dma_in || !chip->dma_out) {
		err = -ENOMEM;
		goto error;
	}

	for (i = 0; i < chip->nurbs; i++) {
		chip->urbs_in[i] = usb_alloc_urb(0, GFP_KERNEL);
		chip->urbs_out[i] = usb_alloc_urb(0, GFP_KERNEL);
		chip->buf_in[i] = usb_alloc_coherent(dev, urbsize, GFP_KERNEL,
						     &chip->dma_in[i]);
		chip->buf_out[i] = usb_alloc_coherent(dev, urbsize, GFP_KERNEL,
						      &chip->dma_out[i]);
		if (!chip->urbs_in[i] || !chip->urbs_out[i] ||
		    !chip->buf_in[i] || !chip->buf_out[i]) {
			err = -ENOMEM;
			goto error;
		}
	}

	err = snd_pcm_new(chip->card, "Babyface Pro", 0, 1, 1, &pcm);
	if (err < 0) {
		dev_err(&intf->dev, "snd_pcm_new failed: %d\n", err);
		goto error;
	}
	pcm->private_data = chip;
	chip->pcm = pcm;
	strscpy(pcm->name, "Babyface Pro", sizeof(pcm->name));
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &babyface_pcm_ops);
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_CAPTURE, &babyface_pcm_ops);

	/* The PCM buffer is host-side (the URB callbacks copy in/out of
	 * it); vmalloc is the standard choice for that.
	 */
	err = snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_VMALLOC,
					     NULL, 0, 1 << 20);
	if (err < 0) {
		dev_err(&intf->dev, "buffer allocation failed: %d\n", err);
		goto error;
	}

	err = babyface_create_masters(chip);
	if (err < 0) {
		dev_err(&intf->dev, "master control creation failed: %d\n", err);
		goto error;
	}

	err = babyface_create_xpoints(chip);
	if (err < 0) {
		dev_err(&intf->dev, "crosspoint creation failed: %d\n", err);
		goto error;
	}

	err = babyface_create_xwidths(chip);
	if (err < 0) {
		dev_err(&intf->dev, "width creation failed: %d\n", err);
		goto error;
	}

	err = babyface_create_trim(chip);
	if (err < 0) {
		dev_err(&intf->dev, "phase/split/trim control creation failed: %d\n", err);
		goto error;
	}

	err = babyface_create_preamp(chip);
	if (err < 0) {
		dev_err(&intf->dev, "preamp control creation failed: %d\n", err);
		goto error;
	}

	err = babyface_create_flags(chip);
	if (err < 0) {
		dev_err(&intf->dev, "flag control creation failed: %d\n", err);
		goto error;
	}

	err = babyface_create_panel(chip);
	if (err < 0) {
		dev_err(&intf->dev, "front-panel control creation failed: %d\n", err);
		goto error;
	}

	/* Set before the card is visible: the "Front Panel Selection"
	 * restore that alsactl issues right after probe must see it.
	 */
	chip->reprobe = bf_seen_before(dev);
	/* The "Front Panel Selection" restore window opens here, once: a
	 * resume does not reopen it, since alsactl does not restore then.
	 */
	chip->panel_start = jiffies;
	chip->panel_restore = true;

	/* The DSP coefficient stream (EQ, bulk ep 0x0A) lives on interface
	 * 1, which has a single altsetting (alt 0) already active in the
	 * default configuration - the endpoint is scheduled, no
	 * SET_INTERFACE or interface claim is needed (the earlier
	 * -EAGAIN was the on-stack transfer buffer, and SET_INTERFACE on
	 * interface 1 wedged the iface-5 audio stream - playback URBs
	 * never completed).
	 */
	err = babyface_create_eq(chip);
	if (err < 0) {
		dev_err(&intf->dev, "EQ control creation failed: %d\n", err);
		goto error;
	}
	/* bf_cold_init() does not clear the DSP EQ, so a reload would leave
	 * the previous filters running while the controls read Off.  Send
	 * the four strips as they now are (off), as a rate change does.
	 */
	scoped_guard(mutex, &chip->mutex)
		err = bf_eq_reupload(chip);
	if (err < 0)
		dev_warn(&intf->dev, "EQ reset failed: %d\n", err);

	err = snd_card_register(chip->card);
	if (err < 0) {
		dev_err(&intf->dev, "snd_card_register failed: %d\n", err);
		goto error;
	}

	/* The panel poll mirrors the physical buttons/wheel into the
	 * Front Panel controls; it runs for the whole card lifetime.
	 */
	babyface_panel_start(chip);

	usb_set_intfdata(intf, chip);
	dev_info(&intf->dev,
		 "Babyface Pro: card %i, %u frames/URB, %u URBs/direction\n",
		 chip->card->number, chip->frames_per_urb, chip->nurbs);
	return 0;

error:
	usb_set_intfdata(intf, NULL);
	snd_card_free(chip->card);
	/* A failed probe does not go back to alt 0 by itself: give the
	 * interrupt bandwidth of alt 1 back to the host controller.
	 */
	if (alt_set)
		usb_set_interface(dev, BF_IFACE, 0);
	return err;
}

static void babyface_disconnect(struct usb_interface *intf)
{
	struct snd_usb_babyface *chip = usb_get_intfdata(intf);

	if (!chip)
		return;

	/* Idempotence guard: a disconnect can race a re-probe (usbfs
	 * detach/re-attach) - tear the card down exactly once.
	 */
	usb_set_intfdata(intf, NULL);
	/* Kill the session before cancelling the work: the URB handlers
	 * queue it, and an unplug is exactly when they see errors.  Setting
	 * ->shutdown under the mutex orders it with every control write,
	 * prepare and hw_params, which test it under the same mutex; the
	 * panel work tests it without the mutex, hence WRITE_ONCE().
	 */
	scoped_guard(mutex, &chip->mutex) {
		if (chip->shutdown)
			return;
		WRITE_ONCE(chip->shutdown, true);
		if (chip->streaming)
			babyface_stream_kill(chip);
	}
	cancel_work_sync(&chip->stream_work);
	babyface_panel_stop(chip);
	/* Wake apps blocked in read/write: the card is going away. */
	dev_info(&chip->dev->dev, "disconnect: stopping PCM substreams\n");
	babyface_pcm_stop_both(chip, SNDRV_PCM_STATE_DISCONNECTED);

	snd_card_disconnect(chip->card);
	/* The session is down and stays down: prepare() and hw_params()
	 * see ->shutdown under the mutex.  Free the URBs and their buffers
	 * now, while the host controller that allocated them is still
	 * there; an application may keep the card open long after.
	 */
	scoped_guard(mutex, &chip->mutex)
		bf_free_urbs(chip);
	/* NEVER snd_card_free() here: it blocks until the last user
	 * closes the card, and an open client (e.g. PipeWire) deadlocks
	 * the disconnect (seen live: pipewire stuck in snd_card_free,
	 * D state).  free_when_closed frees on the last close.
	 */
	snd_card_free_when_closed(chip->card);
}

static int babyface_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct snd_usb_babyface *chip = usb_get_intfdata(intf);

	if (!chip)
		return 0;
	snd_power_change_state(chip->card, SNDRV_CTL_POWER_D3hot);
	snd_pcm_suspend_all(chip->pcm);
	/* The URB handlers queue the work: kill them first. */
	scoped_guard(mutex, &chip->mutex) {
		if (chip->streaming)
			babyface_stream_kill(chip);
	}
	cancel_work_sync(&chip->stream_work);
	babyface_panel_stop(chip);
	return 0;
}

/* The register state of a resumed device.  Caller holds chip->mutex. */
static int bf_resume_locked(struct snd_usb_babyface *chip)
{
	int err;

	err = usb_set_interface(chip->dev, BF_IFACE, chip->alt);
	if (err < 0)
		return err;
	err = bf_cold_init(chip);
	if (err < 0)
		return err;
	err = babyface_restore_state(chip);
	if (err < 0)
		return err;
	err = bf_state_apply_flags(chip);
	if (err < 0)
		return err;
	/* The device lost its DSP across the suspend; the bulk EQ uploads
	 * are not part of the register state re-applied above, so re-send
	 * them.
	 */
	return bf_eq_reupload(chip);
}

static int babyface_resume(struct usb_interface *intf)
{
	struct snd_usb_babyface *chip = usb_get_intfdata(intf);
	int err;

	if (!chip)
		return 0;

	/* The device lost its state across the suspend; re-run the cold
	 * init and re-apply the cached mixer state.  Suspended PCM
	 * substreams are woken by the core - apps get -ESTRPIPE and
	 * restart (prepare starts a new session).
	 *
	 * This is also the reset_resume handler.  Some hosts reset the
	 * device on resume; that needs nothing more than the cold init
	 * already does here, and without the handler the USB core unbinds
	 * and re-probes the driver instead: the card goes away, open PCMs
	 * fail, and udev's alsactl restore then loads the mixer state
	 * stored at the last shutdown over the current one.
	 */
	scoped_guard(mutex, &chip->mutex)
		err = bf_resume_locked(chip);
	if (!err)
		babyface_panel_start(chip);
	/* Back to D0 even on an error, so a control or PCM call fails
	 * instead of sleeping until the next resume.
	 */
	snd_power_change_state(chip->card, SNDRV_CTL_POWER_D0);
	return err;
}

static const struct usb_device_id babyface_ids[] = {
	{ USB_DEVICE(USB_VENDOR_RME, USB_PRODUCT_BABYFACE_PRO_FS) },
	{ }
};
MODULE_DEVICE_TABLE(usb, babyface_ids);

static struct usb_driver babyface_driver = {
	.name = "snd-usb-babyface-pro",
	.probe = babyface_probe,
	.disconnect = babyface_disconnect,
	.suspend = babyface_suspend,
	.resume = babyface_resume,
	.reset_resume = babyface_resume,
	.id_table = babyface_ids,
};

static int __init babyface_init(void)
{
	return usb_register(&babyface_driver);
}

static void __exit babyface_exit(void)
{
	usb_deregister(&babyface_driver);
}

module_init(babyface_init);
module_exit(babyface_exit);

MODULE_AUTHOR("Ismaïl Bahloul <ismail@ismailbahloul.com>");
MODULE_DESCRIPTION("RME Babyface Pro / Pro FS (proprietary mode) USB audio driver");
MODULE_LICENSE("GPL");
