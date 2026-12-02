// SPDX-License-Identifier: GPL-2.0-only
//
// sn622x-sdw-sdca.c -- Senary SN622X SDCA ALSA SoC SoundWire audio driver
//
// Copyright(c) 2025 Senary Semiconductor Corp.
//

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/find.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/soundwire/sdw.h>
#include <linux/soundwire/sdw_registers.h>
#include <linux/soundwire/sdw_type.h>

#include <sound/jack.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/sdca.h>
#include <sound/sdca_asoc.h>
#include <sound/sdca_function.h>
#include <sound/sdca_regmap.h>
#include <sound/sdw.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>

#include "sn622x-sdca.h"
#include "senary-sdca-sdw-common.h"

#define SN622X_LOG_PREFIX	"sn622x"

/* Resume wait after bus re-enumeration (SoundWire SDCA slave pattern). */
#define SN622X_PROBE_TIMEOUT_MS			5000U
#define SN622X_PWR_D0				SDCA_PDE_PS0
#define SN622X_PWR_D3				SDCA_PDE_PS3
#define SN622X_MUTE_ON				1
#define SN622X_PDE_PS_POLL_BUDGET_US		2000000U
#define SN622X_FUN_NEEDS_INIT			BIT(5)
#define SN622X_FUN_HAS_BEEN_RESET		BIT(6)

static const struct senary_sdca_pde_ps_cfg sn622x_pde_cfg = {
	.ps_active = SN622X_PWR_D0,
	.ps_sleep = SN622X_PWR_D3,
	.poll_budget_us = SN622X_PDE_PS_POLL_BUDGET_US,
};

static const struct senary_sdca_fu_dapm_cfg sn622x_fu_cfg = {
	.mute_on = SN622X_MUTE_ON,
	.route_after_mute_min_us = SN622X_ROUTE_AFTER_MUTE_US_MIN,
	.route_after_mute_max_us = SN622X_ROUTE_AFTER_MUTE_US_MAX,
};

#define SN622X_DBG(dev, fmt, ...) dev_dbg(dev, "sn622x: " fmt, ##__VA_ARGS__)

#define sn622x_slave_attached	senary_sdca_slave_attached
#define sn622x_slave_bus_ready	senary_sdca_slave_bus_ready

static bool sn622x_sdca_disco_omits_mic(const struct sdw_slave *slave);

/*
 * SDCA control addresses via SDW_SDCA_CTL(fun, ent, ctl, ch) / SDW_SDCA_MBQ_CTL.
 * Q7.8 speaker volume: PRIM = SCP, SECOND = MBQ on the same FU control.
 * DPN channel enable (SoundWire port SCP) is programmed by the bus/stream core.
 */
#define SN622X_SDCA_U32(r)			((u32)(r))

/* Speaker (function 1) — PDE, CS, FU10 mute/vol */
#define SN622X_REG_RATE_SEL \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_SPEAKER, SN622X_SDCA_ENT_CS01, \
				     SN622X_SDCA_CTL_SAMPLE_FREQ_INDEX, 0))
#define SN622X_REG_MUTE \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_SPEAKER, SN622X_SDCA_ENT_USER_FU10, \
				     SN622X_SDCA_CTL_FU_MUTE, SN622X_SDCA_CH_L))
#define SN622X_REG_RIGHT_MUTE \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_SPEAKER, SN622X_SDCA_ENT_USER_FU10, \
				     SN622X_SDCA_CTL_FU_MUTE, SN622X_SDCA_CH_R))
#define SN622X_REG_VOL \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_SPEAKER, SN622X_SDCA_ENT_USER_FU10, \
				     SN622X_SDCA_CTL_FU_VOLUME, SN622X_SDCA_CH_L))
#define SN622X_REG_CHR_VOL \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_SPEAKER, SN622X_SDCA_ENT_USER_FU10, \
				     SN622X_SDCA_CTL_FU_VOLUME, SN622X_SDCA_CH_R))
/* Q7.8 channel volume: integer in bits 15:8, fraction in bits 7:0 (regmap-sdw-mbq). */
#define SN622X_VOL_Q78(int_part, frac_part) \
	((((unsigned int)(int_part) & 0xff) << 8) | ((unsigned int)(frac_part) & 0xff))
/*
 * FU10 default channel volume programmed in DAPM FU POST_PMU; unmute follows
 * TRIGGER_START.
 */
#define SN622X_SPK_VOL_DEFAULT	SN622X_VOL_Q78(0x00, 0xfa)
#define SN622X_REG_SPEAKER_FUN_STATUS_CTL \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_SPEAKER, SN622X_SDCA_ENT_ENTITY0, \
				     SN622X_SDCA_CTL_FUNCTION_STATUS, 0))

/* Speaker vendor SCP (not SDCA): charge-pump enable value per SN6220 map */
#define SN622X_VENDOR_REG_CHARGE_PUMP	0x00002086u
#define SN622X_CHARGE_PUMP_ENABLE	0x0bu

/* DMIC capture (function 2) */
#define SN622X_REG_DMIC_CAP_MUTE \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_MIC_ARRAY, SN622X_SDCA_ENT_USER_FU20, \
				     SN622X_SDCA_CTL_FU_MUTE, SN622X_SDCA_CH_L))
#define SN622X_REG_DMIC_CAP_CHR_MUTE \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_MIC_ARRAY, SN622X_SDCA_ENT_USER_FU20, \
				     SN622X_SDCA_CTL_FU_MUTE, SN622X_SDCA_CH_R))
#define SN622X_REG_DMIC_CAP_VOL \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_MIC_ARRAY, SN622X_SDCA_ENT_USER_FU20, \
				     SN622X_SDCA_CTL_FU_VOLUME, SN622X_SDCA_CH_L))
#define SN622X_REG_DMIC_CAP_CHR_VOL \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_MIC_ARRAY, SN622X_SDCA_ENT_USER_FU20, \
				     SN622X_SDCA_CTL_FU_VOLUME, SN622X_SDCA_CH_R))
#define SN622X_REG_DMIC_CAP_RATE_SEL \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_MIC_ARRAY, SN622X_SDCA_ENT_CS02, \
				     SN622X_SDCA_CTL_SAMPLE_FREQ_INDEX, 0))
#define SN622X_REG_DMIC_FUN_STATUS_CTL \
	SN622X_SDCA_U32(SDW_SDCA_CTL(SN622X_FUNC_NUM_MIC_ARRAY, SN622X_SDCA_ENT_ENTITY0, \
				     SN622X_SDCA_CTL_FUNCTION_STATUS, 0))

static int sn622x_dapm_pde_event(struct snd_soc_dapm_widget *w,
				 struct snd_kcontrol *kcontrol, int event,
				 unsigned int fun, unsigned int ent)
{
	struct snd_soc_component *component =
		snd_soc_dapm_to_component(w->dapm);
	struct sn622x_sdca_priv *sn622x =
		snd_soc_component_get_drvdata(component);

	if (!sn622x || !sn622x->regmap)
		return -ENODEV;

	return senary_sdca_dapm_pde_event(w, kcontrol, event, fun, ent,
					    sn622x->regmap, &sn622x_pde_cfg,
					    SN622X_LOG_PREFIX);
}

static int sn622x_pde_spk_event(struct snd_soc_dapm_widget *w,
				struct snd_kcontrol *kcontrol, int event)
{
	return sn622x_dapm_pde_event(w, kcontrol, event,
				     SN622X_FUNC_NUM_SPEAKER,
				     SN622X_SDCA_ENT_PDE03);
}

static int sn622x_pde_dmic_event(struct snd_soc_dapm_widget *w,
				 struct snd_kcontrol *kcontrol, int event)
{
	return sn622x_dapm_pde_event(w, kcontrol, event,
				     SN622X_FUNC_NUM_MIC_ARRAY,
				     SN622X_SDCA_ENT_PDE03);
}

