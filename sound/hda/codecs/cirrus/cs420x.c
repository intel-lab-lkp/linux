// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Cirrus Logic CS420x HD-audio codec
 *
 * Copyright (c) 2009 Takashi Iwai <tiwai@suse.de>
 */

#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>
#include <sound/core.h>
#include <linux/pci.h>
#include <sound/tlv.h>
#include <sound/hda_codec.h>
#include "hda_local.h"
#include "hda_auto_parser.h"
#include "hda_jack.h"
#include "../generic.h"

struct cs4208_mb81_data {
	struct hda_codec *codec;
	struct mutex gpio_mutex; /* serializes jack-to-GPIO updates */
	struct mutex hs_mutex; /* serializes NID 0x24 COEFs and HS detection */
	struct delayed_work hs_detect_work;
	struct completion hs_stop_comp;
	struct completion dev_free_done;
	unsigned int hs_seq; /* incremented on plug/unplug/suspend to abort stale runs */
	atomic_t hs_detecting;
	u16 hs_switch; /* last detected CS4208_COEF_HS_SWITCH_CTL value */
	u8 pm_retries; /* bounded retries on late-bind -EACCES */
	bool ready; /* true once SNDRV_DEV_JACK registration completes */
	bool snd_dev_added; /* SNDRV_DEV_JACK lifecycle device added */
	bool need_boot_detect; /* defer boot HS detect until .dev_register */
	bool hs_detected; /* true once current plug's HS type is detected */
	bool hs_pm_held; /* runtime PM ref held across 500 ms debounce */
	bool hs_stopping;
	bool hs_mic_present;
};

struct cs_spec {
	struct hda_gen_spec gen;

	unsigned int gpio_mask;
	unsigned int gpio_dir;
	unsigned int gpio_data;
	unsigned int gpio_eapd_hp; /* EAPD GPIO bit for headphones */
	unsigned int gpio_eapd_speaker; /* EAPD GPIO bit for speakers */

	hda_nid_t vendor_nid;

	/* for MBP SPDIF control */
	int (*spdif_sw_put)(struct snd_kcontrol *kcontrol,
			    struct snd_ctl_elem_value *ucontrol);

	/* for MacBook 8,1 TDM digital speakers (NULL on other models) */
	struct cs4208_mb81_data *mb81;
};

/* available models with CS420x */
enum {
	CS420X_MBP53,
	CS420X_MBP55,
	CS420X_IMAC27,
	CS420X_GPIO_13,
	CS420X_GPIO_23,
	CS420X_MBP101,
	CS420X_MBP81,
	CS420X_MBA42,
	CS420X_AUTO,
	/* aliases */
	CS420X_IMAC27_122 = CS420X_GPIO_23,
	CS420X_APPLE = CS420X_GPIO_13,
};

/* Vendor-specific processing widget */
#define CS420X_VENDOR_NID	0x11
#define CS_DIG_OUT1_PIN_NID	0x10
#define CS_DIG_OUT2_PIN_NID	0x15
#define CS_DMIC1_PIN_NID	0x0e
#define CS_DMIC2_PIN_NID	0x12

/* coef indices */
#define IDX_SPDIF_STAT		0x0000
#define IDX_SPDIF_CTL		0x0001
#define IDX_ADC_CFG		0x0002
/* SZC bitmask, 4 modes below:
 * 0 = immediate,
 * 1 = digital immediate, analog zero-cross
 * 2 = digtail & analog soft-ramp
 * 3 = digital soft-ramp, analog zero-cross
 */
#define   CS_COEF_ADC_SZC_MASK		(3 << 0)
#define   CS_COEF_ADC_MIC_SZC_MODE	(3 << 0) /* SZC setup for mic */
#define   CS_COEF_ADC_LI_SZC_MODE	(3 << 0) /* SZC setup for line-in */
/* PGA mode: 0 = differential, 1 = signle-ended */
#define   CS_COEF_ADC_MIC_PGA_MODE	(1 << 5) /* PGA setup for mic */
#define   CS_COEF_ADC_LI_PGA_MODE	(1 << 6) /* PGA setup for line-in */
#define IDX_DAC_CFG		0x0003
/* SZC bitmask, 4 modes below:
 * 0 = Immediate
 * 1 = zero-cross
 * 2 = soft-ramp
 * 3 = soft-ramp on zero-cross
 */
#define   CS_COEF_DAC_HP_SZC_MODE	(3 << 0) /* nid 0x02 */
#define   CS_COEF_DAC_LO_SZC_MODE	(3 << 2) /* nid 0x03 */
#define   CS_COEF_DAC_SPK_SZC_MODE	(3 << 4) /* nid 0x04 */

#define IDX_BEEP_CFG		0x0004
/* 0x0008 - test reg key */
/* 0x0009 - 0x0014 -> 12 test regs */
/* 0x0015 - visibility reg */

/* Cirrus Logic CS4208 */
#define CS4208_VENDOR_NID	0x24

/* CS4208 vendor COEFs for headset type detection (NID 0x24) */
#define CS4208_COEF_HSDET_CTL		0x0019 /* (HSDET_CTL2 << 8) | CTL1 */
#define CS4208_COEF_HS_SWITCH_CTL	0x001a
#define CS4208_COEF_HS_DET_STATUS	0x001b
#define CS4208_COEF_DC_DET_LVL		0x001d

#define CS4208_HSDET_MANUAL_DIS		0x0088
#define CS4208_HSDET_MANUAL_ACT		0x402c
#define CS4208_HSDET_AUTO_ACT		0xe388

#define CS4208_HS_SW_CTIA		0x00a6 /* HS3=GND, HS4=HSBIAS+MIC */
#define CS4208_HS_SW_OMTP		0x0059 /* HS4=GND, HS3=HSBIAS+MIC */
#define CS4208_HS_SW_HEADPHONE		0x00f3 /* HS3+HS4=GND, no MIC */

#define CS4208_HSDET_TYPE_MASK		0x0003
#define CS4208_HSDET_TYPE_CTIA		0
#define CS4208_HSDET_TYPE_OMTP		1
#define CS4208_HSDET_TYPE_HP		2
#define CS4208_HSDET_AUTO_DONE		0x0004
#define CS4208_HSDET_COMP1_OUT		0x0040
#define CS4208_HSDET_COMP2_OUT		0x0080

static inline int cs_vendor_coef_get(struct hda_codec *codec, unsigned int idx)
{
	struct cs_spec *spec = codec->spec;

	snd_hda_codec_write(codec, spec->vendor_nid, 0,
			    AC_VERB_SET_COEF_INDEX, idx);
	return snd_hda_codec_read(codec, spec->vendor_nid, 0,
				  AC_VERB_GET_PROC_COEF, 0);
}

static inline void cs_vendor_coef_set(struct hda_codec *codec, unsigned int idx,
				      unsigned int coef)
{
	struct cs_spec *spec = codec->spec;

	snd_hda_codec_write(codec, spec->vendor_nid, 0,
			    AC_VERB_SET_COEF_INDEX, idx);
	snd_hda_codec_write(codec, spec->vendor_nid, 0,
			    AC_VERB_SET_PROC_COEF, coef);
}

/*
 * auto-mute and auto-mic switching
 * CS421x auto-output redirecting
 * HP/SPK/SPDIF
 */

static hda_nid_t cs4208_mb81_hp_pin(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;
	const struct auto_pin_cfg *cfg = &spec->gen.autocfg;

	if (cfg->hp_outs)
		return cfg->hp_pins[0];
	if (cfg->line_outs && cfg->line_out_type == AUTO_PIN_HP_OUT)
		return cfg->line_out_pins[0];
	return 0;
}

static bool cs4208_mb81_hp_present(struct hda_codec *codec)
{
	hda_nid_t hp_pin = cs4208_mb81_hp_pin(codec);

	return hp_pin && is_jack_detectable(codec, hp_pin) &&
	       snd_hda_jack_detect_state(codec, hp_pin) == HDA_JACK_PRESENT;
}

static bool cs4208_mb81_update_gpio(struct hda_codec *codec, bool write_mask)
{
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81 = spec->mb81;
	bool hp_present;

	/*
	 * Pin runtime PM before taking gpio_mutex so verbs inside the lock
	 * cannot trigger runtime resume -> cs_init() -> gpio_mutex deadlock.
	 */
	CLASS(snd_hda_power_pm, pm)(codec);
	mutex_lock(&mb81->gpio_mutex);
	hp_present = cs4208_mb81_hp_present(codec);
	spec->gpio_data = hp_present ?
		spec->gpio_eapd_hp : spec->gpio_eapd_speaker;
	if (write_mask)
		snd_hda_codec_set_gpio(codec, spec->gpio_mask, spec->gpio_dir,
				       spec->gpio_data, 0);
	else
		snd_hda_codec_write(codec, 0x01, 0,
				    AC_VERB_SET_GPIO_DATA, spec->gpio_data);
	mutex_unlock(&mb81->gpio_mutex);

	return hp_present;
}

