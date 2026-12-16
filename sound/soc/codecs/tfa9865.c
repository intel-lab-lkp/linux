// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for the NXP TFA98xx mono class-D speaker amplifiers without a DSP
 *
 * Speaker protection (if any) is done by the host. Register definitions and
 * the initialization sequences are taken from the NXP tfa98xx kernel driver:
 * Copyright (C) 2014-2020 NXP Semiconductors, All Rights Reserved.
 *
 * The TFA9873 and TFA9874 board settings come from the NXP "container" file:
 * the entry of the device at the I2C address holds bitfield writes (TDM slot
 * setup, boost and protection settings) and each profile holds bitfield
 * writes applied when entering it (up to the "default" marker).
 *
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define TFA9865_SYS_CTRL0		0x00
#define TFA9865_SYS_CTRL0_PWDN		0	/* power down */
#define TFA9865_SYS_CTRL0_I2CR		BIT(1)	/* register reset, self clearing */
#define TFA9865_SYS_CTRL0_AMPE		3	/* enable amplifier */
#define TFA9865_SYS_CTRL0_DCA		4	/* enable boost converter */
#define TFA9865_SYS_CTRL1		0x01
#define TFA9865_SYS_CTRL1_MANSCONF	BIT(2)	/* I2C configuration done */
#define TFA9865_SYS_CTRL2		0x02
#define TFA9865_SYS_CTRL2_AUDFS		GENMASK(3, 0)	/* sample rate */
#define TFA9865_REVISIONNUMBER		0x03
#define TFA9865_REVISIONNUMBER_REV	GENMASK(7, 0)
#define TFA9865_REVISIONNUMBER_FAM	GENMASK(15, 8)
#define TFA9865_CLK_GATING_CTRL		0x04
#define TFA9865_CLK_GATING_CTRL_MANAOOSC BIT(6)	/* oscillator off in power down */
#define TFA9865_DEVICE_INFO		0x06
#define TFA9865_DEVICE_INFO_DEVREV	GENMASK(15, 8)
#define TFA9865_HIDE_UNHIDE_KEY		0x0f
#define TFA9865_HIDE_UNHIDE_KEY_UNHIDE	0x5a6b
#define TFA9865_STATUS_FLAGS2		0x12
#define TFA9865_STATUS_FLAGS2_MANSTATE	GENMASK(3, 0)	/* device manager state */
#define TFA9865_TDM_CFG1		0x21
#define TFA9865_TDM_CFG1_TDMSPKS	8	/* slot for the amplifier input */
#define TFA9865_TDM_GAIN		0x5f
#define TFA9865_TDM_GAIN_TDMSPKG	5	/* input attenuation */
#define TFA9865_TDM_GAIN_TDMSPKG_MAX	31
#define TFA9865_KEY1			0xa0
#define TFA9865_KEY2			0xa1
#define TFA9865_KEY1_SEED		0xfb

#define TFA9865_FAMILY			0x98
#define TFA9865_REVISION		0x66

#define TFA9865_MANSTATE_POWERDOWN	0
#define TFA9865_MANSTATE_WAIT_SRC	1

#define TFA9873_REVISIONNUMBER_REV	GENMASK(7, 0)
#define TFA9873_REVISIONNUMBER_MTP	GENMASK(15, 8)	/* A0, B0, C0 */
#define TFA9873_REVISION		0x73
#define TFA9874_REVISION		0x74

/* A bitfield write of the container */
struct tfa9873_bf {
	u16 value;
	u16 field;	/* reg << 8 | pos << 4 | (len - 1) */
};

struct tfa9865_data;

struct tfa9865 {
	const struct tfa9865_data *data;
	struct regmap *regmap;
	struct gpio_desc *reset_gpiod;
	/* Protects powered and unmuted */
	struct mutex lock;
	bool powered;
	bool unmuted;

	/* TFA9873 and TFA9874 settings, written on every power up */
	const struct reg_sequence *opt;
	unsigned int num_opt;
	struct tfa9873_bf *cnt_init;
	unsigned int num_cnt_init;
	struct tfa9873_bf *cnt_prof;
	unsigned int num_cnt_prof;
};

struct tfa9865_data {
	const struct regmap_config *regmap_config;
	const struct snd_soc_component_driver *component;
	struct snd_soc_dai_driver *dai;
	/* identifies the chip and brings it to its initial state */
	int (*init)(struct tfa9865 *tfa9865, struct device *dev);
	unsigned int reset_settle_us;
	u8 revision;
};

