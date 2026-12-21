// SPDX-License-Identifier: GPL-2.0-only
/*
 * RME Babyface Pro / Pro FS - proprietary-mode USB audio driver
 *
 * ALSA control surface: the hardware mixer (output masters and mutes,
 * the crosspoint matrix, preamps, routing flags, varispeed pitch),
 * the front-panel poll and controls, and the hardware DSP EQ
 * (3-band + low cut).
 *
 * See babyfacepro.h for the shared device state and register map,
 * and babyfacepro.c for the core driver (protocol, PCM streaming,
 * state persistence, card lifecycle).
 */
#include <linux/log2.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/workqueue.h>
#include <sound/control.h>
#include <sound/tlv.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>

#include "babyfacepro.h"

/*
 * The two high bits of wIndex in a 0x12 write are the two lowest bits of
 * an 18-bit gain, wValue holding the rest (gain >> 2), as
 * snd_bbfpro_vol_update() splits it for this unit in class-compliant mode.
 * Every write here carries a 16-bit level and leaves them at 0.
 */

static const struct bf_source bf_sources[14] = {
	{ "AN1",     0,  0 },
	{ "AN2",     1,  1 },
	{ "AN3",     2,  2 },
	{ "AN4",     3,  3 },
	{ "AS1/2",   4,  5 },
	{ "ADAT3/4", 6,  7 },
	{ "ADAT5/6", 8,  9 },
	{ "ADAT7/8", 10, 11 },
	{ "PB1",    12, 13 },
	{ "PB2",    14, 15 },
	{ "PB3",    16, 17 },
	{ "PB4",    18, 19 },
	{ "PB5",    20, 21 },
	{ "PB6",    22, 23 },
};

/* The crosspoint blocks are in the canonical output order (AN1/2, PH3/4,
 * AS1/2, ...), one per output pair at 0x34 * pair, see BF_REG_XPOINT_BASE_L.
 * They used to be read as starting at 0x34, with the first two swapped,
 * which put every pair from AS1/2 on the wrong output (see that comment).
 */

/* Master-register output order - the master map lists AN1/2 first
 * (0x03E0) and the Phones master SECOND (0x03E2, HARDWARE-VERIFIED
 * 2026-08-24).  Control index -> canonical output (AN1/2=0, PH3/4=1, ...)
 * = the master register position directly: the names 'AN1/2 Playback
 * Volume' etc. must match the register they write (corrected 2026-08-26
 * - a {1,0,...} swap made 'AN1/2' drive the Phones and 'PH3/4' drive
 * the AN1/2 analog out).
 */
static const u8 bf_master_out[6] = { 0, 1, 2, 3, 4, 5 };

/* dBx2 -> 16-bit master (0x2000*2^(half_db/12), rounded), from the
 * 12th-root table 2^(n/12).
 */
static const u16 bf_twelfth[12] = {
	0x1000, 0x10f4, 0x11f6, 0x1307, 0x1429, 0x155c,
	0x16a1, 0x17f9, 0x1966, 0x1ae9, 0x1c82, 0x1e34,
};

static int bf_master_16bit(int half_db)
{
	int k = half_db / 12;
	int n = half_db % 12;
	u32 v;

	if (n < 0) {
		n += 12;
		k--;
	}
	v = (u32)bf_twelfth[n] << 1;	/* 0x2000*2^(n/12) */
	if (k >= 0) {
		v <<= k;
	} else {
		v += 1u << (-k - 1);	/* round-half-up */
		v >>= -k;
	}
	return (u16)clamp(v, 1, 0x4000);
}

/* A master control step (BF_MASTER_STEP_*) -> the two registers. */
static u8 bf_master_reg8(unsigned int step)
{
	if (step == 0)
		return BF_MASTER_MUTE;
	return (u8)clamp((int)step - BF_MASTER_STEP_0DB + BF_MASTER_8_0DB,
			 BF_MASTER_8_MIN, 0xff);
}

static u16 bf_master_reg16(unsigned int step)
{
	if (step == 0)
		return 0;
	return bf_master_16bit((int)step - BF_MASTER_STEP_0DB);
}

/* The cold-init register clear zeroes the mixer registers TotalMix
 * re-uploads afterwards.  The kernel driver has no saved scene (no
 * readback for faders), so on a probe with no saved state it applies a
 * factory routing so the card makes sound without any user-space mixer:
 * the six playback channels feed every output at unity, and the
 * hardware inputs (AN1-4, AS1/2, ADAT) are NOT routed - raising an
 * input's crosspoint in a mixer is what monitors it.
 *
 * The inputs are left out deliberately.  Routing all 14 sources into
 * every output at unity (the earlier default) summed a live mic or line
 * input straight into the main out and the headphones the moment the
 * module loaded, before alsa-restore had a chance to put the user's own
 * levels back - a feedback and level hazard a user reported, and the "mic
 * audible in the phones" surprise.  The failure is asymmetric: a
 * default that is too quiet is turned up in a second, one that is too
 * loud cannot be taken back.
 *
 * The two analog masters (AN1/2, the main out; PH3/4, the headphone
 * out) come up at -20 dB rather than TotalMix's 0 dB, for the same
 * reason - the six playback channels into an output at unity sum, and
 * -20 dB is plainly audible but safe.  It is not an invented number: it
 * is the exact 8-bit/16-bit pair the hardware's own DIM button writes.
 *
 * The other four outputs (AS1/2, ADAT3/4, ADAT5/6, ADAT7/8) are all
 * digital, carried over the single optical port - nothing downstream
 * of them can be damaged by a loud signal the way a speaker or a pair
 * of headphones can, so there is no hazard to mitigate, only a
 * digital feed that would otherwise arrive 20 dB quiet for no reason
 * a downstream device could infer.  They keep TotalMix's own 0 dB
 * default (raised 2026-09-15 after David Fredman pointed out the
 * blanket -20 dB reached them too, on his report of the AN1/2/PH3/4
 * default).
 */
int babyface_write_default_mixer(struct snd_usb_babyface *chip)
{
	int out, src, ret;
	u16 level;

	/* Output masters: the two analog outputs at -20 dB, the four
	 * digital ones at 0 dB (see the comment above).  Unmuted either
	 * way.
	 */
	for (out = 0; out < 6; out++) {
		bool analog = out < 2;
		u8 gain8 = analog ? BF_MASTER_MINUS20_8 : BF_MASTER_UNMUTE;
		u16 gain16 = analog ? BF_MASTER_MINUS20_16 : BF_MASTER_0DB;

		ret = bf_vendor_write(chip, BF_REQ_GAIN, gain8,
				      BF_REG_MASTER_8 + 2 * out);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_GAIN, gain8,
				      BF_REG_MASTER_8 + 2 * out + 1);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, gain16,
				      BF_REG_MASTER_16 + 2 * out);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, gain16,
				      BF_REG_MASTER_16 + 2 * out + 1);
		if (ret < 0)
			return ret;
		chip->master[out][0] = analog ? BF_MASTER_STEP_MINUS20 :
						BF_MASTER_STEP_0DB;
		chip->master[out][1] = chip->master[out][0];
		chip->muted[out] = false;
	}

	/* Every playback source into every output pair, L and R, at 0 dB,
	 * and the hardware inputs off.  The addresses use the source's
	 * idx_l/idx_r on the pair's block - writing the raw index on both
	 * bases would put PB1 R on the L side and PB1 L on the R side (L+R
	 * on both = mono).  The "cross" registers (L-reg idx_r / R-reg
	 * idx_l), which the 0x16 cold-init clear (0x00-0x3D) leaves as the
	 * last session set them, are written too: a stereo source writes
	 * all four of its cells, the cross ones 0 at full stereo width.
	 */
	for (src = 0; src < 14; src++)
		chip->xwidth[src] = BF_WIDTH_STEREO;
	for (out = 0; out < 6; out++) {
		for (src = 0; src < 14; src++) {
			/* Only the playback channels are routed out of the
			 * box; a hardware input stays out of every output
			 * until a mixer raises its crosspoint.
			 */
			level = src < BF_SRC_PB1 ? 0 : BF_FADER_STEREO_0DB;
			ret = bf_xpoint_write(chip, out, src, level, level);
			if (ret < 0)
				return ret;
		}
	}

	/* Mirror the defaults into the control cache (14 controls/output). */
	for (out = 0; out < 6; out++)
		for (src = 0; src < 14; src++) {
			level = src < BF_SRC_PB1 ? 0 : BF_FADER_STEREO_0DB;
			chip->xpoint[out][src][0] = level;
			chip->xpoint[out][src][1] = level;
		}

	/* Host settings word - composed from tracked state (clock defaults
	 * to Internal, chip->clock_optical is zero-initialized).
	 */
	return bf_settings_write(chip);
}

/* The cold init's 0x16 clear leaves the 8-bit masters muted: the
 * output stays silent until a master write lands (hardware-verified
 * 2026-08-24 - only a write un-mutes the 8-bit register).  Re-apply
 * the six output masters + mutes from the cache; used by the state
 * restore that follows the cold init.
 */
/* dB TLV for the output masters: 0.5 dB per step, step 0 = mute,
 * step 1 = -90 dB, 181 = 0 dB, and the top step 193 = +6 dB, above
 * unity as on the OUT wheel (BF_MASTER_STEP_*).  WirePlumber needs it
 * to map the volume 1:1 to the hardware control instead of applying a
 * software volume on top.
 */
static const DECLARE_TLV_DB_SCALE(bf_master_tlv, -9050, 50, 1);

static int bf_master_info(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 2;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = BF_MASTER_STEP_MAX;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_master_get(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->master[out][0];
	ucontrol->value.integer.value[1] = chip->master[out][1];
	return 0;
}

/* DIM takes 20 dB off the current level, as TotalMix does: with the
 * Phones master at -10 dB it writes the -30 dB pair (0xb7 / 0x0103),
 * at -21.8 dB the -41.8 dB pair.  It never mutes: a level within 20 dB
 * of the bottom goes to the bottom step.  Step 0 is the fader's own
 * mute and stays muted.
 */
static u16 bf_dim_step(u16 step)
{
	if (!step)
		return 0;
	return step > BF_DIM_STEPS ? step - BF_DIM_STEPS : 1;
}

/* The two master registers to put on the wire.  The cache keeps the
 * real volume and every writer derives the wire value from it the same
 * way: mute wins, then DIM.
 */
static u8 bf_out_reg8(bool muted, bool dim, u16 step)
{
	if (muted)
		return BF_MASTER_MUTE;
	return bf_master_reg8(dim ? bf_dim_step(step) : step);
}

static u16 bf_out_reg16(bool muted, bool dim, u16 step)
{
	if (muted)
		return 0;
	return bf_master_reg16(dim ? bf_dim_step(step) : step);
}

/* The four master registers of one output, in TotalMix's order: the
 * 8-bit is the analog level, the 16-bit the digital one.
 */
static int bf_master_write(struct snd_usb_babyface *chip, int out,
			   bool muted, bool dim, u16 l, u16 r)
{
	int ret;

	ret = bf_vendor_write(chip, BF_REQ_GAIN, bf_out_reg8(muted, dim, l),
			      BF_REG_MASTER_8 + 2 * out);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_GAIN, bf_out_reg8(muted, dim, r),
			      BF_REG_MASTER_8 + 2 * out + 1);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT,
			      bf_out_reg16(muted, dim, l),
			      BF_REG_MASTER_16 + 2 * out);
	if (ret < 0)
		return ret;
	return bf_vendor_write(chip, BF_REQ_CROSSPOINT,
			       bf_out_reg16(muted, dim, r),
			       BF_REG_MASTER_16 + 2 * out + 1);
}

/* Replay the masters from the cache.  DIM is applied here already, so
 * that the Phones never play 20 dB too loud while the rest of a resume
 * is written.
 */
int bf_apply_masters(struct snd_usb_babyface *chip)
{
	int out, ret;

	for (out = 0; out < 6; out++) {
		ret = bf_master_write(chip, out, chip->muted[out],
				      out == 1 && chip->dim,
				      chip->master[out][0],
				      chip->master[out][1]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

/* A master set by anything but the OUT wheel: the wheel starts again
 * from the master, not from its own tracked level (which may hold a
 * balance below the floor that no longer applies).  Caller holds the
 * mutex.
 */
static void bf_panel_master_set(struct snd_usb_babyface *chip, int out)
{
	chip->panel_master_last[out][0] = 0xffff;
	chip->panel_master_last[out][1] = 0xffff;
}

static int bf_master_put(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];
	long nl = ucontrol->value.integer.value[0];
	long nr = ucontrol->value.integer.value[1];
	bool muted, dim;
	u16 l, r;
	int ret = 0;

	/* Reject anything outside the declared range, so the registers and
	 * the cache stay in spec (the ALSA core only enforces this with
	 * CONFIG_SND_CTL_INPUT_VALIDATION).  Check before narrowing:
	 * .value.integer.value[] is a long.
	 */
	if (nl < 0 || nl > BF_MASTER_STEP_MAX ||
	    nr < 0 || nr > BF_MASTER_STEP_MAX)
		return -EINVAL;
	l = nl;
	r = nr;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (l == chip->master[out][0] && r == chip->master[out][1])
		return 0;

	muted = chip->muted[out];
	dim = out == 1 && chip->dim;

	ret = bf_master_write(chip, out, muted, dim, l, r);
	if (ret < 0) {
		/* Some registers may hold the new level: put the cached one
		 * back, or writing it again would be taken as no change.
		 */
		bf_master_write(chip, out, muted, dim, chip->master[out][0],
				chip->master[out][1]);
		return ret;
	}

	chip->master[out][0] = l;
	chip->master[out][1] = r;
	bf_panel_master_set(chip, out);
	/* A Phones change while DIM is engaged re-bases the restore point. */
	if (chip->dim && out == 1) {
		chip->dim_saved[0] = l;
		chip->dim_saved[1] = r;
	}
	return 1;
}

static int bf_mute_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];

	guard(mutex)(&chip->mutex);

	/* ALSA convention: 1 = enabled (sound on) = not muted. */
	ucontrol->value.integer.value[0] = !chip->muted[out];
	return 0;
}

static int bf_mute_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];
	bool muted = !ucontrol->value.integer.value[0];
	bool dim;
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (muted == chip->muted[out])
		return 0;

	dim = out == 1 && chip->dim;

	/* TotalMix keeps the pre-mute fader value host-side, so unmute
	 * restores it; mute is the 8-bit mute code and a zero 16-bit.
	 */
	ret = bf_master_write(chip, out, muted, dim, chip->master[out][0],
			      chip->master[out][1]);
	if (ret < 0) {
		bf_master_write(chip, out, !muted, dim, chip->master[out][0],
				chip->master[out][1]);
		return ret;
	}
	chip->muted[out] = muted;
	return 1;
}

/* The crosspoint fader is linear in amplitude, and its top is +6 dB:
 * BF_FADER_TOP for a mono source (0 dB = BF_FADER_0DB, the pan law's
 * centre), BF_FADER_STEREO_TOP for a stereo one (0 dB = 0x2000).  The
 * control's maximum is that top, so one TLV fits both.  Raw 0 is off.
 */
static const DECLARE_TLV_DB_LINEAR(bf_xpoint_tlv, TLV_DB_GAIN_MUTE, 600);

/* The same level on the mono and the stereo scale (0x16a0 = 0x2000). */
static u16 bf_xpoint_mono_to_stereo(u16 raw)
{
	return (u16)min_t(u32, ((u32)raw * BF_FADER_STEREO_0DB +
				BF_FADER_0DB / 2) / BF_FADER_0DB,
			  BF_FADER_STEREO_TOP);
}

static u16 bf_xpoint_stereo_to_mono(u16 raw)
{
	return (u16)(((u32)raw * BF_FADER_0DB + BF_FADER_STEREO_0DB / 2) /
		     BF_FADER_STEREO_0DB);
}

/* The top of a source's crosspoint control: +6 dB on its own scale. */
static u16 bf_xpoint_top(int src)
{
	return src < BF_SRC_STEREO ? BF_FADER_TOP : BF_FADER_STEREO_TOP;
}

/* (1 + w) / 2 of a level, w in hundredths (-100..100), rounded: 0x2000
 * at w = 98 gives 0x1fae and its complement 0x0052, as TotalMix writes.
 */
static u16 bf_width_part(u16 level, int w)
{
	return (u16)(((u32)level * (u32)(100 + w) + 100) / 200);
}