static void cs_automute(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;

	snd_hda_gen_update_outputs(codec);

	if (spec->mb81) {
		cs4208_mb81_update_gpio(codec, false);
		return;
	}

	if (spec->gpio_eapd_hp || spec->gpio_eapd_speaker) {
		if (spec->gen.automute_speaker)
			spec->gpio_data = spec->gen.hp_jack_present ?
				spec->gpio_eapd_hp : spec->gpio_eapd_speaker;
		else
			spec->gpio_data =
				spec->gpio_eapd_hp | spec->gpio_eapd_speaker;
		snd_hda_codec_write(codec, 0x01, 0,
				    AC_VERB_SET_GPIO_DATA, spec->gpio_data);
	}
}

static bool is_active_pin(struct hda_codec *codec, hda_nid_t nid)
{
	unsigned int val;

	val = snd_hda_codec_get_pincfg(codec, nid);
	return (get_defcfg_connect(val) != AC_JACK_PORT_NONE);
}

static void init_input_coef(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;
	unsigned int coef;

	/* CS420x has multiple ADC, CS421x has single ADC */
	if (spec->vendor_nid == CS420X_VENDOR_NID) {
		coef = cs_vendor_coef_get(codec, IDX_BEEP_CFG);
		if (is_active_pin(codec, CS_DMIC2_PIN_NID))
			coef |= 1 << 4; /* DMIC2 2 chan on, GPIO1 off */
		if (is_active_pin(codec, CS_DMIC1_PIN_NID))
			coef |= 1 << 3; /* DMIC1 2 chan on, GPIO0 off
					 * No effect if SPDIF_OUT2 is
					 * selected in IDX_SPDIF_CTL.
					 */

		cs_vendor_coef_set(codec, IDX_BEEP_CFG, coef);
	}
}

static const struct hda_verb cs_coef_init_verbs[] = {
	{0x11, AC_VERB_SET_PROC_STATE, 1},
	{0x11, AC_VERB_SET_COEF_INDEX, IDX_DAC_CFG},
	{0x11, AC_VERB_SET_PROC_COEF,
	 (0x002a /* DAC1/2/3 SZCMode Soft Ramp */
	  | 0x0040 /* Mute DACs on FIFO error */
	  | 0x1000 /* Enable DACs High Pass Filter */
	  | 0x0400 /* Disable Coefficient Auto increment */
	  )},
	/* ADC1/2 - Digital and Analog Soft Ramp */
	{0x11, AC_VERB_SET_COEF_INDEX, IDX_ADC_CFG},
	{0x11, AC_VERB_SET_PROC_COEF, 0x000a},
	/* Beep */
	{0x11, AC_VERB_SET_COEF_INDEX, IDX_BEEP_CFG},
	{0x11, AC_VERB_SET_PROC_COEF, 0x0007}, /* Enable Beep thru DAC1/2/3 */

	{} /* terminator */
};

static const struct hda_verb cs4208_coef_init_verbs[] = {
	{0x01, AC_VERB_SET_POWER_STATE, 0x00}, /* AFG: D0 */
	{0x24, AC_VERB_SET_PROC_STATE, 0x01},  /* VPW: processing on */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x0033},
	{0x24, AC_VERB_SET_PROC_COEF, 0x0001}, /* A1 ICS */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x0034},
	{0x24, AC_VERB_SET_PROC_COEF, 0x1C01}, /* A1 Enable, A Thresh = 300mV */
	{} /* terminator */
};

/*
 * MacBook 8,1 NID 0x24 vendor coefficients (from Apple Boot Camp CONF_0807):
 * configures the 4-channel TDM speaker link on TX1 (CIR 0x00/0x03/0x04/0x05/
 * 0x1f/0x36) and board-specific A1 combo-jack sense parameters (CIR 0x33/0x34)
 * in place of the generic cs4208_coef_init_verbs sequence.
 */
static const struct hda_verb cs4208_mb81_coef_verbs[] = {
	{0x01, AC_VERB_SET_POWER_STATE, 0x00}, /* AFG: D0 */
	{0x24, AC_VERB_SET_PROC_STATE, 0x01},  /* VPW: processing on */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x0000},
	{0x24, AC_VERB_SET_PROC_COEF, 0x00c4}, /* ASP/TDM master & frame config */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x0003},
	{0x24, AC_VERB_SET_PROC_COEF, 0x0baa}, /* TX1/RX1 TDM slot format */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x0004},
	{0x24, AC_VERB_SET_PROC_COEF, 0x0c04}, /* TX1 ch 0: slot 4, ch 1: slot 12 */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x0005},
	{0x24, AC_VERB_SET_PROC_COEF, 0x1000}, /* TX1 ch 2: slot 0, ch 3: slot 16 */
	{0x24, AC_VERB_SET_COEF_INDEX, CS4208_COEF_DC_DET_LVL},
	{0x24, AC_VERB_SET_PROC_COEF, 0x0bf6}, /* DC detect level = 0x36 */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x001f},
	{0x24, AC_VERB_SET_PROC_COEF, 0x0000}, /* ASP/digital routing control */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x0033},
	{0x24, AC_VERB_SET_PROC_COEF, 0x0821}, /* A1 ICS (MB8,1 combo jack) */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x0034},
	{0x24, AC_VERB_SET_PROC_COEF, 0x3b21}, /* A1 Enable/threshold (MB8,1) */
	{0x24, AC_VERB_SET_COEF_INDEX, 0x0036},
	{0x24, AC_VERB_SET_PROC_COEF, 0x0034}, /* ASP clock/interface config */
	{} /* terminator */
};

static bool cs_is_shutting_down(void)
{
	return system_state == SYSTEM_HALT ||
	       system_state == SYSTEM_POWER_OFF ||
	       system_state == SYSTEM_RESTART;
}

/* Pin/release runtime PM across debounce; must be called with hs_mutex held. */
static void cs4208_mb81_acquire_pm_locked(struct cs4208_mb81_data *mb81)
{
	if (!mb81->hs_pm_held) {
		pm_runtime_get_noresume(hda_codec_dev(mb81->codec));
		mb81->hs_pm_held = true;
	}
}

static void cs4208_mb81_release_pm_locked(struct cs4208_mb81_data *mb81)
{
	if (mb81->hs_pm_held) {
		mb81->hs_pm_held = false;
		pm_runtime_put_autosuspend(hda_codec_dev(mb81->codec));
	}
}

/* Reset headset mic state; must be called with mb81->hs_mutex held. */
static void cs4208_mb81_reset_hs_state(struct hda_codec *codec, bool write_hw)
{
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81 = spec->mb81;

	WRITE_ONCE(mb81->hs_mic_present, false);
	mb81->hs_detected = false;
	mb81->hs_switch = CS4208_HS_SW_HEADPHONE;
	if (write_hw) {
		cs_vendor_coef_set(codec, CS4208_COEF_HSDET_CTL,
				   CS4208_HSDET_MANUAL_DIS);
		cs_vendor_coef_set(codec, CS4208_COEF_HS_SWITCH_CTL,
				   CS4208_HS_SW_HEADPHONE);
	}
}

/*
 * Release mb81->hs_mutex across detection sleeps so hp_cb(),
 * mic_autoswitch_hook, and cs_suspend() never stall on the 300-700 ms
 * settling/polling windows.  Re-checking hs_stopping, shutdown state, and
 * hs_seq after re-acquiring hs_mutex aborts superseded or shutdown-interrupted
 * runs before any further verbs run.
 */
static bool cs4208_mb81_hs_sleep(struct cs4208_mb81_data *mb81,
				 unsigned int seq, unsigned int msecs)
{
	unsigned long rem;

	if (READ_ONCE(mb81->hs_stopping) || cs_is_shutting_down() ||
	    mb81->hs_seq != seq)
		return true;
	mutex_unlock(&mb81->hs_mutex);
	rem = wait_for_completion_timeout(&mb81->hs_stop_comp,
					  msecs_to_jiffies(msecs));
	mutex_lock(&mb81->hs_mutex);
	return rem != 0 || READ_ONCE(mb81->hs_stopping) ||
	       cs_is_shutting_down() || mb81->hs_seq != seq;
}

static void cs4208_mb81_restore_mic_pin(struct hda_codec *codec,
					unsigned int pinctl, unsigned int pwr)
{
	unsigned int target = snd_hda_codec_get_pin_target(codec, 0x18);

	snd_hda_codec_write(codec, 0x18, 0, AC_VERB_SET_PIN_WIDGET_CONTROL,
			    target ? target : pinctl);
	snd_hda_codec_write(codec, 0x18, 0, AC_VERB_SET_POWER_STATE, pwr);
}

/*
 * Run CS4208 HS3/HS4 headset type detection under mb81->hs_mutex (temporarily
 * dropped across settling sleeps).  Returns true if the caller should sync and
 * report pin 0x18, or false if the run was aborted by shutdown, bus error, or
 * superseded by a newer jack/suspend event.
 */