/*
 * The amplifier is enabled only while the output path is powered and the
 * stream is unmuted. Enabling it before the I2S clocks run makes it pop.
 */
static int tfa9865_update_ampe(struct tfa9865 *tfa9865)
{
	bool on = tfa9865->powered && tfa9865->unmuted;

	return regmap_update_bits(tfa9865->regmap, TFA9865_SYS_CTRL0,
				  BIT(TFA9865_SYS_CTRL0_AMPE),
				  on ? BIT(TFA9865_SYS_CTRL0_AMPE) : 0);
}

static int tfa9865_ampe_event(struct snd_soc_dapm_widget *w,
			      struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(component);

	guard(mutex)(&tfa9865->lock);
	tfa9865->powered = SND_SOC_DAPM_EVENT_ON(event);

	return tfa9865_update_ampe(tfa9865);
}

static bool tfa9865_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case TFA9865_SYS_CTRL0:		/* I2CR clears itself */
	case TFA9865_HIDE_UNHIDE_KEY:
	case 0x10 ... 0x15:		/* status and interrupt flags */
	case TFA9865_KEY1:
	case TFA9865_KEY2:
	case TFA9865_KEY1_SEED:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config tfa9865_regmap = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = 0xff,

	.volatile_reg = tfa9865_volatile_reg,
	.cache_type = REGCACHE_MAPLE,
};

static const char * const tdmspks_text[] = { "Left", "Right" };
static SOC_ENUM_SINGLE_DECL(tdmspks_enum, TFA9865_TDM_CFG1, TFA9865_TDM_CFG1_TDMSPKS,
			    tdmspks_text);
static const struct snd_kcontrol_new tdmspks_mux = SOC_DAPM_ENUM("Amp Input", tdmspks_enum);
static const struct snd_kcontrol_new amp_switch = SOC_DAPM_SINGLE_VIRT("Switch", 1);

static const struct snd_kcontrol_new tfa9865_controls[] = {
	/* The input attenuation has no documented scale, larger is quieter */
	SOC_SINGLE("Playback Volume", TFA9865_TDM_GAIN, TFA9865_TDM_GAIN_TDMSPKG,
		   TFA9865_TDM_GAIN_TDMSPKG_MAX, 1),
};

static const struct snd_soc_dapm_widget tfa9865_dapm_widgets[] = {
	SND_SOC_DAPM_OUTPUT("OUT"),
	SND_SOC_DAPM_SUPPLY("POWER", TFA9865_SYS_CTRL0, TFA9865_SYS_CTRL0_PWDN, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("BOOST", TFA9865_SYS_CTRL0, TFA9865_SYS_CTRL0_DCA, 0, NULL, 0),
	SND_SOC_DAPM_OUT_DRV_E("AMPE", SND_SOC_NOPM, 0, 0, NULL, 0, tfa9865_ampe_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_SWITCH("Amp", SND_SOC_NOPM, 0, 0, &amp_switch),

	SND_SOC_DAPM_MUX("Amp Input", SND_SOC_NOPM, 0, 0, &tdmspks_mux),
	SND_SOC_DAPM_AIF_IN("AIFINL", "HiFi Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("AIFINR", "HiFi Playback", 1, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route tfa9865_dapm_routes[] = {
	{"OUT", NULL, "AMPE"},
	{"AMPE", NULL, "POWER"},
	{"AMPE", NULL, "BOOST"},
	{"AMPE", NULL, "Amp"},
	{"Amp", "Switch", "Amp Input"},
	{"Amp Input", "Left", "AIFINL"},
	{"Amp Input", "Right", "AIFINR"},
};

static const struct snd_soc_component_driver tfa9865_component = {
	.controls		= tfa9865_controls,
	.num_controls		= ARRAY_SIZE(tfa9865_controls),
	.dapm_widgets		= tfa9865_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(tfa9865_dapm_widgets),
	.dapm_routes		= tfa9865_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(tfa9865_dapm_routes),
	.use_pmdown_time	= 1,
	.endianness		= 1,
};

static const unsigned int tfa9865_rates[] = {
	8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000
};

static int tfa9865_find_sample_rate(unsigned int rate)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(tfa9865_rates); i++)
		if (tfa9865_rates[i] == rate)
			return i;

	return -EINVAL;
}

static int tfa9865_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	int sr;

	/* Only the 32-bit I2S slots configured at reset are supported */
	if (params_physical_width(params) != 32) {
		dev_err(component->dev, "unsupported slot width: %d\n",
			params_physical_width(params));
		return -EINVAL;
	}

	sr = tfa9865_find_sample_rate(params_rate(params));
	if (sr < 0) {
		dev_err(component->dev, "unsupported sample rate: %d\n",
			params_rate(params));
		return sr;
	}

	return snd_soc_component_update_bits(component, TFA9865_SYS_CTRL2,
					     TFA9865_SYS_CTRL2_AUDFS,
					     FIELD_PREP(TFA9865_SYS_CTRL2_AUDFS, sr));
}