/* What a mono input's (AN1-4) crosspoint carries on the wire for the
 * level the mixer set, on side `left` (the L register) or not:
 *  - an engaged MS processor mutes AN2 in the AN1/2 and PH3/4 blocks;
 *  - the pair's Trim scales the level in every output's mix (the DSP
 *    applies it globally, PROTOCOL.md "Trim"), as TotalMix's
 *    fader x trim;
 *  - a phase invert NOTs the L register in every output's mix, a zero
 *    cell staying zero (cap_ms2 writes 0x0000, not 0xffff).
 * The cache (chip->xpoint) keeps the mixer's own level either way.
 * Every write of a mono input's cell goes through here (the crosspoint
 * write, the panel wheel), so faders, Trim, MS, phase and the state
 * restore all agree, and nothing is written behind the cache.
 *
 * The cells are linear (0x16a0 = 0 dB), so the trim is the master
 * curve's gain over its 0 dB.  A fader near its top with a positive
 * trim is clamped to the fader's top, so that pair's balance can shift
 * there.
 */
static u16 bf_mono_cell(struct snd_usb_babyface *chip, int out, int src,
			u16 level, bool left)
{
	u32 v = level;

	if (src >= BF_SRC_STEREO)
		return level;
	if (chip->ms_proc && src == 1 && out <= 1) {
		v = 0;
	} else if (chip->trim[src]) {
		v = (v * bf_master_16bit(chip->trim[src] * 2) +
		     BF_MASTER_0DB / 2) / BF_MASTER_0DB;
		v = min_t(u32, v, BF_FADER_TOP);
	}
	if (left && chip->phase[src] && v)
		v = (u16)~v;
	return (u16)v;
}

/* Write a crosspoint slot on the wire: the pair's block of the map, see
 * BF_REG_XPOINT_BASE_L.
 *
 * AN1/2 is the block at 0x0000.  It used to be written as a "low map"
 * beside a "standard map" that this function put at 0x0068 (AN1/2 was
 * thought to be the second block, the Phones the first), and every other
 * pair was written one block off.  Measured on a Pro FS through the six
 * digital loopbacks (2026-10-26), one source routed to one pair at a time:
 * the AN1/2 control came out on AN1/2 and AS1/2, AS1/2 on ADAT3/4, ADAT3/4
 * on ADAT5/6, ADAT5/6 on ADAT7/8, and ADAT7/8 on nothing (0x0138 is the FX
 * send).  That also explains the finding of 2026-09-14 that sweeping the
 * "standard map" alone changed nothing on AN1/2: it was AS1/2's submix.
 *
 * The two high bits of wIndex stay 0 here, as on every write: they are
 * the level's two lowest bits, see the top of this file.
 */
int bf_xpoint_write(struct snd_usb_babyface *chip, int out, int src,
		    u16 l, u16 r)
{
	const struct bf_source *s = &bf_sources[src];
	u16 base_l = BF_REG_XPOINT_BASE_L + BF_REG_XPOINT_STRIDE * out;
	u16 base_r = BF_REG_XPOINT_BASE_R + BF_REG_XPOINT_STRIDE * out;
	int w, ret;

	if (src < BF_SRC_STEREO) {
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT,
				      bf_mono_cell(chip, out, src, l, true),
				      base_l + s->idx_l);
		if (ret < 0)
			return ret;
		return bf_vendor_write(chip, BF_REQ_CROSSPOINT,
				       bf_mono_cell(chip, out, src, r, false),
				       base_r + s->idx_r);
	}

	/* A stereo source's width, as TotalMix FX writes it: each output
	 * side takes that side's level, (1 + w) / 2 of it from the source's
	 * own channel and (1 - w) / 2 from the other one.  At +1.00 the
	 * cross terms are 0.  In the order TotalMix sends them.
	 */
	w = chip->xwidth[src];
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_width_part(l, w),
			      base_l + s->idx_l);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_width_part(r, -w),
			      base_r + s->idx_l);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_width_part(l, -w),
			      base_l + s->idx_r);
	if (ret < 0)
		return ret;
	return bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_width_part(r, w),
			       base_r + s->idx_r);
}

static int bf_xpoint_info(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 2;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = bf_xpoint_top(kctl->private_value & 0xff);
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_xpoint_get(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value >> 8;
	int src = kctl->private_value & 0xff;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->xpoint[out][src][0];
	ucontrol->value.integer.value[1] = chip->xpoint[out][src][1];
	return 0;
}

static int bf_xpoint_put(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value >> 8;
	int src = kctl->private_value & 0xff;
	long nl = ucontrol->value.integer.value[0];
	long nr = ucontrol->value.integer.value[1];
	u16 l, r;
	int ret = 0;

	/* Check before narrowing: a value of 0x10000 or more would wrap to a
	 * passing u16 (see the note in bf_master_put()).
	 */
	if (nl < 0 || nl > bf_xpoint_top(src) ||
	    nr < 0 || nr > bf_xpoint_top(src))
		return -EINVAL;
	l = nl;
	r = nr;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (l == chip->xpoint[out][src][0] && r == chip->xpoint[out][src][1])
		return 0;

	ret = bf_xpoint_write(chip, out, src, l, r);
	if (ret < 0)
		return ret;

	chip->xpoint[out][src][0] = l;
	chip->xpoint[out][src][1] = r;
	return 1;
}

/* Output pairs in the canonical order (AN1/2, PH3/4, AS1/2, ...). */
static const char *const bf_out_names[6] = {
	"AN1/2", "PH3/4", "AS1/2", "ADAT3/4", "ADAT5/6", "ADAT7/8"
};

int babyface_create_xpoints(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int out, src, err;

	for (out = 0; out < 6; out++) {
		for (src = 0; src < 14; src++) {
			kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
				.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
				.name = "Playback Volume",
				.index = out * 14 + src,
				.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
					  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
				.info = bf_xpoint_info,
				.get = bf_xpoint_get,
				.put = bf_xpoint_put,
				.tlv.p = bf_xpoint_tlv,
				.private_value = (out << 8) | src,
			}, chip);
			if (!kctl)
				return -ENOMEM;
			/* Name the control by its source and destination
			 * ("PB1 to AN1/2 Playback Volume"): the same name on
			 * six outputs, told apart only by index, is not usable
			 * in a mixer application.
			 */
			strscpy(kctl->id.name, bf_sources[src].name,
				sizeof(kctl->id.name));
			strlcat(kctl->id.name, " to ", sizeof(kctl->id.name));
			strlcat(kctl->id.name, bf_out_names[out],
				sizeof(kctl->id.name));
			strlcat(kctl->id.name, " Playback Volume",
				sizeof(kctl->id.name));
			err = snd_ctl_add(chip->card, kctl);
			if (err < 0)
				return err;
			chip->xpoint_kctl[out][src] = kctl;
		}
	}

	return 0;
}

int babyface_create_masters(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int i, err;

	for (i = 0; i < 6; i++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = bf_out_names[i],
			.index = i,
			.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
				  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
			.info = bf_master_info,
			.get = bf_master_get,
			.put = bf_master_put,
			.tlv.p = bf_master_tlv,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		strlcat(kctl->id.name, " Playback Volume", sizeof(kctl->id.name));
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->master_kctl[i] = kctl;

		/* One switch for the pair: bf_mute_put() mutes both channels
		 * together.
		 */
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = bf_out_names[i],
			.index = i,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_mute_get,
			.put = bf_mute_put,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		strlcat(kctl->id.name, " Playback Switch", sizeof(kctl->id.name));
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;

		dev_dbg(&chip->dev->dev, "output %d = %s\n", i, bf_out_names[i]);
	}

	return 0;
}

/* Boost's 0x21 commit value (bit 0 IN3, bit 1 IN4) is NOT a persisted register bit -
 * PROTOCOL.md's "Ref level" section found it only in the one-shot 0x21
 * value alongside the 0x17 state write, so it has to be re-sent
 * alongside EVERY preamp write (phantom/PAD toggles, AN 1>2, link and
 * the state replay included), or Boost would silently degrade to plain
 * -10dBV the next time anything else touches this shared byte.
 */
int bf_preamp_commit(struct snd_usb_babyface *chip)
{
	u16 boost = 0;
	int i;

	for (i = 0; i < 2; i++)
		if (chip->ref_level[i] == BF_REF_LEVEL_BOOST)
			boost |= BIT(i);
	return bf_vendor_write(chip, BF_REQ_PREAMP_COMMIT, boost, 0x0000);
}

int bf_preamp_state_write(struct snd_usb_babyface *chip)
{
	int ret;

	ret = bf_vendor_write(chip, BF_REQ_PREAMP, chip->preamp, BF_REG_PREAMP);
	if (ret < 0)
		return ret;
	return bf_preamp_commit(chip);
}

/* Phase (polarity) invert (AN1-4 only, PROTOCOL.md "Phase toggle",
 * hardware-verified 2026-08-23): NEGATE (bitwise NOT, not two's
 * complement) the L crosspoint register on every output pair's block.
 * `chip->xpoint[out][mic][0]` keeps the PLAIN value the user set - only
 * the value WRITTEN to hardware is negated (bf_mono_cell) - so the
 * crosspoint control's readback still reports the real fader position.
 *
 * The negation lives in the crosspoint write path, so a later fader or
 * panel-wheel write on the same slot keeps it (it used to write the
 * plain value and silently un-invert phase until the next toggle).
 * This sets the flag and rewrites the input's cells from the cache.
 */
/* The input's cells in every output's mix, from the cache. */
static int bf_phase_write(struct snd_usb_babyface *chip, int mic)
{
	int out, ret;

	for (out = 0; out < 6; out++) {
		ret = bf_xpoint_write(chip, out, mic, chip->xpoint[out][mic][0],
				      chip->xpoint[out][mic][1]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

int bf_phase_apply(struct snd_usb_babyface *chip, int mic, bool invert)
{
	bool was = chip->phase[mic];
	int ret;

	chip->phase[mic] = invert;
	ret = bf_phase_write(chip, mic);
	if (ret < 0) {
		/* Back to the old polarity, on the wire too as far as it
		 * goes: a write may have landed before the one that failed.
		 */
		chip->phase[mic] = was;
		bf_phase_write(chip, mic);
	}
	return ret;
}

static int bf_phase_get(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int mic = kctl->private_value;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->phase[mic];
	return 0;
}

static int bf_phase_put(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int mic = kctl->private_value;
	bool invert = ucontrol->value.integer.value[0];
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (invert == chip->phase[mic])
		return 0;
	ret = bf_phase_apply(chip, mic, invert);
	if (ret < 0)
		return ret;
	return 1;
}

/* MIX-mode monitoring level (fader curve).
 * Calibrated crosspoint-fader curve (AN1->AN1/2, cap_calib.pcap
 * 2026-08-22; the same table as tuxmix-core/src/usb.rs FADER_CURVE).
 * dB stored x2 (half-dB grid): the MIX wheel steps +/-0.5 dB per click
 * on this curve (cap_mix.pcap).  0x0000 = -inf (digital mute),
 * 0x0003 = -62 dB, ... 0x2D41 = +6 dB.  Raw values interpolate linearly
 * between the 1-dB points.
 */
#define BF_FADER_DB2_INF	(-130)	/* -65 dB = the wheel's -inf floor */

static const struct bf_fader_pt {
	s16 db2;	/* dB x 2 */
	u16 raw;
} bf_fader_curve[] = {
	{ -124, 0x0003 }, { -122, 0x0004 }, { -120, 0x0005 },
	{ -118, 0x0006 }, { -116, 0x0007 }, { -114, 0x0008 },
	{ -112, 0x0009 }, { -110, 0x000a }, { -108, 0x000b },
	{ -106, 0x000d }, { -104, 0x000e }, { -102, 0x0010 },
	{ -100, 0x0012 }, {  -98, 0x0014 }, {  -96, 0x0017 },
	{  -94, 0x0019 }, {  -92, 0x001d }, {  -90, 0x0020 },
	{  -88, 0x0024 }, {  -86, 0x0029 }, {  -84, 0x002e },
	{  -82, 0x0033 }, {  -80, 0x003a }, {  -78, 0x0041 },
	{  -76, 0x0049 }, {  -74, 0x0051 }, {  -72, 0x005b },
	{  -70, 0x0067 }, {  -68, 0x0073 }, {  -66, 0x0081 },
	{  -64, 0x0091 }, {  -62, 0x00a3 }, {  -60, 0x00b7 },
	{  -58, 0x00cd }, {  -56, 0x00e6 }, {  -54, 0x0102 },
	{  -52, 0x0122 }, {  -50, 0x0145 }, {  -48, 0x016d },
	{  -46, 0x019a }, {  -44, 0x01cc }, {  -42, 0x0204 },
	{  -40, 0x0243 }, {  -38, 0x028a }, {  -36, 0x02d9 },
	{  -34, 0x0332 }, {  -32, 0x0396 }, {  -30, 0x0406 },
	{  -28, 0x0483 }, {  -26, 0x0510 }, {  -24, 0x05af },
	{  -22, 0x0660 }, {  -20, 0x0727 }, {  -18, 0x0807 },
	{  -16, 0x0902 }, {  -14, 0x0a1b }, {  -12, 0x0b57 },
	{  -10, 0x0cb9 }, {   -8, 0x0e47 }, {   -6, 0x1004 },
	{   -4, 0x11f9 }, {   -2, 0x142a }, {    0, 0x16a0 },
	{    2, 0x1963 }, {    4, 0x1c7c }, {    6, 0x1ff6 },
	{    8, 0x23dc }, {   10, 0x283d }, {   12, 0x2d41 },
};

/* Fader raw -> dBx2 (linear interpolation; raw 0 = -inf). */
static int bf_fader_raw_to_db2(u16 raw)
{
	int i;

	if (raw == 0 || raw < bf_fader_curve[0].raw)
		return BF_FADER_DB2_INF;
	for (i = 0; i < ARRAY_SIZE(bf_fader_curve) - 1; i++) {
		if (raw <= bf_fader_curve[i + 1].raw) {
			u32 num = (u32)(raw - bf_fader_curve[i].raw) *
				  (u32)(bf_fader_curve[i + 1].db2 - bf_fader_curve[i].db2);
			u32 den = bf_fader_curve[i + 1].raw - bf_fader_curve[i].raw;

			return bf_fader_curve[i].db2 + (int)((num + den / 2) / den);
		}
	}
	return bf_fader_curve[ARRAY_SIZE(bf_fader_curve) - 1].db2;
}

/* dBx2 -> fader raw (linear interpolation; below -62 dB = mute 0). */
static u16 bf_fader_db2_to_raw(int db2)
{
	int i;

	if (db2 <= bf_fader_curve[0].db2)
		return db2 < bf_fader_curve[0].db2 ? 0 : bf_fader_curve[0].raw;
	for (i = 0; i < ARRAY_SIZE(bf_fader_curve) - 1; i++) {
		if (db2 <= bf_fader_curve[i + 1].db2) {
			u32 num = (u32)(db2 - bf_fader_curve[i].db2) *
				  (u32)(bf_fader_curve[i + 1].raw - bf_fader_curve[i].raw);
			u32 den = bf_fader_curve[i + 1].db2 - bf_fader_curve[i].db2;

			return bf_fader_curve[i].raw + (u16)((num + den / 2) / den);
		}
	}
	return bf_fader_curve[ARRAY_SIZE(bf_fader_curve) - 1].raw;
}

/* Input Trim (T button, AN1-4): PROTOCOL.md "Trim (T)" (cap_trim*.pcap,
 * hardware-verified) - the analog input's own gain-trim, applied through
 * the crosspoint registers (there is no separate trim register).  The
 * captures pin TotalMix's value for a cell as fader x trim
 * (`standard_raw`), and note that the DSP applies the trim globally while
 * TotalMix re-emits only the selected submix.  So the driver scales the
 * pair's cached levels in every output's mix (`bf_mono_cell`) and
 * rewrites both channels' cells from the cache; `mic` may be either
 * channel of the pair, and the base is derived (`mic & ~1`).  The FX
 * send is left as it is.
 *
 * It used to write the trim alone, on the MASTER curve (0x2000 = 0 dB),
 * into the pair's four AN1/2-block cells: that replaced the faders
 * instead of scaling them, behind the crosspoint cache.  A trim of -6
 * wrote 0x1000, putting both inputs into AN1/2 at -3 dB on the mono
 * curve with their faders down, and a trim of 0 wrote 0x2000 (+3 dB).
 *
 * Trim is one value per pair, as TotalMix's linked strips write it, but
 * is exposed as 2 per-channel ALSA controls, one per input strip.
 * `bf_trim_put` keeps the pair's two entries equal and notifies the
 * sibling control, so the cache never claims a split the strips don't
 * have.
 */
int bf_trim_apply(struct snd_usb_babyface *chip, int mic)
{
	int base = mic & ~1;
	int out, src, ret;

	for (out = 0; out < 6; out++) {
		for (src = base; src <= base + 1; src++) {
			ret = bf_xpoint_write(chip, out, src,
					      chip->xpoint[out][src][0],
					      chip->xpoint[out][src][1]);
			if (ret < 0)
				return ret;
		}
	}
	return 0;
}

/* Trim's control value is dB as well, -65..+6. */
static const DECLARE_TLV_DB_SCALE(bf_trim_tlv, -6500, 100, 0);

static int bf_trim_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = -65;
	uinfo->value.integer.max = 6;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_trim_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int mic = kctl->private_value;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->trim[mic];
	return 0;
}

static int bf_trim_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int mic = kctl->private_value;
	int sib = mic ^ 1;
	long db = ucontrol->value.integer.value[0];
	int ret = 0;

	if (db < -65 || db > 6)
		return -EINVAL;

	scoped_guard(mutex, &chip->mutex) {
		int old = chip->trim[mic];

		if (chip->shutdown)
			return -ENODEV;
		if (db == old)
			return 0;
		/* One value per pair, so both channels of the pair change:
		 * mirror the cache and tell user space about the sibling
		 * control.  Set first, since the write reads it.
		 */
		chip->trim[mic] = db;
		chip->trim[sib] = db;
		ret = bf_trim_apply(chip, mic);
		if (ret < 0) {
			/* Back to the old trim, on the wire too as far as
			 * it goes: a write may have landed before the one
			 * that failed.
			 */
			chip->trim[mic] = old;
			chip->trim[sib] = old;
			bf_trim_apply(chip, mic);
			return ret;
		}
		ret = 1;
	}
	if (ret == 1 && chip->trim_kctl[sib])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->trim_kctl[sib]->id);
	return ret;
}

