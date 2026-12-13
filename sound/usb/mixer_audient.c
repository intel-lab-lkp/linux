// SPDX-License-Identifier: GPL-2.0
/*
 * Audient driver for ALSA
 * Copyright (C) 2026 Christian Ruppert <arc@gmx.li>
 *
 * Supported models: EVO4 (2708:0006), iD14 MkI (2708:0002).
 * The iD14 MkII and other iD models keep the generic driver: their units
 * may differ.
 *
 * EVO4 support is based on the work of Ivan Hazucha for audient-evo-py.
 * https://github.com/vanzaho/audient-evo-py/
 */


#include <asm/byteorder.h>
#include <linux/usb.h>
#include <linux/usb/audio.h>
#include <linux/usb/audio-v2.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/bitops.h>
#include <sound/core.h>
#include <sound/control.h>
#include <sound/tlv.h>

#include "usbaudio.h"
#include "mixer.h"
#include "mixer_quirks.h"
#include "helper.h"
#include "mixer_audient.h"


enum snd_audient_type {
	SND_AUDIENT_TYPE_MONITOR = 0,
	SND_AUDIENT_TYPE_PHANTOM,
	SND_AUDIENT_TYPE_MUTE,
	SND_AUDIENT_TYPE_MUTE_OUT,
	SND_AUDIENT_TYPE_MIXER,
	SND_AUDIENT_TYPE_ID14_MON_VOLUME,
	SND_AUDIENT_TYPE_ID14_MON_CUT,
	SND_AUDIENT_TYPE_ID14_MON_DIM,
	SND_AUDIENT_TYPE_ID14_MON_DIM_LEVEL,
	SND_AUDIENT_TYPE_ID14_MON_MONO,
	SND_AUDIENT_TYPE_ID14_MON_MONO_MODE,
	SND_AUDIENT_TYPE_ID14_MON_POLARITY,
	SND_AUDIENT_TYPE_ID14_MON_TALKBACK,
	SND_AUDIENT_TYPE_ID14_HP_VOLUME,
	SND_AUDIENT_TYPE_ID14_HP_MUTE,
	SND_AUDIENT_TYPE_ID14_ROUTE_MAIN_L,
	SND_AUDIENT_TYPE_ID14_ROUTE_MAIN_R,
	SND_AUDIENT_TYPE_ID14_ROUTE_HP_L,
	SND_AUDIENT_TYPE_ID14_ROUTE_HP_R,
	SND_AUDIENT_TYPE_ID14_IN_BOOST,
	SND_AUDIENT_TYPE_ID14_IN_POLARITY,
	SND_AUDIENT_TYPE_ID14_MON_ID_KEY,
	SND_AUDIENT_TYPE_ID14_MON_TALKBACK_SRC,
	SND_AUDIENT_TYPE_ID14_OPTICAL_MODE,
	SND_AUDIENT_TYPE_ID14_FU12,
	SND_AUDIENT_TYPE_NCTYPES
};

/* Mixer matrix: -128dB (mute) to +6dB */
static const DECLARE_TLV_DB_MINMAX_MUTE(snd_audient_tlv_mixer, -12800, 600);

/*
 * iD14 MkI FU 12, the mixer output level: CN 1-2 Main, 3-4 Cue. GET RANGE
 * works (-127 ... 0 dB, 1 dB steps), but GET CUR returns a reply buffer the
 * device shares with other units, not the FU 12 value. So the generic
 * control shows stale data, and its sticky-GET check passes and then writes
 * that stale value to Main L.
 *
 * The firmware ignores Main L (CN 1) but applies Main R (CN 2), so any Main
 * level other than 0 dB unbalances the main outputs (Cue L and Cue R both
 * work). This control holds Main at 0 dB: a put sends 0 dB to CN 1-2
 * whatever it asks for, and get reports it.
 *
 * It keeps the generic control's name and format: four values, 0 ... 127
 * in 1 dB steps, 127 = 0 dB, 0 = mute (0x8000). It shows the last value the
 * device accepted, and every put sends all four channels.
 */
#define ID14_FU12_MAIN_CHANNELS	2	/* CN 1-2, held at 0 dB */
#define ID14_FU12_MAX		127
#define ID14_FU12_MUTE		0
#define ID14_FU12_HW_MUTE	(-128 * 256)

static const DECLARE_TLV_DB_MINMAX_MUTE(snd_audient_tlv_id14_fu12, -12700, 0);

/* control type flags */
#define SND_AUDIENT_CTYPE_FLAGS_SIGNED		BIT(0)
#define SND_AUDIENT_CTYPE_FLAGS_INIT_HW		BIT(1)
#define SND_AUDIENT_CTYPE_FLAGS_GET_BROKEN	BIT(2)
#define SND_AUDIENT_CTYPE_FLAGS_CACHE		BIT(3)

/* Private control element types for quirky controls */
#define SNDRV_AUDIENT_CTL_ELEM_TYPE_ID14_FU12	(SNDRV_CTL_ELEM_TYPE_LAST + 1)

/*
 * An enumerated control: item i sends values[i]. A get of a device value
 * outside the list returns -EIO; it does not show a wrong item.
 */
struct snd_audient_enum {
	const char *const *texts;
	const u32 *values;
	unsigned int items;
};

