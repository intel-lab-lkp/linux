// SPDX-License-Identifier: GPL-2.0
/*
 * Audient iD mixer controls
 *
 * Supported models:
 * - iD14 MkI (2708:0002)
 *
 * Other Audient iD models keep the generic driver. Their units may differ,
 * and this code does not cover them. As in mixer_scarlett2.c, a later
 * model can add its own control tables to this file. Unit IDs, tables and
 * functions named id14_* are for the iD14 MkI only. The id_* helpers take
 * a table.
 *
 * The iD14 MkI (2708:0002) has its monitor controller, output routing,
 * headphone level, input options and a 14 x 4 mixer on Audient extension
 * units and on feature units whose descriptors declare no controls. The
 * generic driver cannot discover these. This file adds them.
 *
 * The protocol comes from Audient's iD application (version 4.4.5 for
 * macOS). USB captures of the application confirmed it.
 *
 * The controls read the device on every get: the front panel changes
 * several of them.
 *
 * Get and put need no lock of their own: the control core runs put with
 * card->controls_rwsem held for writing and get with it held for reading.
 */

#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/usb/audio.h>
#include <linux/usb/audio-v2.h>
#include <sound/control.h>
#include <sound/tlv.h>

#include "usbaudio.h"
#include "mixer.h"
#include "helper.h"
#include "mixer_audient_id.h"

/* Unit IDs */
#define ID14_FU_OUT		0x0a	/* feature unit before the outputs */
#define ID14_ROUTE		0x33	/* routing XU: CN = destination */
#define ID14_MON		0x36	/* monitor controller XU */
#define ID14_MIXER		0x3c	/* mixer unit: 14 inputs x 4 outputs */

/* Control selectors */
#define ID14_ROUTE_SOURCE	0x06	/* u8: source of the destination */
#define ID14_MON_MONO		0x00
#define ID14_MON_MONO_MODE	0x01
#define ID14_MON_POLARITY	0x03
#define ID14_MON_CUT		0x04
#define ID14_MON_DIM		0x05
#define ID14_MON_DIM_LEVEL	0x06	/* s16, 1/256 dB */
#define ID14_MON_TALKBACK	0x07
#define ID14_MON_VOLUME		0x12	/* s16, 1/256 dB; the knob also sets it */

/*
 * Volumes are the device's s16 in 1/256 dB; the knob and the iD application
 * use 1 dB steps. The controls show the steps: 0 (-128 dB, mute) ... 128 (0 dB).
 */
#define ID_DB(db)		((db) * 256)
#define ID_DB_MIN		ID_DB(-128)	/* 0x8000: mute */
#define ID_VOL_MAX		128		/* control value for 0 dB */

enum id_kind {
	ID_BOOL,	/* u8: 1 = on */
	ID_BOOL_INV,	/* u8: 1 = cut or mute, shown as a switch that is off */
	ID_VOL,		/* s16 in 1/256 dB; control value 0 ... ID_VOL_MAX, 1 dB steps */
	ID_ENUM,	/* item list with device values (struct id_enum) */
};

struct id_enum {
	const char *const *texts;
	const u32 *values;
	unsigned int items;
	u8 len;		/* bytes on the wire */
};

struct id_ctl {
	const char *name;
	enum id_kind kind;
	u8 unit;
	u8 cs;
	u8 cn;		/* first channel number */
	u8 channels;
	const struct id_enum *e;
};

/*
 * The texts have one item more than the values. A put cannot select the last
 * item, "Other": it shows a device value outside the list.
 */
