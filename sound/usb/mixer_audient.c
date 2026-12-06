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
	u32 init;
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
		.flags = SND_AUDIENT_CTYPE_FLAGS_SIGNED,
		.len = 2,
		.min.integer = -128 * 256,
		.max.integer = 6 * 256,
		.unit = 0x3C,
		.sel = 0x01,
		.tlv = snd_audient_tlv_mixer,
	},
};


struct snd_audient_ctrl {
	char *name;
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
		.name = "Mic 1 Capture Volume",
		.type = SND_AUDIENT_TYPE_MIXER,
		.channels = 2,
		.hwchannels = 2,
		.val_offs = 0,
	},
	{
		.name = "Mic 2 Capture Volume",
		.type = SND_AUDIENT_TYPE_MIXER,
		.channels = 2,
		.hwchannels = 2,
		.val_offs = 2,
	},
	{
		.name = "Master Left Capture Volume",
		.type = SND_AUDIENT_TYPE_MIXER,
		.channels = 2,
		.hwchannels = 2,
		.val_offs = 4,
	},
	{
		.name = "Master Right Capture Volume",
		.type = SND_AUDIENT_TYPE_MIXER,
		.channels = 2,
		.hwchannels = 2,
		.val_offs = 6,
	},
	{
		.name = "Loopback Left Capture Volume",
		.type = SND_AUDIENT_TYPE_MIXER,
		.channels = 2,
		.hwchannels = 2,
		.val_offs = 8,
	},
	{
		.name = "Loopback Right Capture Volume",
		.type = SND_AUDIENT_TYPE_MIXER,
		.channels = 2,
		.hwchannels = 2,
		.val_offs = 10,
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

static const struct audient_devinfo {
	u32 usb_id;
	const struct snd_audient_ctrl *controls;
} audient_devinfo[] = {
	{
		.usb_id = USB_ID(USB_AUDIENT_VID, USB_EVO4_PID),
		.controls = snd_audient_evo4_controls,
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


static int snd_audient_raw_get_one(struct usb_mixer_interface *const mixer,
			const struct snd_audient_ctrl_type *const ctype,
			const u8 cidx, u32 *const value)
{
	int ret;
	__le32 buf = 0;
	s32 val;

	ret = snd_audient_get_cur(mixer, ctype, cidx, &buf);
	if (ret < 0)
		return ret;

	val = le32_to_cpu(buf);

	if (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_SIGNED)
		val = sign_extend32(val, 8 * ctype->len - 1);

	*value = val;

	return ret;
}

static int snd_audient_raw_set_one(struct usb_mixer_interface *const mixer,
			const struct snd_audient_ctrl_type *const ctype,
			const u8 cidx, const u32 value)
{
	int ret;
	u32 val;

	if (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_GET_BROKEN) {
		val = !value;		/* just make it different */
	} else {
		ret = snd_audient_raw_get_one(mixer, ctype, cidx, &val);
		if (ret < 0)
			return ret;
	}

	if (val != value) {
		__le32 buf = cpu_to_le32(value);

		ret = snd_audient_set_cur(mixer, ctype, cidx, &buf);
		if (ret < 0)
			return ret;

		return 1;
	}

	return 0;
}


static int snd_ctl_audient_boolean_get(struct snd_kcontrol *kctl,
				       struct snd_ctl_elem_value *ctl_val)
{
	struct usb_mixer_elem_list *const list = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *const mixer = list->mixer;

	const unsigned int nchan = snd_audient_kctl_channels(kctl);
	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	int i;

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;

	for (i = 0; i < hwchan; i++) {
		u32 buf;
		int ret;

		ret = snd_audient_raw_get_one(mixer, ctype, base + i, &buf);
		if (ret < 0)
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
	struct usb_mixer_elem_list *list = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *mixer = list->mixer;

	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	int changed = 0;
	int i;

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;

	for (i = 0; i < hwchan; i++) {
		u32 buf = ctl_val->value.integer.value[i] ? ctype->max.integer
							  : ctype->min.integer;
		int ret;

		ret = snd_audient_raw_set_one(mixer, ctype, base + i, buf);
		if (ret < 0)
			return ret;

		if (ret)
			changed = 1;
	}

	return changed;
}

static int snd_ctl_audient_integer_get(struct snd_kcontrol *kctl,
				   struct snd_ctl_elem_value *ctl_val)
{
	struct usb_mixer_elem_list *const list = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *const mixer = list->mixer;

	const unsigned int nchan = snd_audient_kctl_channels(kctl);
	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	int i;

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;

	for (i = 0; i < hwchan; i++) {
		s32 val;
		int ret;

		ret = snd_audient_raw_get_one(mixer, ctype, base + i, &val);
		if (ret < 0)
			return ret;

		if (val < ctype->min.integer)
			val = ctype->min.integer;

		if (val > ctype->max.integer)
			val = ctype->max.integer;

		ctl_val->value.integer.value[i] = val;
	}

	for (; i < nchan; i++)
		ctl_val->value.integer.value[i] = ctype->min.integer;

	return 0;
}

static int snd_ctl_audient_integer_set(struct snd_kcontrol *kctl,
				   struct snd_ctl_elem_value *ctl_val)
{
	struct usb_mixer_elem_list *list = snd_kcontrol_chip(kctl);
	struct usb_mixer_interface *mixer = list->mixer;

	const unsigned int hwchan = snd_audient_kctl_hwchannels(kctl);
	const struct snd_audient_ctrl_type *const ctype
						= snd_audient_kctl_type(kctl);
	const u8 base = snd_audient_kctl_cidxoffs(kctl);

	int changed = 0;
	int i;

	for (i = 0; i < hwchan; i++) {
		long val = ctl_val->value.integer.value[i];

		if ((val < ctype->min.integer) || (val > ctype->max.integer))
			return -EINVAL;
	}

	CLASS(snd_usb_lock, pm)(mixer->chip);
	if (pm.err < 0)
		return pm.err;

	for (i = 0; i < hwchan; i++) {
		s32 val = ctl_val->value.integer.value[i];
		int ret;

		ret = snd_audient_raw_set_one(mixer, ctype, base + i, val);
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

	if (ctype->type == SNDRV_CTL_ELEM_TYPE_BOOLEAN) {
		uinfo->value.integer.min = 0;
		uinfo->value.integer.max = 1;
	} else {
		uinfo->value.integer.min = ctype->min.integer;
		uinfo->value.integer.max = ctype->max.integer;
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

	knew.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	knew.name = ctrl->name;
	knew.info = snd_ctl_audient_info;
	knew.private_value = snd_audient_kctl_priv(ctrl->type, ctrl->val_offs,
						   ctrl->hwchannels);
	knew.tlv.p = ctype->tlv;
	knew.access = SNDRV_CTL_ELEM_ACCESS_READWRITE
			| SNDRV_CTL_ELEM_ACCESS_VOLATILE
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
	default:
		return -EINVAL;
	}

	if (ctype->flags & SND_AUDIENT_CTYPE_FLAGS_INIT_HW) {
		int i;

		for (i = 0; i < ctrl->hwchannels; i++) {
			int ret = snd_audient_raw_set_one(mixer, ctype,
							  ctrl->val_offs + i,
							  ctype->init);
			if (ret < 0)
				usb_audio_warn(mixer->chip,
					       "%s: cannot set channel %d (%d)\n",
					       ctrl->name, i, ret);
		}
	}

	elem = kzalloc_obj(*elem);
	if (!elem)
		return -ENOMEM;

	elem->head.mixer = mixer;
	elem->channels = ctrl->channels;

	kctl = snd_ctl_new1(&knew, elem);
	if (!kctl) {
		kfree(elem);
		return -ENOMEM;
	}

	kctl->private_free = snd_usb_mixer_elem_free;

	return snd_usb_mixer_add_control(&elem->head, kctl);
}


/* called from mixer_quirks.c */
int snd_audient_controls_create(struct usb_mixer_interface *mixer)
{
	const struct audient_devinfo *info;
	const struct snd_audient_ctrl *ctrl;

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

	return 0;
}