#define SND_AUDIENT_ENUM(name, texts_, ...)				\
	static const u32 name##_values[] = { __VA_ARGS__ };		\
	static const struct snd_audient_enum name = {			\
		.texts = texts_,					\
		.values = name##_values,				\
		.items = ARRAY_SIZE(name##_values),			\
	};								\
	static_assert(ARRAY_SIZE(texts_) == ARRAY_SIZE(name##_values))

/*
 * iD14 MkI units. The monitor controller, output routing, headphone level,
 * input options and the mixer sit on extension units and on feature units
 * whose descriptors declare no controls; the generic driver cannot find them.
 */
#define ID14_IT_DIGITAL		0x01	/* input terminal: optical and coaxial */
#define ID14_FU_OUT		0x0a	/* before the outputs: CN 3-4 headphones */
#define ID14_FU_IN		0x0b	/* inputs: CN 1-2 Mic, 3-10 Digi */
#define ID14_FU_MIX		0x0c	/* after the mixer: CN 1-2 Main, 3-4 Cue */
#define ID14_ROUTE		0x33	/* routing XU: CN = destination */
#define ID14_MON		0x36	/* monitor controller XU */

/* Monitor controller selectors */
#define ID14_MON_MONO		0x00
#define ID14_MON_MONO_MODE	0x01
#define ID14_MON_POLARITY	0x03
#define ID14_MON_CUT		0x04
#define ID14_MON_DIM		0x05
#define ID14_MON_DIM_LEVEL	0x06	/* s16, 1/256 dB */
#define ID14_MON_TALKBACK	0x07
#define ID14_MON_TALKBACK_SRC	0x08	/* GET always returns 0 */
#define ID14_MON_ID_KEY		0x10	/* u16: the selector the iD key toggles */
#define ID14_MON_VOLUME		0x12	/* s16, 1/256 dB; the knob also sets it */

#define ID14_IN_BOOST		0x0b	/* s16: 0x0a00 = +10 dB, 0 = off */
#define ID14_IN_POLARITY	0x0d
#define ID14_IT_OPTICAL_MODE	0x00	/* u32: 0 ADAT, 1 S/PDIF */

#define ID14_ROUTE_SOURCE	0x06	/* u8: source of the destination */

/*
 * iD14 volumes: s16 in 1/256 dB, -128 ... 0 dB, in the 1 dB steps of the
 * front panel knob. Control value 0 is -128 dB, 128 is 0 dB. -128 dB is not
 * a mute: on the headphones the level stops falling at a small residual.
 */
static const DECLARE_TLV_DB_SCALE(snd_audient_tlv_id14_vol, -12800, 100, 0);

/* Mono mode: one-speaker sum (Left, Right) or phantom centre */
static const char *const snd_audient_id14_mono_mode_texts[] = {
	"Left", "Centre", "Right",
};
SND_AUDIENT_ENUM(snd_audient_id14_mono_mode,
		 snd_audient_id14_mono_mode_texts, 1, 0, 2);

/*
 * Output routing. Main Mix is 0x14/0x15 on the main outputs and 0x18/0x19
 * on the headphones; DAW Thru on destination n plays DAW n + 1. DAW Thru
 * bypasses the monitor controller (speaker volume, cut and dim), so the
 * main outputs play the USB stream at full scale. The headphone volume and
 * mute still act on every headphone source.
 */
static const char *const snd_audient_id14_route_main_texts[] = {
	"Main Mix", "Cue Mix", "DAW Thru (full scale)",
};
static const char *const snd_audient_id14_route_hp_texts[] = {
	"Main Mix", "Cue Mix", "DAW Thru",
};
SND_AUDIENT_ENUM(snd_audient_id14_route_main_l,
		 snd_audient_id14_route_main_texts, 0x14, 0x10, 0x00);
SND_AUDIENT_ENUM(snd_audient_id14_route_main_r,
		 snd_audient_id14_route_main_texts, 0x15, 0x11, 0x01);
SND_AUDIENT_ENUM(snd_audient_id14_route_hp_l,
		 snd_audient_id14_route_hp_texts, 0x18, 0x10, 0x02);
SND_AUDIENT_ENUM(snd_audient_id14_route_hp_r,
		 snd_audient_id14_route_hp_texts, 0x19, 0x11, 0x03);

/*
 * iD key function: the value is the monitor controller selector the key
 * toggles. ScrollControl (0xffff) toggles nothing: the knob then scrolls
 * through the HID interface.
 */
static const char *const snd_audient_id14_id_key_texts[] = {
	"ScrollControl", "Mono", "Mono + Polarity", "Dim", "Talkback",
};
SND_AUDIENT_ENUM(snd_audient_id14_id_key, snd_audient_id14_id_key_texts,
		 0xffff, ID14_MON_MONO, ID14_MON_POLARITY, ID14_MON_DIM,
		 ID14_MON_TALKBACK);

/* Talkback source: the routing source number of the input; none = 0xff */
static const char *const snd_audient_id14_talkback_texts[] = {
	"None", "Mic 1", "Mic 2", "Digi 1", "Digi 2", "Digi 3", "Digi 4",
	"Digi 5", "Digi 6", "Digi 7", "Digi 8",
};
SND_AUDIENT_ENUM(snd_audient_id14_talkback, snd_audient_id14_talkback_texts,
		 0xff, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13);

static const char *const snd_audient_id14_optical_texts[] = {
	"ADAT", "S/PDIF",
};
SND_AUDIENT_ENUM(snd_audient_id14_optical, snd_audient_id14_optical_texts,
		 0, 1);

/*
 * Write-only: GET stalls or does not report writes. Show the last value
 * written, write the init value at probe, and send every put.
 */
#define ID14_WO	(SND_AUDIENT_CTYPE_FLAGS_CACHE		\
		 | SND_AUDIENT_CTYPE_FLAGS_GET_BROKEN	\
		 | SND_AUDIENT_CTYPE_FLAGS_INIT_HW)

#define ID14_BOOL(unit_, sel_)				\
	{						\
		.type = SNDRV_CTL_ELEM_TYPE_BOOLEAN,	\
		.len = 1,				\
		.min.integer = 0,			\
		.max.integer = 1,			\
		.unit = (unit_),			\
		.sel = (sel_),				\
	}

/* 1 = cut or mute: shown as a switch that is off */
#define ID14_BOOL_INV(unit_, sel_)			\
	{						\
		.type = SNDRV_CTL_ELEM_TYPE_BOOLEAN,	\
		.len = 1,				\
		.min.integer = 1,			\
		.max.integer = 0,			\
		.unit = (unit_),			\
		.sel = (sel_),				\
	}

#define ID14_VOLUME(unit_, sel_)			\
	{						\
		.type = SNDRV_CTL_ELEM_TYPE_INTEGER,	\
		.flags = SND_AUDIENT_CTYPE_FLAGS_SIGNED,	\
		.len = 2,				\
		.min.integer = -128 * 256,		\
		.max.integer = 0,			\
		.res = 256,				\
		.tlv = snd_audient_tlv_id14_vol,	\
		.unit = (unit_),			\
		.sel = (sel_),				\
	}

/*
 * A readable enum. It has no cache entry, so a get always reads the device
 * and never uses init. Write-only enums set .init and .flags without this
 * macro.
 */
#define ID14_ENUM(unit_, sel_, len_, enum_)		\
	{						\
		.type = SNDRV_CTL_ELEM_TYPE_ENUMERATED,	\
		.len = (len_),				\
		.enumeration = &(enum_),		\
		.unit = (unit_),			\
		.sel = (sel_),				\
	}

static const struct snd_audient_ctrl_type {
	snd_ctl_elem_type_t type;
	unsigned long flags;
	size_t len;		/* datatype size, can be 1, 2 or 4 bytes */
	union {
		long integer;
	} min;		/* for booleans holds physical int value for false */
	union {
		long integer;
	} max;		/* for booleans holds physical int value for true */
	u32 init;	/* hardware and cache are initialized to this value */
	unsigned int res;	/* integers: device units per step, 0 = raw value */
	const struct snd_audient_enum *enumeration;
	const unsigned int *tlv;
	u8 unit;
	u8 sel;
} snd_audient_ctypes[SND_AUDIENT_TYPE_NCTYPES] = {
	[SND_AUDIENT_TYPE_MONITOR] = {
		.type = SNDRV_CTL_ELEM_TYPE_INTEGER,
		.len = 2,
		.min.integer = 0,
		.max.integer = 127,
		.unit = 0x38,
		.sel = 0x00,
		/* no TLV here because we can't describe the cross-fader */
	},
	[SND_AUDIENT_TYPE_PHANTOM] = {
		.type = SNDRV_CTL_ELEM_TYPE_BOOLEAN,
		.len = 4,
		.min.integer = 0,
		.max.integer = 1,
		.unit = 0x3A,
		.sel = 0x00,
	},
	[SND_AUDIENT_TYPE_MUTE] = {
		.type = SNDRV_CTL_ELEM_TYPE_BOOLEAN,
		.len = 4,
		.min.integer = 1,
		.max.integer = 0,
		.unit = 0x3A,
		.sel = 0x02,
	},
	[SND_AUDIENT_TYPE_MUTE_OUT] = {
		.type = SNDRV_CTL_ELEM_TYPE_BOOLEAN,
		.len = 4,
		.min.integer = 1,
		.max.integer = 0,
		.unit = 0x3B,
		.sel = 0x01,
	},
	[SND_AUDIENT_TYPE_MIXER] = {
		.type = SNDRV_CTL_ELEM_TYPE_INTEGER,
		.flags = SND_AUDIENT_CTYPE_FLAGS_SIGNED
			 | SND_AUDIENT_CTYPE_FLAGS_CACHE,
		.len = 2,
		.min.integer = -128 * 256,
		.max.integer = 6 * 256,
		.unit = 0x3C,
		.sel = 0x01,
		.tlv = snd_audient_tlv_mixer,
	},
	[SND_AUDIENT_TYPE_ID14_MON_VOLUME] =
		ID14_VOLUME(ID14_MON, ID14_MON_VOLUME),
	[SND_AUDIENT_TYPE_ID14_MON_CUT] =
		ID14_BOOL_INV(ID14_MON, ID14_MON_CUT),
	[SND_AUDIENT_TYPE_ID14_MON_DIM] =
		ID14_BOOL(ID14_MON, ID14_MON_DIM),
	[SND_AUDIENT_TYPE_ID14_MON_DIM_LEVEL] =
		ID14_VOLUME(ID14_MON, ID14_MON_DIM_LEVEL),
	[SND_AUDIENT_TYPE_ID14_MON_MONO] =
		ID14_BOOL(ID14_MON, ID14_MON_MONO),
	[SND_AUDIENT_TYPE_ID14_MON_MONO_MODE] =
		ID14_ENUM(ID14_MON, ID14_MON_MONO_MODE, 1,
			  snd_audient_id14_mono_mode),
	[SND_AUDIENT_TYPE_ID14_MON_POLARITY] =
		ID14_BOOL(ID14_MON, ID14_MON_POLARITY),
	[SND_AUDIENT_TYPE_ID14_MON_TALKBACK] =
		ID14_BOOL(ID14_MON, ID14_MON_TALKBACK),
	[SND_AUDIENT_TYPE_ID14_HP_VOLUME] =
		ID14_VOLUME(ID14_FU_OUT, UAC_FU_VOLUME),
	[SND_AUDIENT_TYPE_ID14_HP_MUTE] =
		ID14_BOOL_INV(ID14_FU_OUT, UAC_FU_MUTE),
	[SND_AUDIENT_TYPE_ID14_ROUTE_MAIN_L] =
		ID14_ENUM(ID14_ROUTE, ID14_ROUTE_SOURCE, 1,
			  snd_audient_id14_route_main_l),
	[SND_AUDIENT_TYPE_ID14_ROUTE_MAIN_R] =
		ID14_ENUM(ID14_ROUTE, ID14_ROUTE_SOURCE, 1,
			  snd_audient_id14_route_main_r),
	[SND_AUDIENT_TYPE_ID14_ROUTE_HP_L] =
		ID14_ENUM(ID14_ROUTE, ID14_ROUTE_SOURCE, 1,
			  snd_audient_id14_route_hp_l),
	[SND_AUDIENT_TYPE_ID14_ROUTE_HP_R] =
		ID14_ENUM(ID14_ROUTE, ID14_ROUTE_SOURCE, 1,
			  snd_audient_id14_route_hp_r),
	/* the documented boost is a fixed +10 dB */
	[SND_AUDIENT_TYPE_ID14_IN_BOOST] = {
		.type = SNDRV_CTL_ELEM_TYPE_BOOLEAN,
		.flags = ID14_WO,
		.len = 2,
		.min.integer = 0,
		.max.integer = 10 * 256,
		.init = 0,
		.unit = ID14_FU_IN,
		.sel = ID14_IN_BOOST,
	},
	[SND_AUDIENT_TYPE_ID14_IN_POLARITY] = {
		.type = SNDRV_CTL_ELEM_TYPE_BOOLEAN,
		.flags = ID14_WO,
		.len = 1,
		.min.integer = 0,
		.max.integer = 1,
		.init = 0,
		.unit = ID14_FU_IN,
		.sel = ID14_IN_POLARITY,
	},
	[SND_AUDIENT_TYPE_ID14_MON_ID_KEY] = {
		.type = SNDRV_CTL_ELEM_TYPE_ENUMERATED,
		.flags = ID14_WO,
		.len = 2,
		.init = 0xffff,		/* ScrollControl */
		.enumeration = &snd_audient_id14_id_key,
		.unit = ID14_MON,
		.sel = ID14_MON_ID_KEY,
	},
	[SND_AUDIENT_TYPE_ID14_MON_TALKBACK_SRC] = {
		.type = SNDRV_CTL_ELEM_TYPE_ENUMERATED,
		.flags = ID14_WO,
		.len = 1,
		.init = 0xff,		/* None */
		.enumeration = &snd_audient_id14_talkback,
		.unit = ID14_MON,
		.sel = ID14_MON_TALKBACK_SRC,
	},
	/* the power-on mode is S/PDIF */
	[SND_AUDIENT_TYPE_ID14_OPTICAL_MODE] = {
		.type = SNDRV_CTL_ELEM_TYPE_ENUMERATED,
		.flags = ID14_WO,
		.len = 4,
		.init = 1,		/* S/PDIF */
		.enumeration = &snd_audient_id14_optical,
		.unit = ID14_IT_DIGITAL,
		.sel = ID14_IT_OPTICAL_MODE,
	},
	[SND_AUDIENT_TYPE_ID14_FU12] = {
		.type = SNDRV_AUDIENT_CTL_ELEM_TYPE_ID14_FU12,
		.flags = SND_AUDIENT_CTYPE_FLAGS_SIGNED
			 | SND_AUDIENT_CTYPE_FLAGS_INIT_HW
			 | SND_AUDIENT_CTYPE_FLAGS_GET_BROKEN
			 | SND_AUDIENT_CTYPE_FLAGS_CACHE,
		.len = 2,
		.min.integer = -127 * 256,
		.max.integer = 0,
		.init = ID14_FU12_HW_MUTE,
		.res = 256,
		.unit = ID14_FU_MIX,
		.sel = UAC_FU_VOLUME,
		.tlv = snd_audient_tlv_id14_fu12,
	},
};


struct snd_audient_ctrl {
	const char *const name;
	enum snd_audient_type type;
	unsigned int channels;
	unsigned int hwchannels;
	unsigned int val_offs;
};

static const struct snd_audient_ctrl snd_audient_evo4_controls[] = {
	{
		.name = "Master Playback Switch",
		.type = SND_AUDIENT_TYPE_MUTE_OUT,
		.channels = 1,
		.hwchannels = 1,
		.val_offs = 0,
	},
	{
		.name = "Mic Playback Switch",
		.type = SND_AUDIENT_TYPE_MUTE,
		.channels = 4,
		.hwchannels = 2,
		.val_offs = 0,
	},
	{
		.name = "Monitor Playback Volume",
		.type = SND_AUDIENT_TYPE_MONITOR,
		.channels = 1,
		.hwchannels = 1,
		.val_offs = 0,
	},
	{
		.name = "Mic 1 Phantom Capture Switch",
		.type = SND_AUDIENT_TYPE_PHANTOM,
		.channels = 1,
		.hwchannels = 1,
		.val_offs = 0,
	},
	{
		.name = "Mic 2 Phantom Capture Switch",
		.type = SND_AUDIENT_TYPE_PHANTOM,
		.channels = 1,
		.hwchannels = 1,
		.val_offs = 1,
	},
	{ 0 }, /* sentinel */
};

static const char *const snd_audient_evo4_matrix[] = {
	"Mic 1 Capture Volume",
	"Mic 2 Capture Volume",
	"Master Left Capture Volume",
	"Master Right Capture Volume",
	"Loopback Left Capture Volume",
	"Loopback Right Capture Volume",
	NULL
};

#define ID14_CTRL(name_, type_, offs_, chans_)		\
	{						\
		.name = (name_),			\
		.type = SND_AUDIENT_TYPE_ID14_##type_,	\
		.channels = (chans_),			\
		.hwchannels = (chans_),			\
		.val_offs = (offs_),			\
	}

static const struct snd_audient_ctrl snd_audient_id14_mk1_controls[] = {
	ID14_CTRL("Monitor Speaker Playback Volume", MON_VOLUME, 0, 1),
	ID14_CTRL("Monitor Speaker Playback Switch", MON_CUT, 0, 1),
	ID14_CTRL("Monitor Dim Playback Switch", MON_DIM, 0, 1),
	ID14_CTRL("Monitor Dim Level Playback Volume", MON_DIM_LEVEL, 0, 1),
	ID14_CTRL("Monitor Mono Playback Switch", MON_MONO, 0, 1),
	ID14_CTRL("Monitor Mono Mode Playback Enum", MON_MONO_MODE, 0, 1),
	ID14_CTRL("Monitor Polarity Invert Playback Switch", MON_POLARITY, 0, 1),
	ID14_CTRL("Monitor Headphone Playback Volume", HP_VOLUME, 3, 2),
	ID14_CTRL("Monitor Headphone Playback Switch", HP_MUTE, 3, 2),
	ID14_CTRL("Talkback Playback Switch", MON_TALKBACK, 0, 1),
	ID14_CTRL("Main Out L Source Playback Enum", ROUTE_MAIN_L, 0, 1),
	ID14_CTRL("Main Out R Source Playback Enum", ROUTE_MAIN_R, 1, 1),
	ID14_CTRL("Headphone L Source Playback Enum", ROUTE_HP_L, 2, 1),
	ID14_CTRL("Headphone R Source Playback Enum", ROUTE_HP_R, 3, 1),
	ID14_CTRL("Mic 1 Boost Capture Switch", IN_BOOST, 1, 1),
	ID14_CTRL("Mic 2 Boost Capture Switch", IN_BOOST, 2, 1),
	ID14_CTRL("Mic 1 Polarity Invert Capture Switch", IN_POLARITY, 1, 1),
	ID14_CTRL("Mic 2 Polarity Invert Capture Switch", IN_POLARITY, 2, 1),
	/* Digi 3-8 refuse polarity (CN 5-10 stall) */
	ID14_CTRL("Digi 1 Polarity Invert Capture Switch", IN_POLARITY, 3, 1),
	ID14_CTRL("Digi 2 Polarity Invert Capture Switch", IN_POLARITY, 4, 1),
	ID14_CTRL("iD Key Function Playback Enum", MON_ID_KEY, 0, 1),
	ID14_CTRL("Talkback Source Capture Enum", MON_TALKBACK_SRC, 0, 1),
	ID14_CTRL("Digital In Mode Capture Enum", OPTICAL_MODE, 0, 1),
	ID14_CTRL("Monitor Mix Playback Volume", FU12, 1, 4),
	{ 0 }, /* sentinel */
};

/*
 * iD14 MkI mixer: unit 60, 14 inputs x 4 outputs, CN = input * 4 + output
 * (outputs Main L, Main R, Cue L, Cue R). Each input has a Main and a Cue
 * pair, so with 2 channels per element, element n starts at CN 2 * n.
 */
#define ID14_MIX(in) "Mix Main " in " Playback Volume",	\
		     "Mix Cue " in " Playback Volume"

static const char *const snd_audient_id14_mk1_matrix[] = {
	ID14_MIX("Mic 1"), ID14_MIX("Mic 2"),
	ID14_MIX("Digi 1"), ID14_MIX("Digi 2"),
	ID14_MIX("Digi 3"), ID14_MIX("Digi 4"),
	ID14_MIX("Digi 5"), ID14_MIX("Digi 6"),
	ID14_MIX("Digi 7"), ID14_MIX("Digi 8"),
	ID14_MIX("DAW 1"), ID14_MIX("DAW 2"),
	ID14_MIX("DAW 3"), ID14_MIX("DAW 4"),
	NULL
};

static const struct audient_devinfo {
	u32 usb_id;
	const struct snd_audient_ctrl *controls;
	const char *const *const matrix_names;
	const unsigned int matrix_channels;
} audient_devinfo[] = {
	{
		.usb_id = USB_ID(USB_AUDIENT_VID, USB_EVO4_PID),
		.controls = snd_audient_evo4_controls,
		.matrix_names = snd_audient_evo4_matrix,
		.matrix_channels = 2,
	},
	{
		.usb_id = USB_ID(USB_AUDIENT_VID, USB_ID14_MK1_PID),
		.controls = snd_audient_id14_mk1_controls,
		.matrix_names = snd_audient_id14_mk1_matrix,
		.matrix_channels = 2,
	},
	{ 0 } /* sentinel */
};


static inline unsigned long snd_audient_kctl_priv(enum snd_audient_type type,
						  u8 valoffs, u8 hwchannels)
{
	unsigned long type_l = type & 0xFF;
	unsigned long valoffs_l = valoffs & 0xFF;
	unsigned long hwchannels_l = hwchannels & 0xFF;

	return (hwchannels_l << 16) | (valoffs_l << 8) | type_l;
}

static __always_inline
const struct snd_audient_ctrl_type *snd_audient_kctl_type(struct snd_kcontrol
							  *kctl)
{
	return &snd_audient_ctypes[kctl->private_value & 0xFF];
}

static __always_inline u16 snd_audient_kctl_cidxoffs(struct snd_kcontrol *kctl)
{
	return (kctl->private_value >> 8) & 0xFF;
}

static __always_inline
u16 snd_audient_kctl_hwchannels(struct snd_kcontrol *kctl)
{
	return (kctl->private_value >> 16) & 0xFF;
}

static inline u16 snd_audient_kctl_channels(struct snd_kcontrol *kctl)
{
	struct usb_mixer_elem_info *info = kctl->private_data;

	return info->channels;
}


#define AUDIENT_REQTYPE_SET (USB_DIR_OUT | USB_TYPE_CLASS \
					 | USB_RECIP_INTERFACE)
#define AUDIENT_REQTYPE_GET (USB_DIR_IN  | USB_TYPE_CLASS \
					 | USB_RECIP_INTERFACE)