static int sn622x_fu_spk_event(struct snd_soc_dapm_widget *w,
			       struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component =
		snd_soc_dapm_to_component(w->dapm);
	struct sn622x_sdca_priv *sn622x =
		snd_soc_component_get_drvdata(component);

	if (!sn622x || !sn622x->regmap)
		return -ENODEV;

	return senary_sdca_fu_mute_event(w, kcontrol, event, sn622x->regmap,
					 SN622X_REG_MUTE, SN622X_REG_RIGHT_MUTE,
					 SN622X_REG_VOL, SN622X_REG_CHR_VOL,
					 SN622X_SPK_VOL_DEFAULT, false,
					 &sn622x_fu_cfg, SN622X_LOG_PREFIX);
}

#define SN622X_DMIC_VOL_DEFAULT	SN622X_VOL_Q78(0xfb, 0x4d)

static int sn622x_fu_dmic_event(struct snd_soc_dapm_widget *w,
				struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component =
		snd_soc_dapm_to_component(w->dapm);
	struct sn622x_sdca_priv *sn622x =
		snd_soc_component_get_drvdata(component);

	if (!sn622x || !sn622x->regmap)
		return -ENODEV;

	return senary_sdca_fu_mute_event(w, kcontrol, event, sn622x->regmap,
					 SN622X_REG_DMIC_CAP_MUTE,
					 SN622X_REG_DMIC_CAP_CHR_MUTE,
					 SN622X_REG_DMIC_CAP_VOL,
					 SN622X_REG_DMIC_CAP_CHR_VOL,
					 SN622X_DMIC_VOL_DEFAULT, false,
					 &sn622x_fu_cfg, SN622X_LOG_PREFIX);
}

/* FU unmute after SDW transport is running (see .trigger START). */
static void sn622x_speaker_fu_unmute(struct device *dev,
				     struct sn622x_sdca_priv *sn622x)
{
	int ret;

	if (!sn622x || !sn622x->regmap || !sn622x_slave_attached(sn622x->slave))
		return;

	ret = regmap_write(sn622x->regmap, SN622X_REG_MUTE, 0);
	if (ret < 0)
		dev_warn(dev, "sn622x: speaker unmute(L) failed (%d)\n", ret);
	ret = regmap_write(sn622x->regmap, SN622X_REG_RIGHT_MUTE, 0);
	if (ret < 0)
		dev_warn(dev, "sn622x: speaker unmute(R) failed (%d)\n", ret);
}

static void sn622x_dmic_fu_unmute(struct device *dev,
				  struct sn622x_sdca_priv *sn622x)
{
	int ret;

	if (!sn622x || !sn622x->regmap || !sn622x_slave_attached(sn622x->slave))
		return;

	ret = regmap_write(sn622x->regmap, SN622X_REG_DMIC_CAP_MUTE, 0);
	if (ret < 0)
		dev_warn(dev, "sn622x: dmic unmute(L) failed (%d)\n", ret);
	ret = regmap_write(sn622x->regmap, SN622X_REG_DMIC_CAP_CHR_MUTE, 0);
	if (ret < 0)
		dev_warn(dev, "sn622x: dmic unmute(R) failed (%d)\n", ret);
}

/* Clear SPEAKER Function Status needs-init / been-reset (write 0x61). Returns 1 if ACKed. */
static int sn622x_speaker_fun_ack_if_needed(struct device *dev,
					    struct sn622x_sdca_priv *sn622x)
{
	struct reg_sequence clear_status =
		REG_SEQ0(SN622X_REG_SPEAKER_FUN_STATUS_CTL, 0x61);
	unsigned int st = 0;
	int ret;

	if (!sn622x || !sn622x->regmap || !sn622x->slave)
		return 0;
	if (sn622x->slave->status != SDW_SLAVE_ATTACHED)
		return 0;

	ret = regmap_read_bypassed(sn622x->regmap,
				   SN622X_REG_SPEAKER_FUN_STATUS_CTL, &st);
	if (ret < 0)
		return 0;
	if (!(st & (SN622X_FUN_NEEDS_INIT | SN622X_FUN_HAS_BEEN_RESET)))
		return 0;

	ret = regmap_multi_reg_write_bypassed(sn622x->regmap, &clear_status, 1);
	if (ret < 0) {
		dev_warn(dev, "sn622x: speaker FUN ACK failed (%d)\n", ret);
		return 0;
	}
	usleep_range(1000, 1500);
	return 1;
}

/*
 * Speaker path setup before streaming: FUN ACK + vendor analog (charge pump).
 * PDE and FU mute/volume are DAPM widgets (MIPI SDCA / sdca_asoc).
 */
static void sn622x_speaker_playback_prepare(struct device *dev,
					    struct sn622x_sdca_priv *sn622x)
{
	if (!sn622x || !sn622x->regmap || !sn622x->slave)
		return;

	mutex_lock(&sn622x->path_lock);

	if (!sn622x_slave_attached(sn622x->slave)) {
		dev_dbg(dev, "sn622x: speaker prepare: skip (not ATTACHED)\n");
		goto out_unlock;
	}

	sn622x_speaker_fun_ack_if_needed(dev, sn622x);

	/*
	 * Enable the speaker charge pump (vendor 0x2086 = 0x0b). FU unmute/volume
	 * is applied later when the DAPM speaker path powers up.
	 */
	{
		unsigned int pump = 0xff;
		struct reg_sequence pump_on =
			REG_SEQ0(SN622X_VENDOR_REG_CHARGE_PUMP, SN622X_CHARGE_PUMP_ENABLE);

		if (regmap_read_bypassed(sn622x->regmap, SN622X_VENDOR_REG_CHARGE_PUMP,
					 &pump) == 0 &&
		    (pump & 0xffu) != SN622X_CHARGE_PUMP_ENABLE) {
			if (regmap_multi_reg_write_bypassed(sn622x->regmap,
							    &pump_on, 1) == 0)
				usleep_range(1000, 1500);
		}
	}

out_unlock:
	mutex_unlock(&sn622x->path_lock);
}

static int sn622x_dmic_apply_defaults(struct device *dev,
				      struct sn622x_sdca_priv *sn622x);

/* DMIC vendor init table; run when analog not yet restored for this attach. */
static void sn622x_restore_dmic_analog(struct device *dev,
				       struct sn622x_sdca_priv *sn622x,
				       const char *why)
{
	struct reg_sequence clear_dmic =
		REG_SEQ0(SN622X_REG_DMIC_FUN_STATUS_CTL, 0x61);
	int ret;

	if (!sn622x || !sn622x->regmap || !sn622x->slave)
		return;
	if (!sn622x_slave_attached(sn622x->slave)) {
		dev_dbg(dev, "sn622x: restore dmic skip (%s): not ATTACHED\n",
			why ? why : "?");
		return;
	}
	if (sn622x->dmic_analog_restored) {
		dev_dbg(dev, "sn622x: restore dmic skip (%s): already done\n",
			why ? why : "?");
		return;
	}
	if (sn622x_sdca_disco_omits_mic(sn622x->slave)) {
		dev_dbg(dev, "sn622x: restore dmic skip (%s): ACPI DisCo has no MIC\n",
			why ? why : "?");
		return;
	}

	dev_dbg(dev, "sn622x: restore dmic analog (%s)\n", why ? why : "?");

	ret = sn622x_dmic_apply_defaults(dev, sn622x);
	if (ret < 0) {
		dev_warn(dev, "sn622x: restore dmic: init table failed (%d)\n",
			 ret);
		return;
	}

	ret = regmap_multi_reg_write_bypassed(sn622x->regmap, &clear_dmic, 1);
	if (ret < 0) {
		dev_warn(dev, "sn622x: restore dmic: FUN STATUS clear failed (%d)\n",
			 ret);
		return;
	}
	usleep_range(1000, 1500);
	sn622x->dmic_analog_restored = true;
}