/* Phase and input trim - registered together since both
 * are per-input-strip controls layered on the same AN1/2 monitor
 * bus crosspoint registers the matrix in babyface_create_xpoints()
 * already created controls for.
 */
int babyface_create_trim(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int src, err;

	for (src = 0; src < 4; src++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Phase Switch",
			.index = src,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_phase_get,
			.put = bf_phase_put,
			.private_value = src,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		strscpy(kctl->id.name, bf_sources[src].name, sizeof(kctl->id.name));
		strlcat(kctl->id.name, " Phase Switch", sizeof(kctl->id.name));
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
	}

	for (src = 0; src < 4; src++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Trim Volume",
			.index = src,
			.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
				  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
			.info = bf_trim_info,
			.get = bf_trim_get,
			.put = bf_trim_put,
			.tlv.p = bf_trim_tlv,
			.private_value = src,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		strscpy(kctl->id.name, bf_sources[src].name, sizeof(kctl->id.name));
		strlcat(kctl->id.name, " Trim Volume", sizeof(kctl->id.name));
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->trim_kctl[src] = kctl;
	}
	return 0;
}

static int bf_phantom_get(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] =
		!!(chip->preamp & kctl->private_value);
	return 0;
}

static int bf_phantom_put(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	u16 bit = kctl->private_value;
	bool on = ucontrol->value.integer.value[0];
	bool cur;
	u16 old;
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	cur = !!(chip->preamp & bit);
	old = chip->preamp;
	/* Send the state even when the cache already agrees: the cache can
	 * be stale (the unit's 48V can go off without the driver knowing,
	 * seen after switching a stereo-linked pair one mic at a time), and
	 * skipping the write then swallowed the request until the unit was
	 * reset. The preamp state write is idempotent.
	 */
	chip->preamp = on ? (chip->preamp | bit) : (chip->preamp & ~bit);
	ret = bf_preamp_state_write(chip);
	if (ret < 0) {
		/* Do not leave the cache claiming a state the device
		 * never took.
		 */
		chip->preamp = old;
		return ret;
	}
	return on != cur;
}

/* Ref Level (Instr 3/4) - see the constants' own comment in the
 * header.  One 3-state value per input: item[0] is IN3, item[1] IN4.
 */
static const char *const bf_reflevel_texts[] = {
	"+4dBu", "-10dBV", "Boost", NULL
};

static int bf_reflevel_info(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 2, 3, bf_reflevel_texts);
}

static int bf_reflevel_get(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.enumerated.item[0] = chip->ref_level[0];
	ucontrol->value.enumerated.item[1] = chip->ref_level[1];
	return 0;
}

static int bf_reflevel_put(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	static const u16 ref_bit[2] = { BF_PREAMP_REF_IN3, BF_PREAMP_REF_IN4 };
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int item[2] = {
		ucontrol->value.enumerated.item[0],
		ucontrol->value.enumerated.item[1],
	};
	int old_ref_level[2];
	u16 old_preamp;
	int i, ret;

	if (item[0] > BF_REF_LEVEL_BOOST || item[1] > BF_REF_LEVEL_BOOST)
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if ((int)item[0] == chip->ref_level[0] &&
	    (int)item[1] == chip->ref_level[1])
		return 0;
	old_preamp = chip->preamp;
	memcpy(old_ref_level, chip->ref_level, sizeof(old_ref_level));
	for (i = 0; i < 2; i++) {
		chip->preamp &= ~ref_bit[i];
		if (item[i] == BF_REF_LEVEL_4DBU)
			chip->preamp |= ref_bit[i];
		chip->ref_level[i] = item[i];
	}
	ret = bf_preamp_state_write(chip);
	if (ret < 0) {
		chip->preamp = old_preamp;
		memcpy(chip->ref_level, old_ref_level, sizeof(old_ref_level));
		return ret;
	}
	return 1;
}

/* Gain scales.
 *
 * The mic preamps (AN1/2) span 0-65 dB in 1 dB steps, carried in a
 * packed byte rather than a plain count:
 *
 *	coarse = min(db / 3, 20)	bits 0-4, 3 dB per step
 *	fine   = db - 3 * coarse	bits 5-7, the 0-2 dB remainder
 *	value  = (fine << 5) | coarse
 *
 * Above 60 dB coarse saturates at 20 and fine continues 3, 4, 5, so
 * 65 dB is 0xb4.  Decoded from USBPcap captures of TotalMix on
 * Windows (bbf-gain2/3/4.pcap, 48 writes, all matching).
 *
 * Bits 5-7 were previously read as a transaction counter and written
 * with a rotating 0x20/0x00/0x40, which both discarded the fine part
 * of the setting and applied 0-2 dB of error depending on where the
 * rotation happened to be.
 *
 * The Hi-Z instrument inputs (AN3/4) are not packed: the value is the
 * gain in 0.5 dB units, 0-9 dB over 0-18.
 */
int bf_gain_max_db(int mic)
{
	return mic < 2 ? BF_GAIN_MAX_DB : 9;
}

u8 bf_gain_raw(int mic, int db)
{
	int coarse, fine;

	if (mic >= 2)
		return db * 2;
	coarse = min(db / 3, BF_GAIN_COARSE_MAX);
	fine = db - 3 * coarse;
	return (u8)((fine << BF_GAIN_FINE_SHIFT) | coarse);
}

/* The preamp control's value already IS the gain in dB (0..65 for the mic
 * inputs, 0..9 for the instrument ones), and the hardware really does
 * resolve every one of those steps - bf_gain_raw() packs it into the
 * register's coarse and fine fields.
 */
static const DECLARE_TLV_DB_SCALE(bf_gain_tlv, 0, 100, 0);

static int bf_gain_info(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = bf_gain_max_db(kctl->private_value);
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_gain_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int mic = kctl->private_value;

	guard(mutex)(&chip->mutex);

	/* chip->gain[] tracks the dB; the packed register value is derived
	 * at write time (bf_gain_raw).
	 */
	ucontrol->value.integer.value[0] = chip->gain[mic];
	return 0;
}

static int bf_gain_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int mic = kctl->private_value;
	long db = ucontrol->value.integer.value[0];
	u8 raw;
	int ret = 0;

	if (db < 0 || db > bf_gain_max_db(mic))
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (db == chip->gain[mic])
		return 0;
	raw = bf_gain_raw(mic, db);

	ret = bf_vendor_write(chip, BF_REQ_GAIN, (u16)raw,
			      BF_REG_GAIN + mic);
	if (ret < 0)
		return ret;
	chip->gain[mic] = db;
	return 1;
}

/* Preamp controls: phantom power, pad, instrument ref level and the
 * four mic/instrument gains.  Registered separately from the output
 * masters (babyface_create_masters()) since they cover a different
 * part of the signal path (mic input, not output routing).
 */
int babyface_create_preamp(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int i, err;

	/* The control name is the type and .index is the channel (0 =
	 * Mic 1/AN1, 1 = Mic 2/AN2), the convention the companion mixer
	 * and existing asound.state files use.
	 */
	for (i = 0; i < 2; i++) {
		u16 bit = i == 0 ? BF_PREAMP_48V_MIC1 : BF_PREAMP_48V_MIC2;

		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Phantom Power Mic 1",
			.index = i,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_phantom_get,
			.put = bf_phantom_put,
			.private_value = bit,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->phantom_kctl[i] = kctl;
	}

	for (i = 0; i < 2; i++) {
		u16 bit = i == 0 ? BF_PREAMP_PAD_MIC1 : BF_PREAMP_PAD_MIC2;

		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Pad Mic 1",
			.index = i,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_phantom_get,
			.put = bf_phantom_put,
			.private_value = bit,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
	}

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Instrument Ref Level",
		.info = bf_reflevel_info,
		.get = bf_reflevel_get,
		.put = bf_reflevel_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	for (i = 0; i < 4; i++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Mic 1 Capture Volume",
			.index = i,
			.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
				  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
			.info = bf_gain_info,
			.get = bf_gain_get,
			.put = bf_gain_put,
			.tlv.p = bf_gain_tlv,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->gain_kctl[i] = kctl;
	}
	return 0;
}

static int bf_pitch_info(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = -50;		/* -5.0 % */
	uinfo->value.integer.max = 50;		/* +5.0 % */
	uinfo->value.integer.step = 1;		/* 0.1 % */
	return 0;
}

static int bf_pitch_get(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->pitch;
	return 0;
}

static int bf_pitch_put(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	long np = ucontrol->value.integer.value[0];
	int p, ret = 0;

	if (np < -50 || np > 50)
		return -EINVAL;
	p = np;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (p == chip->pitch)
		return ret;

	/* The DDS quad is a ratio on top of the family rate, the same at
	 * every sample rate; bf_pitch_write() sends it with the settings
	 * keepalive that commits it.
	 */
	ret = bf_pitch_write(chip, p);
	if (ret < 0)
		return ret;
	chip->pitch = p;
	return 1;
}

static int bf_loopback_get(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->loopback[out];
	return 0;
}

/* Write the full 30-channel loopback map: pair (2*out, 2*out+1) at
 * `on` (0x0001/0x0000), all other channels cleared - exactly what
 * TotalMix sends on every loopback toggle (cap_loopback2.pcap).  The
 * full-map write is also the reliable OFF (the old per-pair write
 * sometimes failed to disengage on the hardware).
 */
int bf_loopback_write_map(struct snd_usb_babyface *chip, int out,
			  bool on)
{
	int ch, ret;

	for (ch = 0; ch < BF_LOOPBACK_CHANNELS; ch++) {
		u16 val = (on && (ch == out * 2 || ch == out * 2 + 1))
			  ? 0x0001 : 0x0000;

		ret = bf_vendor_write(chip, BF_REQ_LOOPBACK, val, ch);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int bf_loopback_put(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value;
	bool on = ucontrol->value.integer.value[0];
	int prev = -1, notify = -1;
	int i, ret = 0;

	scoped_guard(mutex, &chip->mutex) {
		if (chip->shutdown)
			return -ENODEV;
		if (on == chip->loopback[out])
			return 0;
		for (i = 0; i < 6; i++)
			if (chip->loopback[i])
				prev = i;
		ret = bf_loopback_write_map(chip, out, on);
		if (ret < 0)
			return ret;
		/* Single-active model (TotalMix writes one pair at 0x0001,
		 * the rest 0x0000): toggling one output clears the others.
		 * The cleared one did not get its own put(), so tell user
		 * space.
		 */
		memset(chip->loopback, 0, sizeof(chip->loopback));
		chip->loopback[out] = on;
		if (on && prev >= 0 && prev != out)
			notify = prev;
		ret = 1;
	}
	if (notify >= 0 && chip->loopback_kctl[notify])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->loopback_kctl[notify]->id);
	return ret;
}

static int bf_an12_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->an12;
	return 0;
}

static int bf_an12_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool an12 = ucontrol->value.integer.value[0];
	u16 v;
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (an12 == chip->an12)
		return 0;
	v = (chip->linked ? 0x0400 : 0x0000) | (an12 ? 0x1000 : 0x0000);
	ret = bf_vendor_write(chip, BF_REQ_PREAMP, v, 0x1000);
	if (ret < 0)
		return ret;
	ret = bf_preamp_commit(chip);
	if (ret < 0)
		return ret;
	chip->an12 = an12;
	return 1;
}

/* Clock source (PROTOCOL.md "Clock source / no-lock state",
 * hardware-verified 2026-08-22, clktest.c): NOT a register write at
 * all - only the BF_REG_KEEPALIVE_SETTINGS word changes (bit 2 =
 * Optical). Matches the naming TuxMix's ALSA backend already looks
 * for ("Sample Clock Source", the same name found on the stock
 * snd-usb-audio Class-Compliant driver) so it picks this control up
 * with zero changes on that side.
 */
static const char *const bf_clock_texts[] = {
	"Internal", "Optical In", NULL
};

static int bf_clock_info(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 2, bf_clock_texts);
}

static int bf_clock_get(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.enumerated.item[0] = chip->clock_optical ? 1 : 0;
	return 0;
}

static int bf_clock_put(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int item = ucontrol->value.enumerated.item[0];
	bool optical;
	int ret = 0;

	if (item > 1)
		return -EINVAL;
	optical = item;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (optical == chip->clock_optical)
		return 0;
	chip->clock_optical = optical;
	ret = bf_settings_write(chip);
	if (ret < 0) {
		chip->clock_optical = !optical;
		return ret;
	}
	return 1;
}

/* Optical Out format: bit 10 of the same BF_REG_KEEPALIVE_SETTINGS
 * word (PROTOCOL.md, LINUX-VALIDATION.md section 7).  The single optical
 * port carries ADAT by default; S/PDIF mode uses only AS1/2.  Like the
 * clock source, this is not a register write of its own.
 */
static const char *const bf_optical_texts[] = {
	"ADAT", "S/PDIF", NULL
};

static int bf_optical_info(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 2, bf_optical_texts);
}

static int bf_optical_get(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.enumerated.item[0] = chip->optical_spdif ? 1 : 0;
	return 0;
}

static int bf_optical_put(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int item = ucontrol->value.enumerated.item[0];
	bool spdif;
	int ret = 0;

	if (item > 1)
		return -EINVAL;
	spdif = item;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (spdif == chip->optical_spdif)
		return 0;
	chip->optical_spdif = spdif;
	ret = bf_settings_write(chip);
	if (ret < 0) {
		chip->optical_spdif = !spdif;
		return ret;
	}
	return 1;
}

static int bf_link_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->linked;
	return 0;
}

static int bf_link_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool linked = ucontrol->value.integer.value[0];
	u16 v;
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (linked == chip->linked)
		return 0;
	v = (linked ? 0x0400 : 0x0000) | (chip->an12 ? 0x1000 : 0x0000);
	ret = bf_vendor_write(chip, BF_REQ_PREAMP, v, 0x1000);
	if (ret < 0)
		return ret;
	ret = bf_preamp_commit(chip);
	if (ret < 0)
		return ret;
	chip->linked = linked;
	return 1;
}