#define ID_ENUM_TEXTS(name, texts_, len_, ...)					\
	static const u32 name##_values[] = { __VA_ARGS__ };			\
	static const struct id_enum name = {					\
		.texts = texts_, .values = name##_values,			\
		.items = ARRAY_SIZE(name##_values), .len = len_,		\
	}
#define ID_ENUM_DEF(name, len_, ...)						\
	ID_ENUM_TEXTS(name, name##_texts, len_, __VA_ARGS__);			\
	static_assert(ARRAY_SIZE(name##_texts) == ARRAY_SIZE(name##_values) + 1)

/* Mono mode: one-speaker sum (Left, Right) or phantom centre. */
static const char *const id14_mono_mode_texts[] = { "Left", "Centre", "Right", "Other" };

ID_ENUM_DEF(id14_mono_mode, 1, 1, 0, 2);

/*
 * Routing sources for each destination. DAW Thru plays the USB stream
 * directly and bypasses the volume knob: full scale. Main Mix is 0x14/0x15
 * on the main outputs and 0x18/0x19 on the headphones.
 */
static const char *const id14_route_texts[] = {
	"Main Mix", "Cue Mix", "DAW Thru (full scale)", "Other",
};

ID_ENUM_TEXTS(id14_route_ml, id14_route_texts, 1, 0x14, 0x10, 0x00);
ID_ENUM_TEXTS(id14_route_mr, id14_route_texts, 1, 0x15, 0x11, 0x01);
ID_ENUM_TEXTS(id14_route_hl, id14_route_texts, 1, 0x18, 0x10, 0x02);
ID_ENUM_TEXTS(id14_route_hr, id14_route_texts, 1, 0x19, 0x11, 0x03);
static_assert(ARRAY_SIZE(id14_route_texts) == ARRAY_SIZE(id14_route_ml_values) + 1);

static const struct id_ctl id14_mk1_ctls[] = {
	{ .name = "Monitor Speaker Playback Volume", .kind = ID_VOL, .unit = ID14_MON,
	  .cs = ID14_MON_VOLUME, .channels = 1 },
	{ .name = "Monitor Speaker Playback Switch", .kind = ID_BOOL_INV, .unit = ID14_MON,
	  .cs = ID14_MON_CUT, .channels = 1 },
	{ .name = "Monitor Dim Playback Switch", .kind = ID_BOOL, .unit = ID14_MON,
	  .cs = ID14_MON_DIM, .channels = 1 },
	{ .name = "Monitor Dim Level Playback Volume", .kind = ID_VOL, .unit = ID14_MON,
	  .cs = ID14_MON_DIM_LEVEL, .channels = 1 },
	{ .name = "Monitor Mono Playback Switch", .kind = ID_BOOL, .unit = ID14_MON,
	  .cs = ID14_MON_MONO, .channels = 1 },
	{ .name = "Monitor Mono Mode Playback Enum", .kind = ID_ENUM, .unit = ID14_MON,
	  .cs = ID14_MON_MONO_MODE, .channels = 1, .e = &id14_mono_mode },
	{ .name = "Monitor Polarity Invert Playback Switch", .kind = ID_BOOL, .unit = ID14_MON,
	  .cs = ID14_MON_POLARITY, .channels = 1 },
	/* The descriptor declares no controls on FU 10; the headphones are CN 3-4. */
	{ .name = "Monitor Headphone Playback Volume", .kind = ID_VOL, .unit = ID14_FU_OUT,
	  .cs = UAC_FU_VOLUME, .cn = 3, .channels = 2 },
	{ .name = "Monitor Headphone Playback Switch", .kind = ID_BOOL_INV, .unit = ID14_FU_OUT,
	  .cs = UAC_FU_MUTE, .cn = 3, .channels = 2 },
	{ .name = "Talkback Playback Switch", .kind = ID_BOOL, .unit = ID14_MON,
	  .cs = ID14_MON_TALKBACK, .channels = 1 },
	{ .name = "Main Out L Source Playback Enum", .kind = ID_ENUM, .unit = ID14_ROUTE,
	  .cs = ID14_ROUTE_SOURCE, .cn = 0, .channels = 1, .e = &id14_route_ml },
	{ .name = "Main Out R Source Playback Enum", .kind = ID_ENUM, .unit = ID14_ROUTE,
	  .cs = ID14_ROUTE_SOURCE, .cn = 1, .channels = 1, .e = &id14_route_mr },
	{ .name = "Headphone L Source Playback Enum", .kind = ID_ENUM, .unit = ID14_ROUTE,
	  .cs = ID14_ROUTE_SOURCE, .cn = 2, .channels = 1, .e = &id14_route_hl },
	{ .name = "Headphone R Source Playback Enum", .kind = ID_ENUM, .unit = ID14_ROUTE,
	  .cs = ID14_ROUTE_SOURCE, .cn = 3, .channels = 1, .e = &id14_route_hr },
	{ }
};

/* Per-control state; the usb_mixer_elem_list must come first (snd_usb_mixer_elem_free). */
struct id_elem {
	struct usb_mixer_elem_list list;
	const struct id_ctl *ctl;
};

/* 0 = -128 dB (mute), 1 dB per step: ID_VOL_MAX = 0 dB. */
static const DECLARE_TLV_DB_SCALE(id_vol_tlv, -12800, 100, 1);

static int id_xfer(struct usb_mixer_interface *mixer, bool set,
		   u8 unit, u8 cs, u8 cn, void *buf, int len)
{
	struct snd_usb_audio *chip = mixer->chip;
	struct usb_device *dev = chip->dev;
	int err;

	CLASS(snd_usb_lock, pm)(chip);
	if (pm.err < 0)
		return pm.err;
	err = snd_usb_ctl_msg(dev,
			      set ? usb_sndctrlpipe(dev, 0) : usb_rcvctrlpipe(dev, 0),
			      UAC2_CS_CUR,
			      USB_TYPE_CLASS | USB_RECIP_INTERFACE |
			      (set ? USB_DIR_OUT : USB_DIR_IN),
			      cs << 8 | cn, unit << 8 | mixer->hostif->desc.bInterfaceNumber,
			      buf, len);
	if (err < 0)
		return err;
	return err == len ? 0 : -EIO;	/* a short transfer is not a value */
}

static int id_len(const struct id_ctl *c)
{
	switch (c->kind) {
	case ID_ENUM:
		return c->e->len;
	case ID_VOL:
		return 2;
	default:
		return 1;
	}
}

static bool id_valid(const struct id_ctl *c, long val)
{
	switch (c->kind) {
	case ID_BOOL:
	case ID_BOOL_INV:
		return val == 0 || val == 1;
	case ID_VOL:
		return val >= 0 && val <= ID_VOL_MAX;
	case ID_ENUM:
		return val >= 0 && val < c->e->items;	/* never "Other" */
	}
	return false;
}

/* Read channel i. An item outside the list reads as the extra last item. */
static int id_read(struct usb_mixer_interface *mixer, const struct id_ctl *c,
		   unsigned int i, long *val)
{
	u8 buf[4] = { 0 };
	unsigned int item;
	s16 raw;
	u32 dev;
	int err;

	err = id_xfer(mixer, false, c->unit, c->cs, c->cn + i, buf, id_len(c));
	if (err < 0)
		return err;
	raw = get_unaligned_le16(buf);

	switch (c->kind) {
	case ID_BOOL:
		*val = !!buf[0];
		break;
	case ID_BOOL_INV:
		*val = !buf[0];
		break;
	case ID_VOL:
		/* the knob moves in whole dB; round anything else to the nearest step */
		*val = clamp_t(long, DIV_ROUND_CLOSEST(raw, ID_DB(1)) + ID_VOL_MAX,
			       0, ID_VOL_MAX);
		break;
	case ID_ENUM:
		dev = get_unaligned_le32(buf);
		for (item = 0; item < c->e->items; item++)
			if (c->e->values[item] == dev)
				break;
		*val = item;	/* c->e->items: "Other" */
		break;
	}
	return 0;
}

static int id_write(struct usb_mixer_interface *mixer, const struct id_ctl *c,
		    unsigned int i, long val)
{
	u8 buf[4] = { 0 };

	switch (c->kind) {
	case ID_BOOL:
		buf[0] = val;
		break;
	case ID_BOOL_INV:
		buf[0] = !val;
		break;
	case ID_VOL:
		put_unaligned_le16(ID_DB(val - ID_VOL_MAX), buf);
		break;
	case ID_ENUM:
		put_unaligned_le32(c->e->values[val], buf);
		break;
	}
	return id_xfer(mixer, true, c->unit, c->cs, c->cn + i, buf, id_len(c));
}

static int id_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *uinfo)
{
	struct id_elem *e = snd_kcontrol_chip(kctl);
	const struct id_ctl *c = e->ctl;

	switch (c->kind) {
	case ID_ENUM:
		return snd_ctl_enum_info(uinfo, c->channels, c->e->items + 1, c->e->texts);
	case ID_VOL:
		uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
		uinfo->value.integer.min = 0;
		uinfo->value.integer.max = ID_VOL_MAX;
		break;
	default:
		uinfo->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
		uinfo->value.integer.min = 0;
		uinfo->value.integer.max = 1;
		break;
	}
	uinfo->count = c->channels;
	return 0;
}

static void id_set_value(const struct id_ctl *c, struct snd_ctl_elem_value *v,
			 unsigned int i, long val)
{
	if (c->kind == ID_ENUM)
		v->value.enumerated.item[i] = val;
	else
		v->value.integer.value[i] = val;
}

static long id_get_value(const struct id_ctl *c, const struct snd_ctl_elem_value *v,
			 unsigned int i)
{
	return c->kind == ID_ENUM ? v->value.enumerated.item[i] : v->value.integer.value[i];
}

static int id_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *v)
{
	struct id_elem *e = snd_kcontrol_chip(kctl);
	const struct id_ctl *c = e->ctl;
	unsigned int i;
	long val;
	int err;

	for (i = 0; i < c->channels; i++) {
		err = id_read(e->list.mixer, c, i, &val);
		if (err < 0)
			return err;
		id_set_value(c, v, i, val);
	}
	return 0;
}

static int id_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *v)
{
	struct id_elem *e = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *mixer = e->list.mixer;
	const struct id_ctl *c = e->ctl;
	unsigned int i;
	long cur, val;
	int err, changed = 0;

	for (i = 0; i < c->channels; i++)
		if (!id_valid(c, id_get_value(c, v, i)))
			return -EINVAL;

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;

	for (i = 0; i < c->channels; i++) {
		val = id_get_value(c, v, i);
		err = id_read(mixer, c, i, &cur);
		if (err < 0)
			return err;
		if (cur == val)
			continue;
		changed = 1;
		err = id_write(mixer, c, i, val);
		if (err < 0)
			return err;
	}
	return changed;
}

static int id_add_ctl(struct usb_mixer_interface *mixer, const struct id_ctl *c)
{
	struct snd_kcontrol_new knew = {
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = c->name,
		/* The front panel changes values: user space must not cache them. */
		.access = SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = id_info,
		.get = id_get,
		.put = id_put,
	};
	struct snd_kcontrol *kctl;
	struct id_elem *e;

	if (c->kind == ID_VOL) {
		knew.access |= SNDRV_CTL_ELEM_ACCESS_TLV_READ;
		knew.tlv.p = id_vol_tlv;
	}

	e = kzalloc_obj(*e);
	if (!e)
		return -ENOMEM;
	e->list.mixer = mixer;
	e->list.id = c->unit;
	e->ctl = c;

	kctl = snd_ctl_new1(&knew, e);
	if (!kctl) {
		kfree(e);
		return -ENOMEM;
	}
	kctl->private_free = snd_usb_mixer_elem_free;
	return snd_usb_mixer_add_list(&e->list, kctl, false, true);
}

/*
 * iD14 MkI mixer crosspoints: CS 1, CN = input * 4 + output, s16 in
 * 1/256 dB. The control value is the raw s16, -128 dB (mute) ... +6 dB;
 * the iD application's pan law needs the fine steps. GET CUR works; no
 * probe writes.
 */
#define ID14_MIX_OUTPUTS	4
#define ID14_MIX_MAX		ID_DB(6)

static const char *const id14_mix_inputs[] = {
	"Mic 1", "Mic 2",
	"Digi 1", "Digi 2", "Digi 3", "Digi 4", "Digi 5", "Digi 6", "Digi 7", "Digi 8",
	"DAW 1", "DAW 2", "DAW 3", "DAW 4",
};

static const char *const id14_mix_outputs[ID14_MIX_OUTPUTS] = {
	"Main L", "Main R", "Cue L", "Cue R",
};

static const DECLARE_TLV_DB_MINMAX_MUTE(id14_mix_tlv, -12800, 600);

static int id14_mix_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = ID_DB_MIN;
	uinfo->value.integer.max = ID14_MIX_MAX;
	return 0;
}