/* DMIC vendor/analog after sdw_stream_add_slave; PDE/FU via DAPM. */
static void sn622x_dmic_capture_prepare(struct device *dev,
					struct sn622x_sdca_priv *sn622x,
					bool bringup)
{
	unsigned int st = 0;
	struct reg_sequence clear_dmic =
		REG_SEQ0(SN622X_REG_DMIC_FUN_STATUS_CTL, 0x61);
	int r;

	if (!sn622x || !sn622x->regmap || !sn622x->slave)
		return;
	if (sn622x_sdca_disco_omits_mic(sn622x->slave))
		return;

	mutex_lock(&sn622x->path_lock);

	if (!sn622x_slave_attached(sn622x->slave)) {
		dev_dbg(dev, "sn622x: dmic prepare: skip (not ATTACHED)\n");
		goto out_unlock;
	}

	if (regmap_read_bypassed(sn622x->regmap, SN622X_REG_DMIC_FUN_STATUS_CTL,
				 &st) == 0 &&
	    (st & (SN622X_FUN_NEEDS_INIT | SN622X_FUN_HAS_BEEN_RESET))) {
		sn622x->dmic_analog_restored = false;
		sn622x->dmic_cap_cfg_done = false;
		regmap_multi_reg_write_bypassed(sn622x->regmap, &clear_dmic, 1);
		usleep_range(1000, 1500);
	}

	if (bringup || !sn622x->dmic_analog_restored)
		sn622x_restore_dmic_analog(dev, sn622x,
					   bringup ? "dmic_pmu" : "dmic_recover");

	if (!sn622x->dmic_cap_cfg_done) {
		static const struct reg_sequence cap_cfg[] = {
			REG_SEQ0(0x00002126u, 0x18),
			REG_SEQ0(0x00002127u, 0x01),
			REG_SEQ0(0x000020f3u, 0x30),
		};

		r = regmap_multi_reg_write_bypassed(sn622x->regmap, cap_cfg,
						    ARRAY_SIZE(cap_cfg));
		if (r < 0)
			dev_warn(dev,
				 "sn622x: dmic prepare: cap vendor cfg failed (%d)\n",
				 r);
		else
			sn622x->dmic_cap_cfg_done = true;
	}

	sn622x->dmic_route_latched = true;
	sn622x->dmic_recover_until = 0;

out_unlock:
	mutex_unlock(&sn622x->path_lock);
}

static int sn622x_sdca_mbq_size(struct device *dev, unsigned int reg)
{
	if (!SDW_SDCA_VALID_CTL(reg))
		return 1;

	switch (reg) {
	case SN622X_REG_VOL:
	case SN622X_REG_CHR_VOL:
	case SN622X_REG_DMIC_CAP_VOL:
	case SN622X_REG_DMIC_CAP_CHR_VOL:
		return 2;
	default:
		return 1;
	}
}

static bool sn622x_sdca_volatile_register(struct device *dev, unsigned int reg)
{
	if (!SDW_SDCA_VALID_CTL(reg))
		return true;

	if (SDW_SDCA_CTL_CSEL(reg) == SDCA_CTL_PDE_ACTUAL_PS)
		return true;

	return false;
}

static const struct regmap_sdw_mbq_cfg sn622x_sdca_mbq_cfg = {
	.mbq_size = sn622x_sdca_mbq_size,
};

static const struct regmap_config sn622x_sdca_regmap = {
	.reg_bits = 32,
	.val_bits = 16,
	.volatile_reg = sn622x_sdca_volatile_register,
	.max_register = 0xffffffff,
	.cache_type = REGCACHE_MAPLE,
	.use_single_read = true,
	.use_single_write = true,
};

static int sn622x_parse_sdca_functions(struct sn622x_sdca_priv *sn622x)
{
	struct sdw_slave *slave = sn622x->slave;
	struct device *dev = &slave->dev;
	int i, ret;

	if (!slave->sdca_data.num_functions) {
		dev_dbg(dev, "sn622x: no SDCA function descriptors from DisCo\n");
		return 0;
	}

	for (i = 0; i < slave->sdca_data.num_functions; i++) {
		struct sdca_function_desc *desc = &slave->sdca_data.function[i];
		struct sdca_function_data *fn;
		bool is_mic = false, is_speaker = false;

		switch (desc->type) {
		case SDCA_FUNCTION_TYPE_SMART_MIC:
		case SDCA_FUNCTION_TYPE_SIMPLE_MIC:
			is_mic = true;
			break;
		case SDCA_FUNCTION_TYPE_SMART_AMP:
		case SDCA_FUNCTION_TYPE_SIMPLE_AMP:
		case SDCA_FUNCTION_TYPE_SPEAKER_MIC:
			is_speaker = true;
			break;
		default:
			break;
		}

		if (desc->adr == SN622X_FUNC_NUM_MIC_ARRAY)
			is_mic = true;
		else if (desc->adr == SN622X_FUNC_NUM_SPEAKER)
			is_speaker = true;

		if (!is_mic && !is_speaker)
			continue;

		fn = devm_kzalloc(dev, sizeof(*fn), GFP_KERNEL);
		if (!fn)
			return -ENOMEM;

		fn->desc = desc;
		ret = sdca_parse_function(dev, fn);
		if (ret) {
			dev_warn(dev,
				 "sn622x: sdca_parse_function(%s adr=%u) failed (%d)%s\n",
				 desc->name ? desc->name : "?", desc->adr, ret,
				 fn->num_init_table ?
				 ", keeping ACPI init table" : "");
			if (!fn->num_init_table)
				continue;
		} else {
			dev_dbg(dev,
				"sn622x: parsed SDCA function %s type=%u adr=%u init_writes=%d\n",
				desc->name ? desc->name : "?", desc->type,
				desc->adr, fn->num_init_table);
		}

		if (is_speaker && !sn622x->speaker_func)
			sn622x->speaker_func = fn;
		else if (is_mic && !sn622x->mic_func)
			sn622x->mic_func = fn;
	}

	return 0;
}

static bool sn622x_sdca_disco_omits_mic(const struct sdw_slave *slave)
{
	return senary_sdca_disco_omits_mic(slave, SN622X_FUNC_NUM_MIC_ARRAY);
}

static int sn622x_dmic_oem_fallback_init(struct device *dev,
					 struct sn622x_sdca_priv *sn622x)
{
	int ret;
	const struct reg_sequence dmic_oem_table[] = {
		REG_SEQ0(0x00002041, 0x00),
		/* Omit PPU11 0x40880380 (NACK on SN6220). */
		REG_SEQ0(0x00002105, 0x66),
		REG_SEQ0(0x00002107, 0x26),
		REG_SEQ0(0x00002109, 0x62),
		REG_SEQ0(SN622X_REG_DMIC_CAP_MUTE, 0x00),
		REG_SEQ0(SN622X_REG_DMIC_CAP_CHR_MUTE, 0x00),
		REG_SEQ0(SN622X_REG_DMIC_CAP_VOL, 0x00),
		REG_SEQ0(SN622X_REG_DMIC_CAP_CHR_VOL, 0x00),
		REG_SEQ0(0x408029d8, 0x0c),
		REG_SEQ0(0x408009d8, 0x00),
		REG_SEQ0(0x408029d9, 0x0c),
		REG_SEQ0(0x408009d9, 0x00),
		REG_SEQ0(0x00002140, 0x18),
		REG_SEQ0(0x00002045, 0x01),
	};