/* AN2's cells in the AN1/2 and PH3/4 blocks, from the cache. */
static int bf_ms_write(struct snd_usb_babyface *chip)
{
	int out, ret;

	for (out = 0; out <= 1; out++) {
		ret = bf_xpoint_write(chip, out, 1, chip->xpoint[out][1][0],
				      chip->xpoint[out][1][1]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int bf_ms_get(struct snd_kcontrol *kctl,
		     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->ms_proc;
	return 0;
}

/* MS-proc: engage per the cap_ms2.pcap ON pattern - 0x0000 in the
 * four AN2 (side) crosspoints, AN1/2 0x0001/0x001B and PH3/4
 * 0x0035/0x004F - the side path is muted (ear-verified 2026-08-26
 * with the mic on AN2: MS ON = silence); release restores each
 * block's cached fader values (host-side, like TotalMix).  The mute
 * lives in bf_mono_cell(), so a fader write while engaged stays muted
 * and the state restore replays it from the cache.
 * (The 0x1000/0x0004 writes are the DISENGAGE restore values seen in
 * cap_ms2 - the driver had them inverted on the engage path.)
 */
static int bf_ms_put(struct snd_kcontrol *kctl,
		     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool on = ucontrol->value.integer.value[0];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (on == chip->ms_proc)
		return 0;
	/* The flag first: bf_xpoint_write() mutes AN2 in the AN1/2 and
	 * PH3/4 blocks while it is set (bf_mono_cell), and writes each
	 * block's cached level back, phase and trim included, when it is
	 * cleared.  On a failed write the old state goes back, on the wire
	 * too as far as it goes.
	 */
	chip->ms_proc = on;
	ret = bf_ms_write(chip);
	if (ret < 0) {
		chip->ms_proc = !on;
		bf_ms_write(chip);
		return ret;
	}
	return 1;
}

/* DIM: 20 dB off the Phones master (out 1, both registers, see
 * bf_dim_step()), plus the 0x17 wVal=0x2000 wIdx=0x2000 flag; release
 * restores the pre-DIM master.  The master cache keeps the real volume.
 * TotalMix dims whichever output its Main Out names; that setting lives
 * on the host only (reassigning it writes nothing), and Phones is what
 * it names on a Babyface Pro out of the box.
 */
static int bf_dim_get(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->dim;
	return 0;
}

/* Apply DIM on the wire.  chip->mutex must be held by the caller, the
 * "Dim Switch" put.
 */
int bf_dim_apply(struct snd_usb_babyface *chip, bool on)
{
	bool old = chip->dim;
	bool muted = chip->muted[1];
	u16 step_l, step_r;
	int ret;

	lockdep_assert_held(&chip->mutex);
	if (on) {
		chip->dim_saved[0] = chip->master[1][0];
		chip->dim_saved[1] = chip->master[1][1];
	}
	chip->dim = on;
	step_l = on ? chip->master[1][0] : chip->dim_saved[0];
	step_r = on ? chip->master[1][1] : chip->dim_saved[1];
	ret = bf_vendor_write(chip, BF_REQ_GAIN,
			      bf_out_reg8(muted, on, step_l),
			      BF_REG_MASTER_8 + 2 * 1);
	if (ret < 0)
		goto out;
	ret = bf_vendor_write(chip, BF_REQ_GAIN,
			      bf_out_reg8(muted, on, step_r),
			      BF_REG_MASTER_8 + 2 * 1 + 1);
	if (ret < 0)
		goto out;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT,
			      bf_out_reg16(muted, on, step_l),
			      BF_REG_MASTER_16 + 2 * 1);
	if (ret < 0)
		goto out;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT,
			      bf_out_reg16(muted, on, step_r),
			      BF_REG_MASTER_16 + 2 * 1 + 1);
	if (ret < 0)
		goto out;
	ret = bf_vendor_write(chip, BF_REQ_PREAMP,
			      on ? 0x2000 : 0x0000, 0x2000);
	if (ret < 0)
		goto out;
	return 0;
out:
	chip->dim = old;
	return ret;
}

static int bf_dim_put(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool on = ucontrol->value.integer.value[0];
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (on == chip->dim)
		return 0;
	ret = bf_dim_apply(chip, on);
	if (ret == 0)
		ret = 1;
	return ret;
}

/* Width of a stereo source (TotalMix FX's width knob, -1.00..+1.00 in
 * hundredths): +1.00 is plain stereo, 0 is mono, -1.00 swaps the sides.
 * It is a property of the source, so it applies to the source's
 * crosspoints into every output; see bf_xpoint_write().
 */
static int bf_xwidth_info(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = -BF_WIDTH_STEREO;
	uinfo->value.integer.max = BF_WIDTH_STEREO;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_xwidth_get(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->xwidth[kctl->private_value];
	return 0;
}

static int bf_xwidth_put(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int src = kctl->private_value;
	long w = ucontrol->value.integer.value[0];
	int out, ret;
	s8 old;

	if (w < -BF_WIDTH_STEREO || w > BF_WIDTH_STEREO)
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (w == chip->xwidth[src])
		return 0;
	old = chip->xwidth[src];
	chip->xwidth[src] = w;
	for (out = 0; out < 6; out++) {
		ret = bf_xpoint_write(chip, out, src, chip->xpoint[out][src][0],
				      chip->xpoint[out][src][1]);
		if (ret < 0) {
			chip->xwidth[src] = old;
			return ret;
		}
	}
	return 1;
}

int babyface_create_xwidths(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int src, err;

	for (src = BF_SRC_STEREO; src < 14; src++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Width",
			.info = bf_xwidth_info,
			.get = bf_xwidth_get,
			.put = bf_xwidth_put,
			.private_value = src,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		/* "AS1/2 Width", "PB1 Width"... */
		strscpy(kctl->id.name, bf_sources[src].name,
			sizeof(kctl->id.name));
		strlcat(kctl->id.name, " Width", sizeof(kctl->id.name));
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
	}
	return 0;
}

static int bf_fx_send_info(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 0x1000;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_fx_send_get(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->fx_send;
	return 0;
}

static int bf_fx_send_put(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	long nv = ucontrol->value.integer.value[0];
	u16 v;
	int ret = 0;

	/* Check before narrowing (a value >= 0x10000 would wrap to a
	 * passing u16); see bf_master_put().
	 */
	if (nv < 0 || nv > 0x1000)
		return -EINVAL;
	v = nv;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (v == chip->fx_send)
		return 0;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, v, 0x0138);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, v, 0x0153);
	if (ret < 0)
		return ret;
	chip->fx_send = v;
	return 1;
}

int babyface_create_flags(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int i, err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Varispeed Pitch",
		.info = bf_pitch_info,
		.get = bf_pitch_get,
		.put = bf_pitch_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	for (i = 0; i < 6; i++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Loopback Switch",
			.index = i,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_loopback_get,
			.put = bf_loopback_put,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->loopback_kctl[i] = kctl;
	}

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "AN 1>2 Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_an12_get,
		.put = bf_an12_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Sample Clock Source",
		.info = bf_clock_info,
		.get = bf_clock_get,
		.put = bf_clock_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Optical Out Format",
		.info = bf_optical_info,
		.get = bf_optical_get,
		.put = bf_optical_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "AN1/2 Link Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_link_get,
		.put = bf_link_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "MS Processor Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_ms_get,
		.put = bf_ms_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Dim Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_dim_get,
		.put = bf_dim_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "FX Send Volume",
		.info = bf_fx_send_info,
		.get = bf_fx_send_get,
		.put = bf_fx_send_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	return 0;
}

/* Control indices in chip->panel_kctl[] (for snd_ctl_notify). */
enum {
	BF_PANEL_KCTL_BUTTON,
	BF_PANEL_KCTL_WHEEL,
	BF_PANEL_KCTL_IN,
	BF_PANEL_KCTL_OUT,
	BF_PANEL_KCTL_MIX,
	BF_PANEL_KCTL_DIM,
	BF_PANEL_KCTL_NUM,
};

static const char *const bf_panel_in_texts[] = {
	"Unknown", "Ch 1/2", "Ch 3/4", "Opt", NULL
};

static const char *const bf_panel_out_texts[] = {
	"Unknown", "Ch 1/2", "Phones", "Opt", NULL
};

static const char *const bf_panel_select_texts[] = {
	"Left", "Right", "Both", "None", "Unknown", NULL
};

/* Item i is the BF_PANEL_BTN_* value i (babyfacepro.h). */
static const char *const bf_panel_button_texts[] = {
	"None", "IN", "SET", "MIX", "OUT", "SELECT", "DIM", NULL
};

/* byte3 button flash -> event code (0 = none).  The idle byte3 is 0x40;
 * a press flashes the value below the base for one or two poll frames.
 */
static int bf_panel_button_decode(u8 flash)
{
	switch (flash) {
	case BF_PANEL_FLASH_IN:		return BF_PANEL_BTN_IN;
	case BF_PANEL_FLASH_SET:	return BF_PANEL_BTN_SET;
	case BF_PANEL_FLASH_MIX:	return BF_PANEL_BTN_MIX;
	case BF_PANEL_FLASH_OUT:	return BF_PANEL_BTN_OUT;
	case BF_PANEL_FLASH_SELECT:	return BF_PANEL_BTN_SELECT;
	case BF_PANEL_FLASH_DIM:	return BF_PANEL_BTN_DIM;
	default:			return BF_PANEL_BTN_NONE;
	}
}

/* (byte2 >> 4) & 7 = IN position 4/5/6 -> enum index (0 = not in range). */
static int bf_panel_in_decode(u8 nib)
{
	switch (nib) {
	case BF_PANEL_IN_CH12:		return 1;
	case BF_PANEL_IN_CH34:		return 2;
	case BF_PANEL_IN_OPT:		return 3;
	default:			return 0;
	}
}

/* byte1 & 7 = OUT position.  0/1/2 for physical Ch 1/2 / Phones / Opt,
 * LED-correlated capture, hardware-verified on both an original
 * Babyface Pro and the Pro FS.
 */
static int bf_panel_out_decode(u8 v)
{
	switch (v) {
	case 0x00:
	case BF_PANEL_OUT_CH12:		return 1;
	case 0x01:
	case BF_PANEL_OUT_PHONES:	return 2;
	case 0x02:
	case BF_PANEL_OUT_OPT:		return 3;
	default:			return 0;
	}
}

/* MIX-mode VU display law - monitoring dBx2 -> the 0x1A 0x000A display
 * value.  Piecewise-linear through the captured (dB, display) points
 * (cap_mix.pcap 2026-08-23: (-62,0) (-54,1) (-48,2) (-42.5,3)
 * (-35,4) (-28.4,5); cap_panel.pcap: (-7.4,10) (-6.7,11)
 * (-4.6,12)) - a log-ish VU scale (coarse at the bottom, ~1.4 dB/step
 * near 0).  The -28..-8 dB middle is interpolated: no capture covers
 * it yet.
 */
static int bf_mix_display(int db2)
{
	static const struct {
		s16 db2;
		u8 disp;
	} pts[] = {
		{ -124, 0 }, { -108, 1 }, {  -96, 2 }, {  -85, 3 },
		{  -70, 4 }, {  -57, 5 }, {  -15, 10 }, {  -13, 11 },
		{   -9, 12 },
	};
	int i;

	if (db2 <= pts[0].db2)
		return 0;
	for (i = 0; i < ARRAY_SIZE(pts) - 1; i++) {
		if (db2 <= pts[i + 1].db2) {
			u32 num = (u32)(db2 - pts[i].db2) *
				  (u32)(pts[i + 1].disp - pts[i].disp);
			u32 den = pts[i + 1].db2 - pts[i].db2;

			return pts[i].disp + (int)((num + den / 2) / den);
		}
	}
	/* Above -4.6 dB: keep the last slope (2 dB/step) up to +6 dB. */
	return pts[ARRAY_SIZE(pts) - 1].disp +
	       clamp((db2 - pts[ARRAY_SIZE(pts) - 1].db2) / 4, 0, 12);
}

/* Tell ALSA clients that the front panel changed a mixer control. */
static void bf_panel_notify_kctl(struct snd_usb_babyface *chip,
				 struct snd_kcontrol *kctl)
{
	if (kctl)
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE, &kctl->id);
}

/* The selection of the IN pair now shown, from panel_sel[]. */
static void bf_panel_sel_load(struct snd_usb_babyface *chip)
{
	int pair = READ_ONCE(chip->panel_in) - 1;
	int sel = pair >= 0 && pair < 3 ? chip->panel_sel[pair] : -1;

	chip->panel_select_known = sel >= 0;
	WRITE_ONCE(chip->panel_select, sel >= 0 ? sel : 3);
}

/* SET and the wheel have nothing to act on while the selection is not
 * known: say so once, since the cause is not visible from the unit.
 */
static void bf_panel_sel_hint(struct snd_usb_babyface *chip)
{
	if (!chip->panel_select_known)
		dev_info_once(&chip->dev->dev,
			      "front panel: the SELECT channel selection is not known (the unit keeps it, and the driver cannot read it), so SET and the wheel do nothing; press SELECT to see it, then set the \"Front Panel Selection\" control of the IN pair shown (index 0 = Ch 1/2) to match\n");
}

/* Canonical output pair of the OUT selection (enum 1 = Ch 1/2,
 * 2 = Phones, 3 = Opt): AN1/2, PH3/4, AS1/2.  "Opt" is the first
 * optical pair, and the optical format does not move it: with the port
 * set to ADAT that pair is ADAT 1/2, with it set to S/PDIF it is the
 * S/PDIF pair (bf_sources), the same output register either way.  The
 * ADAT7/8 this used to point at was an assumption - PROTOCOL.md leaves
 * the optical outputs unmeasured.
 */
static int bf_panel_out_pair(struct snd_usb_babyface *chip)
{
	switch (READ_ONCE(chip->panel_out)) {
	case 2:
		return 1;
	case 3:
		return 2;
	default:
		return 0;
	}
}

/* Seed the MIX level from the reference crosspoint of the current
 * IN/SELECT selection.  Called when MIX
 * is engaged and whenever SELECT moves while it is on.
 */
static void bf_panel_mix_seed(struct snd_usb_babyface *chip)
{
	int out = bf_panel_out_pair(chip);
	int in = READ_ONCE(chip->panel_in);
	int sel = READ_ONCE(chip->panel_select);
	int ref = in == 3 ? 4 : (in == 2 ? 2 : 0) + (sel == 1 ? 1 : 0);
	u16 raw = chip->xpoint[out][ref][0];
	int db2;

	/* The curve is the mono one: bring a stereo level onto it. */
	if (ref >= BF_SRC_STEREO)
		raw = bf_xpoint_stereo_to_mono(raw);
	db2 = bf_fader_raw_to_db2(raw);

	/* A muted crosspoint reads as -inf, six steps below the curve's
	 * first point; seeding there would burn six clockwise clicks
	 * before anything is audible.  Start at the first point instead.
	 */
	if (db2 < bf_fader_curve[0].db2)
		db2 = bf_fader_curve[0].db2;
	chip->panel_mix_db2 = db2;
}

/* The sources the MIX wheel moves: the SELECT-chosen channel(s) of the
 * IN pair (manual sec. 5.1: SELECT steps left/right/both; none =
 * nothing), or for Opt the AS1/2 pair, a single stereo source that
 * SELECT does not split.  Source indices: AN1/AN2 = 0/1, AN3/AN4 = 2/3,
 * AS1/2 = 4.  Returns how many, 0 when nothing is selected.  Reads the
 * selection once.
 */
static int bf_panel_mix_targets(struct snd_usb_babyface *chip, u8 targets[2])
{
	int in = READ_ONCE(chip->panel_in);
	int sel = READ_ONCE(chip->panel_select);
	int base = in == 2 ? 2 : 0;
	int n = 0;

	if (in == 3) {
		targets[n++] = 4;
	} else if (sel != 3) {
		targets[n++] = base + (sel == 1 ? 1 : 0);
		if (sel == 2)
			targets[n++] = base + 1;
	}
	return n;
}

/* The kernel driver plays the TotalMix role for the MIX button (the
 * standalone emulator is hardware-validated in tuxmix-core/src/panel.rs
 * + usb.rs): one wheel click in fader mode = +/-0.5 dB on the SELECT-
 * chosen channel(s) of the IN-selected pair, into the OUT-selected
 * output's crosspoint block - the STANDARD map only (cap_mix.pcap /
 * cap_select2.pcap, no low-map mirror).  Mirrors the change into the
 * xpoint cache so the ALSA controls follow the wheel.  Takes the mutex.
 */