#define U8_U8(HI, LO) ((((u16)(HI)) << 8) | ((LO) & 0xFF))

static inline int snd_audient_get_cur(struct usb_mixer_interface *mixer,
			const struct snd_audient_ctrl_type *const ctype,
			const u8 cidx, void *const buf)
{
	struct usb_device *const dev = mixer->chip->dev;
	const u16 value = U8_U8(ctype->sel, cidx);
	const u16 index = U8_U8(ctype->unit,
				mixer->hostif->desc.bInterfaceNumber);

	const int ret = snd_usb_ctl_msg(dev, usb_rcvctrlpipe(dev, 0),
					UAC2_CS_CUR, AUDIENT_REQTYPE_GET,
					value, index, buf, ctype->len);

	if ((ret >= 0) && (ret != ctype->len))
		return -EIO;

	return ret;
}

static inline int snd_audient_set_cur(struct usb_mixer_interface *mixer,
			const struct snd_audient_ctrl_type *const ctype,
			const u8 cidx, void *const buf)
{
	struct usb_device *const dev = mixer->chip->dev;
	const u16 value = U8_U8(ctype->sel, cidx);
	const u16 index = U8_U8(ctype->unit,
				mixer->hostif->desc.bInterfaceNumber);

	const int ret = snd_usb_ctl_msg(dev, usb_sndctrlpipe(dev, 0),
					UAC2_CS_CUR, AUDIENT_REQTYPE_SET,
					value, index, buf, ctype->len);

	if ((ret >= 0) && (ret != ctype->len))
		return -EIO;

	return ret;
}