	if (!sn622x || !sn622x->regmap || !sn622x->slave)
		return -ENODEV;

	dev_warn_once(dev,
		      "sn622x: using DMIC OEM init fallback (no ACPI init table)\n");
	ret = regmap_multi_reg_write_bypassed(sn622x->regmap, dmic_oem_table,
					      ARRAY_SIZE(dmic_oem_table));
	if (ret < 0) {
		dev_warn(dev, "sn622x: DMIC OEM fallback failed (%d)\n", ret);
		return ret;
	}

	usleep_range(1000, 1500);
	return 0;
}

static int sn622x_dmic_apply_defaults(struct device *dev,
				      struct sn622x_sdca_priv *sn622x)
{
	int ret;

	if (!sn622x || !sn622x->regmap || !sn622x->slave)
		return -ENODEV;

	if (sn622x_sdca_disco_omits_mic(sn622x->slave))
		return 0;

	ret = senary_sdca_write_init_table(dev, sn622x->regmap, sn622x->mic_func,
					   "dmic", SN622X_LOG_PREFIX);
	if (ret == 0) {
		usleep_range(1000, 1500);
		return 0;
	}

	return sn622x_dmic_oem_fallback_init(dev, sn622x);
}

static int sn622x_speaker_apply_defaults(struct device *dev,
					 struct sn622x_sdca_priv *sn622x)
{
	int ret;

	ret = senary_sdca_write_init_table(dev, sn622x->regmap,
					   sn622x->speaker_func, "speaker",
					   SN622X_LOG_PREFIX);
	if (ret == 0) {
		usleep_range(1000, 1500);
		return 0;
	}
	return ret == -ENOENT ? 0 : ret;
}

static int sn622x_sdca_io_init(struct device *dev, struct sdw_slave *slave)
{
	struct sn622x_sdca_priv *sn622x = dev_get_drvdata(dev);
	int ret;
	unsigned int dmic_func_status;
	if (sn622x->hw_init) {
		SN622X_DBG(dev, "io_init: skip (hw_init already true)\n");
		return 0;
	}

	mutex_lock(&sn622x->path_lock);
	if (sn622x->hw_init) {
		mutex_unlock(&sn622x->path_lock);
		return 0;
	}

	senary_sdca_irq_mask_all(slave);
	regcache_cache_only(sn622x->regmap, false);

	if (!sn622x->first_hw_init) {
		/*
		 * Enable runtime PM on first ATTACHED (SDCA SoundWire slave pattern).
		 * Must call pm_runtime_set_active() before pm_runtime_enable().
		 */
		pm_runtime_set_autosuspend_delay(dev, 3000);
		pm_runtime_use_autosuspend(dev);
		pm_runtime_set_active(dev);
		pm_runtime_mark_last_busy(dev);
		pm_runtime_enable(dev);
	}

	pm_runtime_get_noresume(dev);

	/*
	 * Re-attach while PCM is open: skip heavy speaker tables, but still
	 * re-enable regmap I/O, IRQ masks, and FUN status handling (same bus).
	 */
	if (sn622x->first_hw_init &&
	    (sn622x->playback_active || sn622x->dmic_active)) {
		unsigned int spk_func_status;

		dev_dbg(dev, "sn622x: io_init: stream open — minimal re-attach\n");

		if (sn622x->playback_active) {
			ret = regmap_read_bypassed(sn622x->regmap,
						   SN622X_REG_SPEAKER_FUN_STATUS_CTL,
						   &spk_func_status);
			if (ret < 0) {
				dev_dbg(dev,
					"sn622x: io_init: SPEAKER FUN STATUS read failed (%d)\n",
					ret);
			} else if (spk_func_status & (SN622X_FUN_NEEDS_INIT |
						      SN622X_FUN_HAS_BEEN_RESET)) {
				ret = sn622x_speaker_apply_defaults(dev, sn622x);
				if (ret < 0)
					dev_warn(dev,
						 "sn622x: io_init: speaker init table failed (%d)\n",
						 ret);
				usleep_range(5000, 8000);
				if (sn622x->slave->status == SDW_SLAVE_ATTACHED)
					sn622x_speaker_fun_ack_if_needed(dev, sn622x);
			}
		}

		if (sn622x->dmic_active &&
		    !sn622x_sdca_disco_omits_mic(slave)) {
			ret = regmap_read_bypassed(sn622x->regmap,
						   SN622X_REG_DMIC_FUN_STATUS_CTL,
						   &dmic_func_status);
			if (ret < 0) {
				dev_dbg(dev,
					"sn622x: io_init: DMIC FUN STATUS read failed (%d)\n",
					ret);
			} else if (dmic_func_status & (SN622X_FUN_NEEDS_INIT |
						       SN622X_FUN_HAS_BEEN_RESET) &&
				   sn622x->slave->status == SDW_SLAVE_ATTACHED) {
				struct reg_sequence clear_dmic =
					REG_SEQ0(SN622X_REG_DMIC_FUN_STATUS_CTL, 0x61);

				sn622x->dmic_analog_restored = false;
				sn622x->dmic_cap_cfg_done = false;
				ret = regmap_multi_reg_write_bypassed(sn622x->regmap,
								      &clear_dmic, 1);
				if (ret < 0)
					dev_warn(dev,
						 "sn622x: io_init: DMIC FUN ACK failed (%d)\n",
						 ret);
				else
					usleep_range(1000, 1500);
			}
		}

		regcache_mark_dirty(sn622x->regmap);
		goto io_init_done;
	}

	{
		unsigned int spk_func_status;

		ret = regmap_read_bypassed(sn622x->regmap,
					   SN622X_REG_SPEAKER_FUN_STATUS_CTL,
					   &spk_func_status);
		if (ret < 0) {
			dev_dbg(dev,
				"sn622x: io_init: SPEAKER FUN STATUS read failed (%d)\n",
				ret);
		} else if (spk_func_status & (SN622X_FUN_NEEDS_INIT |
					      SN622X_FUN_HAS_BEEN_RESET)) {
			ret = sn622x_speaker_apply_defaults(dev, sn622x);
			if (ret < 0)
				dev_warn(dev,
					 "sn622x: io_init: speaker init table failed (%d)\n",
					 ret);
			usleep_range(5000, 8000);
			if (sn622x->slave->status == SDW_SLAVE_ATTACHED)
				sn622x_speaker_fun_ack_if_needed(dev, sn622x);
		}

		if (!sn622x_sdca_disco_omits_mic(slave)) {
			ret = regmap_read_bypassed(sn622x->regmap,
						   SN622X_REG_DMIC_FUN_STATUS_CTL,
						   &dmic_func_status);
			if (ret < 0) {
				dev_dbg(dev,
					"sn622x: io_init: DMIC FUN STATUS read failed (%d)\n",
					ret);
			} else if (dmic_func_status & (SN622X_FUN_NEEDS_INIT |
						       SN622X_FUN_HAS_BEEN_RESET) &&
				   sn622x->slave->status == SDW_SLAVE_ATTACHED) {
				struct reg_sequence clear_dmic =
					REG_SEQ0(SN622X_REG_DMIC_FUN_STATUS_CTL, 0x61);

				sn622x->dmic_analog_restored = false;
				sn622x->dmic_cap_cfg_done = false;
				ret = regmap_multi_reg_write_bypassed(sn622x->regmap,
							      &clear_dmic, 1);
				if (ret < 0)
					dev_warn(dev,
						 "sn622x: io_init: DMIC FUN ACK failed (%d)\n",
						 ret);
				else
					usleep_range(1000, 1500);
			}
		}
	}

io_init_done:

	sn622x->hw_init = true;
	sn622x->first_hw_init = true;

	pm_runtime_put_autosuspend(dev);

	SN622X_DBG(dev, "io_init: complete (hw_init set)\n");
	mutex_unlock(&sn622x->path_lock);
	return 0;
}