static bool cs4208_mb81_hs_detect_locked(struct hda_codec *codec,
					 bool hp_present, unsigned int seq)
{
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81 = spec->mb81;
	hda_nid_t hp_pin = cs4208_mb81_hp_pin(codec);
	unsigned int pwr = 0, pinctl = 0, status = 0, hs_type, hs_switch, val;
	bool pin_saved = false, bus_err = false;
	int i, ret;

	if (!hp_present || !hp_pin) {
		cs4208_mb81_reset_hs_state(codec, true);
		return true;
	}

	val = snd_hda_codec_read(codec, 0x18, 0, AC_VERB_GET_POWER_STATE, 0);
	if (val == -1U)
		return false;
	pwr = val & AC_PWRST_SETTING;

	val = snd_hda_codec_read(codec, 0x18, 0,
				 AC_VERB_GET_PIN_WIDGET_CONTROL, 0);
	if (val == -1U)
		return false;
	pinctl = val;
	pin_saved = true;

	/* Enable HSBIAS via pin 0x18 VREF_80 for type detection */
	snd_hda_codec_write(codec, 0x18, 0, AC_VERB_SET_POWER_STATE,
			    AC_PWRST_D0);
	snd_hda_codec_write(codec, 0x18, 0, AC_VERB_SET_PIN_WIDGET_CONTROL,
			    PIN_IN | AC_PINCTL_VREF_80);
	if (cs4208_mb81_hs_sleep(mb81, seq, 100))
		goto out_abort;

	/* Re-verify plug presence after bias ramp */
	val = snd_hda_codec_read(codec, hp_pin, 0, AC_VERB_GET_PIN_SENSE, 0);
	if (val == -1U) {
		bus_err = true;
		goto out_abort;
	}
	if (!(val & AC_PINSENSE_PRESENCE))
		goto out_abort;

	/* Run hardware auto headset type detection */
	cs_vendor_coef_set(codec, CS4208_COEF_HS_SWITCH_CTL,
			   CS4208_HS_SW_HEADPHONE);
	cs_vendor_coef_set(codec, CS4208_COEF_HSDET_CTL,
			   CS4208_HSDET_MANUAL_DIS);
	cs_vendor_coef_set(codec, CS4208_COEF_HSDET_CTL,
			   CS4208_HSDET_AUTO_ACT);

	for (i = 0; i < 20; i++) {
		if (cs4208_mb81_hs_sleep(mb81, seq, 20))
			goto out_abort;
		ret = cs_vendor_coef_get(codec, CS4208_COEF_HS_DET_STATUS);
		if (ret < 0) {
			bus_err = true;
			goto out_abort;
		}
		status = ret;
		if (status & CS4208_HSDET_AUTO_DONE)
			break;
	}

	hs_type = (status & CS4208_HSDET_AUTO_DONE) ?
		  (status & CS4208_HSDET_TYPE_MASK) : CS4208_HSDET_TYPE_HP;

	/* Manual comparator fallback if auto detect reports headphone/invalid */
	if (hs_type >= CS4208_HSDET_TYPE_HP) {
		unsigned int c_ctia, c_omtp, comp1, comp2;

		cs_vendor_coef_set(codec, CS4208_COEF_HSDET_CTL,
				   CS4208_HSDET_MANUAL_ACT);
		cs_vendor_coef_set(codec, CS4208_COEF_HS_SWITCH_CTL,
				   CS4208_HS_SW_CTIA);
		if (cs4208_mb81_hs_sleep(mb81, seq, 100))
			goto out_abort;
		ret = cs_vendor_coef_get(codec, CS4208_COEF_HS_DET_STATUS);
		if (ret < 0) {
			bus_err = true;
			goto out_abort;
		}
		c_ctia = ret;

		cs_vendor_coef_set(codec, CS4208_COEF_HS_SWITCH_CTL,
				   CS4208_HS_SW_OMTP);
		if (cs4208_mb81_hs_sleep(mb81, seq, 100))
			goto out_abort;
		ret = cs_vendor_coef_get(codec, CS4208_COEF_HS_DET_STATUS);
		if (ret < 0) {
			bus_err = true;
			goto out_abort;
		}
		c_omtp = ret;

		comp1 = ((c_ctia & CS4208_HSDET_COMP1_OUT) ? 1 : 0) |
			((c_omtp & CS4208_HSDET_COMP1_OUT) ? 2 : 0);
		comp2 = ((c_ctia & CS4208_HSDET_COMP2_OUT) ? 1 : 0) |
			((c_omtp & CS4208_HSDET_COMP2_OUT) ? 2 : 0);

		if (comp1 == 1 || (comp1 != 2 && comp2 == 1))
			hs_type = CS4208_HSDET_TYPE_CTIA;
		else if (comp1 == 2 || comp2 == 2)
			hs_type = CS4208_HSDET_TYPE_OMTP;
		else
			hs_type = CS4208_HSDET_TYPE_HP;
	}

	/* Re-verify plug presence right before committing detection result */
	val = snd_hda_codec_read(codec, hp_pin, 0, AC_VERB_GET_PIN_SENSE, 0);
	if (val == -1U) {
		bus_err = true;
		goto out_abort;
	}
	if (!(val & AC_PINSENSE_PRESENCE))
		goto out_abort;

	switch (hs_type) {
	case CS4208_HSDET_TYPE_CTIA:
		hs_switch = CS4208_HS_SW_CTIA;
		WRITE_ONCE(mb81->hs_mic_present, true);
		break;
	case CS4208_HSDET_TYPE_OMTP:
		hs_switch = CS4208_HS_SW_OMTP;
		WRITE_ONCE(mb81->hs_mic_present, true);
		break;
	default:
		hs_switch = CS4208_HS_SW_HEADPHONE;
		WRITE_ONCE(mb81->hs_mic_present, false);
		break;
	}

	mb81->hs_switch = hs_switch;
	mb81->hs_detected = true;
	cs_vendor_coef_set(codec, CS4208_COEF_HSDET_CTL,
			   CS4208_HSDET_MANUAL_DIS);
	cs_vendor_coef_set(codec, CS4208_COEF_HS_SWITCH_CTL, hs_switch);

	/* Restore pin 0x18; auto-mic will activate it if a mic was detected */
	cs4208_mb81_restore_mic_pin(codec, pinctl, pwr);

	codec_dbg(codec, "CS4208 HS type detect: type=%u sw=0x%04x mic=%d\n",
		  hs_type, hs_switch, READ_ONCE(mb81->hs_mic_present));
	return true;

out_abort:
	if (!READ_ONCE(mb81->hs_stopping) && !cs_is_shutting_down()) {
		if (pin_saved)
			cs4208_mb81_restore_mic_pin(codec, pinctl, pwr);
		if (mb81->hs_seq != seq || bus_err) {
			/*
			 * Superseded by a newer plug/bounce/suspend event or
			 * aborted on a bus read error: stop the detector and
			 * restore the prior HS switch without clearing
			 * hs_mic_present (true unplug already cleared and
			 * synced state in hp_cb()).
			 */
			cs_vendor_coef_set(codec, CS4208_COEF_HSDET_CTL,
					   CS4208_HSDET_MANUAL_DIS);
			cs_vendor_coef_set(codec, CS4208_COEF_HS_SWITCH_CTL,
					   mb81->hs_switch);
		} else {
			cs4208_mb81_reset_hs_state(codec, true);
		}
	} else {
		cs4208_mb81_reset_hs_state(codec, false);
	}
	return !READ_ONCE(mb81->hs_stopping) && !cs_is_shutting_down() &&
	       !bus_err && mb81->hs_seq == seq;
}

/*
 * Pin 0x18 (headset mic) has no independent mechanical jack-sense switch.
 * block_report stays set on pin 0x18 so snd_hda_jack_report_sync() never
 * reports it concurrently with cs4208_mb81_sync_mic_jack(); all pin 0x18
 * state updates and snd_jack_report() calls are serialized here under
 * mb81->hs_mutex (and mic_autoswitch_hook restores pin_sense if polled).
 */
static void cs4208_mb81_sync_mic_jack(struct hda_codec *codec, bool report)
{
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81 = spec->mb81;
	struct hda_jack_tbl *jack = snd_hda_jack_tbl_get(codec, 0x18);
	bool present = READ_ONCE(mb81->hs_mic_present);

	if (jack) {
		jack->pin_sense = present ? AC_PINSENSE_PRESENCE : 0;
		jack->jack_dirty = 0;
	}
	snd_hda_gen_mic_autoswitch(codec, NULL);
	if (report && jack && jack->jack)
		snd_jack_report(jack->jack, present ? jack->type : 0);
}

static void cs4208_mb81_mic_autoswitch(struct hda_codec *codec,
				       struct hda_jack_callback *cb)
{
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81 = spec->mb81;

	if (!mb81)
		return;

	/*
	 * Pin runtime PM before taking hs_mutex so mux_select() verbs inside
	 * snd_hda_gen_mic_autoswitch() cannot trigger runtime resume ->
	 * cs_init() -> hs_mutex deadlock.
	 */
	CLASS(snd_hda_power_pm, pm)(codec);
	mutex_lock(&mb81->hs_mutex);
	cs4208_mb81_sync_mic_jack(codec, false);
	mutex_unlock(&mb81->hs_mutex);
}

static void cs4208_mb81_stop_detect(struct cs4208_mb81_data *mb81)
{
	WRITE_ONCE(mb81->hs_stopping, true);
	complete_all(&mb81->hs_stop_comp);
	disable_delayed_work_sync(&mb81->hs_detect_work);
	mutex_lock(&mb81->hs_mutex);
	cs4208_mb81_release_pm_locked(mb81);
	mutex_unlock(&mb81->hs_mutex);
}