static int tfa9865_mute_stream(struct snd_soc_dai *dai, int mute, int stream)
{
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(dai->component);

	guard(mutex)(&tfa9865->lock);
	tfa9865->unmuted = !mute;

	return tfa9865_update_ampe(tfa9865);
}

static const struct snd_soc_dai_ops tfa9865_dai_ops = {
	.hw_params = tfa9865_hw_params,
	.mute_stream = tfa9865_mute_stream,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver tfa9865_dai = {
	.name = "tfa9865-hifi",
	.playback = {
		.stream_name	= "HiFi Playback",
		.formats	= SNDRV_PCM_FMTBIT_S32_LE,
		.rates		= SNDRV_PCM_RATE_8000_48000,
		.rate_min	= 8000,
		.rate_max	= 48000,
		.channels_min	= 1,
		.channels_max	= 2,
	},
	.ops = &tfa9865_dai_ops,
};

static int tfa9865_wait_manstate(struct tfa9865 *tfa9865, unsigned int state)
{
	unsigned int val;

	return regmap_read_poll_timeout(tfa9865->regmap, TFA9865_STATUS_FLAGS2, val,
					FIELD_GET(TFA9865_STATUS_FLAGS2_MANSTATE, val) == state,
					1000, 50000);
}

static const struct reg_sequence tfa9865_b0_init[] = {
	/* "generated code" version 2 for TFA9865 B0 from the NXP driver */
	{ 0x00, 0xf241 },
	{ 0x02, 0x0c28 },
	{ 0x08, 0x009a },
	{ 0x50, 0xc000 },
	{ 0x54, 0x10e0 },
	{ 0x5a, 0x5f5e },
	{ 0x5b, 0x74e2 },
	{ 0x5c, 0xb02b },
	{ 0x5f, 0x00a0 },
	{ 0x62, 0x06c4 },
	{ 0x63, 0x80d4 },
	{ 0x65, 0x0c58 },
	{ 0x67, 0x006e },
	{ 0x68, 0x0820 },
	{ 0x69, 0x0119 },
	{ 0x74, 0x6028 },
	{ 0x75, 0x1daa },
	{ 0x78, 0x0001 },
	{ 0x7c, 0x10f2 },
	{ 0xdd, 0x01b6 },
};

static int tfa9865_init(struct tfa9865 *tfa9865)
{
	struct regmap *regmap = tfa9865->regmap;
	unsigned int seed;
	int ret;

	/*
	 * Start from the register defaults, also when the device stayed
	 * powered (no reset GPIO, driver rebind). This clears MANSCONF, so
	 * the device manager waits in WAIT_SRC below.
	 */
	ret = regmap_write(regmap, TFA9865_SYS_CTRL0, TFA9865_SYS_CTRL0_I2CR);
	if (ret)
		return ret;
	usleep_range(1000, 2000);

	/* The reset changed every register, forget what was read before */
	regcache_drop_region(regmap, 0, tfa9865_regmap.max_register);

	/* Leave power down to make the protected registers accessible */
	regmap_clear_bits(regmap, TFA9865_SYS_CTRL0, BIT(TFA9865_SYS_CTRL0_PWDN));
	regmap_clear_bits(regmap, TFA9865_CLK_GATING_CTRL, TFA9865_CLK_GATING_CTRL_MANAOOSC);
	ret = tfa9865_wait_manstate(tfa9865, TFA9865_MANSTATE_WAIT_SRC);
	if (ret)
		return ret;

	/* Unlock key 1 and key 2 */
	regmap_write(regmap, TFA9865_HIDE_UNHIDE_KEY, 0x5a6b);
	ret = regmap_read(regmap, TFA9865_KEY1_SEED, &seed);
	if (ret)
		return ret;
	regmap_write(regmap, TFA9865_KEY1, seed ^ 0x005a);
	regmap_write(regmap, TFA9865_KEY2, 0x005a);

	ret = regmap_multi_reg_write(regmap, tfa9865_b0_init, ARRAY_SIZE(tfa9865_b0_init));

	/* Lock the keys again */
	regmap_write(regmap, TFA9865_KEY2, 0);
	regmap_write(regmap, TFA9865_KEY1, 0);
	regmap_write(regmap, TFA9865_HIDE_UNHIDE_KEY, 0);
	if (ret)
		return ret;

	/* Go back to power down with the oscillator off */
	regmap_set_bits(regmap, TFA9865_SYS_CTRL0, BIT(TFA9865_SYS_CTRL0_PWDN));
	ret = tfa9865_wait_manstate(tfa9865, TFA9865_MANSTATE_POWERDOWN);
	if (ret)
		return ret;
	regmap_set_bits(regmap, TFA9865_CLK_GATING_CTRL, TFA9865_CLK_GATING_CTRL_MANAOOSC);

	/* Input attenuation used by the vendor configuration */
	regmap_update_bits(regmap, TFA9865_TDM_GAIN,
			   TFA9865_TDM_GAIN_TDMSPKG_MAX << TFA9865_TDM_GAIN_TDMSPKG,
			   5 << TFA9865_TDM_GAIN_TDMSPKG);

	/* Configuration done, let the device manager start on power up */
	return regmap_set_bits(regmap, TFA9865_SYS_CTRL1, TFA9865_SYS_CTRL1_MANSCONF);
}

static int tfa9865_b0_setup(struct tfa9865 *tfa9865, struct device *dev)
{
	unsigned int val, devrev;
	int ret;

	ret = regmap_read(tfa9865->regmap, TFA9865_REVISIONNUMBER, &val);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read revision number\n");

	if (FIELD_GET(TFA9865_REVISIONNUMBER_FAM, val) != TFA9865_FAMILY ||
	    FIELD_GET(TFA9865_REVISIONNUMBER_REV, val) != TFA9865_REVISION)
		return dev_err_probe(dev, -ENODEV, "unknown revision number %#x\n", val);

	ret = regmap_read(tfa9865->regmap, TFA9865_DEVICE_INFO, &val);
	if (ret)
		return ret;

	/* Only the B0 init sequence is known */
	devrev = FIELD_GET(TFA9865_DEVICE_INFO_DEVREV, val);
	if (((devrev >> 2) & 0x3) != 1 || (devrev & 0xf0))
		return dev_err_probe(dev, -ENODEV, "unsupported device revision %#x\n", devrev);

	ret = tfa9865_init(tfa9865);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize\n");

	return 0;
}

static const struct tfa9865_data tfa9865_data = {
	.regmap_config = &tfa9865_regmap,
	.component = &tfa9865_component,
	.dai = &tfa9865_dai,
	.init = tfa9865_b0_setup,
	.reset_settle_us = 1000,
};

/* "optimal settings" of the NXP driver, per TFA9874 revision */
static const struct reg_sequence tfa9874_a0_opt[] = {
	{ 0x02, 0x22a8 }, { 0x51, 0x0020 }, { 0x52, 0x57dc }, { 0x58, 0x16a4 },
	{ 0x61, 0x0110 }, { 0x66, 0x0701 }, { 0x6f, 0x00a3 }, { 0x70, 0x07f8 },
	{ 0x73, 0x0007 }, { 0x74, 0x5068 }, { 0x75, 0x0d28 }, { 0x83, 0x0594 },
	{ 0x84, 0x0001 }, { 0x85, 0x0001 }, { 0x88, 0x0000 }, { 0xc4, 0x2001 },
};

static const struct reg_sequence tfa9874_b0_opt[] = {
	{ 0x02, 0x22a8 }, { 0x51, 0x0020 }, { 0x52, 0x57dc }, { 0x58, 0x16a4 },
	{ 0x61, 0x0110 }, { 0x66, 0x0701 }, { 0x6f, 0x00a3 }, { 0x70, 0x07f8 },
	{ 0x73, 0x0047 }, { 0x74, 0x5068 }, { 0x75, 0x0d28 }, { 0x83, 0x0595 },
	{ 0x84, 0x0001 }, { 0x85, 0x0001 }, { 0x88, 0x0000 }, { 0xc4, 0x2001 },
};

static const struct reg_sequence tfa9874_c0_opt[] = {
	{ 0x02, 0x22c8 }, { 0x52, 0x57dc }, { 0x53, 0x003e }, { 0x56, 0x0400 },
	{ 0x61, 0x0110 }, { 0x6f, 0x00a5 }, { 0x70, 0x07f8 }, { 0x73, 0x0047 },
	{ 0x74, 0x5098 }, { 0x75, 0x8d28 }, { 0x80, 0x0000 }, { 0x83, 0x0799 },
	{ 0x84, 0x0081 },
};

static int tfa9873_write_bf_list(struct tfa9865 *tfa9865,
				 const struct tfa9873_bf *list, unsigned int n)
{
	int ret;

	for (unsigned int i = 0; i < n; i++) {
		unsigned int reg = list[i].field >> 8;
		unsigned int pos = (list[i].field >> 4) & 0xf;
		unsigned int len = (list[i].field & 0xf) + 1;

		ret = regmap_update_bits(tfa9865->regmap, reg,
					 GENMASK(pos + len - 1, pos),
					 (unsigned int)list[i].value << pos);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * Write the revision specific settings. As in the NXP driver, they are
 * protected by key 2 rather than by the hide/unhide key, which is closed
 * again once the keys are written. Both keys are locked afterwards.
 */
static int tfa9873_write_opt(struct tfa9865 *tfa9865)
{
	struct regmap *regmap = tfa9865->regmap;
	unsigned int seed;
	int ret, err;

	if (!tfa9865->num_opt)
		return 0;

	ret = regmap_write(regmap, TFA9865_HIDE_UNHIDE_KEY, TFA9865_HIDE_UNHIDE_KEY_UNHIDE);
	if (ret)
		return ret;
	ret = regmap_read(regmap, TFA9865_KEY1_SEED, &seed);
	if (!ret)
		ret = regmap_write(regmap, TFA9865_KEY1, seed ^ 0x005a);
	if (!ret)
		ret = regmap_write(regmap, TFA9865_KEY2, 0x005a);
	err = regmap_write(regmap, TFA9865_HIDE_UNHIDE_KEY, 0);
	if (!ret)
		ret = err;
	if (!ret)
		ret = regmap_multi_reg_write(regmap, tfa9865->opt, tfa9865->num_opt);

	err = regmap_write(regmap, TFA9865_HIDE_UNHIDE_KEY, TFA9865_HIDE_UNHIDE_KEY_UNHIDE);
	if (!err)
		err = regmap_write(regmap, TFA9865_KEY2, 0);
	if (!err)
		err = regmap_write(regmap, TFA9865_KEY1, 0);
	if (!err)
		err = regmap_write(regmap, TFA9865_HIDE_UNHIDE_KEY, 0);

	return ret ?: err;
}

static int tfa9873_power_up(struct tfa9865 *tfa9865)
{
	int ret;

	ret = tfa9873_write_opt(tfa9865);
	if (ret)
		return ret;

	/*
	 * (Re)write the board settings, the amplifiers can share a reset
	 * line. No I2CR soft reset here: the chip drops I2C writes for a
	 * while after it, losing part of the settings.
	 */
	ret = tfa9873_write_bf_list(tfa9865, tfa9865->cnt_init, tfa9865->num_cnt_init);
	if (ret)
		return ret;
	ret = tfa9873_write_bf_list(tfa9865, tfa9865->cnt_prof, tfa9865->num_cnt_prof);
	if (ret)
		return ret;

	ret = regmap_set_bits(tfa9865->regmap, TFA9865_SYS_CTRL1, TFA9865_SYS_CTRL1_MANSCONF);
	if (ret)
		return ret;

	/* The amplifier is enabled after power up, on unmute */
	ret = regmap_clear_bits(tfa9865->regmap, TFA9865_SYS_CTRL0,
				BIT(TFA9865_SYS_CTRL0_AMPE));
	if (ret)
		return ret;

	/* Leaves power down once the I2S clocks run */
	return regmap_clear_bits(tfa9865->regmap, TFA9865_SYS_CTRL0,
				 BIT(TFA9865_SYS_CTRL0_PWDN));
}

static int tfa9873_amp_event(struct snd_soc_dapm_widget *w,
			     struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(component);
	int ret;

	guard(mutex)(&tfa9865->lock);

	if (SND_SOC_DAPM_EVENT_ON(event)) {
		ret = tfa9873_power_up(tfa9865);
		if (ret)
			return ret;
		tfa9865->powered = true;
		return tfa9865_update_ampe(tfa9865);
	}

	tfa9865->powered = false;
	ret = tfa9865_update_ampe(tfa9865);
	if (ret)
		return ret;

	return regmap_set_bits(tfa9865->regmap, TFA9865_SYS_CTRL0,
			       BIT(TFA9865_SYS_CTRL0_PWDN));
}

static const struct snd_soc_dapm_widget tfa9873_dapm_widgets[] = {
	SND_SOC_DAPM_OUTPUT("OUT"),
	SND_SOC_DAPM_OUT_DRV_E("Amp", SND_SOC_NOPM, 0, 0, NULL, 0, tfa9873_amp_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_AIF_IN("AIFINL", "Playback", 0, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route tfa9873_dapm_routes[] = {
	{"Amp", NULL, "AIFINL"},
	{"OUT", NULL, "Amp"},
};

static const struct snd_soc_component_driver tfa9873_component = {
	.dapm_widgets		= tfa9873_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(tfa9873_dapm_widgets),
	.dapm_routes		= tfa9873_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(tfa9873_dapm_routes),
	.use_pmdown_time	= 1,
	.endianness		= 1,
};

static int tfa9873_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	/* The TDM interface setup comes from the container file */
	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_CBC_CFC)
		return -EINVAL;

	return 0;
}

static const struct snd_soc_dai_ops tfa9873_dai_ops = {
	.set_fmt = tfa9873_set_fmt,
	.mute_stream = tfa9865_mute_stream,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver tfa9873_dai = {
	.name = "tfa9873-hifi",
	.playback = {
		.stream_name	= "Playback",
		.formats	= SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE |
				  SNDRV_PCM_FMTBIT_S32_LE,
		.rates		= SNDRV_PCM_RATE_48000,
		.channels_min	= 1,
		.channels_max	= 2,
	},
	.ops = &tfa9873_dai_ops,
};

/* No cache: the amplifiers can share a reset line */
static const struct regmap_config tfa9873_regmap = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = 0xff,
	.cache_type = REGCACHE_NONE,
};

/* Container descriptor types */
#define TFA9873_DSC_PROFILE		1
#define TFA9873_DSC_BITFIELD		16
#define TFA9873_DSC_DEFAULT		17

#define TFA9873_CNT_NDEV		40
#define TFA9873_CNT_INDEX		46
#define TFA9873_CNT_DEV_LEN		12
#define TFA9873_CNT_PROFILE_LEN		8

/*
 * Container descriptors hold a 24 bit offset. Return the @len bytes at
 * @extra bytes past it, if they are all inside the file.
 */
static const u8 *tfa9873_cnt_ptr(const struct firmware *fw, u32 desc,
				 size_t extra, size_t len)
{
	size_t ofs = desc & 0xffffff, end;

	if (check_add_overflow(ofs, extra, &ofs) ||
	    check_add_overflow(ofs, len, &end) || end > fw->size)
		return NULL;

	return fw->data + ofs;
}

/* A NUL terminated string inside the file, or "" */
static const char *tfa9873_cnt_str(const struct firmware *fw, u32 desc)
{
	const char *s = (const char *)tfa9873_cnt_ptr(fw, desc, 0, 1);

	if (!s || !memchr(s, 0, fw->data + fw->size - (const u8 *)s))
		return "";

	return s;
}

/* Collect the bitfield writes of a list of @n items, up to a "default" marker */
static int tfa9873_cnt_collect(struct device *dev, const struct firmware *fw,
			       const u8 *items, unsigned int n,
			       struct tfa9873_bf **out, unsigned int *num)
{
	struct tfa9873_bf *list;
	unsigned int k = 0;

	list = devm_kcalloc(dev, n, sizeof(*list), GFP_KERNEL);
	if (!list)
		return -ENOMEM;

	for (unsigned int i = 0; i < n; i++) {
		u32 desc = get_unaligned_le32(items + 4 * i);
		const u8 *bf;

		if (desc >> 24 == TFA9873_DSC_DEFAULT)
			break;
		if (desc >> 24 != TFA9873_DSC_BITFIELD)
			continue;
		bf = tfa9873_cnt_ptr(fw, desc, 0, 4);
		if (!bf)
			return -EINVAL;
		list[k].value = get_unaligned_le16(bf);
		list[k].field = get_unaligned_le16(bf + 2);
		/* The field must fit in its 16 bit register */
		if (((list[k].field >> 4) & 0xf) + (list[k].field & 0xf) + 1 > 16)
			return -EINVAL;
		k++;
	}

	*out = list;
	*num = k;

	return 0;
}

/* Collect the bitfield writes of the profile named @profile in a device entry */
static int tfa9873_cnt_profile(struct tfa9865 *tfa9865, struct device *dev,
			       const struct firmware *fw, const u8 *items,
			       unsigned int n, const char *profile)
{
	for (unsigned int i = 0; i < n; i++) {
		u32 desc = get_unaligned_le32(items + 4 * i);
		const u8 *prof = tfa9873_cnt_ptr(fw, desc, 0, TFA9873_CNT_PROFILE_LEN);
		const u8 *pitems;
		unsigned int pn;

		if (desc >> 24 != TFA9873_DSC_PROFILE || !prof)
			continue;
		if (strcmp(tfa9873_cnt_str(fw, get_unaligned_le32(prof + 4)), profile))
			continue;
		/* The count includes the name */
		if (!prof[0])
			return -EINVAL;
		pn = prof[0] - 1;
		pitems = tfa9873_cnt_ptr(fw, desc, TFA9873_CNT_PROFILE_LEN, 4 * pn);
		if (!pitems)
			return -EINVAL;

		return tfa9873_cnt_collect(dev, fw, pitems, pn, &tfa9865->cnt_prof,
					   &tfa9865->num_cnt_prof);
	}

	return -ENOENT;
}

static int tfa9873_parse_container(struct tfa9865 *tfa9865, struct device *dev,
				   const struct firmware *fw, u8 addr,
				   const char *profile)
{
	const u8 *data = fw->data;
	unsigned int ndev;

	if (fw->size < TFA9873_CNT_INDEX || memcmp(data, "PM", 2))
		return -EINVAL;
	ndev = get_unaligned_le16(data + TFA9873_CNT_NDEV);
	if (fw->size - TFA9873_CNT_INDEX < 4 * ndev)
		return -EINVAL;

	for (unsigned int i = 0; i < ndev; i++) {
		u32 desc = get_unaligned_le32(data + TFA9873_CNT_INDEX + 4 * i);
		const u8 *entry = tfa9873_cnt_ptr(fw, desc, 0, TFA9873_CNT_DEV_LEN);
		const u8 *items;
		unsigned int n;
		int ret;

		if (!entry || entry[2] != addr)
			continue;
		n = entry[0];
		items = tfa9873_cnt_ptr(fw, desc, TFA9873_CNT_DEV_LEN, 4 * n);
		if (!items)
			return -EINVAL;

		ret = tfa9873_cnt_collect(dev, fw, items, n, &tfa9865->cnt_init,
					  &tfa9865->num_cnt_init);
		if (ret)
			return ret;

		ret = tfa9873_cnt_profile(tfa9865, dev, fw, items, n, profile);
		if (ret != -ENOENT)
			return ret;

		dev_warn(dev, "no profile '%s'\n", profile);
		return 0;
	}

	return -ENODEV;
}

static int tfa9873_init(struct tfa9865 *tfa9865, struct device *dev)
{
	struct i2c_client *i2c = to_i2c_client(dev);
	const char *fw_name = "tfa98xx.cnt", *profile = "speaker";
	const struct firmware *fw;
	unsigned int val;
	int ret;

	ret = regmap_read(tfa9865->regmap, TFA9865_REVISIONNUMBER, &val);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read revision number\n");

	if (FIELD_GET(TFA9873_REVISIONNUMBER_REV, val) != tfa9865->data->revision)
		return dev_err_probe(dev, -ENODEV, "unknown revision number %#x\n", val);

	/* Without a reset line, start from the register defaults too */
	if (!tfa9865->reset_gpiod) {
		ret = regmap_write(tfa9865->regmap, TFA9865_SYS_CTRL0, TFA9865_SYS_CTRL0_I2CR);
		if (ret)
			return ret;
		/* The chip ignores I2C writes for a while after the reset */
		usleep_range(5000, 6000);
	}

	if (tfa9865->data->revision == TFA9874_REVISION) {
		switch (FIELD_GET(TFA9873_REVISIONNUMBER_MTP, val)) {
		case 0xa:
			tfa9865->opt = tfa9874_a0_opt;
			tfa9865->num_opt = ARRAY_SIZE(tfa9874_a0_opt);
			break;
		case 0xb:
			tfa9865->opt = tfa9874_b0_opt;
			tfa9865->num_opt = ARRAY_SIZE(tfa9874_b0_opt);
			break;
		case 0xc:
			tfa9865->opt = tfa9874_c0_opt;
			tfa9865->num_opt = ARRAY_SIZE(tfa9874_c0_opt);
			break;
		default:
			dev_warn(dev, "no optimal settings for revision %#x\n", val);
			break;
		}
	}

	device_property_read_string(dev, "firmware-name", &fw_name);
	ret = request_firmware(&fw, fw_name, dev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to load %s\n", fw_name);

	ret = tfa9873_parse_container(tfa9865, dev, fw, i2c->addr, profile);
	release_firmware(fw);
	if (ret)
		return dev_err_probe(dev, ret, "no settings for %#x in %s\n",
				     i2c->addr, fw_name);

	dev_dbg(dev, "revision %#x, %u init and %u '%s' settings\n", val,
		tfa9865->num_cnt_init, tfa9865->num_cnt_prof, profile);

	return regmap_set_bits(tfa9865->regmap, TFA9865_SYS_CTRL0,
			       BIT(TFA9865_SYS_CTRL0_PWDN));
}

static const struct tfa9865_data tfa9873_data = {
	.regmap_config = &tfa9873_regmap,
	.component = &tfa9873_component,
	.dai = &tfa9873_dai,
	.init = tfa9873_init,
	.reset_settle_us = 5000,
	.revision = TFA9873_REVISION,
};

static const struct tfa9865_data tfa9874_data = {
	.regmap_config = &tfa9873_regmap,
	.component = &tfa9873_component,
	.dai = &tfa9873_dai,
	.init = tfa9873_init,
	.reset_settle_us = 5000,
	.revision = TFA9874_REVISION,
};

static int tfa9865_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	const struct tfa9865_data *data;
	struct tfa9865 *tfa9865;
	int ret;

	data = i2c_get_match_data(i2c);
	if (!data)
		return -ENODEV;

	tfa9865 = devm_kzalloc(dev, sizeof(*tfa9865), GFP_KERNEL);
	if (!tfa9865)
		return -ENOMEM;
	tfa9865->data = data;

	i2c_set_clientdata(i2c, tfa9865);

	ret = devm_mutex_init(dev, &tfa9865->lock);
	if (ret)
		return ret;

	ret = devm_regulator_get_enable_optional(dev, "vddd");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to enable vddd supply\n");

	tfa9865->reset_gpiod = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(tfa9865->reset_gpiod))
		return dev_err_probe(dev, PTR_ERR(tfa9865->reset_gpiod),
				     "failed to get reset gpio\n");
	if (tfa9865->reset_gpiod) {
		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(tfa9865->reset_gpiod, 0);
		usleep_range(data->reset_settle_us, data->reset_settle_us + 1000);
	}

	tfa9865->regmap = devm_regmap_init_i2c(i2c, data->regmap_config);
	if (IS_ERR(tfa9865->regmap))
		return PTR_ERR(tfa9865->regmap);

	ret = data->init(tfa9865, dev);
	if (ret)
		return ret;

	return devm_snd_soc_register_component(dev, data->component, data->dai, 1);
}

static const struct of_device_id tfa9865_of_match[] = {
	{ .compatible = "nxp,tfa9865", .data = &tfa9865_data },
	{ .compatible = "nxp,tfa9873", .data = &tfa9873_data },
	{ .compatible = "nxp,tfa9874", .data = &tfa9874_data },
	{ }
};
MODULE_DEVICE_TABLE(of, tfa9865_of_match);

static const struct i2c_device_id tfa9865_i2c_id[] = {
	{ .name = "tfa9865", .driver_data = (kernel_ulong_t)&tfa9865_data },
	{ .name = "tfa9873", .driver_data = (kernel_ulong_t)&tfa9873_data },
	{ .name = "tfa9874", .driver_data = (kernel_ulong_t)&tfa9874_data },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tfa9865_i2c_id);

static struct i2c_driver tfa9865_i2c_driver = {
	.driver = {
		.name = "tfa9865",
		.of_match_table = tfa9865_of_match,
	},
	.probe = tfa9865_i2c_probe,
	.id_table = tfa9865_i2c_id,
};
module_i2c_driver(tfa9865_i2c_driver);

MODULE_DESCRIPTION("ASoC NXP TFA98xx speaker amplifier driver");
MODULE_LICENSE("GPL");