static void sn622x_schedule_bus_recover(struct sn622x_sdca_priv *sn622x,
					unsigned int delay_ms)
{
	mod_delayed_work(system_wq, &sn622x->bus_recover_work,
			 msecs_to_jiffies(delay_ms));
}

static bool sn622x_dmic_needs_recover(const struct sn622x_sdca_priv *sn622x)
{
	if (!sn622x->dmic_active || sn622x->dmic_route_latched)
		return false;
	if (sn622x->dmic_recover_until &&
	    time_after(jiffies, sn622x->dmic_recover_until))
		return false;
	return true;
}

/*
 * Deferred bring-up after UNATTACH (external HP mux): runtime PM cleanup,
 * io_init when re-attached, DMIC vendor prepare retries while capture is open.
 */
static void sn622x_bus_recover_work(struct work_struct *work)
{
	struct sn622x_sdca_priv *sn622x =
		container_of(work, struct sn622x_sdca_priv, bus_recover_work.work);
	struct device *dev;
	bool got_pm = false;
	int ret;

	if (!sn622x->slave)
		return;

	dev = &sn622x->slave->dev;

	if (!sn622x_slave_attached(sn622x->slave)) {
		if (sn622x_dmic_needs_recover(sn622x))
			sn622x_schedule_bus_recover(sn622x,
						    SN622X_BUS_RECOVER_DMIC_MS);
		return;
	}

	if (pm_runtime_enabled(dev)) {
		ret = pm_runtime_resume_and_get(dev);
		if (ret == -EACCES)
			return;
		if (ret < 0) {
			dev_dbg(dev, "sn622x: bus_recover: rpm get skipped (%d)\n", ret);
			return;
		}
		if (ret == 0)
			got_pm = true;
	} else if (sn622x->hw_init) {
		return;
	}

	senary_sdca_pm_recover(dev, SN622X_LOG_PREFIX);

	if (!sn622x->hw_init)
		sn622x_sdca_io_init(dev, sn622x->slave);

	if (sn622x_dmic_needs_recover(sn622x) &&
	    (!sn622x->playback_active || !sn622x->dmic_route_latched)) {
		dev_dbg(dev, "sn622x: bus_recover: DMIC capture prepare\n");
		sn622x_dmic_capture_prepare(dev, sn622x, false);
		if (sn622x_dmic_needs_recover(sn622x))
			sn622x_schedule_bus_recover(sn622x,
						    SN622X_BUS_RECOVER_DMIC_MS);
	}

	if (got_pm) {
		pm_runtime_mark_last_busy(dev);
		pm_runtime_put_autosuspend(dev);
	}
}

static int sn622x_sdca_update_status(struct sdw_slave *slave,
				     enum sdw_slave_status status)
{
	struct sn622x_sdca_priv *sn622x = dev_get_drvdata(&slave->dev);

	SN622X_DBG(&slave->dev, "update_status: %s hw_init=%d dev_num=%u\n",
		   senary_sdca_status_str(status), sn622x->hw_init, slave->dev_num);

	if (status == SDW_SLAVE_UNATTACHED) {
		unsigned long prev_unattach = sn622x->last_unattach_jiffies;
		bool stop_dmic_recover = false;

		mutex_lock(&sn622x->path_lock);
		sn622x->hw_init = false;
		sn622x->last_unattach_jiffies = jiffies;
		sn622x->dmic_route_latched = false;
		sn622x->dmic_analog_restored = false;
		sn622x->dmic_cap_cfg_done = false;
		if (prev_unattach &&
		    time_before(jiffies, prev_unattach +
				msecs_to_jiffies(SN622X_UNATTACH_STORM_WINDOW_MS)))
			sn622x->unattach_storm++;
		else
			sn622x->unattach_storm = 1;
		if (sn622x->dmic_active &&
		    sn622x->unattach_storm >= SN622X_UNATTACH_STORM_MAX) {
			dev_warn(&slave->dev,
				 "sn622x: rapid UNATTACH — stop DMIC recover\n");
			sn622x->dmic_active = false;
			sn622x->dmic_recover_until = 0;
			stop_dmic_recover = true;
		} else if (sn622x->dmic_active) {
			sn622x->dmic_recover_until = jiffies + 2 * HZ;
		}
		mutex_unlock(&sn622x->path_lock);

		if (stop_dmic_recover) {
			cancel_delayed_work(&sn622x->bus_recover_work);
		} else {
			sn622x_schedule_bus_recover(sn622x,
						    SN622X_BUS_RECOVER_SETTLE_MS);
		}
	}

	if (status == SDW_SLAVE_ATTACHED) {
		if (sn622x->unattach_storm &&
		    time_after(jiffies, sn622x->last_unattach_jiffies +
			       msecs_to_jiffies(3000)))
			sn622x->unattach_storm = 0;
		senary_sdca_irq_mask_all(slave);
	}

	if (status != SDW_SLAVE_ATTACHED)
		return 0;

	if (sn622x->hw_init) {
		dev_dbg(&slave->dev,
			"sn622x: update_status ATTACHED: io_init already done\n");
		return 0;
	}

	if (sn622x->first_hw_init &&
	    time_before(jiffies, sn622x->last_unattach_jiffies +
			msecs_to_jiffies(SN622X_ATTACH_DEBOUNCE_MS))) {
		unsigned long deadline = sn622x->last_unattach_jiffies +
			msecs_to_jiffies(SN622X_ATTACH_DEBOUNCE_MS);
		unsigned int remain_ms;

		remain_ms = time_before(jiffies, deadline) ?
			jiffies_to_msecs(deadline - jiffies) : 0;
		if (remain_ms)
			usleep_range(remain_ms * 1000, remain_ms * 1000 + 500);

		dev_dbg(&slave->dev,
			"sn622x: io_init after %u ms post-UNATTACH debounce\n",
			remain_ms);
		senary_sdca_pm_recover(&slave->dev, SN622X_LOG_PREFIX);
		return sn622x_sdca_io_init(&slave->dev, slave);
	}

	senary_sdca_pm_recover(&slave->dev, SN622X_LOG_PREFIX);
	return sn622x_sdca_io_init(&slave->dev, slave);
}