static int cs4208_mb81_dev_register(struct snd_device *device)
{
	struct cs4208_mb81_data *mb81 = device->device_data;
	struct hda_codec *codec = mb81->codec;
	bool boot_detect;

	mutex_lock(&mb81->hs_mutex);
	WRITE_ONCE(mb81->ready, true);
	boot_detect = mb81->need_boot_detect && !READ_ONCE(mb81->hs_stopping);
	mb81->need_boot_detect = false;
	mutex_unlock(&mb81->hs_mutex);

	if (!boot_detect)
		return 0;

	/*
	 * Synchronize with any runtime suspend started after SNDRV_DEV_CODEC
	 * enabled runtime PM and dropped its probe power ref: snd_hda_power_up()
	 * waits out RPM_SUSPENDING / resumes to D0 before we pin hs_pm_held and
	 * queue hs_detect_work.  On late bind where pm_runtime_enable() runs
	 * after snd_card_register(), hs_detect_work retries on -EACCES.
	 */
	snd_hda_power_up(codec);
	mutex_lock(&mb81->hs_mutex);
	if (!READ_ONCE(mb81->hs_stopping) && !mb81->hs_detected &&
	    !atomic_read(&mb81->hs_detecting) &&
	    !delayed_work_pending(&mb81->hs_detect_work)) {
		mb81->hs_seq++;
		cs4208_mb81_acquire_pm_locked(mb81);
		queue_delayed_work(system_freezable_power_efficient_wq,
				   &mb81->hs_detect_work, 0);
	}
	mutex_unlock(&mb81->hs_mutex);
	snd_hda_power_down(codec);
	return 0;
}

static int cs4208_mb81_dev_disconnect(struct snd_device *device)
{
	struct cs4208_mb81_data *mb81 = device->device_data;

	/*
	 * Stay non-blocking here: azx_acquire_irq() can call
	 * snd_card_disconnect() synchronously under bus->core.cmd_mutex
	 * (and from hs_detect_work or while hs_mutex is held).  Signal stop
	 * and cancel any queued timer now; cs4208_mb81_dev_free() /
	 * cs_remove() drain hs_detect_work synchronously.
	 */
	WRITE_ONCE(mb81->hs_stopping, true);
	complete_all(&mb81->hs_stop_comp);
	cancel_delayed_work(&mb81->hs_detect_work);
	return 0;
}

static int cs4208_mb81_dev_free(struct snd_device *device)
{
	struct cs4208_mb81_data *mb81 = device->device_data;

	cs4208_mb81_stop_detect(mb81);
	complete_all(&mb81->dev_free_done);
	return 0;
}

static const struct snd_device_ops cs4208_mb81_dev_ops = {
	.dev_register = cs4208_mb81_dev_register,
	.dev_disconnect = cs4208_mb81_dev_disconnect,
	.dev_free = cs4208_mb81_dev_free,
};

static void cs4208_mb81_hs_detect_work(struct work_struct *work)
{
	struct cs4208_mb81_data *mb81 =
		container_of(work, struct cs4208_mb81_data,
			     hs_detect_work.work);
	struct hda_codec *codec = mb81->codec;
	hda_nid_t hp_pin = cs4208_mb81_hp_pin(codec);
	unsigned int seq, sense;
	bool hp_present, report;
	int err;

	if (READ_ONCE(mb81->hs_stopping) || cs_is_shutting_down() ||
	    !READ_ONCE(mb81->ready)) {
		mutex_lock(&mb81->hs_mutex);
		cs4208_mb81_release_pm_locked(mb81);
		mutex_unlock(&mb81->hs_mutex);
		return;
	}

	atomic_inc(&mb81->hs_detecting);

	err = snd_hda_power_up(codec);
	mutex_lock(&mb81->hs_mutex);
	if (!READ_ONCE(mb81->hs_stopping) && !cs_is_shutting_down() &&
	    delayed_work_pending(&mb81->hs_detect_work))
		/* A newer debounced plug/resume re-armed the timer; keep its PM ref */
		goto out_unlock;
	if (err == -EACCES && !READ_ONCE(mb81->hs_stopping) &&
	    !cs_is_shutting_down() && mb81->pm_retries < 20) {
		/*
		 * Late bind / rebind registers SNDRV_DEV_JACK before
		 * snd_hda_codec_register() enables runtime PM; keep hs_pm_held
		 * and retry briefly until runtime PM is enabled.
		 */
		mb81->pm_retries++;
		cs4208_mb81_acquire_pm_locked(mb81);
		mod_delayed_work(system_freezable_power_efficient_wq,
				 &mb81->hs_detect_work,
				 msecs_to_jiffies(50));
		goto out_unlock;
	}
	mb81->pm_retries = 0;
	/* Hand off debounce PM ref to snd_hda_power_up() above */
	cs4208_mb81_release_pm_locked(mb81);
	if (err >= 0 && !READ_ONCE(mb81->hs_stopping) &&
	    !cs_is_shutting_down()) {
		seq = mb81->hs_seq;
		if (!hp_pin) {
			hp_present = false;
		} else {
			sense = snd_hda_codec_read(codec, hp_pin, 0,
						   AC_VERB_GET_PIN_SENSE, 0);
			if (sense == -1U)
				goto out_unlock;
			hp_present = !!(sense & AC_PINSENSE_PRESENCE);
		}
		report = cs4208_mb81_hs_detect_locked(codec, hp_present, seq);
		if (report && !READ_ONCE(mb81->hs_stopping) &&
		    !cs_is_shutting_down())
			cs4208_mb81_sync_mic_jack(codec, true);
	}
out_unlock:
	mutex_unlock(&mb81->hs_mutex);
	atomic_dec(&mb81->hs_detecting);
	snd_hda_power_down(codec);
}

/* Errata: CS4207 rev C0/C1/C2 Silicon
 *
 * http://www.cirrus.com/en/pubs/errata/ER880C3.pdf
 *
 * 6. At high temperature (TA > +85°C), the digital supply current (IVD)
 * may be excessive (up to an additional 200 μA), which is most easily
 * observed while the part is being held in reset (RESET# active low).
 *
 * Root Cause: At initial powerup of the device, the logic that drives
 * the clock and write enable to the S/PDIF SRC RAMs is not properly
 * initialized.
 * Certain random patterns will cause a steady leakage current in those
 * RAM cells. The issue will resolve once the SRCs are used (turned on).
 *
 * Workaround: The following verb sequence briefly turns on the S/PDIF SRC
 * blocks, which will alleviate the issue.
 */

static const struct hda_verb cs_errata_init_verbs[] = {
	{0x01, AC_VERB_SET_POWER_STATE, 0x00}, /* AFG: D0 */
	{0x11, AC_VERB_SET_PROC_STATE, 0x01},  /* VPW: processing on */

	{0x11, AC_VERB_SET_COEF_INDEX, 0x0008},
	{0x11, AC_VERB_SET_PROC_COEF, 0x9999},
	{0x11, AC_VERB_SET_COEF_INDEX, 0x0017},
	{0x11, AC_VERB_SET_PROC_COEF, 0xa412},
	{0x11, AC_VERB_SET_COEF_INDEX, 0x0001},
	{0x11, AC_VERB_SET_PROC_COEF, 0x0009},

	{0x07, AC_VERB_SET_POWER_STATE, 0x00}, /* S/PDIF Rx: D0 */
	{0x08, AC_VERB_SET_POWER_STATE, 0x00}, /* S/PDIF Tx: D0 */

	{0x11, AC_VERB_SET_COEF_INDEX, 0x0017},
	{0x11, AC_VERB_SET_PROC_COEF, 0x2412},
	{0x11, AC_VERB_SET_COEF_INDEX, 0x0008},
	{0x11, AC_VERB_SET_PROC_COEF, 0x0000},
	{0x11, AC_VERB_SET_COEF_INDEX, 0x0001},
	{0x11, AC_VERB_SET_PROC_COEF, 0x0008},
	{0x11, AC_VERB_SET_PROC_STATE, 0x00},
	{} /* terminator */
};

/* SPDIF setup */
static void init_digital_coef(struct hda_codec *codec)
{
	unsigned int coef;

	coef = 0x0002; /* SRC_MUTE soft-mute on SPDIF (if no lock) */
	coef |= 0x0008; /* Replace with mute on error */
	if (is_active_pin(codec, CS_DIG_OUT2_PIN_NID))
		coef |= 0x4000; /* RX to TX1 or TX2 Loopthru / SPDIF2
				 * SPDIF_OUT2 is shared with GPIO1 and
				 * DMIC_SDA2.
				 */
	cs_vendor_coef_set(codec, IDX_SPDIF_CTL, coef);
}