/*
 * Per-mixer state. The lock serializes the transfers and the cache of the
 * Audient controls, between gets, puts and the resume callback. It is not
 * mixer->lock: a generic put holds mixer->lock while it resumes the device,
 * and the resume calls snd_audient_resume().
 */
struct snd_audient_data {
	struct mutex lock;	/* transfers and cache of the Audient controls */
	bool resume_failed;	/* a write failed in this resume: stop writing */
};

static struct mutex *snd_audient_lock(struct usb_mixer_interface *mixer)
{
	struct snd_audient_data *const data = mixer->private_data;

	return &data->lock;
}

/* called once per resume, before the resume callbacks of the controls */
static int snd_audient_private_resume(struct usb_mixer_interface *mixer)
{
	struct snd_audient_data *const data = mixer->private_data;

	guard(mutex)(&data->lock);
	data->resume_failed = false;

	return 0;
}

static void snd_audient_private_free(struct usb_mixer_interface *mixer)
{
	struct snd_audient_data *const data = mixer->private_data;

	mutex_destroy(&data->lock);
	kfree(data);
	mixer->private_data = NULL;
}

static int snd_audient_raw_get_one(struct usb_mixer_elem_info *const elem,
			const struct snd_audient_ctrl_type *const ctype,
			const unsigned int cidx, u32 *const value)
{
	struct usb_mixer_interface *const mixer = elem->head.mixer;
	int ret;
	__le32 buf = 0;
	s32 val;

	if (cidx >= MAX_CHANNELS)
		return -EINVAL;

	if (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_CACHE) {
		if (test_bit(cidx, elem->cached)) {
			*value = elem->cache_val[cidx];

			return ctype->len;
		} else if (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_GET_BROKEN) {
			/*
			 * GET_BROKEN controls are write-only: an invalid
			 * cache entry does not trigger a GET.
			 */
			return -ENODATA;
		}
	}


	ret = snd_audient_get_cur(mixer, ctype, cidx, &buf);
	if (ret < 0)
		return ret;

	val = le32_to_cpu(buf);

	if (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_SIGNED)
		val = sign_extend32(val, 8 * ctype->len - 1);

	*value = val;

	set_bit(cidx, elem->cached);
	elem->cache_val[cidx] = val;

	return ret;
}