static int sn622x_sdca_read_prop(struct sdw_slave *slave)
{
	struct sdw_slave_prop *prop = &slave->prop;
	struct sdw_dpn_prop *dpn;
	unsigned long addr;
	unsigned int bit;
	int nval;
	int i, j;

	sdw_slave_read_lane_mapping(slave);
	prop->scp_int1_mask = SDW_SCP_INT1_BUS_CLASH | SDW_SCP_INT1_PARITY;
	prop->quirks = SDW_SLAVE_QUIRKS_INVALID_INITIAL_PARITY;
	prop->paging_support = true;
	prop->use_domain_irq = true;
	/* dev_num 1 on this link: wake_capable is unsupported on Intel hosts. */
	prop->wake_capable = false;

	/* SN6220: speaker playback (port1); DMIC capture (port3) if DisCo has MIC */
	prop->source_ports = 0;
	if (!sn622x_sdca_disco_omits_mic(slave))
		prop->source_ports = BIT(SN622X_PORT_DMIC_CAPTURE);
	prop->sink_ports = BIT(SN622X_PORT_SPEAKER_PLAYBACK);

	nval = hweight32(prop->source_ports);
	prop->src_dpn_prop = devm_kcalloc(&slave->dev, nval,
					   sizeof(*prop->src_dpn_prop), GFP_KERNEL);
	if (!prop->src_dpn_prop)
		return -ENOMEM;
	i = 0;
	dpn = prop->src_dpn_prop;
	addr = prop->source_ports;
	for_each_set_bit(bit, &addr, 32) {
		dpn[i].num = bit;
		dpn[i].type = SDW_DPN_FULL;
		dpn[i].simple_ch_prep_sm = true;
		dpn[i].ch_prep_timeout = 10;
		i++;
	}
	nval = hweight32(prop->sink_ports);
	prop->sink_dpn_prop = devm_kcalloc(&slave->dev, nval,
					   sizeof(*prop->sink_dpn_prop), GFP_KERNEL);
	if (!prop->sink_dpn_prop)
		return -ENOMEM;
	j = 0;
	dpn = prop->sink_dpn_prop;
	addr = prop->sink_ports;
	for_each_set_bit(bit, &addr, 32) {
		dpn[j].num = bit;
		dpn[j].type = SDW_DPN_FULL;
		dpn[j].simple_ch_prep_sm = true;
		dpn[j].ch_prep_timeout = 10;
		j++;
	}
	prop->clk_stop_timeout = 900;
	/*
	 * Use MIPI simple clock-stop: avoids sdw_bus_wait_for_clk_prep_deprep()
	 * on SDW_BROADCAST_DEV_NUM (15). Kernel logs "slave:15" for that wait,
	 * not a second physical device — SN622X is typically dev_num 6 on LNL.
	 */
	prop->simple_clk_stop_capable = true;
	/*
	 * SN6224: DPN_LaneCtrl writes return -ENODATA
	 * (Command Ignored) and block prepare. Skip lane programming until
	 * DisCo/ACPI provides a valid lane map for this silicon.
	 */
	prop->lane_control_support = false;
	SN622X_DBG(&slave->dev,
		   "read_prop: src_ports=0x%x sink_ports=0x%x disco_omits_mic=%d lane irq paging\n",
		   prop->source_ports, prop->sink_ports,
		   sn622x_sdca_disco_omits_mic(slave));

	return 0;
}

static int sn622x_sdca_flush_pending_irqs(struct sn622x_sdca_priv *sn622x,
					  struct device *dev)
{
	if (!sn622x || !sn622x->slave)
		return 0;

	return senary_sdca_flush_pending_irqs(sn622x->slave, dev, SN622X_LOG_PREFIX,
					    &sn622x->scp_sdca_stat1,
					    &sn622x->scp_sdca_stat2);
}

static int sn622x_sdca_clk_stop(struct sdw_slave *slave,
				enum sdw_clk_stop_mode mode,
				enum sdw_clk_stop_type type)
{
	struct sn622x_sdca_priv *sn622x = dev_get_drvdata(&slave->dev);

	if (!sn622x)
		return 0;

	switch (type) {
	case SDW_CLK_PRE_PREPARE:
		mutex_lock(&sn622x->disable_irq_lock);
		sn622x_sdca_flush_pending_irqs(sn622x, &slave->dev);
		mutex_unlock(&sn622x->disable_irq_lock);
		dev_dbg(&slave->dev, "sn622x: clk_stop PRE_PREPARE\n");
		break;
	case SDW_CLK_POST_DEPREPARE:
		break;
	default:
		break;
	}

	return 0;
}

static int sn622x_sdca_interrupt_callback(struct sdw_slave *slave,
					  struct sdw_slave_intr_status *status)
{
	struct sn622x_sdca_priv *sn622x = dev_get_drvdata(&slave->dev);
	int ret;

	if (!sn622x)
		return 0;

	/*
	 * Bus expects the codec to clear SCP SDCA INT1/2 when cascade is set.
	 * Leaving them set can stall alert handling; do not touch DP0_INT here.
	 */

	SN622X_DBG(&slave->dev,
		   "irq: control_port=%#x sdca_cascade=%u\n",
		   status->control_port, status->sdca_cascade);

	mutex_lock(&sn622x->disable_irq_lock);

	ret = sn622x_sdca_flush_pending_irqs(sn622x, &slave->dev);
	if (ret < 0 && ret != -EBUSY)
		goto io_error;

	SN622X_DBG(&slave->dev, "irq: INT1=0x%x INT2=0x%x\n",
		   sn622x->scp_sdca_stat1, sn622x->scp_sdca_stat2);

	mutex_unlock(&sn622x->disable_irq_lock);
	return 0;

io_error:
	mutex_unlock(&sn622x->disable_irq_lock);
	dev_err_ratelimited(&slave->dev, "%s: IO error (%d)\n", __func__, ret);
	return ret;
}

static const struct sdw_slave_ops sn622x_sdca_slave_ops = {
	.read_prop = sn622x_sdca_read_prop,
	.interrupt_callback = sn622x_sdca_interrupt_callback,
	.update_status = sn622x_sdca_update_status,
	.clk_stop = sn622x_sdca_clk_stop,
};

static int sn622x_sdca_probe(struct snd_soc_component *component)
{
	struct sn622x_sdca_priv *sn622x = snd_soc_component_get_drvdata(component);
	int ret;

	sn622x->component = component;

	if (!sn622x->first_hw_init)
		return 0;

	ret = pm_runtime_resume(component->dev);
	if (ret < 0 && ret != -EACCES)
		return ret;

	return 0;
}

static int sn622x_sdca_pcm_hw_params(struct snd_pcm_substream *substream,
				     struct snd_pcm_hw_params *params,
				     struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct sn622x_sdca_priv *sn622x = snd_soc_component_get_drvdata(component);
	struct sdw_stream_config stream_config = {};
	struct sdw_port_config port_config = {};
	struct sdw_stream_runtime *sdw_stream;
	int port;
	int ret;
	bool got_pm = false;

	sdw_stream = snd_soc_dai_get_dma_data(dai, substream);
	if (!sdw_stream) {
		dev_warn(dai->dev,
			 "sn622x: hw_params: no SDW stream (set_stream not run yet?)\n");
		return -EINVAL;
	}
	if (!sn622x->slave) {
		dev_warn(dai->dev, "sn622x: hw_params: slave NULL\n");
		return -EINVAL;
	}
	/* No stream programming while slave is not ATTACHED (-ENODEV, no bus poll). */
	if (!sn622x_slave_attached(sn622x->slave)) {
		dev_err_ratelimited(dai->dev,
				    "sn622x: hw_params: slave not ATTACHED\n");
		return -ENODEV;
	}

	dev_dbg(dai->dev, "sn622x: hw_params: dai=%s id=%d stream=%s\n",
		dai->name, dai->id, snd_pcm_stream_str(substream));

	ret = pm_runtime_resume_and_get(component->dev);
	if (ret < 0 && ret != -EACCES) {
		dev_err(dai->dev,
			"sn622x: hw_params: pm_runtime_resume_and_get failed (%d)\n",
			ret);
		return ret;
	}
	if (ret == 0)
		got_pm = true;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		if (dai->id == SN622X_DAI_SPEAKER)
			port = SN622X_PORT_SPEAKER_PLAYBACK;
		else {
			ret = -EINVAL;
			goto out;
		}
	} else {
		if (dai->id == SN622X_DAI_DMIC)
			port = SN622X_PORT_DMIC_CAPTURE;
		else {
			ret = -EINVAL;
			goto out;
		}
	}

	/* Fixed 48 kHz; SN622X_FORMATS includes S24_LE for SOF topology matching. */
	if (params_rate(params) != 48000) {
		dev_err(dai->dev, "%s: Rate %d is not supported\n",
			__func__, params_rate(params));
		ret = -EINVAL;
		goto out;
	}

	snd_sdw_params_to_config(substream, params, &stream_config, &port_config);
	stream_config.frame_rate = 48000;
	port_config.num = port;

	ret = sdw_stream_add_slave(sn622x->slave, &stream_config,
				   &port_config, 1, sdw_stream);

	if (ret) {
		dev_err(dai->dev, "%s: sdw_stream_add_slave port %d failed: %d\n",
			__func__, port, ret);
		goto out;
	}

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK &&
	    dai->id == SN622X_DAI_SPEAKER) {
		ret = regmap_write(sn622x->regmap, SN622X_REG_RATE_SEL, 0x01);
		if (ret < 0) {
			dev_err(dai->dev,
				"sn622x: hw_params: speaker rate_sel failed (%d)\n",
				ret);
			goto stream_err;
		}
		sn622x->playback_active |= SN622X_PB_ACTIVE_SPK;
		sn622x_speaker_playback_prepare(dai->dev, sn622x);
	} else if (substream->stream == SNDRV_PCM_STREAM_CAPTURE &&
		   dai->id == SN622X_DAI_DMIC) {
		sn622x->dmic_route_latched = false;
		ret = regmap_write(sn622x->regmap, SN622X_REG_DMIC_CAP_RATE_SEL,
				   0x01);
		if (ret < 0) {
			dev_err(dai->dev,
				"sn622x: hw_params: dmic rate_sel failed (%d)\n",
				ret);
			goto stream_err;
		}
		sn622x_dmic_capture_prepare(dai->dev, sn622x, true);
	}
	ret = 0;
	goto out;