static void bf_panel_mix_wheel(struct snd_usb_babyface *chip, int delta)
{
	int out = bf_panel_out_pair(chip);
	u8 targets[2];
	int n;
	int db2;
	u16 raw;
	int i;

	/* Locked before the selection is read: a "Front Panel Selection"
	 * write in between would re-seed the level for another channel.
	 */
	guard(mutex)(&chip->mutex);
	n = bf_panel_mix_targets(chip, targets);
	if (!n) {
		bf_panel_sel_hint(chip);
		return;
	}

	db2 = clamp(chip->panel_mix_db2 + delta, BF_FADER_DB2_INF, 12);
	chip->panel_mix_db2 = db2;
	raw = bf_fader_db2_to_raw(db2);
	for (i = 0; i < n; i++) {
		u16 v = targets[i] >= BF_SRC_STEREO ?
			bf_xpoint_mono_to_stereo(raw) : raw;

		bf_xpoint_write(chip, out, targets[i], v, v);
		chip->xpoint[out][targets[i]][0] = v;
		chip->xpoint[out][targets[i]][1] = v;
		bf_panel_notify_kctl(chip, chip->xpoint_kctl[out][targets[i]]);
		/* MIX-mode VU display shadow (0x1A 0x000A+mic): TotalMix
		 * mirrors the monitoring level into the panel display family
		 * (cap_mix/cap_panel.pcap) - the input VU segments follow it.
		 * Written only on change (the captures show TotalMix updating
		 * it on segment crossings).  Law = bf_mix_display(), whose
		 * middle range is interpolated.
		 */
		if (targets[i] < 4) {
			int disp = bf_mix_display(db2);

			if (disp != chip->panel_mix_disp[targets[i]]) {
				bf_vendor_write(chip, BF_REQ_GAIN,
						(u16)disp,
						BF_REG_PANEL_GAIN + targets[i]);
				chip->panel_mix_disp[targets[i]] = disp;
			}
		}
	}
}

/* A muted output ignores the wheel, as it does under TotalMix.  The
 * firmware still moves the analog level by itself, up from the mute
 * code, so the output would become faintly audible while the mute switch
 * still reads off: put the mute back.  Caller holds the mutex.
 */
static void bf_panel_remute(struct snd_usb_babyface *chip, int out)
{
	bf_vendor_write(chip, BF_REQ_GAIN, BF_MASTER_MUTE,
			BF_REG_MASTER_8 + 2 * out);
	bf_vendor_write(chip, BF_REQ_GAIN, BF_MASTER_MUTE,
			BF_REG_MASTER_8 + 2 * out + 1);
}

/* Write an output's L/R masters (8-bit companions + 16-bit) and mirror
 * into the cache - used by the balance wheel on an unmuted output.
 * Caller holds the mutex.
 */
static void bf_panel_write_master(struct snd_usb_babyface *chip, int out,
				  u16 l, u16 r)
{
	bool muted = chip->muted[out];
	bool dim = out == 1 && chip->dim;

	bf_vendor_write(chip, BF_REQ_GAIN, bf_out_reg8(muted, dim, l),
			BF_REG_MASTER_8 + 2 * out);
	bf_vendor_write(chip, BF_REQ_GAIN, bf_out_reg8(muted, dim, r),
			BF_REG_MASTER_8 + 2 * out + 1);
	bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_out_reg16(muted, dim, l),
			BF_REG_MASTER_16 + 2 * out);
	bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_out_reg16(muted, dim, r),
			BF_REG_MASTER_16 + 2 * out + 1);
	chip->master[out][0] = l;
	chip->master[out][1] = r;
	bf_panel_master_set(chip, out);
	/* A Phones change while DIM is engaged re-bases the restore. */
	if (chip->dim && out == 1) {
		chip->dim_saved[0] = l;
		chip->dim_saved[1] = r;
	}
	if (chip->master_kctl[out])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->master_kctl[out]->id);
}

/* Front-panel OUT wheel, measured on hardware 2026-09-17 with a tone
 * looped from the headphone output into IN3/IN4:
 *
 *  - The firmware moves an analog output's level by itself when the
 *    wheel turns, with its own ~12 ms smoothing, even when the host
 *    writes nothing.  See bf_out_wheel_step() for the step size.
 *  - A host write to the 8-bit master (the analog gain) overrides that.
 *    Writing it on every poll from the host's own count made the level
 *    saw-tooth by 1-3 dB while turning, heard as heavy zipper noise.
 *  - The 16-bit master does not affect the analog level, but it is the
 *    digital outputs' level.  TotalMix writes only the 16-bit during a
 *    wheel gesture, and the 8-bit once the wheel is at rest.
 *
 * So while the wheel turns, only the 16-bit is written, and the cache
 * follows the firmware's own count so the ALSA controls read the real
 * level.  A muted output ignores the wheel (see bf_panel_remute()).
 * Both sides move by the louder side's step, so a balance (hold-SELECT)
 * is kept.  Same output mapping as the MIX wheel (Phones = canon 1,
 * Opt = canon 2, else AN1/2).
 */
static void bf_panel_out_wheel_write(struct snd_usb_babyface *chip, int out,
				     u16 l, u16 r)
{
	bool muted = chip->muted[out];
	bool dim = out == 1 && chip->dim;

	bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_out_reg16(muted, dim, l),
			BF_REG_MASTER_16 + 2 * out);
	bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_out_reg16(muted, dim, r),
			BF_REG_MASTER_16 + 2 * out + 1);
	chip->master[out][0] = l;
	chip->master[out][1] = r;
	/* A Phones change while DIM is engaged re-bases the restore. */
	if (chip->dim && out == 1) {
		chip->dim_saved[0] = l;
		chip->dim_saved[1] = r;
	}
	if (chip->master_kctl[out])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->master_kctl[out]->id);
}

/* A click that follows the previous one within this gap moves twice as
 * far.  In the recordings the firmware doubled clicks up to 58 ms apart
 * and not from 67 ms.  A normal poll every ~21 ms can't tell those
 * apart, so after an OUT wheel click the panel is polled every
 * BF_PANEL_FAST_POLL_MS for BF_PANEL_FAST_HOLD_MS, and each click is
 * dated at the middle of the interval it was seen in.  A wrong guess is
 * fixed by the resync at rest below.
 */
#define BF_OUT_WHEEL_ACCEL_MS	62
#define BF_PANEL_FAST_POLL_MS	5
#define BF_PANEL_FAST_HOLD_MS	200

/* Quiet time after the last click before the resync write. */
#define BF_OUT_WHEEL_RESYNC_MS	150

/* The device's own OUT wheel range: below -90 dB a side is muted.
 * BF_OUT_WHEEL_MUTED is where a muted louder side is kept.
 */
#define BF_OUT_WHEEL_FLOOR	(-180)		/* half-dB */
#define BF_OUT_WHEEL_MUTED	(BF_OUT_WHEEL_FLOOR - 1)
/* Lowest level the 8-bit master is known to take (BF_MASTER_8_MIN). */
#define BF_OUT_WHEEL_8BIT_MIN	(BF_MASTER_8_MIN - BF_MASTER_8_0DB)

/**
 * bf_out_wheel_step - the firmware's OUT wheel step, in half-dB
 * @half_db: the louder side's level before the click, in half-dB
 *
 * Measured on the headphone output (a tone looped into IN3/IN4, the
 * driver writing nothing):
 *
 *	-9.5 dB and up		0.5 dB per click
 *	-10 to -25.5 dB		1 dB
 *	-26 to -41.5 dB		1.5 dB
 *	-42 to -57.5 dB		2 dB
 *	-58 dB and down		3 dB
 *
 * A fast click moves twice as far.  Both sides move by the step of the
 * louder one, so a balance is kept.
 */
static int bf_out_wheel_step(int half_db)
{
	if (half_db >= -19)
		return 1;
	if (half_db >= -51)
		return 2;
	if (half_db >= -83)
		return 3;
	if (half_db >= -115)
		return 4;
	return 6;
}

/* The wheel's view of one side: its own tracked level while the master
 * is still what the wheel wrote, else the master's level.
 */
static int bf_out_wheel_level(struct snd_usb_babyface *chip, int out, int ch)
{
	u16 step = chip->master[out][ch];

	if (step == chip->panel_master_last[out][ch])
		return chip->panel_out_hdb[out][ch];
	if (!step)
		return BF_OUT_WHEEL_MUTED;
	return step - BF_MASTER_STEP_0DB;
}

/* One click on both sides.  They move together, so a balance is kept.
 * When the louder side would go below the floor, both stop there and the
 * louder side mutes; from mute, turning up continues from the floor
 * (-90 dB up one step is -87).  A quieter side below the floor is muted
 * but keeps its offset, so the balance comes back as the level rises.
 */
static void bf_out_wheel_click(int db[2], int step)
{
	int louder = max(db[0], db[1]);
	int shift = step;

	if (louder < BF_OUT_WHEEL_FLOOR) {
		if (step < 0)
			return;
		shift = BF_OUT_WHEEL_FLOOR - louder + step;
	} else if (louder + step < BF_OUT_WHEEL_FLOOR) {
		shift = BF_OUT_WHEEL_MUTED - louder;
	} else if (louder + step > 12) {
		shift = 12 - louder;
	}
	db[0] += shift;
	db[1] += shift;
}

static void bf_panel_out_wheel(struct snd_usb_babyface *chip, int delta)
{
	int out = bf_panel_out_pair(chip);
	int dir = delta > 0 ? 1 : -1;
	int clicks = abs(delta);
	ktime_t now = ktime_get();
	bool fast;
	int ch, i, step, louder;
	int db[2];
	u16 next[2];

	chip->panel_fast_until = jiffies +
				 msecs_to_jiffies(BF_PANEL_FAST_HOLD_MS);
	/* The click came some time since the previous poll: take the
	 * middle.  Clicks after the first in this poll came within one
	 * interval, so only the first can be slow.  A reversal starts a
	 * new turn.
	 */
	if (chip->panel_poll_t)
		now = ktime_sub(now,
				ktime_divns(ktime_sub(now, chip->panel_poll_t), 2));

	guard(mutex)(&chip->mutex);
	if (chip->muted[out]) {
		bf_panel_remute(chip, out);
		return;
	}
	fast = chip->panel_out_wheel_t &&
	       dir == chip->panel_out_wheel_dir &&
	       out == chip->panel_out_wheel_out &&
	       ktime_ms_delta(now, chip->panel_out_wheel_t) <
	       BF_OUT_WHEEL_ACCEL_MS;
	for (ch = 0; ch < 2; ch++)
		db[ch] = bf_out_wheel_level(chip, out, ch);
	for (i = 0; i < clicks; i++) {
		/* Muted, the louder side counts as the floor. */
		louder = max3(db[0], db[1], BF_OUT_WHEEL_FLOOR);
		step = dir * bf_out_wheel_step(louder);
		if (fast || i)
			step *= 2;
		bf_out_wheel_click(db, step);
	}
	for (ch = 0; ch < 2; ch++)
		next[ch] = db[ch] < BF_OUT_WHEEL_FLOOR ? 0 :
			   db[ch] + BF_MASTER_STEP_0DB;
	bf_panel_out_wheel_write(chip, out, next[0], next[1]);
	for (ch = 0; ch < 2; ch++) {
		chip->panel_master_last[out][ch] = next[ch];
		chip->panel_out_hdb[out][ch] = db[ch];
	}
	chip->panel_out_wheel_t = now;
	chip->panel_out_wheel_dir = dir;
	chip->panel_out_wheel_out = out;
	chip->panel_out_resync = true;
}

/* Once the wheel has rested, write the wheel's level to the 8-bit (and
 * 16-bit) master, as TotalMix does at the end of a gesture.  The level
 * already follows the firmware's step rule, so this normally changes
 * nothing audible.  It fixes the rare click whose speed the driver
 * guessed wrong: one zone step per such click, smoothed by the
 * firmware.  Nothing is written below -64 dB, where the 8-bit codes the
 * device takes are unknown, nor after a mixer application has set the
 * master since (that write already set the device).
 */
static void bf_panel_out_resync(struct snd_usb_babyface *chip)
{
	int out, ch;
	int db[2];
	bool dim;

	if (!chip->panel_out_resync ||
	    ktime_ms_delta(ktime_get(), chip->panel_out_wheel_t) <
	    BF_OUT_WHEEL_RESYNC_MS)
		return;

	guard(mutex)(&chip->mutex);
	chip->panel_out_resync = false;
	out = chip->panel_out_wheel_out;
	dim = out == 1 && chip->dim;
	for (ch = 0; ch < 2; ch++) {
		if (chip->master[out][ch] != chip->panel_master_last[out][ch])
			return;
		/* The level on the wire: 20 dB lower under DIM. */
		db[ch] = chip->panel_out_hdb[out][ch] -
			 (dim ? BF_DIM_STEPS : 0);
		if (db[ch] < BF_OUT_WHEEL_8BIT_MIN)
			return;
	}
	if (!chip->muted[out])
		bf_master_write(chip, out, false, dim, chip->master[out][0],
				chip->master[out][1]);
}

/* IN-mode wheel: the gain of the SELECT-chosen channel(s) of the
 * IN-selected pair, +/-1 dB per click (manual sec. 5.1: SELECT steps
 * left/right/both, then the wheel changes the gain).  Writes the PANEL
 * gain registers 0x1A 0x000A+mic (cap_select.pcap 2026-08-24 - the
 * "ADC gain" family, which drives the same preamp as the GUI
 * 0x0000+mic; the cache tracks the raw either way).  Opt has no
 * preamp and SELECT None = no target.
 */
static void bf_panel_gain_wheel(struct snd_usb_babyface *chip, int delta)
{
	int in, sel, base;
	u8 mics[2];
	int n = 0;
	int i;

	guard(mutex)(&chip->mutex);
	in = READ_ONCE(chip->panel_in);
	sel = READ_ONCE(chip->panel_select);
	base = in == 2 ? 2 : 0;
	if (in == 3)
		return;
	if (sel == 3) {
		bf_panel_sel_hint(chip);
		return;
	}
	mics[n++] = base + (sel == 1 ? 1 : 0);
	if (sel == 2)
		mics[n++] = base + 1;

	for (i = 0; i < n; i++) {
		int mic = mics[i];
		int db = clamp((int)chip->gain[mic] + delta,
				0, bf_gain_max_db(mic));
		u8 raw = bf_gain_raw(mic, db);

		bf_vendor_write(chip, BF_REQ_GAIN, raw, BF_REG_PANEL_GAIN + mic);
		if (db != chip->gain[mic]) {
			chip->gain[mic] = db;
			bf_panel_notify_kctl(chip, chip->gain_kctl[mic]);
		}
	}
}

/* OUT-balance wheel (hold SELECT + wheel - manual sec. 5.1 "Output
 * Balance"): moves the stereo image of the OUT-selected output by
 * attenuating one side.  The louder side stays where it is; the other
 * moves by the OUT wheel's step for its distance below the louder one
 * (bf_out_wheel_step()), so the image moves in 0.5 dB steps near the
 * centre and faster towards one side, and that side mutes below the
 * wheel's floor.  The balance is read from the L/R masters, so the
 * gesture needs no state of its own, and the OUT wheel above moves both
 * sides by the same step, which keeps it.
 */
static void bf_panel_balance_wheel(struct snd_usb_babyface *chip, int delta)
{
	int out = bf_panel_out_pair(chip);
	int db[2], ch, i, louder, bal, lim;

	guard(mutex)(&chip->mutex);
	if (chip->muted[out]) {
		bf_panel_remute(chip, out);
		return;
	}
	/* Read under the lock so the L/R pair is consistent with the
	 * master/mute/dim writers (they update chip->master[] under the
	 * same mutex).
	 */
	for (ch = 0; ch < 2; ch++)
		db[ch] = chip->master[out][ch] ?
			 chip->master[out][ch] - BF_MASTER_STEP_0DB :
			 BF_OUT_WHEEL_MUTED;
	louder = max(db[0], db[1]);
	if (louder < BF_OUT_WHEEL_FLOOR)
		return;
	/* bal > 0: the left side is the quieter one, the image is right. */
	bal = db[1] - db[0];
	for (i = 0; i < abs(delta); i++)
		bal += (delta > 0 ? 1 : -1) * bf_out_wheel_step(-abs(bal));
	lim = louder - BF_OUT_WHEEL_MUTED;
	bal = clamp(bal, -lim, lim);
	db[0] = bal > 0 ? louder - bal : louder;
	db[1] = bal < 0 ? louder + bal : louder;
	for (ch = 0; ch < 2; ch++)
		db[ch] = db[ch] < BF_OUT_WHEEL_FLOOR ? 0 :
			 db[ch] + BF_MASTER_STEP_0DB;

	bf_panel_write_master(chip, out, db[0], db[1]);
}