static int snd_audient_raw_set_one(struct usb_mixer_elem_info *const elem,
			const struct snd_audient_ctrl_type *const ctype,
			const unsigned int cidx, const u32 value, bool force)
{
	struct usb_mixer_interface *const mixer = elem->head.mixer;
	int ret;
	u32 val;

	if (cidx >= MAX_CHANNELS)
		return -EINVAL;

	if (force) {
		val = !value;		/* just make it different */
	} else {
		ret = snd_audient_raw_get_one(elem, ctype, cidx, &val);
		if (ret == -ENODATA)	/* GET_BROKEN and not cached yet */
			val = !value;	/* just make it different */
		else if (ret < 0)
			return ret;
	}

	force = force || (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_GET_BROKEN);

	if (force || (val != value)) {
		__le32 buf = cpu_to_le32(value);

		ret = snd_audient_set_cur(mixer, ctype, cidx, &buf);
		if (ret < 0)
			return ret;

		set_bit(cidx, elem->cached);
		elem->cache_val[cidx] = value;
	}

	return val != value;
}


/*
 * With a step size (res), an integer control counts steps from min:
 * 0 ... (max - min) / res. Without one it shows the device value.
 */
static inline long
snd_audient_int_max(const struct snd_audient_ctrl_type *ctype)
{
	return ctype->res ? (ctype->max.integer - ctype->min.integer) / ctype->res
			  : ctype->max.integer;
}

