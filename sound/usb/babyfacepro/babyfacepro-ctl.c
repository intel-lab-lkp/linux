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
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/workqueue.h>
#include <sound/control.h>
#include <sound/tlv.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>

#include "babyfacepro.h"

/* The flag-cycle counter, its writer and the per-block crosspoint
 * "cross" register clear are crosspoint/mixer-only, so they live here
 * rather than in the core driver file.
 */

/* The transaction-flag counter cycle on 16-bit writes. */
const u16 bf_flag_cycle[4] = { 0xc000, 0x4000, 0x8000, 0x0000 };

/* Write with the per-transaction flag-cycle word OR'd into idx.  The
 * device wants the flag word (0xc000/0x4000/0x8000/0x0000, rotating)
 * set on every 0x12/0x1a write; this is the hot path for the mixer
 * puts, so it is factored out.
 */
int bf_vendor_write_cycle(struct snd_usb_babyface *chip, u8 req, u16 val, u16 idx)
{
	u16 flag = bf_flag_cycle[chip->flag_cnt];

	chip->flag_cnt = (chip->flag_cnt + 1) & 3;
	return bf_vendor_write(chip, req, val, idx | flag);
}

/* The 0x16 cold-init clear covers only 0x00-0x3D - the "cross"
 * registers of a block (L-reg odd / R-reg even of the stereo
 * sources) survive from the previous session and would sum L+R into
 * BOTH channels of the output (mono).  Zero them explicitly: 10 odd
 * L-registers (5,7,...23) + 10 even R-registers (4,6,...22).
 */
int bf_crosspoint_clear_cross(struct snd_usb_babyface *chip,
			      unsigned int pair)
{
	int ret, k;

	for (k = BF_CROSS_L_FIRST; k <= BF_CROSS_L_LAST; k += 2) {
		ret = bf_vendor_write_cycle(chip, BF_REQ_CROSSPOINT, 0x0000,
					    BF_REG_XPOINT_BASE_L +
					    BF_REG_XPOINT_STRIDE * pair + k);
		if (ret < 0)
			return ret;
	}
	for (k = BF_CROSS_R_FIRST; k <= BF_CROSS_R_LAST; k += 2) {
		ret = bf_vendor_write_cycle(chip, BF_REQ_CROSSPOINT, 0x0000,
					    BF_REG_XPOINT_BASE_R +
					    BF_REG_XPOINT_STRIDE * pair + k);
		if (ret < 0)
			return ret;
	}
	return 0;
}

const struct bf_source bf_sources[14] = {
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

int bf_master_16bit(int half_db)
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
u8 bf_master_reg8(unsigned int step)
{
	if (step == 0)
		return BF_MASTER_MUTE;
	return (u8)clamp((int)step - BF_MASTER_STEP_0DB + BF_MASTER_8_0DB,
			 BF_MASTER_8_MIN, 0xff);
}

u16 bf_master_reg16(unsigned int step)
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
 * levels back - the feedback/level hazard issue #4 raised, and the "mic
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
 * default - issue #4).
 */
int babyface_write_default_mixer(struct snd_usb_babyface *chip)
{
	int out, src, ret;
	u16 flag;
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
		flag = bf_flag_cycle[chip->flag_cnt];
		chip->flag_cnt = (chip->flag_cnt + 1) & 3;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, gain16,
				      (BF_REG_MASTER_16 + 2 * out) | flag);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, gain16,
				      (BF_REG_MASTER_16 + 2 * out + 1) | flag);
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
	 * idx_l) are cleared.
	 */
	for (out = 0; out < 6; out++) {
		for (src = 0; src < 14; src++) {
			/* Only the playback channels are routed out of the
			 * box; a hardware input stays out of every output
			 * until a mixer raises its crosspoint.
			 */
			level = src < BF_SRC_PB1 ? 0 : BF_FADER_0DB;
			ret = bf_xpoint_write(chip, out, src, level, level);
			if (ret < 0)
				return ret;
		}
		ret = bf_crosspoint_clear_cross(chip, out);
		if (ret < 0)
			return ret;
	}

	/* Mirror the defaults into the control cache (14 controls/output). */
	for (out = 0; out < 6; out++)
		for (src = 0; src < 14; src++) {
			level = src < BF_SRC_PB1 ? 0 : BF_FADER_0DB;
			chip->xpoint[out][src][0] = level;
			chip->xpoint[out][src][1] = level;
		}

	/* Host settings word (clock source Internal). */
	return bf_settings_write(chip);
}