stream_err:
	sdw_stream_remove_slave(sn622x->slave, sdw_stream);
out:
	if (got_pm) {
		pm_runtime_mark_last_busy(component->dev);
		pm_runtime_put_autosuspend(component->dev);
	}
	return ret;
}

static int sn622x_sdca_pcm_hw_free(struct snd_pcm_substream *substream,
				   struct snd_soc_dai *dai)
{
	struct sn622x_sdca_priv *sn622x = snd_soc_component_get_drvdata(dai->component);
	struct sdw_stream_runtime *sdw_stream =
		snd_soc_dai_get_dma_data(dai, substream);

	if (!sn622x->slave)
		return -EINVAL;

	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE &&
	    dai->id == SN622X_DAI_DMIC) {
		mutex_lock(&sn622x->path_lock);
		sn622x->dmic_active = false;
		sn622x->dmic_route_latched = false;
		sn622x->dmic_recover_until = 0;
		mutex_unlock(&sn622x->path_lock);
		cancel_delayed_work_sync(&sn622x->bus_recover_work);
		/*
		 * Closing capture must not drop a deferred io_init (ATTACH
		 * debounce) while the slave is still on the bus.
		 */
		if (sn622x_slave_attached(sn622x->slave) && !sn622x->hw_init)
			sn622x_schedule_bus_recover(sn622x,
						    SN622X_BUS_RECOVER_SETTLE_MS);
	}
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK &&
	    dai->id == SN622X_DAI_SPEAKER)
		sn622x->playback_active &= ~SN622X_PB_ACTIVE_SPK;

	return sdw_stream_remove_slave(sn622x->slave, sdw_stream);
}

static int sn622x_sdca_set_sdw_stream(struct snd_soc_dai *dai, void *sdw_stream,
				      int direction)
{
	snd_soc_dai_dma_data_set(dai, direction, sdw_stream);
	return 0;
}

static void sn622x_sdca_shutdown(struct snd_pcm_substream *substream,
				 struct snd_soc_dai *dai)
{
	snd_soc_dai_set_dma_data(dai, substream, NULL);
}

/*
 * Speaker (SDCA function 1) and DMIC (function 2): one PDE SUPPLY per function.
 * Duplex is two DAPM paths; each stream powers only its own PDE/FU.
 * HP/speaker mux is outside this driver.
 */