static inline long
snd_audient_int_min(const struct snd_audient_ctrl_type *ctype)
{
	return ctype->res ? 0 : ctype->min.integer;
}

static long snd_audient_int_to_ctl(const struct snd_audient_ctrl_type *ctype,
				   u32 buf)
{
	s32 val = (s32)buf;
	val = clamp(val, ctype->min.integer, ctype->max.integer);
	if (!ctype->res)
		return val;

	/* round a device value between two steps to the nearest one */
	return min(DIV_ROUND_CLOSEST(val - ctype->min.integer, (long)ctype->res),
		   snd_audient_int_max(ctype));
}

static inline u32
snd_audient_int_from_ctl(const struct snd_audient_ctrl_type *ctype, long val)
{
	s32 ret;

	if (ctype->res)
		ret = ctype->min.integer + val * ctype->res;
	else
		ret = val;

	return (u32)ret;
}


/* The item index of a device value, or -EIO if the value is not in the list */
static int snd_audient_enum_item(const struct snd_audient_enum *e, u32 value)
{
	unsigned int item;

	for (item = 0; item < e->items; item++)
		if (e->values[item] == value)
			return item;

	return -EIO;
}

static inline u32
snd_audient_fu12_from_ctl(const struct snd_audient_ctrl_type *ctype, long val)
{
	s32 ret;

	if (val == ID14_FU12_MUTE)
		ret = ID14_FU12_HW_MUTE;
	else
		ret = ctype->min.integer + val * ctype->res;

	return (u32)ret;
}

