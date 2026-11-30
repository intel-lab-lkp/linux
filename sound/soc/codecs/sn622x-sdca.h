/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * sn622x-sdca.h -- SN622X (SN6220) SDCA ALSA SoC audio driver header
 * SN6220: speaker + SoftMic/DMIC only. No jack detect; HP mux is external.
 *
 * Copyright(c) 2025 Senary Semiconductor Corp.
 */

#ifndef __SN622X_SDCA_H__
#define __SN622X_SDCA_H__

#include <linux/bits.h>
#include <linux/mutex.h>
#include <linux/soundwire/sdw.h>
#include <linux/workqueue.h>
#include <sound/soc.h>

struct sn622x_sdca_priv {
	struct regmap *regmap;
	struct regmap *mbq_regmap;
	struct snd_soc_component *component;
	struct sdw_slave *slave;
	bool hw_init;
	bool first_hw_init;
	struct delayed_work dmic_on_work;
	struct delayed_work spk_chen_work; /* rewrite CHEN after stream is up */
	struct delayed_work settle_work; /* one io_init after a jack/bus flap */
	unsigned long last_unattach_jiffies;
	unsigned int dmic_rate;
	bool dmic_active;
	bool dmic_route_latched; /* SoftMic PDE D0 + unmute/CHEN applied this capture */
	bool dmic_cap_cfg_done; /* SoftMic rate/vol written since last SoftAmp ATTACH */
	bool dmic_analog_restored; /* SoftMic init table done (keep across brief UNATTACH) */
	bool spk_parked_for_dmic; /* SoftMic muted+D3 Speakers; restore on SoftMic hw_free */
	unsigned long dmic_recover_until; /* jiffies: SoftMic health retries after flap */
	unsigned int unattach_storm; /* consecutive SoftAmp flaps; abort SoftMic recover */
	struct mutex path_lock;	   /* SoftMic/speaker prepare vs teardown vs io_init */
	struct mutex disable_irq_lock;
	bool disable_irq;
	unsigned int playback_active;	/* SN622X_PB_ACTIVE_* while PCM open */
	unsigned int scp_sdca_stat1;
	unsigned int scp_sdca_stat2;
	u8 last_dev_num;	/* restore after transient ALERT drops dev_num */
	unsigned int vendor_reg_addr;
};

/*
 * SoundWire data port numbers (SN6220: speaker port 1, DMIC/SoftMic port 3).
 */
#define SN622X_PORT_SPEAKER_PLAYBACK		1
#define SN622X_PORT_DMIC_CAPTURE		3

/* Order matches sn622x_sdca_dai[] .id — speaker + dmic only */
enum sn622x_dai_id {
	SN622X_DAI_SPEAKER = 0,
	SN622X_DAI_DMIC = 1,
};

/* playback_active bits (set in hw_params, cleared in hw_free) */
#define SN622X_PB_ACTIVE_SPK			BIT(0)

/* µs settle times for path prepare */
#define SN622X_ROUTE_AFTER_MUTE_US_MIN		5000
#define SN622X_ROUTE_AFTER_MUTE_US_MAX		8000
#define SN622X_ROUTE_AFTER_D3_US_MIN		10000
#define SN622X_ROUTE_AFTER_D3_US_MAX		15000
#define SN622X_ROUTE_BEFORE_ACTIVE_US_MIN	10000
#define SN622X_ROUTE_BEFORE_ACTIVE_US_MAX	15000
#define SN622X_UAJ_DMIC_PPU11   0x40880380  // = 0x30

/*
 * Rate locked to 48 kHz (SoftMic RATE_SEL=1, Speakers RATE_SEL=1).
 * Formats must still include S24_LE: SOF opens Speakers/Mic as S24 and
 * rejecting it hangs Audacity / PipeWire. Prefer S16 when the host asks.
 */
#define SN622X_STEREO_RATES	SNDRV_PCM_RATE_48000
#define SN622X_FORMATS		(SNDRV_PCM_FMTBIT_S16_LE | \
				 SNDRV_PCM_FMTBIT_S24_LE)

int sn622x_sdca_init(struct device *dev, struct regmap *regmap,
		      struct regmap *mbq_regmap, struct sdw_slave *slave);

#endif /* __SN622X_SDCA_H__ */