static const struct snd_soc_dapm_widget sn622x_sdca_dapm_widgets[] = {
	SND_SOC_DAPM_AIF_IN("SPK RX", "Speaker Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("DMIC TX", "DMic Capture", 0, SND_SOC_NOPM, 0, 0),

	SND_SOC_DAPM_SUPPLY("PDE SPK", SND_SOC_NOPM, 0, 0,
			    sn622x_pde_spk_event,
			    SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_SUPPLY("PDE DMIC", SND_SOC_NOPM, 0, 0,
			    sn622x_pde_dmic_event,
			    SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),

	SND_SOC_DAPM_DAC_E("FU SPK", NULL, SND_SOC_NOPM, 0, 0,
			   sn622x_fu_spk_event,
			   SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_ADC_E("FU DMIC", NULL, SND_SOC_NOPM, 0, 0,
			   sn622x_fu_dmic_event,
			   SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),

	SND_SOC_DAPM_OUTPUT("SPK"),
	SND_SOC_DAPM_INPUT("DMIC"),
};

static const struct snd_soc_dapm_route sn622x_sdca_audio_map[] = {
	{ "FU SPK", NULL, "SPK RX" },
	{ "FU SPK", NULL, "PDE SPK" },
	{ "SPK", NULL, "FU SPK" },

	{ "FU DMIC", NULL, "DMIC" },
	{ "FU DMIC", NULL, "PDE DMIC" },
	{ "DMIC TX", NULL, "FU DMIC" },
};

static int sn622x_sdca_trigger(struct snd_pcm_substream *substream, int cmd,
			      struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct sn622x_sdca_priv *sn622x = snd_soc_component_get_drvdata(component);
	bool got_pm = false;
	int ret;

	if (cmd != SNDRV_PCM_TRIGGER_START &&
	    cmd != SNDRV_PCM_TRIGGER_RESUME &&
	    cmd != SNDRV_PCM_TRIGGER_PAUSE_RELEASE)
		return 0;

	ret = pm_runtime_resume_and_get(component->dev);
	if (ret < 0 && ret != -EACCES)
		return ret;
	if (ret == 0)
		got_pm = true;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK &&
	    dai->id == SN622X_DAI_SPEAKER)
		sn622x_speaker_fu_unmute(dai->dev, sn622x);
	else if (substream->stream == SNDRV_PCM_STREAM_CAPTURE &&
		 dai->id == SN622X_DAI_DMIC) {
		sn622x->dmic_active = true;
		if (!sn622x->dmic_route_latched)
			sn622x_dmic_capture_prepare(dai->dev, sn622x, false);
		sn622x_dmic_fu_unmute(dai->dev, sn622x);
	}

	if (got_pm) {
		pm_runtime_mark_last_busy(component->dev);
		pm_runtime_put_autosuspend(component->dev);
	}
	return 0;
}

static const struct snd_soc_dai_ops sn622x_sdca_ops = {
	.hw_params	= sn622x_sdca_pcm_hw_params,
	.hw_free	= sn622x_sdca_pcm_hw_free,
	.trigger	= sn622x_sdca_trigger,
	.set_stream	= sn622x_sdca_set_sdw_stream,
	.shutdown	= sn622x_sdca_shutdown,
};

static struct snd_soc_dai_driver sn622x_sdca_dai[] = {
	{
		.name = "sn622x-sdca-aif",
		.id = SN622X_DAI_SPEAKER,
		.playback = {
			.stream_name = "Speaker Playback",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SN622X_STEREO_RATES,
			.formats = SN622X_FORMATS,
		},
		.ops = &sn622x_sdca_ops,
	},
	{
		.name = "sn622x-sdca-aif2",
		.id = SN622X_DAI_DMIC,
		.capture = {
			.stream_name = "DMic Capture",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SN622X_STEREO_RATES,
			.formats = SN622X_FORMATS,
		},
		.ops = &sn622x_sdca_ops,
	},
};

static const struct snd_soc_component_driver soc_sdca_dev_sn622x = {
	.probe = sn622x_sdca_probe,
	.dapm_widgets = sn622x_sdca_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(sn622x_sdca_dapm_widgets),
	.dapm_routes = sn622x_sdca_audio_map,
	.num_dapm_routes = ARRAY_SIZE(sn622x_sdca_audio_map),
	/* SN6220: no jack detect — HP path switched externally */
	.set_jack = NULL,
	.endianness = 1,
};

int sn622x_sdca_init(struct device *dev, struct regmap *regmap,
		     struct sdw_slave *slave)
{
	struct sn622x_sdca_priv *sn622x;
	int ret;

	sn622x = devm_kzalloc(dev, sizeof(*sn622x), GFP_KERNEL);
	if (!sn622x)
		return -ENOMEM;

	dev_set_drvdata(dev, sn622x);
	sn622x->slave = slave;
	sn622x->regmap = regmap;

	ret = sn622x_parse_sdca_functions(sn622x);
	if (ret < 0)
		return ret;

	mutex_init(&sn622x->disable_irq_lock);
	mutex_init(&sn622x->path_lock);
	INIT_DELAYED_WORK(&sn622x->bus_recover_work, sn622x_bus_recover_work);

	regcache_cache_only(sn622x->regmap, true);

	ret = devm_snd_soc_register_component(dev,
					      &soc_sdca_dev_sn622x, sn622x_sdca_dai,
					      ARRAY_SIZE(sn622x_sdca_dai));
	if (ret < 0)
		return ret;

	/*
	 * Do not enable runtime PM here. SoundWire slaves are only powered /
	 * accessible after ATTACHED; enable RPM from io_init() then.
	 */
	SN622X_DBG(dev, "snd_soc_register_component OK\n");
	return 0;
}

static int sn622x_sdca_sdw_probe(struct sdw_slave *slave,
				 const struct sdw_device_id *id)
{
	struct regmap *regmap;
	int ret;

	SN622X_DBG(&slave->dev, "sdw_probe: dev_num=%u status=%s\n",
		   slave->dev_num, senary_sdca_status_str(slave->status));

	/*
	 * read_prop runs once at slave add; force again on driver bind so a
	 * module reload picks up lane_control_support=false without reboot.
	 */
	slave->prop.lane_control_support = false;

	regmap = devm_regmap_init_sdw_mbq_cfg(&slave->dev, slave,
					      &sn622x_sdca_regmap,
					      &sn622x_sdca_mbq_cfg);
	if (IS_ERR(regmap)) {
		dev_err(&slave->dev,
			"sn622x: devm_regmap_init_sdw_mbq_cfg failed (%ld)\n",
			PTR_ERR(regmap));
		return PTR_ERR(regmap);
	}

	ret = sn622x_sdca_init(&slave->dev, regmap, slave);
	if (ret < 0)
		dev_err(&slave->dev, "sn622x: sn622x_sdca_init failed (%d)\n", ret);
	else
		SN622X_DBG(&slave->dev, "SoundWire probe finished OK\n");

	return ret;
}

static void sn622x_sdca_sdw_remove(struct sdw_slave *slave)
{
	struct sn622x_sdca_priv *sn622x = dev_get_drvdata(&slave->dev);

	SN622X_DBG(&slave->dev, "SoundWire driver remove\n");
	sn622x->dmic_active = false;
	cancel_delayed_work_sync(&sn622x->bus_recover_work);
	if (sn622x->first_hw_init) {
		pm_runtime_dont_use_autosuspend(&slave->dev);
		pm_runtime_disable(&slave->dev);
	}
	mutex_destroy(&sn622x->path_lock);
	mutex_destroy(&sn622x->disable_irq_lock);
}

static const struct sdw_device_id sn622x_sdca_id[] = {
	/*
	 * SN6220: 0x184c and 0x6220. SN6224: 0x1850 and 0x6224.
	 * 0x6220/0x6224 use Senary part_id values from the data sheet (not 0x1864).
	 */
	SDW_SLAVE_ENTRY_EXT(0x0496, 0x184c, 0x3, 0x1, 0),
	SDW_SLAVE_ENTRY_EXT(0x0496, 0x184c, 0x0, 0x1, 0),
	SDW_SLAVE_ENTRY_EXT(0x0496, 0x6220, 0x3, 0x1, 0),
	SDW_SLAVE_ENTRY_EXT(0x0496, 0x6220, 0x0, 0x1, 0),
	SDW_SLAVE_ENTRY_EXT(0x0496, 0x1850, 0x3, 0x1, 0),
	SDW_SLAVE_ENTRY_EXT(0x0496, 0x1850, 0x0, 0x1, 0),
	SDW_SLAVE_ENTRY_EXT(0x0496, 0x6224, 0x3, 0x1, 0),
	SDW_SLAVE_ENTRY_EXT(0x0496, 0x6224, 0x0, 0x1, 0),
	{ }
};
MODULE_DEVICE_TABLE(sdw, sn622x_sdca_id);

static int sn622x_sdca_dev_suspend(struct device *dev)
{
	struct sn622x_sdca_priv *sn622x = dev_get_drvdata(dev);

	if (!sn622x->first_hw_init)
		return 0;

	SN622X_DBG(dev, "runtime suspend\n");

	cancel_delayed_work_sync(&sn622x->bus_recover_work);
	regcache_cache_only(sn622x->regmap, true);

	return 0;
}

static int sn622x_sdca_dev_system_suspend(struct device *dev)
{
	struct sn622x_sdca_priv *sn622x = dev_get_drvdata(dev);

	if (!sn622x->first_hw_init)
		return 0;

	cancel_delayed_work_sync(&sn622x->bus_recover_work);

	SN622X_DBG(dev, "system suspend: mask SDCA IRQs\n");
	mutex_lock(&sn622x->disable_irq_lock);
	if (sn622x->hw_init && sn622x_slave_attached(sn622x->slave))
		senary_sdca_irq_mask_all(sn622x->slave);
	mutex_unlock(&sn622x->disable_irq_lock);

	sn622x->dmic_analog_restored = false;
	sn622x->dmic_cap_cfg_done = false;
	sn622x->dmic_route_latched = false;

	return sn622x_sdca_dev_suspend(dev);
}

static int sn622x_sdca_dev_resume(struct device *dev)
{
	struct sdw_slave *slave = dev_to_sdw_dev(dev);
	struct sn622x_sdca_priv *sn622x = dev_get_drvdata(dev);

	return senary_sdca_regmap_resume(dev, slave, sn622x->regmap,
					 sn622x->first_hw_init,
					 SN622X_PROBE_TIMEOUT_MS,
					 SN622X_LOG_PREFIX);
}

static const struct dev_pm_ops sn622x_sdca_pm = {
	SYSTEM_SLEEP_PM_OPS(sn622x_sdca_dev_system_suspend, sn622x_sdca_dev_resume)
	RUNTIME_PM_OPS(sn622x_sdca_dev_suspend, sn622x_sdca_dev_resume, NULL)
};

static struct sdw_driver sn622x_sdca_sdw_driver = {
	.driver = {
		.name = "sn622x-sdca",
		.pm = pm_ptr(&sn622x_sdca_pm),
	},
	.probe = sn622x_sdca_sdw_probe,
	.remove = sn622x_sdca_sdw_remove,
	.ops = &sn622x_sdca_slave_ops,
	.id_table = sn622x_sdca_id,
};
module_sdw_driver(sn622x_sdca_sdw_driver);

MODULE_DESCRIPTION("ASoC SN622X SDCA SoundWire driver speaker+DMIC (no jack detect; HP mux external)");
MODULE_AUTHOR("Senary Semiconductor Corp.");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("SND_SOC_SDCA");
MODULE_SOFTDEP("pre: snd-soc-sdca");