static inline long
snd_audient_fu12_to_ctl(const struct snd_audient_ctrl_type *ctype, u32 buf)
{
	s32 val = (s32)buf;

	if (val == ID14_FU12_HW_MUTE)
		return ID14_FU12_MUTE;
	else
		return min(DIV_ROUND_CLOSEST(val - ctype->min.integer,
					     (long)ctype->res),
			   snd_audient_int_max(ctype));
}

/* the value the probe writes to channel i, and an unknown one reads */
static u32 snd_audient_init_val(const struct snd_audient_ctrl_type *ctype,
				unsigned int i)
{
	if (ctype->type == SNDRV_AUDIENT_CTL_ELEM_TYPE_ID14_FU12 &&
	    i < ID14_FU12_MAIN_CHANNELS)
		return ctype->max.integer;

	return ctype->init;
}

static int snd_ctl_audient_get(struct snd_kcontrol *kctl,
				       struct snd_ctl_elem_value *ctl_val)
{
	struct usb_mixer_elem_info *const elem = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *const mixer = elem->head.mixer;

	const unsigned int nchan = snd_audient_kctl_channels(kctl);
	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	int i;

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;
	/* serializes the transfers and the cache, also between gets */
	guard(mutex)(snd_audient_lock(mixer));

	for (i = 0; i < nchan; i++) {
		u32 buf = 0;
		long ret;

		/* channels the device does not have are not read */
		if (i < hwchan) {
			ret = snd_audient_raw_get_one(elem, ctype, base + i,
						      &buf);
			if (ret == -ENODATA)	/* unknown write-only value */
				buf = snd_audient_init_val(ctype, i);
			else if (ret < 0)
				return ret;
		}

		switch (ctype->type) {
		case SNDRV_CTL_ELEM_TYPE_BOOLEAN:
			if (i >= hwchan)
				ctl_val->value.integer.value[i] = 0;
			else if (buf == ctype->min.integer)
				ctl_val->value.integer.value[i] = false;
			else
				ctl_val->value.integer.value[i] = true;
			break;
		case SNDRV_CTL_ELEM_TYPE_INTEGER:
			if (i >= hwchan)
				ctl_val->value.integer.value[i] =
					snd_audient_int_min(ctype);
			else
				ctl_val->value.integer.value[i] =
					snd_audient_int_to_ctl(ctype, buf);
			break;
		case SNDRV_CTL_ELEM_TYPE_ENUMERATED:
			if (i >= hwchan) {
				ctl_val->value.enumerated.item[i] = 0;
			} else {
				ret = snd_audient_enum_item(ctype->enumeration,
							    buf);
				if (ret < 0)
					return ret;

				ctl_val->value.enumerated.item[i] = ret;
			}
			break;
		case SNDRV_AUDIENT_CTL_ELEM_TYPE_ID14_FU12:
			ctl_val->value.integer.value[i] =
					snd_audient_fu12_to_ctl(ctype, buf);
			break;
		}
	}

	return 0;
}

static int snd_ctl_audient_set(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_value *ctl_val)
{
	struct usb_mixer_elem_info *const elem = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *const mixer = elem->head.mixer;

	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	typeof(ctl_val->value) *const v = &ctl_val->value;
	const struct snd_audient_enum *const e = ctype->enumeration;

	int changed = 0;
	int i;


	for (i = 0; i < hwchan; i++) {
		switch (ctype->type) {
		case SNDRV_CTL_ELEM_TYPE_INTEGER:
			if (v->integer.value[i] < snd_audient_int_min(ctype) ||
			    v->integer.value[i] > snd_audient_int_max(ctype))
				return -EINVAL;
			break;
		case SNDRV_CTL_ELEM_TYPE_ENUMERATED:
			if (v->enumerated.item[i] >= e->items)
				return -EINVAL;
			break;
		case SNDRV_AUDIENT_CTL_ELEM_TYPE_ID14_FU12:
			if (v->integer.value[i] < 0
			    || v->integer.value[i] > ID14_FU12_MAX)
				return -EINVAL;
			break;
		}
	}

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;
	/* serializes the transfers and the cache, also between gets */
	guard(mutex)(snd_audient_lock(mixer));

	for (i = 0; i < hwchan; i++) {
		u32 val;
		int ret;

		switch (ctype->type) {
		case SNDRV_CTL_ELEM_TYPE_BOOLEAN:
			val = v->integer.value[i] ? ctype->max.integer
						  : ctype->min.integer;
			break;
		case SNDRV_CTL_ELEM_TYPE_INTEGER:
			val = snd_audient_int_from_ctl(ctype,
						       v->integer.value[i]);
			break;
		case SNDRV_CTL_ELEM_TYPE_ENUMERATED:
			val = e->values[v->enumerated.item[i]];
			break;
		case SNDRV_AUDIENT_CTL_ELEM_TYPE_ID14_FU12:
			if (i < ID14_FU12_MAIN_CHANNELS) {
				val = ctype->max.integer;
			} else {
				val = snd_audient_fu12_from_ctl(ctype,
							v->integer.value[i]);
			}
			break;
		default:
			return -EINVAL;
		}

		ret = snd_audient_raw_set_one(elem, ctype, base + i, val,
					      false);
		if (ret < 0)
			return ret;

		if (ret)
			changed = 1;
	}

	return changed;
}

static int snd_ctl_audient_info(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_info *uinfo)
{
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);

	uinfo->type = ctype->type;
	uinfo->count = snd_audient_kctl_channels(kctl);

	switch (ctype->type) {
	case SNDRV_CTL_ELEM_TYPE_BOOLEAN:
		uinfo->value.integer.min = 0;
		uinfo->value.integer.max = 1;
		break;
	case SNDRV_CTL_ELEM_TYPE_INTEGER:
		uinfo->value.integer.min = snd_audient_int_min(ctype);
		uinfo->value.integer.max = snd_audient_int_max(ctype);
		break;
	case SNDRV_CTL_ELEM_TYPE_ENUMERATED:
		return snd_ctl_enum_info(uinfo,
					 snd_audient_kctl_channels(kctl),
					 ctype->enumeration->items,
					 ctype->enumeration->texts);
	case SNDRV_AUDIENT_CTL_ELEM_TYPE_ID14_FU12:
		uinfo->value.integer.min = 0;
		uinfo->value.integer.max = ID14_FU12_MAX;
		uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
		break;
	}

	return 0;
}