static int cs_init(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81 = spec->mb81;

	if (spec->vendor_nid == CS420X_VENDOR_NID) {
		/* init_verb sequence for C0/C1/C2 errata*/
		snd_hda_sequence_write(codec, cs_errata_init_verbs);
		snd_hda_sequence_write(codec, cs_coef_init_verbs);
	} else if (spec->vendor_nid == CS4208_VENDOR_NID) {
		if (mb81) {
			mutex_lock(&mb81->hs_mutex);
			snd_hda_sequence_write(codec, cs4208_mb81_coef_verbs);
			mutex_unlock(&mb81->hs_mutex);
		} else {
			snd_hda_sequence_write(codec, cs4208_coef_init_verbs);
		}
	}

	snd_hda_gen_init(codec);

	if (mb81) {
		bool hp_present = cs4208_mb81_update_gpio(codec, true);
		bool sys_resume = codec->core.dev.power.power_state.event !=
				  PM_EVENT_ON;
		bool ready, stopping;

		mutex_lock(&mb81->hs_mutex);
		ready = READ_ONCE(mb81->ready);
		stopping = READ_ONCE(mb81->hs_stopping);
		if (!hp_present) {
			cancel_delayed_work(&mb81->hs_detect_work);
			mb81->hs_seq++;
			mb81->need_boot_detect = false;
			cs4208_mb81_release_pm_locked(mb81);
			cs4208_mb81_reset_hs_state(codec, true);
			cs4208_mb81_sync_mic_jack(codec, ready && !stopping);
		} else {
			/*
			 * Restore the last detected HS switch immediately so
			 * runtime resume for capture has no silence or
			 * mid-stream dropout (use the safe 3-pole default and
			 * re-detect on boot, S3/S4 resume, or when an
			 * accessory was inserted while in D3).
			 */
			if (!ready || sys_resume) {
				mb81->hs_switch = CS4208_HS_SW_HEADPHONE;
				mb81->hs_detected = false;
			}
			cs_vendor_coef_set(codec, CS4208_COEF_HSDET_CTL,
					   CS4208_HSDET_MANUAL_DIS);
			cs_vendor_coef_set(codec, CS4208_COEF_HS_SWITCH_CTL,
					   mb81->hs_switch);
			cs4208_mb81_sync_mic_jack(codec, ready && !stopping);
			if (!stopping && !mb81->hs_detected &&
			    !atomic_read(&mb81->hs_detecting)) {
				if (!ready) {
					mb81->need_boot_detect = true;
				} else {
					mb81->hs_seq++;
					cs4208_mb81_acquire_pm_locked(mb81);
					mod_delayed_work(system_freezable_power_efficient_wq,
							 &mb81->hs_detect_work,
							 msecs_to_jiffies(500));
				}
			}
		}
		mutex_unlock(&mb81->hs_mutex);
	} else if (spec->gpio_mask) {
		snd_hda_codec_set_gpio(codec, spec->gpio_mask, spec->gpio_dir,
				       spec->gpio_data, 0);
	}

	if (spec->vendor_nid == CS420X_VENDOR_NID) {
		init_input_coef(codec);
		init_digital_coef(codec);
	}

	return 0;
}

static int cs_build_controls(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;
	int err;

	err = snd_hda_gen_build_controls(codec);
	if (err < 0)
		return err;
	snd_hda_apply_fixup(codec, HDA_FIXUP_ACT_BUILD);
	if (spec->mb81) {
		/*
		 * Register an SNDRV_DEV_JACK lifecycle hook after all CS4208
		 * jacks are created so boot detection starts only after jack
		 * registration and hs_detect_work is drained before CS4208
		 * jack teardown on card free.
		 */
		err = snd_device_new(codec->card, SNDRV_DEV_JACK, spec->mb81,
				     &cs4208_mb81_dev_ops);
		if (err < 0)
			return err;
		spec->mb81->snd_dev_added = true;
	}
	return 0;
}

static int cs_parse_auto_config(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;
	int err;
	int i;

	err = snd_hda_parse_pin_defcfg(codec, &spec->gen.autocfg, NULL, 0);
	if (err < 0)
		return err;

	err = snd_hda_gen_parse_auto_config(codec, &spec->gen.autocfg);
	if (err < 0)
		return err;

	/* keep the ADCs powered up when it's dynamically switchable */
	if (spec->gen.dyn_adc_switch) {
		unsigned int done = 0;

		for (i = 0; i < spec->gen.input_mux.num_items; i++) {
			int idx = spec->gen.dyn_adc_idx[i];

			if (done & (1 << idx))
				continue;
			snd_hda_gen_fix_pin_power(codec,
						  spec->gen.adc_nids[idx]);
			done |= 1 << idx;
		}
	}

	return 0;
}

static const struct hda_model_fixup cs420x_models[] = {
	{ .id = CS420X_MBP53, .name = "mbp53" },
	{ .id = CS420X_MBP55, .name = "mbp55" },
	{ .id = CS420X_IMAC27, .name = "imac27" },
	{ .id = CS420X_IMAC27_122, .name = "imac27_122" },
	{ .id = CS420X_APPLE, .name = "apple" },
	{ .id = CS420X_MBP101, .name = "mbp101" },
	{ .id = CS420X_MBP81, .name = "mbp81" },
	{ .id = CS420X_MBA42, .name = "mba42" },
	{}
};

static const struct hda_quirk cs420x_fixup_tbl[] = {
	SND_PCI_QUIRK(0x10de, 0x0ac0, "MacBookPro 5,3", CS420X_MBP53),
	SND_PCI_QUIRK(0x10de, 0x0d94, "MacBookAir 3,1(2)", CS420X_MBP55),
	SND_PCI_QUIRK(0x10de, 0xcb79, "MacBookPro 5,5", CS420X_MBP55),
	SND_PCI_QUIRK(0x10de, 0xcb89, "MacBookPro 7,1", CS420X_MBP55),
	/* this conflicts with too many other models */
	/*SND_PCI_QUIRK(0x8086, 0x7270, "IMac 27 Inch", CS420X_IMAC27),*/

	/* codec SSID */
	SND_PCI_QUIRK(0x106b, 0x0600, "iMac 14,1", CS420X_IMAC27_122),
	SND_PCI_QUIRK(0x106b, 0x0900, "iMac 12,1", CS420X_IMAC27_122),
	SND_PCI_QUIRK(0x106b, 0x1c00, "MacBookPro 8,1", CS420X_MBP81),
	SND_PCI_QUIRK(0x106b, 0x2000, "iMac 12,2", CS420X_IMAC27_122),
	SND_PCI_QUIRK(0x106b, 0x2800, "MacBookPro 10,1", CS420X_MBP101),
	SND_PCI_QUIRK(0x106b, 0x5600, "MacBookAir 5,2", CS420X_MBP81),
	SND_PCI_QUIRK(0x106b, 0x5b00, "MacBookAir 4,2", CS420X_MBA42),
	SND_PCI_QUIRK_VENDOR(0x106b, "Apple", CS420X_APPLE),
	{} /* terminator */
};

static const struct hda_pintbl mbp53_pincfgs[] = {
	{ 0x09, 0x012b4050 },
	{ 0x0a, 0x90100141 },
	{ 0x0b, 0x90100140 },
	{ 0x0c, 0x018b3020 },
	{ 0x0d, 0x90a00110 },
	{ 0x0e, 0x400000f0 },
	{ 0x0f, 0x01cbe030 },
	{ 0x10, 0x014be060 },
	{ 0x12, 0x400000f0 },
	{ 0x15, 0x400000f0 },
	{} /* terminator */
};

static const struct hda_pintbl mbp55_pincfgs[] = {
	{ 0x09, 0x012b4030 },
	{ 0x0a, 0x90100121 },
	{ 0x0b, 0x90100120 },
	{ 0x0c, 0x400000f0 },
	{ 0x0d, 0x90a00110 },
	{ 0x0e, 0x400000f0 },
	{ 0x0f, 0x400000f0 },
	{ 0x10, 0x014be040 },
	{ 0x12, 0x400000f0 },
	{ 0x15, 0x400000f0 },
	{} /* terminator */
};

static const struct hda_pintbl imac27_pincfgs[] = {
	{ 0x09, 0x012b4050 },
	{ 0x0a, 0x90100140 },
	{ 0x0b, 0x90100142 },
	{ 0x0c, 0x018b3020 },
	{ 0x0d, 0x90a00110 },
	{ 0x0e, 0x400000f0 },
	{ 0x0f, 0x01cbe030 },
	{ 0x10, 0x014be060 },
	{ 0x12, 0x01ab9070 },
	{ 0x15, 0x400000f0 },
	{} /* terminator */
};

static const struct hda_pintbl mbp101_pincfgs[] = {
	{ 0x0d, 0x40ab90f0 },
	{ 0x0e, 0x90a600f0 },
	{ 0x12, 0x50a600f0 },
	{} /* terminator */
};

static const struct hda_pintbl mba42_pincfgs[] = {
	{ 0x09, 0x012b4030 }, /* HP */
	{ 0x0a, 0x400000f0 },
	{ 0x0b, 0x90100120 }, /* speaker */
	{ 0x0c, 0x400000f0 },
	{ 0x0d, 0x90a00110 }, /* mic */
	{ 0x0e, 0x400000f0 },
	{ 0x0f, 0x400000f0 },
	{ 0x10, 0x400000f0 },
	{ 0x12, 0x400000f0 },
	{ 0x15, 0x400000f0 },
	{} /* terminator */
};