/* SET press (byte3 0x42 flash): toggle 48V phantom on the
 * SELECT-chosen mic(s) of the IN-selected pair.  The hardware only
 * does this in standalone mode (online, TotalMix ignores SET - no USB
 * write in the captures), but the driver IS the host: it writes the
 * preamp state itself and the P48 LEDs follow (the tuxmix-core
 * emulator, hardware-verified).  Restricted to IN mode + Ch1/2 (the
 * phantom-capable pair); Opt/Ch3/4 and SELECT None = no target.
 */
static void bf_panel_set_phantom(struct snd_usb_babyface *chip)
{
	int sel;
	u16 bits = 0;
	u16 old;
	int m;

	guard(mutex)(&chip->mutex);
	sel = READ_ONCE(chip->panel_select);
	if (READ_ONCE(chip->panel_mix) || READ_ONCE(chip->panel_in) != 1)
		return;
	if (sel == 3) {
		bf_panel_sel_hint(chip);
		return;
	}
	if (sel != 1)
		bits |= BF_PREAMP_48V_MIC1;
	if (sel != 0)
		bits |= BF_PREAMP_48V_MIC2;

	old = chip->preamp;
	/* One channel selected: toggle it.  Both selected: ALIGN both to
	 * the same state, so repeated SET presses cycle all-on <-> all-off
	 * (a mixed phantom state cannot persist with both selected).
	 */
	if (sel == 2) {
		if ((chip->preamp & bits) == bits)
			chip->preamp &= ~bits;
		else
			chip->preamp |= bits;
	} else {
		chip->preamp ^= bits;
	}
	if (bf_preamp_state_write(chip) < 0)
		chip->preamp = old;
	if ((chip->preamp ^ old) & BF_PREAMP_48V_MIC1)
		bf_panel_notify_kctl(chip, chip->phantom_kctl[0]);
	if ((chip->preamp ^ old) & BF_PREAMP_48V_MIC2)
		bf_panel_notify_kctl(chip, chip->phantom_kctl[1]);
	for (m = 0; m < 4; m++)
		chip->panel_mix_disp[m] = 0;
}

static void bf_panel_notify(struct snd_usb_babyface *chip, int ctl)
{
	if (chip->panel_kctl[ctl])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->panel_kctl[ctl]->id);
}

/* One 0x17 read + decode.  Called from the poll work.  The decoded state
 * (panel_button/wheel/in/out/select/mix/dim) is also read by the control
 * get callbacks, and panel_select is written by the SELECT control's
 * put(): those fields are shared between the worker and the ALSA control
 * layer, so every access to them goes through READ_ONCE()/WRITE_ONCE(),
 * which keeps the lock-free access defined and tear-free rather than a
 * plain data race (the worker is the only writer of the other fields).
 */
/* A SELECT press: the first one after an IN switch only shows the
 * selection, the next ones step it.  Returns the control to notify.
 * Caller holds chip->mutex, as bf_panel_select_put() does for the same
 * state.
 */
static struct snd_kcontrol *bf_panel_select_press(struct snd_usb_babyface *chip)
{
	int pair = READ_ONCE(chip->panel_in) - 1;
	int sel;

	if (!chip->panel_select_known || pair < 0)
		return NULL;
	if (!chip->panel_select_armed) {
		/* Disarmed (IN switch since the last step): the press only
		 * shows the selection - the device steps it on the NEXT
		 * press (user-verified 2026-08-28).
		 */
		chip->panel_select_armed = true;
		return NULL;
	}
	sel = (READ_ONCE(chip->panel_select) + 1) & 3;
	WRITE_ONCE(chip->panel_select, sel);
	chip->panel_sel[pair] = sel;
	if (READ_ONCE(chip->panel_mix))
		bf_panel_mix_seed(chip);
	return chip->panel_select_kctl[pair];
}

/* SELECT held long enough to be the OUT-balance gesture, not a tap. */
#define BF_PANEL_SEL_HOLD_MS	200

static bool bf_panel_sel_held(struct snd_usb_babyface *chip)
{
	return chip->panel_sel_down &&
	       time_after_eq(jiffies, chip->panel_sel_t +
			     msecs_to_jiffies(BF_PANEL_SEL_HOLD_MS));
}

/* byte2's mode class: 0 = fader (0x0x), 1 = OUT, 2 = IN (0x4x/0x5x/0x6x).
 * The OUT counter is a full byte (cap_set2.pcap) that starts at 0x80:
 * every value with bit 7 is OUT, including a carry past 0x9f, and none
 * of them is an IN position.
 */
static u8 bf_panel_cls(u8 b2)
{
	if (b2 & 0x80)
		return 1;
	return (b2 >> 4) == 0x0 ? 0 : 2;
}

/* The IN position in byte2, 0 when byte2 holds none (fader or OUT). */
static int bf_panel_in_pos(u8 b2)
{
	if (b2 & 0x80)
		return 0;
	return bf_panel_in_decode((b2 >> BF_PANEL_IN_SHIFT) & 0x7);
}

static void bf_panel_tick(struct snd_usb_babyface *chip)
{
	u8 st[4];
	int delta, in, out;
	bool dim;
	u8 cls, pcls;
	int btn;
	bool mix_flash, fader_now;

	if (bf_vendor_read(chip, BF_REQ_PREAMP, BF_REG_PANEL_READ, st) < 0)
		return;	/* device gone / busy - retry next tick */

	if (!chip->panel_seen) {
		chip->panel_seen = true;
		memcpy(chip->panel_prev, st, sizeof(st));
		/* Seed the state controls from the first snapshot. */
		in = bf_panel_in_pos(st[2]);
		scoped_guard(mutex, &chip->mutex) {
			if (in)
				WRITE_ONCE(chip->panel_in, in);
			/* The IN pair is only known from here on: pick up its
			 * selection (kept across a suspend, or set by alsactl).
			 */
			bf_panel_sel_load(chip);
			out = bf_panel_out_decode(st[1] & 0x07);
			if (out)
				WRITE_ONCE(chip->panel_out, out);
			WRITE_ONCE(chip->panel_mix, !!(st[0] & 0x80));
			/* Already in MIX: start the wheel from the crosspoint,
			 * as a MIX press does, not from 0 dB.
			 */
			if (chip->panel_mix)
				bf_panel_mix_seed(chip);
		}
		WRITE_ONCE(chip->panel_saw_fader, (st[2] >> 4) == 0x0);
		WRITE_ONCE(chip->panel_dim, !!(st[1] & 0x20));
		/* The card is registered before the first poll: tell the
		 * clients that read the state before it was known.
		 */
		bf_panel_notify(chip, BF_PANEL_KCTL_IN);
		bf_panel_notify(chip, BF_PANEL_KCTL_OUT);
		bf_panel_notify(chip, BF_PANEL_KCTL_MIX);
		bf_panel_notify(chip, BF_PANEL_KCTL_DIM);
		return;
	}

	/* Button flash (byte3 over the 0x40 idle base).  Notify on the
	 * edge, as the other flash-driven controls do, so a subscriber sees
	 * each press once rather than on every poll while it is held.
	 */
	btn = bf_panel_button_decode(st[3]);
	if (btn && chip->panel_prev[3] != st[3]) {
		WRITE_ONCE(chip->panel_button, btn);
		bf_panel_notify(chip, BF_PANEL_KCTL_BUTTON);
	}

	/* Wheel: signed 4-bit wrap delta of the byte2 low nibble - only
	 * while the mode class is unchanged.  A mode switch (IN 0x4x ->
	 * fader 0x0x on a MIX press, or the OUT counter carrying 0x8F ->
	 * 0x90 - the OUT counter is a full byte, cap_set2.pcap) must not
	 * be read as a wheel jump (see bf_panel_cls()).
	 */
	cls = bf_panel_cls(st[2]);
	pcls = bf_panel_cls(chip->panel_prev[2]);
	delta = (int)(st[2] & 0x0f) - (int)(chip->panel_prev[2] & 0x0f);
	if (delta > 8)
		delta -= 16;
	else if (delta < -8)
		delta += 16;
	/* A SELECT released in this same poll no longer holds. */
	if (st[3] != BF_PANEL_FLASH_SELECT)
		chip->panel_sel_down = false;
	/* Nor is a click read as a turn when the IN pair or the output
	 * changed in the same poll: it would go to the one left behind.
	 */
	if (bf_panel_in_pos(st[2]) != bf_panel_in_pos(chip->panel_prev[2]) ||
	    (st[1] & 0x07) != (chip->panel_prev[1] & 0x07))
		delta = 0;
	if (delta && cls == pcls) {
		WRITE_ONCE(chip->panel_wheel,
			   clamp(READ_ONCE(chip->panel_wheel) + delta,
				 SHRT_MIN, SHRT_MAX));
		bf_panel_notify(chip, BF_PANEL_KCTL_WHEEL);
		/* Wheel by mode (LINUX-VALIDATION sec. 12, the TotalMix
		 * emulator): MIX -> monitoring level, OUT (0x8x/0x9x) -> the
		 * selected output master (or its balance while SELECT is
		 * held), IN (0x4x/0x5x/0x6x) -> the SELECT-chosen preamp
		 * gain.
		 */
		if (READ_ONCE(chip->panel_mix))
			bf_panel_mix_wheel(chip, delta);
		else if (bf_panel_sel_held(chip) && cls == 1)
			bf_panel_balance_wheel(chip, delta);
		else if (cls == 1)
			bf_panel_out_wheel(chip, delta);
		else if (cls == 2)
			bf_panel_gain_wheel(chip, delta);
	}
	bf_panel_out_resync(chip);

	/* Selections - keep the previous when the field is not in range
	 * (the fader-mode readback drops the IN position bits).
	 */
	in = bf_panel_in_pos(st[2]);
	if (in && in != READ_ONCE(chip->panel_in)) {
		scoped_guard(mutex, &chip->mutex) {
			WRITE_ONCE(chip->panel_in, in);
			/* The unit keeps one SELECT selection per IN
			 * pair, and an IN switch does not clear it
			 * (hardware-verified 2026-10-02: back on Ch 1/2
			 * after a trip through Ch 3/4, the first SELECT
			 * press showed the L it had left, while Ch 3/4
			 * showed nothing).  Switch to the new pair's.
			 */
			bf_panel_sel_load(chip);
			/* The LEDs go dark on an IN switch: the next
			 * SELECT press only shows the selection again (no
			 * step), the one after that steps it
			 * (user-verified 2026-08-28).
			 */
			chip->panel_select_armed = false;
		}
		bf_panel_notify(chip, BF_PANEL_KCTL_IN);
	}
	out = bf_panel_out_decode(st[1] & 0x07);
	if (out && out != READ_ONCE(chip->panel_out)) {
		WRITE_ONCE(chip->panel_out, out);
		bf_panel_notify(chip, BF_PANEL_KCTL_OUT);
	}

	/* Back from OUT mode to IN: the LEDs went dark, and the next SELECT
	 * press only shows the selection again, as after an IN switch
	 * (checked on the unit 2026-12-09: Left, OUT, a SELECT tap, IN,
	 * then SELECT showed Left).
	 */
	if (pcls == 1 && cls == 2) {
		guard(mutex)(&chip->mutex);
		chip->panel_select_armed = false;
	}

	/* SELECT press cycles the channel selection L -> R -> both -> none
	 * -> L (manual sec. 5.1).  The state is NOT in the readback
	 * (panelprobe 2026-08-24), so it is tracked host-side.  Not in OUT
	 * mode: there SELECT starts the balance gesture and the unit keeps
	 * its selection (same check).
	 */
	if (st[3] == BF_PANEL_FLASH_SELECT &&
	    chip->panel_prev[3] != BF_PANEL_FLASH_SELECT && cls != 1) {
		struct snd_kcontrol *kctl;

		scoped_guard(mutex, &chip->mutex)
			kctl = bf_panel_select_press(chip);
		if (kctl)
			snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
				       &kctl->id);
	}
	/* SELECT hold (the OUT-balance gesture, manual sec. 5.1 "Output
	 * Balance"): a tap flashes byte3 0x50 for ~2-3 frames at 20 Hz
	 * (~100-150 ms - selhold_probe2), a hold keeps it sustained, and
	 * byte0 does NOT gain the 0x80 engaged bit - so the duration is
	 * the only discriminator, timed rather than counted in polls: the
	 * poll interval is a module parameter and drops to 5 ms after an
	 * OUT wheel click.
	 */
	if (st[3] != BF_PANEL_FLASH_SELECT) {
		chip->panel_sel_down = false;
	} else if (!chip->panel_sel_down) {
		chip->panel_sel_down = true;
		chip->panel_sel_t = jiffies;
	}

	/* SET (A) press: host-side 48V phantom toggle on the
	 * SELECT-chosen mic(s) (see bf_panel_set_phantom).  In IN mode
	 * only: panel_in keeps the last IN pair through OUT mode, and a SET
	 * there must not switch 48V on a mic nobody is looking at.
	 */
	if (st[3] == BF_PANEL_FLASH_SET &&
	    chip->panel_prev[3] != BF_PANEL_FLASH_SET && cls == 2)
		bf_panel_set_phantom(chip);

	/* DIM is a software-assignable button. Report presses without
	 * choosing a monitor output or changing any gain in the driver.
	 */
	if (st[3] == BF_PANEL_FLASH_DIM &&
	    chip->panel_prev[3] != BF_PANEL_FLASH_DIM) {
		chip->dim_press_count = (chip->dim_press_count + 1) & 0x7fffffff;
		if (chip->dim_press_kctl)
			snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
				       &chip->dim_press_kctl->id);
	}

	/* MIX (fader mode) - HOST-latched, like TotalMix (cap_mix.pcap,
	 * cap_select2.pcap): the raw press readback is `0D 0D 41 44` -
	 * byte3 flash 0x44, NO engaged bit, byte2 still in the current
	 * mode.  The host acks the flash with `0x17 0x8480 0x8C80` -> the
	 * device latches fader mode (byte0/1 gain the 0x80 bit, byte2 =
	 * 0x00+n counter) and STAYS there after the physical release; the
	 * SECOND 0x44 flash exits it (`0x17 0x0400 0x8000` + `0x8080`).
	 * A mode button (IN/OUT/SET) pressed during MIX makes the device
	 * leave fader mode by itself -> same exit writes (the user: IN
	 * must return to gain control).  `panel_saw_fader` gates the
	 * device-driven exit so a pre-ack readback (byte2 still 0x4x
	 * while the 0x44 flash shows) never ends MIX before it started.
	 */
	mix_flash = st[3] == BF_PANEL_FLASH_MIX &&
		    chip->panel_prev[3] != BF_PANEL_FLASH_MIX;
	fader_now = (st[2] >> 4) == 0x0;

	/* The 0x17 writes below go under the mutex, like every other 0x17
	 * write: a preamp write and its 0x21 commit must not have one of
	 * these in between.
	 */
	if (mix_flash) {
		if (READ_ONCE(chip->panel_mix)) {
			scoped_guard(mutex, &chip->mutex) {
				bf_vendor_write(chip, BF_REQ_PREAMP, 0x0400,
						0x8000);
				bf_vendor_write(chip, BF_REQ_PREAMP, 0x0400,
						0x8080);
			}
			WRITE_ONCE(chip->panel_mix, false);
			WRITE_ONCE(chip->panel_saw_fader, false);
		} else {
			u8 targets[2];
			int disp, m, n;

			guard(mutex)(&chip->mutex);
			bf_vendor_write(chip, BF_REQ_PREAMP, 0x8480, 0x8c80);
			WRITE_ONCE(chip->panel_mix, true);
			/* Seed the monitoring level at the reference
			 * crosspoint's current value so the first wheel
			 * click doesn't jump from -inf (the reference =
			 * the first SELECT-chosen channel of the IN pair;
			 * Opt = the AS1/2 pair).
			 */
			bf_panel_mix_seed(chip);
			/* Seed the VU display shadow at the CURRENT level
			 * (cap_panel.pcap: TotalMix writes the display value
			 * of the current fader on engage - 10 in that
			 * session - not a hard 0; cap_mix's 0 was because the
			 * fader sat at the bottom).  Only the channels the
			 * wheel moves, the same ones it writes on a click.
			 */
			for (m = 0; m < 4; m++)
				chip->panel_mix_disp[m] = 0;
			disp = bf_mix_display(chip->panel_mix_db2);
			n = bf_panel_mix_targets(chip, targets);
			for (m = 0; m < n; m++) {
				if (targets[m] >= 4)
					continue;
				bf_vendor_write(chip, BF_REQ_GAIN, (u16)disp,
						BF_REG_PANEL_GAIN + targets[m]);
				chip->panel_mix_disp[targets[m]] = disp;
			}
		}
		bf_panel_notify(chip, BF_PANEL_KCTL_MIX);
	}
	if (fader_now) {
		/* Do not re-arm the gate on a tick that just left MIX:
		 * the device's byte2 can still show fader mode for a
		 * frame or two after the exit writes.
		 */
		if (READ_ONCE(chip->panel_mix))
			WRITE_ONCE(chip->panel_saw_fader, true);
	} else if (READ_ONCE(chip->panel_mix) && READ_ONCE(chip->panel_saw_fader) &&
		   st[3] != BF_PANEL_FLASH_MIX) {
		/* device left fader mode by itself (IN/OUT/SET press) */
		scoped_guard(mutex, &chip->mutex) {
			bf_vendor_write(chip, BF_REQ_PREAMP, 0x0400, 0x8000);
			bf_vendor_write(chip, BF_REQ_PREAMP, 0x0400, 0x8080);
		}
		WRITE_ONCE(chip->panel_mix, false);
		WRITE_ONCE(chip->panel_saw_fader, false);
		bf_panel_notify(chip, BF_PANEL_KCTL_MIX);
	}

	dim = !!(st[1] & 0x20);
	if (dim != READ_ONCE(chip->panel_dim)) {
		WRITE_ONCE(chip->panel_dim, dim);
		bf_panel_notify(chip, BF_PANEL_KCTL_DIM);
	}

	memcpy(chip->panel_prev, st, sizeof(st));
}