/* The cold init's 0x16 clear leaves the 8-bit masters muted: the
 * output stays silent until a master write lands (hardware-verified
 * 2026-08-24 - only a write un-mutes the 8-bit register).  Re-apply
 * the six output masters + mutes from the cache; used by the state
 * restore that follows the cold init.
 */
int bf_apply_masters(struct snd_usb_babyface *chip)
{
	int out, ret;
	u16 flag;

	for (out = 0; out < 6; out++) {
		u16 l = chip->muted[out] ? 0 : chip->master[out][0];
		u16 r = chip->muted[out] ? 0 : chip->master[out][1];
		u8 l8 = bf_master_reg8(l);
		u8 r8 = bf_master_reg8(r);

		ret = bf_vendor_write(chip, BF_REQ_GAIN, l8,
				      BF_REG_MASTER_8 + 2 * out);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_GAIN, r8,
				      BF_REG_MASTER_8 + 2 * out + 1);
		if (ret < 0)
			return ret;
		flag = bf_flag_cycle[chip->flag_cnt];
		chip->flag_cnt = (chip->flag_cnt + 1) & 3;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_master_reg16(l),
				      (BF_REG_MASTER_16 + 2 * out) | flag);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_master_reg16(r),
				      (BF_REG_MASTER_16 + 2 * out + 1) | flag);
		if (ret < 0)
			return ret;
	}
	return 0;
}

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

	ucontrol->value.integer.value[0] = chip->master[out][0];
	ucontrol->value.integer.value[1] = chip->master[out][1];
	return 0;
}

static int bf_master_put(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];
	long nl = ucontrol->value.integer.value[0];
	long nr = ucontrol->value.integer.value[1];
	u16 l, r, wire_l, wire_r, flag;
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
	if (l == chip->master[out][0] && r == chip->master[out][1])
		return 0;

	wire_l = chip->muted[out] ? 0 : l;
	wire_r = chip->muted[out] ? 0 : r;
	flag = bf_flag_cycle[chip->flag_cnt];
	chip->flag_cnt = (chip->flag_cnt + 1) & 3;

	/* Both registers, as TotalMix writes them: the 8-bit is the analog
	 * level, the 16-bit the digital one.
	 */
	ret = bf_vendor_write(chip, BF_REQ_GAIN, bf_master_reg8(wire_l),
			      BF_REG_MASTER_8 + 2 * out);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_GAIN, bf_master_reg8(wire_r),
			      BF_REG_MASTER_8 + 2 * out + 1);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_master_reg16(wire_l),
			      (BF_REG_MASTER_16 + 2 * out) | flag);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_master_reg16(wire_r),
			      (BF_REG_MASTER_16 + 2 * out + 1) | flag);
	if (ret < 0)
		return ret;

	chip->master[out][0] = l;
	chip->master[out][1] = r;
	return 1;
}

static int bf_mute_info(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
	/* One switch for the pair: bf_mute_put() writes both channels
	 * together, so a count of 2 would silently ignore value[1].
	 */
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 1;
	return 0;
}

static int bf_mute_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];

	/* ALSA convention: 1 = enabled (sound on) = not muted. */
	ucontrol->value.integer.value[0] = !chip->muted[out];
	ucontrol->value.integer.value[1] = !chip->muted[out];
	return 0;
}