static const struct hda_pintbl mba6_pincfgs[] = {
	{ 0x10, 0x032120f0 }, /* HP */
	{ 0x11, 0x500000f0 },
	{ 0x12, 0x90100010 }, /* Speaker */
	{ 0x13, 0x500000f0 },
	{ 0x14, 0x500000f0 },
	{ 0x15, 0x770000f0 },
	{ 0x16, 0x770000f0 },
	{ 0x17, 0x430000f0 },
	{ 0x18, 0x43ab9030 }, /* Mic */
	{ 0x19, 0x770000f0 },
	{ 0x1a, 0x770000f0 },
	{ 0x1b, 0x770000f0 },
	{ 0x1c, 0x90a00090 },
	{ 0x1d, 0x500000f0 },
	{ 0x1e, 0x500000f0 },
	{ 0x1f, 0x500000f0 },
	{ 0x20, 0x500000f0 },
	{ 0x21, 0x430000f0 },
	{ 0x22, 0x430000f0 },
	{} /* terminator */
};

static void cs420x_fixup_gpio_13(struct hda_codec *codec,
				 const struct hda_fixup *fix, int action)
{
	if (action == HDA_FIXUP_ACT_PRE_PROBE) {
		struct cs_spec *spec = codec->spec;

		spec->gpio_eapd_hp = 2; /* GPIO1 = headphones */
		spec->gpio_eapd_speaker = 8; /* GPIO3 = speakers */
		spec->gpio_mask = spec->gpio_dir =
			spec->gpio_eapd_hp | spec->gpio_eapd_speaker;
	}
}

static void cs420x_fixup_gpio_23(struct hda_codec *codec,
				 const struct hda_fixup *fix, int action)
{
	if (action == HDA_FIXUP_ACT_PRE_PROBE) {
		struct cs_spec *spec = codec->spec;

		spec->gpio_eapd_hp = 4; /* GPIO2 = headphones */
		spec->gpio_eapd_speaker = 8; /* GPIO3 = speakers */
		spec->gpio_mask = spec->gpio_dir =
			spec->gpio_eapd_hp | spec->gpio_eapd_speaker;
	}
}

static const struct hda_fixup cs420x_fixups[] = {
	[CS420X_MBP53] = {
		.type = HDA_FIXUP_PINS,
		.v.pins = mbp53_pincfgs,
		.chained = true,
		.chain_id = CS420X_APPLE,
	},
	[CS420X_MBP55] = {
		.type = HDA_FIXUP_PINS,
		.v.pins = mbp55_pincfgs,
		.chained = true,
		.chain_id = CS420X_GPIO_13,
	},
	[CS420X_IMAC27] = {
		.type = HDA_FIXUP_PINS,
		.v.pins = imac27_pincfgs,
		.chained = true,
		.chain_id = CS420X_GPIO_13,
	},
	[CS420X_GPIO_13] = {
		.type = HDA_FIXUP_FUNC,
		.v.func = cs420x_fixup_gpio_13,
	},
	[CS420X_GPIO_23] = {
		.type = HDA_FIXUP_FUNC,
		.v.func = cs420x_fixup_gpio_23,
	},
	[CS420X_MBP101] = {
		.type = HDA_FIXUP_PINS,
		.v.pins = mbp101_pincfgs,
		.chained = true,
		.chain_id = CS420X_GPIO_13,
	},
	[CS420X_MBP81] = {
		.type = HDA_FIXUP_VERBS,
		.v.verbs = (const struct hda_verb[]) {
			/* internal mic ADC2: right only, single ended */
			{0x11, AC_VERB_SET_COEF_INDEX, IDX_ADC_CFG},
			{0x11, AC_VERB_SET_PROC_COEF, 0x102a},
			{}
		},
		.chained = true,
		.chain_id = CS420X_GPIO_13,
	},
	[CS420X_MBA42] = {
		.type = HDA_FIXUP_PINS,
		.v.pins = mba42_pincfgs,
		.chained = true,
		.chain_id = CS420X_GPIO_13,
	},
};

static struct cs_spec *cs_alloc_spec(struct hda_codec *codec, int vendor_nid)
{
	struct cs_spec *spec;

	spec = kzalloc_obj(*spec);
	if (!spec)
		return NULL;
	codec->spec = spec;
	spec->vendor_nid = vendor_nid;
	codec->power_save_node = 1;
	snd_hda_gen_spec_init(&spec->gen);

	return spec;
}

static int cs420x_probe(struct hda_codec *codec)
{
	int err;

	codec->single_adc_amp = 1;

	snd_hda_pick_fixup(codec, cs420x_models, cs420x_fixup_tbl,
			   cs420x_fixups);
	snd_hda_apply_fixup(codec, HDA_FIXUP_ACT_PRE_PROBE);

	err = cs_parse_auto_config(codec);
	if (err < 0)
		return err;

	snd_hda_apply_fixup(codec, HDA_FIXUP_ACT_PROBE);

	return 0;
}

/*
 * CS4208 support:
 * Its layout is no longer compatible with CS4206/CS4207
 */
enum {
	CS4208_MAC_AUTO,
	CS4208_MBA6,
	CS4208_MBP11,
	CS4208_MACMINI,
	CS4208_MB81,
	CS4208_GPIO0,
};

static const struct hda_model_fixup cs4208_models[] = {
	{ .id = CS4208_GPIO0, .name = "gpio0" },
	{ .id = CS4208_MBA6, .name = "mba6" },
	{ .id = CS4208_MBP11, .name = "mbp11" },
	{ .id = CS4208_MACMINI, .name = "macmini" },
	{ .id = CS4208_MB81, .name = "mb81" },
	{}
};

static const struct hda_quirk cs4208_fixup_tbl[] = {
	SND_PCI_QUIRK_VENDOR(0x106b, "Apple", CS4208_MAC_AUTO),
	{} /* terminator */
};

/* codec SSID matching */
static const struct hda_quirk cs4208_mac_fixup_tbl[] = {
	SND_PCI_QUIRK(0x106b, 0x5d00, "MacBookPro 11,1", CS4208_MBP11),
	SND_PCI_QUIRK(0x106b, 0x5e00, "MacBookPro 11,2", CS4208_MBP11),
	SND_PCI_QUIRK(0x106b, 0x6400, "MacBook 8,1", CS4208_MB81),
	SND_PCI_QUIRK(0x106b, 0x6c00, "MacMini 7,1", CS4208_MACMINI),
	SND_PCI_QUIRK(0x106b, 0x7100, "MacBookAir 6,1", CS4208_MBA6),
	SND_PCI_QUIRK(0x106b, 0x7200, "MacBookAir 6,2", CS4208_MBA6),
	SND_PCI_QUIRK(0x106b, 0x7800, "MacPro 6,1", CS4208_MACMINI),
	SND_PCI_QUIRK(0x106b, 0x7b00, "MacBookPro 12,1", CS4208_MBP11),
	SND_PCI_QUIRK(0x106b, 0x7f00, "iMac 16,1", CS4208_MBP11),
	{} /* terminator */
};

static void cs4208_fixup_gpio0(struct hda_codec *codec,
			       const struct hda_fixup *fix, int action)
{
	if (action == HDA_FIXUP_ACT_PRE_PROBE) {
		struct cs_spec *spec = codec->spec;

		spec->gpio_eapd_hp = 0;
		spec->gpio_eapd_speaker = 1;
		spec->gpio_mask = spec->gpio_dir =
			spec->gpio_eapd_hp | spec->gpio_eapd_speaker;
	}
}

static const struct hda_fixup cs4208_fixups[];

/* remap the fixup from codec SSID and apply it */
static void cs4208_fixup_mac(struct hda_codec *codec,
			     const struct hda_fixup *fix, int action)
{
	if (action != HDA_FIXUP_ACT_PRE_PROBE)
		return;

	codec->fixup_id = HDA_FIXUP_ID_NOT_SET;
	snd_hda_pick_fixup(codec, NULL, cs4208_mac_fixup_tbl, cs4208_fixups);
	if (codec->fixup_id == HDA_FIXUP_ID_NOT_SET)
		codec->fixup_id = CS4208_GPIO0; /* default fixup */
	snd_hda_apply_fixup(codec, action);
}

/* MacMini 7,1 has the inverted jack detection */
static void cs4208_fixup_macmini(struct hda_codec *codec,
				 const struct hda_fixup *fix, int action)
{
	static const struct hda_pintbl pincfgs[] = {
		{ 0x18, 0x00ab9150 }, /* mic (audio-in) jack: disable detect */
		{ 0x21, 0x004be140 }, /* SPDIF: disable detect */
		{ }
	};

	if (action == HDA_FIXUP_ACT_PRE_PROBE) {
		/* HP pin (0x10) has an inverted detection */
		codec->inv_jack_detect = 1;
		/* disable the bogus Mic and SPDIF jack detections */
		snd_hda_apply_pincfgs(codec, pincfgs);
	}
}