struct id14_mix {
	struct usb_mixer_elem_list list;	/* first: snd_usb_mixer_elem_free */
	u8 cn;
};

static int id14_mix_read(struct id14_mix *m, long *val)
{
	u8 buf[2];
	int err;

	err = id_xfer(m->list.mixer, false, ID14_MIXER, UAC2_MU_MIXER, m->cn, buf, sizeof(buf));
	if (err < 0)
		return err;
	*val = clamp_t(long, (s16)get_unaligned_le16(buf), ID_DB_MIN, ID14_MIX_MAX);
	return 0;
}

static int id14_mix_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *v)
{
	struct id14_mix *m = snd_kcontrol_chip(kctl);
	long val;
	int err;

	err = id14_mix_read(m, &val);
	if (err < 0)
		return err;
	v->value.integer.value[0] = val;
	return 0;
}

static int id14_mix_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *v)
{
	struct id14_mix *m = snd_kcontrol_chip(kctl);
	long cur, val = v->value.integer.value[0];
	u8 buf[2];
	int err;

	if (val < ID_DB_MIN || val > ID14_MIX_MAX)
		return -EINVAL;
	CLASS(snd_usb_lock, pm)(m->list.mixer->chip);
	if (pm.err < 0)
		return pm.err;
	err = id14_mix_read(m, &cur);
	if (err < 0 || cur == val)
		return err;
	put_unaligned_le16(val, buf);
	err = id_xfer(m->list.mixer, true, ID14_MIXER, UAC2_MU_MIXER, m->cn, buf, sizeof(buf));
	return err < 0 ? err : 1;
}