void babyface_panel_work(struct work_struct *work)
{
	struct snd_usb_babyface *chip = container_of(work,
			struct snd_usb_babyface, panel_work.work);
	unsigned int ms;

	if (READ_ONCE(chip->shutdown))
		return;
	bf_panel_tick(chip);
	chip->panel_poll_t = ktime_get();
	if (chip->panel_restore &&
	    time_after_eq(jiffies, chip->panel_start + 3 * HZ))
		WRITE_ONCE(chip->panel_restore, false);
	/* Poll fast for a moment after an OUT wheel click.  Once the window
	 * is over, keep its end at "now": left alone it would fall 2^31
	 * jiffies behind and test as in the future again on 32-bit.
	 */
	if (time_before(jiffies, chip->panel_fast_until)) {
		ms = BF_PANEL_FAST_POLL_MS;
	} else {
		chip->panel_fast_until = jiffies;
		ms = chip->panel_poll_ms;
	}
	schedule_delayed_work(&chip->panel_work, msecs_to_jiffies(ms));
}

void babyface_panel_start(struct snd_usb_babyface *chip)
{
	chip->panel_seen = false;
	/* The SELECT channel selection is not in the readback, so the
	 * driver follows it from the presses.  The unit keeps one per IN
	 * pair across a driver reload and even a power cycle, with the LEDs
	 * dark until the next SELECT press, which shows it again instead of
	 * stepping (hardware-verified 2026-09-29: after an unplug, the
	 * first press lit both channels).  What panel_sel[] holds comes
	 * from before a suspend, from alsactl after a boot, or is not
	 * known, and an unknown selection targets nothing: SET, the IN
	 * wheel and the MIX wheel then do nothing rather than act on the
	 * wrong channel, until "Front Panel Select" is set to what the LEDs
	 * show.
	 */
	bf_panel_sel_load(chip);
	chip->panel_select_armed = false;
	chip->panel_fast_until = jiffies;
	chip->panel_poll_t = 0;
	/* No master holds 0xffff: the wheel starts from the masters. */
	memset(chip->panel_master_last, 0xff, sizeof(chip->panel_master_last));
	schedule_delayed_work(&chip->panel_work, 0);
}

void babyface_panel_stop(struct snd_usb_babyface *chip)
{
	cancel_delayed_work_sync(&chip->panel_work);
}

/* The button/wheel controls hold the LATEST state and are NOT consumed
 * on read: wireplumber subscribes to every notifying control and reads
 * it, so a clear-on-get would let another reader eat the event.  Each
 * consumer tracks its own baseline and acts on changes (the button is a
 * last-press code, the wheel an accumulated signed delta).  VOLATILE
 * keeps alsactl from caching them.
 */
static int bf_panel_button_info(struct snd_kcontrol *kctl,
				struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, BF_PANEL_BTN_DIM + 1,
					 bf_panel_button_texts);
}

static int bf_panel_button_get(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.enumerated.item[0] = READ_ONCE(chip->panel_button);
	return 0;
}

static int bf_panel_wheel_info(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = SHRT_MIN;
	uinfo->value.integer.max = SHRT_MAX;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_panel_wheel_get(struct snd_kcontrol *kctl,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.integer.value[0] = READ_ONCE(chip->panel_wheel);
	return 0;
}

static int bf_panel_in_info(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 4, bf_panel_in_texts);
}

static int bf_panel_in_get(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.enumerated.item[0] = READ_ONCE(chip->panel_in);
	return 0;
}

static int bf_panel_out_info(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 4, bf_panel_out_texts);
}

static int bf_panel_out_get(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.enumerated.item[0] = READ_ONCE(chip->panel_out);
	return 0;
}

static int bf_panel_select_info(struct snd_kcontrol *kctl,
				struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 5, bf_panel_select_texts);
}

static int bf_panel_select_get(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	s8 sel;

	guard(mutex)(&chip->mutex);
	sel = chip->panel_sel[kctl->private_value];

	ucontrol->value.enumerated.item[0] = sel >= 0 ? sel : 4;
	return 0;
}

/* Writable so software (or the user, after a driver reload) can
 * re-sync the host-tracked SELECT state to the physical card - the
 * L/R/both/none state is NOT in the 0x17 readback, and the unit keeps
 * one per IN pair across reloads and power cycles, so the driver cannot
 * know it after a load.  Writing what the LEDs show for the pair now
 * selected tells it (TotalMix parity: it also lets software select
 * channels directly).
 */
static int bf_panel_select_put(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int v = ucontrol->value.enumerated.item[0];
	int pair = kctl->private_value;
	/* alsactl restores the values of its last store shortly after
	 * every probe.
	 */
	bool restore = READ_ONCE(chip->panel_restore);
	s8 sel = v < 4 ? v : -1;

	if (v > 4)
		return -EINVAL;
	/* After a boot they are what there is.  After a re-probe the unit
	 * may have taken SELECT presses since that store, and a wrong
	 * selection makes SET and the wheels act on a channel that is not
	 * the lit one: leave the pair unknown, as for a never-seen pair.
	 * Fail the write instead of dropping it silently, so the caller
	 * (alsactl restoring a stale store) sees it did not take; writes
	 * succeed once the restore window is over.
	 */
	if (restore && chip->reprobe)
		return -EAGAIN;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (pair == READ_ONCE(chip->panel_in) - 1 && !restore && sel >= 0)
		/* Set while the LEDs show the selection: the next press steps
		 * it.
		 */
		chip->panel_select_armed = true;
	if (sel == chip->panel_sel[pair])
		return 0;
	chip->panel_sel[pair] = sel;
	if (pair == READ_ONCE(chip->panel_in) - 1) {
		bf_panel_sel_load(chip);
		if (READ_ONCE(chip->panel_mix))
			bf_panel_mix_seed(chip);
	}
	return 1;
}

/* Shared boolean get - private_value selects mix (0) / dim (1). */
static int bf_panel_bool_get(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.integer.value[0] =
		kctl->private_value ? READ_ONCE(chip->panel_dim) : READ_ONCE(chip->panel_mix);
	return 0;
}

static int bf_dim_press_info(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 0x7fffffff;
	return 0;
}

static int bf_dim_press_get(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.integer.value[0] = READ_ONCE(chip->dim_press_count);
	return 0;
}

int babyface_create_panel(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int err, pair;

	memset(chip->panel_kctl, 0, sizeof(chip->panel_kctl));

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Button",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_panel_button_info,
		.get = bf_panel_button_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_BUTTON] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Wheel",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_panel_wheel_info,
		.get = bf_panel_wheel_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_WHEEL] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel In",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_panel_in_info,
		.get = bf_panel_in_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_IN] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Out",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_panel_out_info,
		.get = bf_panel_out_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_OUT] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Mix",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = snd_ctl_boolean_mono_info,
		.get = bf_panel_bool_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_MIX] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Dim",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = snd_ctl_boolean_mono_info,
		.get = bf_panel_bool_get,
		.private_value = 1,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_DIM] = kctl;

	/* One per IN pair (index 0 = Ch 1/2, 1 = Ch 3/4, 2 = Opt): the
	 * unit keeps one selection per pair, and a plain control, not a
	 * volatile one, is what alsactl keeps across boots.  Named apart from
	 * the single volatile "Front Panel Select" this replaces, whose stored
	 * value alsactl must not apply.
	 */
	for (pair = 0; pair < 3; pair++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Front Panel Selection",
			.index = pair,
			.info = bf_panel_select_info,
			.get = bf_panel_select_get,
			.put = bf_panel_select_put,
			.private_value = pair,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->panel_select_kctl[pair] = kctl;
	}

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "DIM Button Press Count",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_dim_press_info,
		.get = bf_dim_press_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->dim_press_kctl = kctl;

	return 0;
}

#define BF_EQ_Q27		(1 << 27)
#define BF_EQ_LC_OFF		0x04000000
#define BF_EQ_BLOCK_LEN		64

/* atan(2^-i) x 2^27 (CORDIC). */
static const s64 bf_atan_tab[28] = {
	0x6487ED5, 0x3B58CE1, 0x1F5B760, 0xFEADD5,
	0x7FD56F, 0x3FFAAB, 0x1FFF55, 0xFFFEB,
	0x7FFFD, 0x40000, 0x20000, 0x10000,
	0x8000, 0x4000, 0x2000, 0x1000,
	0x800, 0x400, 0x200, 0x100,
	0x80, 0x40, 0x20, 0x10,
	0x8, 0x4, 0x2, 0x1,
};

/* sin/cos of an angle in [0, pi/2] (Q27).  Simultaneous CORDIC, 28
 * iterations (~1e-8 residual).  eq_selftest.c verifies the whole
 * pipeline against the double-precision reference.
 */
static void bf_sincos(s64 ang, s64 *sn, s64 *cs)
{
	s64 x = 0x4DBA76D;	/* 1/1.64676 x 2^27 (CORDIC gain) */
	s64 y = 0;
	s64 z = ang;
	int i;

	for (i = 0; i < 28; i++) {
		s64 d = z >= 0 ? 1 : -1;
		s64 nx = x - d * (y >> i);
		s64 ny = y + d * (x >> i);

		x = nx;
		y = ny;
		z -= d * bf_atan_tab[i];
	}
	*cs = x;
	*sn = y;
}

/* 2^u for u in Q27, u in [-2, 2] (gain-amplitude range). */
static s64 bf_exp2(s64 u)
{
	s64 n = u >> 27;
	s64 r = u & (BF_EQ_Q27 - 1);	/* u - n.2^27, no left shift of n < 0 */
	s64 rl = (r * 0x58B90C0 + (1 << 26)) >> 27;	/* r.ln2 */
	s64 e = BF_EQ_Q27;
	s64 term = BF_EQ_Q27;
	int k;

	for (k = 1; k <= 10; k++) {
		term = div_s64((term * rl + (1 << 26)) >> 27, k);
		e += term;
	}
	return n >= 0 ? e << n : e >> -n;
}

/* The strip's shared output gain, c4, is the product of its bands' b0/a0:
 * the three biquads are normalised to b0 = 1 and run in cascade, so the
 * levels they take out go into one gain.  acc and band_c4 are Q27, a band
 * that is off has 1.0 (BF_EQ_Q27) and leaves acc alone.
 */
static s32 bf_eq_cascade(s32 acc, s32 band_c4)
{
	s64 v = ((s64)acc * band_c4 + (1 << 26)) >> 27;

	/* Q27 in an s32 tops out near 16.0 (+24 dB): boosts on several
	 * bands can go past it, so saturate rather than wrap to a negative
	 * gain.
	 */
	return (s32)clamp_t(s64, v, 0, S32_MAX);
}

/* The 5 stored words (c0..c3 + shared c4) for one band.
 * type: 1 bell, 2 low shelf, 3 high shelf.  freq_hz, fs in Hz;
 * q100 = Q x 100; gain_x10 = dB x 10.  fs is the stream rate.
 */
static void bf_eq_band_words(s32 *w, int type, s32 freq_hz, s32 q100,
			     s32 gain_x10, s32 fs)
{
	s64 f = freq_hz;
	s64 w0, c, s, u, su, cu, alpha, A, sq;
	s64 b0, b1, b2, a0, a1, a2;
	s64 pi = 0x1921FB54;	/* pi, Q27 */
	s64 hpi = 0xC90FDAA;	/* pi/2, Q27 */
	s64 t;
	int both = 0, cflip = 0;

	if (type == 0 || gain_x10 == 0 || q100 <= 0 || freq_hz <= 0) {
		/* Inactive band (type Off, or no gain/Q yet): identity
		 * words.  Also guards the alpha division below against
		 * the default Q=0 the controls start with - a user
		 * setting gain before Q used to hit a kernel
		 * divide-by-zero oops.  A frequency of 0 Hz, the default
		 * before one is set, would put a double pole at DC.
		 */
		w[0] = 0;
		w[1] = 0;
		w[2] = 0;
		w[3] = 0;
		/* w[4] is the shared scale bf_eq_update_strip() reads when the
		 * band has a type and a gain but no Q yet (Q defaults to 0).
		 * Leaving it unwritten uploaded a garbage shared scale.
		 */
		w[4] = BF_EQ_Q27;
		return;
	}

	/* At 32 kHz the 20 kHz top of the range is past Nyquist: hold the
	 * band 1% below it, where a pole on z = -1 or a folded frequency
	 * cannot happen.  From 44.1 kHz up the whole range is below that.
	 */
	if (f > fs / 2 - fs / 100)
		f = fs / 2 - fs / 100;

	/* w0 = 2.pi.f/fs (Q27), reduced to [0, pi/2]. */
	w0 = div_s64(f * BF_EQ_Q27, fs);
	w0 = (w0 * 0x3243F6A9) >> 27;	/* x 2.pi */
	t = w0;
	if (t > pi) {
		t -= pi;
		both = 1;
	}
	if (t > hpi) {
		t = pi - t;
		cflip = 1;
	}
	bf_sincos(t, &s, &c);
	if (both) {
		s = -s;
		c = -c;
	}
	if (cflip)
		c = -c;

	/* alpha = sin(w0 / (2Q)), the way TotalMix computes it, not the
	 * cookbook's sin(w0) / (2Q): the two agree where w0 is small and
	 * part ways as it grows, which is the effective Q that shrinks above
	 * a few kHz in the captures (tools/usbdump/eq_biquad.md).  Checked
	 * for Q 0.7 to 5 up to 16 kHz.  The angle is held to pi/2: past it
	 * sin() falls again, and towards pi it would make a vanishing alpha,
	 * a resonance with its poles on the unit circle.  It only matters for
	 * a low Q at a high frequency (below Q 1, w0 > pi.Q), where the band
	 * is as wide as it gets.
	 */
	u = div64_s64(w0 * 100 + q100, 2 * (s64)q100);
	if (u > hpi)
		u = hpi;
	bf_sincos(u, &su, &cu);
	alpha = su;
	/* A = 10^(g/40), sqrt(A): g = gain_x10/10 dB */
	A = bf_exp2((s64)gain_x10 * 0x11021E);
	sq = bf_exp2((s64)gain_x10 * 0x8810F);

	if (type == 1) {
		s64 ta = (alpha * A + (1 << 26)) >> 27;

		b0 = BF_EQ_Q27 + ta;
		b1 = -2 * c;
		b2 = BF_EQ_Q27 - ta;
		a0 = BF_EQ_Q27 + div64_s64(alpha * BF_EQ_Q27 + A / 2, A);
		a1 = -2 * c;
		a2 = BF_EQ_Q27 - div64_s64(alpha * BF_EQ_Q27 + A / 2, A);
	} else {
		s64 ap1 = A + BF_EQ_Q27;
		s64 am1 = A - BF_EQ_Q27;
		s64 cp0 = (am1 * c + (1 << 26)) >> 27;	/* (A-1).c */
		s64 cp1 = (ap1 * c + (1 << 26)) >> 27;	/* (A+1).c */
		s64 ab = (2 * sq * alpha + (1 << 26)) >> 27;

		if (type == 2) {	/* low shelf */
			b0 = (A * (ap1 - cp0 + ab) + (1 << 26)) >> 27;
			b1 = (2 * A * (am1 - cp1) + (1 << 26)) >> 27;
			b2 = (A * (ap1 - cp0 - ab) + (1 << 26)) >> 27;
			a0 = ap1 + cp0 + ab;
			a1 = -2 * (am1 + cp1);
			a2 = ap1 + cp0 - ab;
		} else {		/* high shelf */
			b0 = (A * (ap1 + cp0 + ab) + (1 << 26)) >> 27;
			b1 = (-2 * A * (am1 + cp1) + (1 << 26)) >> 27;
			b2 = (A * (ap1 + cp0 - ab) + (1 << 26)) >> 27;
			a0 = ap1 - cp0 + ab;
			a1 = 2 * (am1 - cp1);
			a2 = ap1 - cp0 - ab;
		}
	}

	w[0] = (s32)div64_s64(a1 * BF_EQ_Q27 + a0 / 2, a0);
	w[1] = (s32)div64_s64(a2 * BF_EQ_Q27 + a0 / 2, a0);
	w[2] = (s32)div64_s64(b1 * BF_EQ_Q27 + b0 / 2, b0);
	w[3] = (s32)div64_s64(b2 * BF_EQ_Q27 + b0 / 2, b0);
	w[4] = (s32)div64_s64(b0 * BF_EQ_Q27 + a0 / 2, a0);
}