static int cs4208_spdif_sw_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct hda_codec *codec = snd_kcontrol_chip(kcontrol);
	struct cs_spec *spec = codec->spec;
	hda_nid_t pin = spec->gen.autocfg.dig_out_pins[0];
	int pinctl = ucontrol->value.integer.value[0] ? PIN_OUT : 0;

	snd_hda_set_pin_ctl_cache(codec, pin, pinctl);
	return spec->spdif_sw_put(kcontrol, ucontrol);
}

/* hook the SPDIF switch */
static void cs4208_fixup_spdif_switch(struct hda_codec *codec,
				      const struct hda_fixup *fix, int action)
{
	if (action == HDA_FIXUP_ACT_BUILD) {
		struct cs_spec *spec = codec->spec;
		struct snd_kcontrol *kctl;

		if (!spec->gen.autocfg.dig_out_pins[0])
			return;
		kctl = snd_hda_find_mixer_ctl(codec, "IEC958 Playback Switch");
		if (!kctl)
			return;
		spec->spdif_sw_put = kctl->put;
		kctl->put = cs4208_spdif_sw_put;
	}
}

static const struct hda_pcm_stream cs4208_mb81_dig_playback = {
	.channels_min = 4,
	.channels_max = 4,
	.rates = SNDRV_PCM_RATE_44100,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.maxbps = 16,
};

/*
 * Although the TDM frame carries 4 slots, the two left-side MAX98357B amps
 * both latch slot 4 (ch 0 = FL) and the two right-side amps latch slot 12
 * (ch 1 = FR); slots 0 and 16 (ch 2/ch 3) are unused.  Mark ch 2/ch 3 NA so
 * userspace treats the speakers as stereo rather than 4.0 surround.
 */
static const struct snd_pcm_chmap_elem cs4208_mb81_chmaps[] = {
	{ .channels = 4,
	  .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR,
		   SNDRV_CHMAP_NA, SNDRV_CHMAP_NA } },
	{ }
};

static int cs4208_mb81_dig_playback_prepare(struct hda_pcm_stream *hinfo,
					    struct hda_codec *codec,
					    unsigned int stream_tag,
					    unsigned int format,
					    struct snd_pcm_substream *substream)
{
	struct cs_spec *spec = codec->spec;
	int err;

	err = snd_hda_multi_out_dig_prepare(codec, &spec->gen.multiout,
					    stream_tag, format, substream);
	if (err < 0)
		return err;

	snd_hda_codec_write(codec, hinfo->nid, 0, AC_VERB_SET_CVT_CHAN_COUNT,
			    substream->runtime->channels - 1);
	return 0;
}

static void cs4208_mb81_hp_cb(struct hda_codec *codec,
			      struct hda_jack_callback *cb)
{
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81 = spec->mb81;
	bool hp_present;

	cs_automute(codec);
	if (!mb81 || READ_ONCE(mb81->hs_stopping))
		return;

	hp_present = cs4208_mb81_hp_present(codec);
	mutex_lock(&mb81->hs_mutex);
	if (READ_ONCE(mb81->hs_stopping))
		goto out_unlock;

	if (hp_present) {
		mb81->hs_seq++;
		mb81->hs_detected = false;
		if (READ_ONCE(mb81->ready)) {
			/*
			 * Debounce 3.5 mm TRRS insertion (matches Cirrus INF
			 * URSettlingTime = 500 ms) and pin runtime PM across
			 * the debounce window so short autosuspend delays do
			 * not cancel pending detection.
			 */
			cs4208_mb81_acquire_pm_locked(mb81);
			mod_delayed_work(system_freezable_power_efficient_wq,
					 &mb81->hs_detect_work,
					 msecs_to_jiffies(500));
		} else {
			mb81->need_boot_detect = true;
		}
	} else {
		/*
		 * On unplug, cancel pending detection and clear pin 0x18
		 * synchronously under hs_mutex (which is never held across
		 * sleeps) so userspace sees the disconnect immediately.
		 */
		cancel_delayed_work(&mb81->hs_detect_work);
		mb81->hs_seq++;
		mb81->need_boot_detect = false;
		cs4208_mb81_release_pm_locked(mb81);
		cs4208_mb81_reset_hs_state(codec, true);
		cs4208_mb81_sync_mic_jack(codec, READ_ONCE(mb81->ready));
	}
out_unlock:
	mutex_unlock(&mb81->hs_mutex);
}

/*
 * MacBook 8,1 drives 4x MAX98357B TDM digital speaker amplifiers via
 * digital pin 0x1d (converter 0x0a) enabled by GPIO0, and gates the
 * combo-jack HS3/HS4 DFETs via GPIO4 and GPIO5.
 */
static void cs4208_fixup_mb81(struct hda_codec *codec,
			      const struct hda_fixup *fix, int action)
{
	static const struct hda_pintbl pincfgs[] = {
		{ 0x10, 0x002b4020 }, /* Headphone */
		{ 0x11, 0x400000f0 },
		{ 0x12, 0x400000f0 },
		{ 0x13, 0x400000f0 },
		{ 0x14, 0x400000f0 },
		{ 0x15, 0x400000f0 },
		{ 0x16, 0x400000f0 },
		{ 0x17, 0x400000f0 },
		{ 0x18, 0x00ab9030 }, /* Headset Mic */
		{ 0x19, 0x90a60100 }, /* Internal Mic */
		{ 0x1a, 0x400000f0 },
		{ 0x1b, 0x400000f0 },
		{ 0x1c, 0x400000f0 },
		{ 0x1d, 0x904600f0 }, /* Internal TDM speaker digital out */
		{ 0x1e, 0x400000f0 },
		{ 0x1f, 0x400000f0 },
		{ 0x20, 0x400000f0 },
		{ 0x21, 0x400000f0 },
		{ 0x22, 0x400000f0 },
		{ }
	};
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81;
	struct hda_jack_callback *cb;
	struct hda_jack_tbl *jack;
	struct snd_kcontrol *kctl;
	hda_nid_t hp_pin, dig_nid;
	int err;

	switch (action) {
	case HDA_FIXUP_ACT_PRE_PROBE:
		mb81 = kzalloc_obj(*mb81);
		if (!mb81) {
			codec_err(codec,
				  "Failed to allocate MacBook 8,1 fixup data\n");
			return;
		}
		mb81->codec = codec;
		mb81->hs_switch = CS4208_HS_SW_HEADPHONE;
		mutex_init(&mb81->gpio_mutex);
		mutex_init(&mb81->hs_mutex);
		INIT_DELAYED_WORK(&mb81->hs_detect_work,
				  cs4208_mb81_hs_detect_work);
		init_completion(&mb81->hs_stop_comp);
		init_completion(&mb81->dev_free_done);
		spec->mb81 = mb81;
		snd_hda_apply_pincfgs(codec, pincfgs);
		codec->single_adc_amp = 1;
		spec->gen.mic_autoswitch_hook = cs4208_mb81_mic_autoswitch;
		spec->gen.stream_digital_playback = &cs4208_mb81_dig_playback;
		spec->gpio_eapd_hp = 0x30;      /* GPIO4 + GPIO5 (HS3/HS4 DFETs) */
		spec->gpio_eapd_speaker = 0x31; /* GPIO0 (amp) + GPIO4 + GPIO5 */
		spec->gpio_mask = 0x31;         /* GPIO0 + GPIO4 + GPIO5 */
		spec->gpio_dir = 0x31;          /* GPIO0, GPIO4, GPIO5 outputs */
		spec->gpio_data = spec->gpio_eapd_speaker;
		break;
	case HDA_FIXUP_ACT_PROBE:
		if (!spec->mb81)
			return;
		/*
		 * Keep headset mic pin 0x18 powered in D0 while AFG is active:
		 * pin 0x18 has no mechanical jack-sense switch and its hardware
		 * unsol is disabled, so add_pin_power_ctls()'s
		 * pin_power_up_callback never runs to set path->pin_enabled,
		 * leaving is_active_nid() skipping pin 0x18 in D3 unless
		 * pin_fixed is set via snd_hda_gen_fix_pin_power().
		 */
		err = snd_hda_gen_fix_pin_power(codec, 0x18);
		if (err < 0)
			codec_warn(codec,
				   "Failed to fix pin 0x18 power: %d\n", err);
		hp_pin = cs4208_mb81_hp_pin(codec);
		if (hp_pin && is_jack_detectable(codec, hp_pin)) {
			cb = snd_hda_jack_detect_enable_callback(codec, hp_pin,
								 cs4208_mb81_hp_cb);
			if (IS_ERR(cb))
				codec_warn(codec,
					   "Failed to register HP jack callback: %pe\n",
					   cb);
		}
		/*
		 * Enable the digital speaker converter before control build so
		 * IEC958 starts unmuted; upper byte sets DIGI_CONVERT_2 (0x01)
		 * matching Apple firmware.
		 */
		dig_nid = spec->gen.multiout.dig_out_nid;
		if (dig_nid)
			snd_hda_codec_write_cache(codec, dig_nid, 0,
						  AC_VERB_SET_DIGI_CONVERT_1,
						  AC_DIG1_ENABLE |
						  AC_DIG1_COPYRIGHT |
						  (0x01 << 8));
		break;
	case HDA_FIXUP_ACT_BUILD:
		if (!spec->mb81)
			return;
		/*
		 * Pin 0x18 has no mechanical jack-sense switch; prevent
		 * snd_hda_jack_report_sync() from reporting it concurrently
		 * with cs4208_mb81_sync_mic_jack() and disable its hardware
		 * unsol response (cached in regmap so resume keeps it off).
		 */
		jack = snd_hda_jack_tbl_get(codec, 0x18);
		if (jack)
			jack->block_report = 1;
		snd_hda_codec_write_cache(codec, 0x18, 0,
					  AC_VERB_SET_UNSOLICITED_ENABLE, 0);
		/*
		 * Never mirror 2-channel analog HP playback onto the 4-channel
		 * TDM speaker converter or clamp HP stream capabilities to it.
		 * Follow controls_rwsem -> spdif_mutex ordering and drop WRITE
		 * permission before clearing share_spdif so concurrent ioctls
		 * during reconfig cannot race and leave share_spdif stuck at 1.
		 */
		scoped_guard(rwsem_write, &codec->card->controls_rwsem) {
			kctl = spec->gen.multiout.share_spdif_kctl;
			if (kctl)
				kctl->vd[0].access &= ~SNDRV_CTL_ELEM_ACCESS_WRITE;
			scoped_guard(mutex, &codec->spdif_mutex)
				spec->gen.multiout.share_spdif = 0;
			if (kctl)
				snd_ctl_notify(codec->card,
					       SNDRV_CTL_EVENT_MASK_INFO |
					       SNDRV_CTL_EVENT_MASK_VALUE,
					       &kctl->id);
		}
		break;
	}
}

