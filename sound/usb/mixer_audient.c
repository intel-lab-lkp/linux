// SPDX-License-Identifier: GPL-2.0
/*
 * Audient driver for ALSA
 * Copyright (C) 2026 Christian Ruppert <arc@gmx.li>
 *
 * EVO4 support is based on the work of Ivan Hazucha for audient-evo-py.
 * https://github.com/vanzaho/audient-evo-py/
 */


#include <asm/byteorder.h>
#include <linux/usb.h>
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
	SND_AUDIENT_TYPE_NCTYPES
};

/* Mixer matrix: -128dB (mute) to +6dB */
static const DECLARE_TLV_DB_MINMAX_MUTE(snd_audient_tlv_mixer, -12800, 600);

#define SND_AUDIENT_CTYPE_FLAGS_SIGNED		BIT(0)
#define SND_AUDIENT_CTYPE_FLAGS_INIT_HW		BIT(1)
#define SND_AUDIENT_CTYPE_FLAGS_GET_BROKEN	BIT(2)
#define SND_AUDIENT_CTYPE_FLAGS_CACHE		BIT(3)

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
	unsigned int res;	/* integers: device units per control step, 0 = 1 */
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


static int snd_ctl_audient_boolean_get(struct snd_kcontrol *kctl,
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
	guard(mutex)(&mixer->lock);

	for (i = 0; i < hwchan; i++) {
		u32 buf;
		int ret;

		ret = snd_audient_raw_get_one(elem, ctype, base + i, &buf);
		if (ret == -ENODATA)	/* unknown write-only value: off */
			buf = ctype->min.integer;
		else if (ret < 0)
			return ret;

		ctl_val->value.integer.value[i] = (buf == ctype->min.integer)
						  ? false : true;
	}

	for (; i < nchan; i++)
		ctl_val->value.integer.value[i] = 0;

	return 0;
}

static int snd_ctl_audient_boolean_set(struct snd_kcontrol *kctl,
				       struct snd_ctl_elem_value *ctl_val)
{
	struct usb_mixer_elem_info *const elem = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *const mixer = elem->head.mixer;

	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	int changed = 0;
	int i;

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;
	/* serializes the transfers and the cache, also between gets */
	guard(mutex)(&mixer->lock);

	for (i = 0; i < hwchan; i++) {
		u32 buf = ctl_val->value.integer.value[i] ? ctype->max.integer
							  : ctype->min.integer;
		int ret;

		ret = snd_audient_raw_set_one(elem, ctype, base + i, buf,
					      false);
		if (ret < 0)
			return ret;

		if (ret)
			changed = 1;
	}

	return changed;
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
				   long val)
{
	val = clamp(val, ctype->min.integer, ctype->max.integer);
	if (!ctype->res)
		return val;

	/* round a device value between two steps to the nearest one */
	return min(DIV_ROUND_CLOSEST(val - ctype->min.integer, (long)ctype->res),
		   snd_audient_int_max(ctype));
}

static inline long
snd_audient_int_from_ctl(const struct snd_audient_ctrl_type *ctype, long val)
{
	return ctype->res ? ctype->min.integer + val * ctype->res : val;
}

static int snd_ctl_audient_integer_get(struct snd_kcontrol *kctl,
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
	guard(mutex)(&mixer->lock);

	for (i = 0; i < hwchan; i++) {
		s32 val;
		int ret;

		ret = snd_audient_raw_get_one(elem, ctype, base + i, &val);
		if (ret == -ENODATA)	/* unknown write-only value: minimum */
			val = ctype->min.integer;
		else if (ret < 0)
			return ret;

		ctl_val->value.integer.value[i] =
			snd_audient_int_to_ctl(ctype, val);
	}

	for (; i < nchan; i++)
		ctl_val->value.integer.value[i] = snd_audient_int_min(ctype);

	return 0;
}

static int snd_ctl_audient_integer_set(struct snd_kcontrol *kctl,
				   struct snd_ctl_elem_value *ctl_val)
{
	struct usb_mixer_elem_info *const elem = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *mixer = elem->head.mixer;

	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	int changed = 0;
	int i;