/* Slope byte: 2^n-1 (n poles) -> 6/12/18/24 dB per oct; 0 = off. */
static u8 bf_eq_lc_slope_byte(s32 slope_db)
{
	switch (slope_db) {
	case 6:  return 0x01;
	case 12: return 0x03;
	case 18: return 0x07;
	case 24: return 0x0F;
	}
	return 0;
}

/* The 0x38 low-cut frequency word: round(K.f'.(11656)/(11656+f')) with
 * K = 11508, f' = f x slope-compensation factor (cap_eq9 fit, 0.003%;
 * the slope factor keeps the composite -3 dB point constant).
 */
static u32 bf_eq_lc_freq_raw(s32 freq_hz, s32 slope_db)
{
	s64 f, word;

	if (freq_hz <= 0)
		return BF_EQ_LC_OFF;
	f = freq_hz;
	switch (slope_db) {
	case 6:
		f = div_s64(f * 15267, 10000);
		break;

	case 18:
		f = div_s64(f * 8061, 10000);
		break;

	case 24:
		f = div_s64(f * 6977, 10000);
		break;
	}
	word = div64_s64(11508 * f * 11656 + (11656 + f) / 2, 11656 + f);
	return (u32)word;
}

static void bf_eq_build_block(u8 *b, int ch, u8 slope,
			      const s32 bands[3][4], s32 shared, u32 lc)
{
	int slot, k;

	memset(b, 0, BF_EQ_BLOCK_LEN);
	b[0] = ch;
	b[1] = slope;
	b[2] = ch;
	b[3] = 0x80;	/* EQ engine active */
	for (slot = 0; slot < 3; slot++) {
		for (k = 0; k < 4; k++) {
			put_unaligned_le32((u32)bands[slot][k],
					   b + 0x04 + slot * 0x10 + 4 * k);
		}
	}
	put_unaligned_le32((u32)shared, b + 0x34);
	put_unaligned_le32(lc, b + 0x38);
}

/* Upload one 64-byte block on bulk OUT ep 0x0A (interface 1). */
static int bf_eq_upload(struct snd_usb_babyface *chip, const u8 *block)
{
	u8 *buf;
	int ret, len;

	/* usb_bulk_msg DMA-maps the buffer: it must not be on the stack
	 * (usb_hcd_map_urb_for_dma returns -EAGAIN for stack buffers).
	 */
	buf = kmemdup(block, BF_EQ_BLOCK_LEN, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	ret = usb_bulk_msg(chip->dev, usb_sndbulkpipe(chip->dev, 0x0a),
			   buf, BF_EQ_BLOCK_LEN, &len, 1000);
	kfree(buf);
	if (ret < 0)
		dev_err(&chip->dev->dev, "EQ bulk upload failed: %d\n", ret);
	return ret;
}

/* Write the block for one strip.  Byte 2 is the channel the EQ acts on,
 * 0-3 for AN1-AN4, as RME's driver writes it, and byte 0 the unit EQ that
 * holds it; strip n uses EQ n.  This used to write two blocks, channels
 * 2n and 2n+1: measured on a Pro FS (a +12 dB bell on each strip, read on
 * the inputs' noise), AN1's EQ acted on AN1 and AN2, AN2's on IN3 and IN4,
 * and AN3's and AN4's on none of the four inputs.
 */
static int bf_eq_write_strip(struct snd_usb_babyface *chip, int strip)
{
	struct bf_eq_channel *e = &chip->eq[strip];
	u8 b[BF_EQ_BLOCK_LEN];
	s32 identity[3][4] = { { 0 }, { 0 }, { 0 } };
	s32 shared = e->on ? e->shared : BF_EQ_Q27;
	u32 lc = e->on ? e->lc_raw : BF_EQ_LC_OFF;
	/* The header slope byte (b[1]) is only valid while the low cut is
	 * engaged: a stale slope with 0x38 = off made the device apply a
	 * garbage-frequency cut (ear-verified: "low cut off" left only
	 * highs).  cap_eq7: byte1 = 0x00 + 0x38 = 0x04000000 when off.
	 */
	u8 slope = (e->on && e->lc_hz > 0) ? e->slope : 0;

	bf_eq_build_block(b, strip, slope, e->on ? e->words : identity,
			  shared, lc);
	return bf_eq_upload(chip, b);
}

/* Recompute one strip's words + low cut from its params, re-upload.
 * Lock-free by convention: every caller must already hold chip->mutex
 * (bf_eq_put() and bf_eq_reupload() do) - asserting it here catches a
 * future caller that forgets, instead of a silent self-deadlock.
 */
static int bf_eq_update_strip(struct snd_usb_babyface *chip, int strip)
{
	struct bf_eq_channel *e = &chip->eq[strip];
	s32 fs = chip->rate ? chip->rate : 48000;
	s32 shared = BF_EQ_Q27;
	int band, i;

	lockdep_assert_held(&chip->mutex);

	for (band = 0; band < 3; band++) {
		s32 w[5];

		bf_eq_band_words(w, e->band_type[band], e->band_freq[band],
				 e->band_q[band], e->band_gain[band], fs);
		for (i = 0; i < 4; i++)
			e->words[band][i] = w[i];
		shared = bf_eq_cascade(shared, w[4]);
	}
	e->shared = shared;
	e->lc_raw = bf_eq_lc_freq_raw(e->lc_hz, e->slope_db);
	e->slope = bf_eq_lc_slope_byte(e->slope_db);
	return bf_eq_write_strip(chip, strip);
}

/* Recompute + re-upload all four strips (rate change). Caller must
 * hold chip->mutex - bf_eq_update_strip()/bf_eq_write_strip() are
 * lock-free by convention (see bf_eq_put()) and the only caller,
 * babyface_pcm_hw_params(), already holds the lock across the rate
 * change; locking here too self-deadlocked it (hung-task: "blocked
 * on a mutex likely owned by" itself, hit via regress.sh's rate
 * sweep).
 */
int bf_eq_reupload(struct snd_usb_babyface *chip)
{
	int strip, err;

	for (strip = 0; strip < 4; strip++) {
		err = bf_eq_update_strip(chip, strip);
		if (err < 0)
			return err;
	}
	return 0;
}

#define EQ_STRIP(pv)	((pv) >> 8)
#define EQ_PARAM(pv)	((pv) & 0xff)
/* params: 0 enable, 1-3 type, 4-6 freq, 7-9 q, 10-12 gain, 13 lc freq, 14 lc slope */

static const char *const bf_eq_type_texts[] = {
	"Off", "Bell", "Low Shelf", "High Shelf", NULL
};

static const char *const bf_eq_slope_texts[] = {
	"6 dB/oct", "12 dB/oct", "18 dB/oct", "24 dB/oct", NULL
};

static int bf_eq_info(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_info *uinfo)
{
	int param = EQ_PARAM(kctl->private_value);

	if (param == 0)
		return snd_ctl_boolean_mono_info(kctl, uinfo);
	if (param == 1 || param == 2 || param == 3)
		return snd_ctl_enum_info(uinfo, 1, 4, bf_eq_type_texts);
	if (param == 14)
		return snd_ctl_enum_info(uinfo, 1, 4, bf_eq_slope_texts);

	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = (param == 10 || param == 11 ||
				    param == 12) ? -240 :
				   (param == 7 || param == 8 ||
				    param == 9) ? 5 : 0;
	uinfo->value.integer.max = (param == 7 || param == 8 ||
				    param == 9) ? 1000 :
				   (param == 10 || param == 11 ||
				    param == 12) ? 240 : 20000;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_eq_get(struct snd_kcontrol *kctl,
		     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	struct bf_eq_channel *e = &chip->eq[EQ_STRIP(kctl->private_value)];
	int param = EQ_PARAM(kctl->private_value);
	int band = (param - 1) % 3;
	s32 *v = NULL;

	guard(mutex)(&chip->mutex);
	switch (param) {
	case 0:
		break;

	case 1:
	case 2:
	case 3:
		v = &e->band_type[band];
		break;

	case 4:
	case 5:
	case 6:
		v = &e->band_freq[band];
		break;

	case 7:
	case 8:
	case 9:
		v = &e->band_q[band];
		break;

	case 10:
	case 11:
	case 12:
		v = &e->band_gain[band];
		break;

	case 13:
		v = &e->lc_hz;
		break;

	case 14:
		v = &e->slope_db;
		break;
	}
	if (param == 0) {
		ucontrol->value.integer.value[0] = e->on;
	} else if (param == 14) {
		/* Inverse of put's index->dB map: slope_db stores the raw
		 * 6/12/18/24 dB/oct value, but an ENUMERATED control's .get
		 * must return the enum item index (0-3), same as .put
		 * receives - returning the raw dB value here (the bug this
		 * replaces) fed back an out-of-range index to every ALSA
		 * consumer (confirmed via amixer: writing index 1 read back
		 * as value 12, not 1).
		 */
		s32 slope = v ? *v : 6;

		ucontrol->value.enumerated.item[0] =
			slope >= 24 ? 3 : slope >= 18 ? 2 : slope >= 12 ? 1 : 0;
	} else if (param == 1 || param == 2 || param == 3) {
		/* ENUMERATED band type: use the enumerated union member. */
		ucontrol->value.enumerated.item[0] = v ? *v : 0;
	} else {
		ucontrol->value.integer.value[0] = v ? *v : 0;
	}
	return 0;
}

static int bf_eq_put(struct snd_kcontrol *kctl,
		     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int strip = EQ_STRIP(kctl->private_value);
	int param = EQ_PARAM(kctl->private_value);
	struct bf_eq_channel *e = &chip->eq[strip];
	int band = (param - 1) % 3;
	long nv;
	s32 *v = NULL;
	s32 old;
	int ret = 0;

	/* Read from the union member matching the control type: ENUMERATED
	 * params (band type 1-3, slope 14) use .enumerated.item, everything
	 * else (BOOL 0, INTEGER) uses .integer.value.
	 */
	if (param == 1 || param == 2 || param == 3 || param == 14)
		nv = min_t(unsigned int, ucontrol->value.enumerated.item[0],
			   INT_MAX);
	else
		nv = ucontrol->value.integer.value[0];

	/* Validate against the bounds bf_eq_info() declares.  The ALSA core
	 * only checks these when CONFIG_SND_CTL_INPUT_VALIDATION is set, so
	 * an out-of-range value here could otherwise reach the Q27
	 * coefficient math (bf_eq_band_words/bf_exp2) and shift by >= width
	 * (undefined behaviour).
	 */
	switch (param) {
	case 0:
		if (nv < 0 || nv > 1)
			return -EINVAL;
		break;
	case 1:
	case 2:
	case 3:
	case 14:
		if (nv < 0 || nv > 3)
			return -EINVAL;
		break;
	case 4:
	case 5:
	case 6:
	case 13:
		if (nv < 0 || nv > 20000)
			return -EINVAL;
		break;
	case 7:
	case 8:
	case 9:
		if (nv < 5 || nv > 1000)
			return -EINVAL;
		break;
	case 10:
	case 11:
	case 12:
		if (nv < -240 || nv > 240)
			return -EINVAL;
		break;
	}

	switch (param) {
	case 0:
		v = NULL;
		break;

	case 1:
	case 2:
	case 3:
		v = &e->band_type[band];
		break;

	case 4:
	case 5:
	case 6:
		v = &e->band_freq[band];
		break;

	case 7:
	case 8:
	case 9:
		v = &e->band_q[band];
		break;

	case 10:
	case 11:
	case 12:
		v = &e->band_gain[band];
		break;

	case 13:
		v = &e->lc_hz;
		break;

	case 14:
		v = &e->slope_db;
		break;
	}
	if (param == 14)	/* slope enum items are 6/12/18/24 */
		nv = nv == 0 ? 6 : nv == 1 ? 12 : nv == 2 ? 18 : 24;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (param == 0) {
		if (e->on != !!nv) {
			e->on = !!nv;
			ret = bf_eq_update_strip(chip, strip);
			if (ret < 0) {
				e->on = !nv;
				return ret;
			}
			ret = 1;
		}
	} else if (v && *v != nv) {
		old = *v;
		*v = nv;
		ret = bf_eq_update_strip(chip, strip);
		if (ret < 0) {
			*v = old;
			return ret;
		}
		ret = 1;
	}
	return ret;
}

/* The Q controls declare 5..1000 (Q x 100) and bf_eq_put() rejects
 * anything below 5, so a zeroed band_q would read back out of range -
 * alsactl then fails to restore it (EINVAL) - and could reach the
 * coefficient math.  Seed the neutral Q 1.0 on every strip at probe,
 * before any saved state is applied so a restore still overrides it.
 */
void bf_eq_defaults(struct snd_usb_babyface *chip)
{
	int strip, band;

	for (strip = 0; strip < 4; strip++) {
		chip->eq[strip].slope_db = 6;
		for (band = 0; band < 3; band++)
			chip->eq[strip].band_q[band] = 100;
	}
}

int babyface_create_eq(struct snd_usb_babyface *chip)
{
	static const char *const names[4] = { "AN1", "AN2", "AN3", "AN4" };
	static const char *const params[] = {
		"EQ Enable",
		"EQ Band 1 Type", "EQ Band 2 Type", "EQ Band 3 Type",
		"EQ Band 1 Freq", "EQ Band 2 Freq", "EQ Band 3 Freq",
		"EQ Band 1 Q", "EQ Band 2 Q", "EQ Band 3 Q",
		"EQ Band 1 Gain", "EQ Band 2 Gain", "EQ Band 3 Gain",
		"EQ Low Cut Freq", "EQ Low Cut Slope",
	};
	int strip, i, err;

	for (strip = 0; strip < 4; strip++) {
		for (i = 0; i < 15; i++) {
			struct snd_kcontrol *kctl;
			char name[64];

			snprintf(name, sizeof(name), "%s %s", names[strip],
				 params[i]);
			kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
				.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
				.name = "EQ",
				.index = 0,
				.info = bf_eq_info,
				.get = bf_eq_get,
				.put = bf_eq_put,
				.private_value = (strip << 8) | i,
			}, chip);
			if (!kctl)
				return -ENOMEM;
			strscpy(kctl->id.name, name, sizeof(kctl->id.name));
			err = snd_ctl_add(chip->card, kctl);
			if (err < 0)
				return err;
		}
	}
	return 0;
}