static int cs_build_pcms(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;
	int err;

	err = snd_hda_gen_build_pcms(codec);
	if (err < 0)
		return err;

	if (spec->mb81 && spec->gen.pcm_rec[1] &&
	    spec->gen.multiout.dig_out_nid) {
		struct hda_pcm_stream *hinfo =
			&spec->gen.pcm_rec[1]->stream[SNDRV_PCM_STREAM_PLAYBACK];

		hinfo->chmap = cs4208_mb81_chmaps;
		hinfo->ops.prepare = cs4208_mb81_dig_playback_prepare;
	}

	return 0;
}

static const struct hda_fixup cs4208_fixups[] = {
	[CS4208_MBA6] = {
		.type = HDA_FIXUP_PINS,
		.v.pins = mba6_pincfgs,
		.chained = true,
		.chain_id = CS4208_GPIO0,
	},
	[CS4208_MBP11] = {
		.type = HDA_FIXUP_FUNC,
		.v.func = cs4208_fixup_spdif_switch,
		.chained = true,
		.chain_id = CS4208_GPIO0,
	},
	[CS4208_MACMINI] = {
		.type = HDA_FIXUP_FUNC,
		.v.func = cs4208_fixup_macmini,
		.chained = true,
		.chain_id = CS4208_GPIO0,
	},
	[CS4208_MB81] = {
		.type = HDA_FIXUP_FUNC,
		.v.func = cs4208_fixup_mb81,
	},
	[CS4208_GPIO0] = {
		.type = HDA_FIXUP_FUNC,
		.v.func = cs4208_fixup_gpio0,
	},
	[CS4208_MAC_AUTO] = {
		.type = HDA_FIXUP_FUNC,
		.v.func = cs4208_fixup_mac,
	},
};

/* correct the 0dB offset of input pins */
static void cs4208_fix_amp_caps(struct hda_codec *codec, hda_nid_t adc)
{
	unsigned int caps;

	caps = query_amp_caps(codec, adc, HDA_INPUT);
	caps &= ~(AC_AMPCAP_OFFSET);
	caps |= 0x02;
	snd_hda_override_amp_caps(codec, adc, HDA_INPUT, caps);
}

static int cs4208_probe(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;
	int err;

	/* exclude NID 0x10 (HP) from output volumes due to different steps */
	spec->gen.out_vol_mask = 1ULL << 0x10;

	snd_hda_pick_fixup(codec, cs4208_models, cs4208_fixup_tbl,
			   cs4208_fixups);
	snd_hda_apply_fixup(codec, HDA_FIXUP_ACT_PRE_PROBE);
	if (codec->fixup_id == CS4208_MB81 && !spec->mb81)
		return -ENOMEM;

	snd_hda_override_wcaps(codec, 0x18,
			       get_wcaps(codec, 0x18) | AC_WCAP_STEREO);
	cs4208_fix_amp_caps(codec, 0x18);
	cs4208_fix_amp_caps(codec, 0x1b);
	cs4208_fix_amp_caps(codec, 0x1c);

	err = cs_parse_auto_config(codec);
	if (err < 0)
		return err;

	snd_hda_apply_fixup(codec, HDA_FIXUP_ACT_PROBE);

	return 0;
}

static int cs_suspend(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81 = spec ? spec->mb81 : NULL;
	bool shutting_down = cs_is_shutting_down();

	if (!mb81)
		return 0;

	if (shutting_down) {
		/*
		 * On shutdown, abort any in-flight detection and drain
		 * hs_mutex without waiting on runtime PM (lock order is
		 * always runtime PM -> hs_mutex).
		 */
		WRITE_ONCE(mb81->hs_stopping, true);
		complete_all(&mb81->hs_stop_comp);
	}

	/*
	 * Use non-sync cancel_delayed_work() under hs_mutex:
	 * cancel_delayed_work_sync() would deadlock if hs_detect_work is
	 * blocked in snd_hda_power_up().  An in-flight hs_detect_work cannot
	 * overlap runtime suspend (it holds snd_hda_power_up()) or S3/S4
	 * (system_freezable_power_efficient_wq is drained before
	 * dpm_suspend()), and on shutdown hs_stopping skips all verbs in
	 * out_abort.
	 */
	mutex_lock(&mb81->hs_mutex);
	cancel_delayed_work(&mb81->hs_detect_work);
	mb81->hs_seq++;
	cs4208_mb81_release_pm_locked(mb81);
	if (shutting_down)
		cs4208_mb81_reset_hs_state(codec, false);
	mutex_unlock(&mb81->hs_mutex);
	return 0;
}

static void cs_remove(struct hda_codec *codec)
{
	struct cs_spec *spec = codec->spec;
	struct cs4208_mb81_data *mb81 = spec ? spec->mb81 : NULL;

	if (mb81) {
		if (mb81->snd_dev_added) {
			if (!READ_ONCE(codec->card->releasing))
				snd_device_free(codec->card, mb81);
			wait_for_completion(&mb81->dev_free_done);
		} else {
			cs4208_mb81_stop_detect(mb81);
		}
		mutex_destroy(&mb81->hs_mutex);
		mutex_destroy(&mb81->gpio_mutex);
		kfree(mb81);
		spec->mb81 = NULL;
	}
	snd_hda_gen_remove(codec);
}

static void cs_unsol_event(struct hda_codec *codec, unsigned int res)
{
	struct cs_spec *spec = codec->spec;

	if (!spec || !spec->mb81) {
		snd_hda_jack_unsol_event(codec, res);
		return;
	}

	/*
	 * Pin runtime PM across jack unsol handling so it cannot overlap
	 * runtime resume (snd_hda_jack_set_dirty_all -> cs_init) and the
	 * lock order remains strictly runtime PM -> hs_mutex.
	 */
	if (snd_hda_power_up(codec) >= 0)
		snd_hda_jack_unsol_event(codec, res);
	snd_hda_power_down(codec);
}

static int cs_codec_probe(struct hda_codec *codec,
			  const struct hda_device_id *id)
{
	struct cs_spec *spec;
	int err;

	spec = cs_alloc_spec(codec, id->driver_data);
	if (!spec)
		return -ENOMEM;
	spec->gen.automute_hook = cs_automute;

	if (spec->vendor_nid == CS4208_VENDOR_NID)
		err = cs4208_probe(codec);
	else
		err = cs420x_probe(codec);
	if (err < 0)
		cs_remove(codec);
	return err;
}

static const struct hda_codec_ops cs_codec_ops = {
	.probe = cs_codec_probe,
	.remove = cs_remove,
	.suspend = cs_suspend,
	.build_controls = cs_build_controls,
	.build_pcms = cs_build_pcms,
	.init = cs_init,
	.unsol_event = cs_unsol_event,
	.stream_pm = snd_hda_gen_stream_pm,
};

/*
 * driver entries
 */
static const struct hda_device_id snd_hda_id_cs420x[] = {
	HDA_CODEC_ID_MODEL(0x10134206, "CS4206", CS420X_VENDOR_NID),
	HDA_CODEC_ID_MODEL(0x10134207, "CS4207", CS420X_VENDOR_NID),
	HDA_CODEC_ID_MODEL(0x10134208, "CS4208", CS4208_VENDOR_NID),
	{} /* terminator */
};
MODULE_DEVICE_TABLE(hdaudio, snd_hda_id_cs420x);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Cirrus Logic CS420x HD-audio codec");

static struct hda_codec_driver cs420x_driver = {
	.id = snd_hda_id_cs420x,
	.ops = &cs_codec_ops,
};

module_hda_codec_driver(cs420x_driver);