	for (i = 0; i < hwchan; i++) {
		long val = ctl_val->value.integer.value[i];

		if (val < snd_audient_int_min(ctype) ||
		    val > snd_audient_int_max(ctype))
			return -EINVAL;
	}

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;
	/* serializes the transfers and the cache, also between gets */
	guard(mutex)(&mixer->lock);

	for (i = 0; i < hwchan; i++) {
		s32 val = snd_audient_int_from_ctl(ctype,
						   ctl_val->value.integer.value[i]);
		int ret;

		ret = snd_audient_raw_set_one(elem, ctype, base + i, val,
					      false);
		if (ret < 0)
			return ret;

		if (ret)
			changed = 1;
	}

	return changed;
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

static int snd_ctl_audient_enum_get(struct snd_kcontrol *kctl,
				    struct snd_ctl_elem_value *ctl_val)
{
	struct usb_mixer_elem_info *const elem = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *const mixer = elem->head.mixer;

	const unsigned int nchan = snd_audient_kctl_channels(kctl);
	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	unsigned int i;

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;
	/* serializes the transfers and the cache, also between gets */
	guard(mutex)(&mixer->lock);

	for (i = 0; i < hwchan; i++) {
		u32 val;
		int item;
		int ret;

		ret = snd_audient_raw_get_one(elem, ctype, base + i, &val);
		if (ret == -ENODATA)	/* unknown write-only value: init */
			val = ctype->init;
		else if (ret < 0)
			return ret;

		item = snd_audient_enum_item(ctype->enumeration, val);
		if (item < 0)
			return item;

		ctl_val->value.enumerated.item[i] = item;
	}

	for (; i < nchan; i++)
		ctl_val->value.enumerated.item[i] = 0;

	return 0;
}

static int snd_ctl_audient_enum_set(struct snd_kcontrol *kctl,
				    struct snd_ctl_elem_value *ctl_val)
{
	struct usb_mixer_elem_info *const elem = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *const mixer = elem->head.mixer;

	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const struct snd_audient_enum *const e = ctype->enumeration;
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	unsigned int i;
	int changed = 0;

	for (i = 0; i < hwchan; i++)
		if (ctl_val->value.enumerated.item[i] >= e->items)
			return -EINVAL;

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;
	/* serializes the transfers and the cache, also between gets */
	guard(mutex)(&mixer->lock);

	for (i = 0; i < hwchan; i++) {
		const unsigned int item = ctl_val->value.enumerated.item[i];
		int ret;

		ret = snd_audient_raw_set_one(elem, ctype, base + i,
					      e->values[item], false);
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

	switch (ctype->type) {
	case SNDRV_CTL_ELEM_TYPE_ENUMERATED:
		return snd_ctl_enum_info(uinfo,
					 snd_audient_kctl_channels(kctl),
					 ctype->enumeration->items,
					 ctype->enumeration->texts);
	case SNDRV_CTL_ELEM_TYPE_BOOLEAN:
		uinfo->value.integer.min = 0;
		uinfo->value.integer.max = 1;
		break;
	default:
		uinfo->value.integer.min = snd_audient_int_min(ctype);
		uinfo->value.integer.max = snd_audient_int_max(ctype);
		break;
	}

	uinfo->type = ctype->type;
	uinfo->count = snd_audient_kctl_channels(kctl);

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

	switch (ctype->type) {
	case SNDRV_CTL_ELEM_TYPE_INTEGER:
		knew.get = snd_ctl_audient_integer_get;
		knew.put = snd_ctl_audient_integer_set;
		break;
	case SNDRV_CTL_ELEM_TYPE_BOOLEAN:
		knew.get = snd_ctl_audient_boolean_get;
		knew.put = snd_ctl_audient_boolean_set;
		break;
	case SNDRV_CTL_ELEM_TYPE_ENUMERATED:
		knew.get = snd_ctl_audient_enum_get;
		knew.put = snd_ctl_audient_enum_set;
		break;
	default:
		return -EINVAL;
	}

	elem = kzalloc_obj(*elem);
	if (!elem)
		return -ENOMEM;

	elem->head.mixer = mixer;
	elem->channels = ctrl->channels;
	elem->head.id = ctype->unit;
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
						      ctype->init, true);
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

	int i;

	for (info = audient_devinfo; info->controls; info++)
		if (info->usb_id == mixer->chip->usb_id)
			break;

	if (!info->controls)
		return -ENODEV;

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
