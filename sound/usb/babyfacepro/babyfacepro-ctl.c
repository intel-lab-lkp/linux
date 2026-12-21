// SPDX-License-Identifier: GPL-2.0-only
/*
 * RME Babyface Pro / Pro FS - proprietary-mode USB audio driver
 *
 * ALSA control surface: the hardware mixer (output masters and mutes,
 * the crosspoint matrix, preamps, routing flags, varispeed pitch).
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