static int bf_mute_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];
	bool muted = !ucontrol->value.integer.value[0];
	u16 flag;
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (muted == chip->muted[out])
		return 0;

	flag = bf_flag_cycle[chip->flag_cnt];
	chip->flag_cnt = (chip->flag_cnt + 1) & 3;

	if (muted) {
		ret = bf_vendor_write(chip, BF_REQ_GAIN, BF_MASTER_MUTE,
				      BF_REG_MASTER_8 + 2 * out);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_GAIN, BF_MASTER_MUTE,
				      BF_REG_MASTER_8 + 2 * out + 1);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, 0x0000,
				      (BF_REG_MASTER_16 + 2 * out) | flag);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, 0x0000,
				      (BF_REG_MASTER_16 + 2 * out + 1) | flag);
		if (ret < 0)
			return ret;
	} else {
		/* Unmute restores the cached volume (TotalMix keeps the
		 * pre-mute fader value host-side), 8-bit + 16-bit.
		 */
		ret = bf_vendor_write(chip, BF_REQ_GAIN,
				      bf_master_reg8(chip->master[out][0]),
				      BF_REG_MASTER_8 + 2 * out);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_GAIN,
				      bf_master_reg8(chip->master[out][1]),
				      BF_REG_MASTER_8 + 2 * out + 1);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT,
				      bf_master_reg16(chip->master[out][0]),
				      (BF_REG_MASTER_16 + 2 * out) | flag);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT,
				      bf_master_reg16(chip->master[out][1]),
				      (BF_REG_MASTER_16 + 2 * out + 1) | flag);
		if (ret < 0)
			return ret;
	}
	chip->muted[out] = muted;
	return 1;
}

/* The crosspoint fader is linear in amplitude: BF_FADER_0DB (0x16a0) is
 * unity and BF_FADER_TOP (0x2d41) is exactly twice that, i.e. +6 dB; the
 * whole fader span follows raw = BF_FADER_0DB * 10^(dB/20).  Raw 0 is
 * off.
 */
static const DECLARE_TLV_DB_LINEAR(bf_xpoint_tlv, TLV_DB_GAIN_MUTE, 600);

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
 * The AN1/2 block has only ever been written without the rotating
 * transaction bits of wIndex, and keeps being: issue #31 reads them as the
 * gain's lowest bits, which is a separate question.
 */
int bf_xpoint_write(struct snd_usb_babyface *chip, int out, int src,
		    u16 l, u16 r)
{
	const struct bf_source *s = &bf_sources[src];
	u16 flag = 0;
	int ret;

	if (out) {
		flag = bf_flag_cycle[chip->flag_cnt];
		chip->flag_cnt = (chip->flag_cnt + 1) & 3;
	}
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, l,
			      (BF_REG_XPOINT_BASE_L +
			       BF_REG_XPOINT_STRIDE * out + s->idx_l) | flag);
	if (ret < 0)
		return ret;
	return bf_vendor_write(chip, BF_REQ_CROSSPOINT, r,
			       (BF_REG_XPOINT_BASE_R +
				BF_REG_XPOINT_STRIDE * out + s->idx_r) | flag);
}

static int bf_xpoint_info(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 2;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = BF_FADER_TOP;	/* +6 dB fader top */
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_xpoint_get(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value >> 8;
	int src = kctl->private_value & 0xff;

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
	if (nl < 0 || nl > BF_FADER_TOP || nr < 0 || nr > BF_FADER_TOP)
		return -EINVAL;
	l = nl;
	r = nr;

	guard(mutex)(&chip->mutex);
	if (l == chip->xpoint[out][src][0] && r == chip->xpoint[out][src][1])
		return 0;

	ret = bf_xpoint_write(chip, out, src, l, r);
	if (ret < 0)
		return ret;

	chip->xpoint[out][src][0] = l;
	chip->xpoint[out][src][1] = r;
	return 1;
}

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
			/* Name the control by its source: "AN1 Playback Volume",
			 * "PB1 Playback Volume"... with a unique index.
			 */
			strscpy(kctl->id.name, bf_sources[src].name,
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
	static const char * const out_names[6] = {
		"AN1/2", "PH3/4", "AS1/2", "ADAT3/4", "ADAT5/6", "ADAT7/8"
	};
	struct snd_kcontrol *kctl;
	int i, err;

	for (i = 0; i < 6; i++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = out_names[i],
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

		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = out_names[i],
			.index = i,
			.info = bf_mute_info,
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

		dev_dbg(&chip->dev->dev, "output %d = %s\n", i, out_names[i]);
	}

	return 0;
}