/*
 * After a reset-resume the device may have lost its state. Send each
 * cached value again, as the generic driver does for its controls, so
 * that the device and the cache agree. After the first failed write in a
 * resume, send nothing more: each write can wait for the USB timeout.
 * Drop the cached value of each channel not written: a readable channel
 * then reads the device on the next get, and a write-only channel
 * returns its init value. Runs on every resume, runtime resume included.
 * Errors do not fail the resume.
 */
static int snd_audient_resume(struct usb_mixer_elem_list *list)
{
	struct usb_mixer_elem_info *const elem = mixer_elem_list_to_info(list);
	struct snd_kcontrol *const kctl = list->kctl;
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);
	struct snd_audient_data *const data = list->mixer->private_data;
	unsigned int i;

	if (!(ctype->flags & SND_AUDIENT_CTYPE_FLAGS_CACHE))
		return 0;

	/*
	 * A get or put can pass its PM reference while the device resumes:
	 * snd_usb_autoresume() does not wait if the device is already active.
	 */
	guard(mutex)(snd_audient_lock(list->mixer));

	for (i = 0; i < hwchan; i++) {
		const unsigned int cidx = base + i;

		if (cidx >= MAX_CHANNELS || !test_bit(cidx, elem->cached))
			continue;

		if (data->resume_failed ||
		    snd_audient_raw_set_one(elem, ctype, cidx,
					    elem->cache_val[cidx], true) < 0) {
			data->resume_failed = true;
			clear_bit(cidx, elem->cached);
		}
	}

	return 0;
}

static int snd_audient_add_ctrl(struct usb_mixer_interface *mixer,
			    const struct snd_audient_ctrl *ctrl)
{
	const struct snd_audient_ctrl_type *ctype
					= &snd_audient_ctypes[ctrl->type];
	struct snd_kcontrol_new knew = { 0 };
	struct snd_kcontrol *kctl;
	struct usb_mixer_elem_info *elem;

	int ret;

	knew.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	knew.name = ctrl->name;
	knew.info = snd_ctl_audient_info;
	knew.private_value = snd_audient_kctl_priv(ctrl->type, ctrl->val_offs,
						   ctrl->hwchannels);
	knew.tlv.p = ctype->tlv;
	knew.access = SNDRV_CTL_ELEM_ACCESS_READWRITE
			| ((ctype->flags & SND_AUDIENT_CTYPE_FLAGS_CACHE)
			   ? 0
			   : SNDRV_CTL_ELEM_ACCESS_VOLATILE)
			| (ctype->tlv ? SNDRV_CTL_ELEM_ACCESS_TLV_READ : 0);

	knew.get = snd_ctl_audient_get;
	knew.put = snd_ctl_audient_set;

	elem = kzalloc_obj(*elem);
	if (!elem)
		return -ENOMEM;

	elem->head.mixer = mixer;
	elem->channels = ctrl->channels;
	elem->head.id = ctype->unit;
	elem->head.resume = snd_audient_resume;
	elem->control = ctype->sel;
	elem->get_cur_broken = (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_CACHE)
			&& (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_GET_BROKEN);

	/*
	 * A failed probe transfer must not fail the card: warn and keep the
	 * control.
	 * We don't initialize the cache: This will be done implicitly when
	 * the control is first successfully accessed.
	 */
	if (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_INIT_HW) {
		int i;

		for (i = 0; i < ctrl->hwchannels; i++) {
			ret = snd_audient_raw_set_one(elem, ctype,
						      ctrl->val_offs + i,
						      snd_audient_init_val(ctype, i),
						      true);
			if (ret < 0)
				usb_audio_warn(mixer->chip,
					       "%s: cannot set channel %d (%d)\n",
					       ctrl->name, i, ret);
		}
	}

	kctl = snd_ctl_new1(&knew, elem);
	if (!kctl) {
		ret = -ENOMEM;
		goto free_elem;
	}

	kctl->private_free = snd_usb_mixer_elem_free;

	return snd_usb_mixer_add_control(&elem->head, kctl);

free_elem:
	kfree(elem);

	return ret;
}


/* called from mixer_quirks.c */
int snd_audient_controls_create(struct usb_mixer_interface *mixer)
{
	const struct audient_devinfo *info;
	const struct snd_audient_ctrl *ctrl;
	struct snd_audient_data *data;

	int i;

	for (info = audient_devinfo; info->controls; info++)
		if (info->usb_id == mixer->chip->usb_id)
			break;

	if (!info->controls)
		return -ENODEV;

	data = kzalloc_obj(*data);
	if (!data)
		return -ENOMEM;

	mutex_init(&data->lock);
	mixer->private_data = data;
	mixer->private_free = snd_audient_private_free;
	mixer->private_resume = snd_audient_private_resume;

	for (ctrl = info->controls; ctrl->name; ctrl++) {
		const int ret = snd_audient_add_ctrl(mixer, ctrl);

		if (ret < 0)
			return ret;
	}

	if (info->matrix_names) {
		for (i = 0; info->matrix_names[i]; i++) {
			const struct snd_audient_ctrl c = {
				.name = info->matrix_names[i],
				.type = SND_AUDIENT_TYPE_MIXER,
				.channels = info->matrix_channels,
				.hwchannels = info->matrix_channels,
				.val_offs = i * info->matrix_channels,
			};

			const int ret = snd_audient_add_ctrl(mixer, &c);

			if (ret < 0)
				return ret;
		}
	}

	return 0;
}