static int id14_mix_add_ctl(struct usb_mixer_interface *mixer, unsigned int in,
			    unsigned int out)
{
	struct snd_kcontrol_new knew = {
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE |
			  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
		.info = id14_mix_info,
		.get = id14_mix_get,
		.put = id14_mix_put,
		.tlv.p = id14_mix_tlv,
	};
	struct snd_kcontrol *kctl;
	struct id14_mix *m;

	m = kzalloc_obj(*m);
	if (!m)
		return -ENOMEM;
	m->list.mixer = mixer;
	m->list.id = ID14_MIXER;
	m->cn = in * ID14_MIX_OUTPUTS + out;

	kctl = snd_ctl_new1(&knew, m);
	if (!kctl) {
		kfree(m);
		return -ENOMEM;
	}
	snprintf(kctl->id.name, sizeof(kctl->id.name), "Mix %s %s Playback Volume",
		 id14_mix_outputs[out], id14_mix_inputs[in]);
	kctl->private_free = snd_usb_mixer_elem_free;
	return snd_usb_mixer_add_list(&m->list, kctl, false, true);
}

/* called from mixer_quirks.c */
int snd_audient_id14_mk1_controls_create(struct usb_mixer_interface *mixer)
{
	const struct id_ctl *c;
	unsigned int in, out;
	int err;

	for (c = id14_mk1_ctls; c->name; c++) {
		err = id_add_ctl(mixer, c);
		if (err < 0)
			return err;
	}
	for (in = 0; in < ARRAY_SIZE(id14_mix_inputs); in++) {
		for (out = 0; out < ID14_MIX_OUTPUTS; out++) {
			err = id14_mix_add_ctl(mixer, in, out);
			if (err < 0)
				return err;
		}
	}
	return 0;
}
