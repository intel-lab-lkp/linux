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
#include <sound/sdca_function.h>
#include <sound/soc.h>

/*
 * SDCA function numbers (SN6220 DisCo / ACPI topology — speaker + mic only).
 */
#define SN622X_FUNC_NUM_SPEAKER		0x01
#define SN622X_FUNC_NUM_MIC_ARRAY	0x02

/* Entity instance IDs */
#define SN622X_SDCA_ENT_ENTITY0		0x00
#define SN622X_SDCA_ENT_CS01		0x01
#define SN622X_SDCA_ENT_CS02		0x02
#define SN622X_SDCA_ENT_PDE03		0x03
#define SN622X_SDCA_ENT_MFPU08		0x08
#define SN622X_SDCA_ENT_USER_FU10	0x10
#define SN622X_SDCA_ENT_USER_FU20	0x20

#define SN622X_SDCA_CTL_FU_MUTE			SDCA_CTL_FU_MUTE
#define SN622X_SDCA_CTL_FU_VOLUME		SDCA_CTL_FU_CHANNEL_VOLUME
#define SN622X_SDCA_CTL_SAMPLE_FREQ_INDEX	SDCA_CTL_CS_SAMPLERATEINDEX
#define SN622X_SDCA_CTL_FUNCTION_STATUS		SDCA_CTL_ENTITY_0_FUNCTION_STATUS
#define SN622X_SDCA_CH_L		0x01
#define SN622X_SDCA_CH_R		0x02

struct sn622x_sdca_priv {
	struct regmap *regmap;
	struct snd_soc_component *component;
	struct sdw_slave *slave;
	bool hw_init;
	bool first_hw_init;
	struct delayed_work bus_recover_work; /* io_init + DMIC retry after UNATTACH */
	struct sdca_function_data *speaker_func;
	struct sdca_function_data *mic_func;
	unsigned long last_unattach_jiffies;
	unsigned int dmic_rate;
	bool dmic_active;
	bool dmic_route_latched; /* capture vendor prepare done this stream */
	bool dmic_cap_cfg_done; /* DMIC vendor cfg latched since last ATTACH */
	bool dmic_analog_restored; /* DMIC init table done (retain across UNATTACH) */
	unsigned long dmic_recover_until; /* jiffies: capture prepare retries */
	unsigned int unattach_storm; /* UNATTACH count in 2s window */
	struct mutex path_lock;	   /* serialize capture/speaker prepare vs io_init */
	struct mutex disable_irq_lock;
	bool disable_irq;
	unsigned int playback_active;	/* SN622X_PB_ACTIVE_* while PCM open */
	unsigned int scp_sdca_stat1;
	unsigned int scp_sdca_stat2;
};

/*
 * SoundWire data port numbers (SN6220: speaker port 1, DMIC port 3).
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
#define SN622X_UAJ_DMIC_PPU11			0x40880380

#define SN622X_BUS_RECOVER_SETTLE_MS		400
#define SN622X_BUS_RECOVER_DMIC_MS		150
#define SN622X_UNATTACH_STORM_MAX		5
#define SN622X_UNATTACH_STORM_WINDOW_MS		2000
#define SN622X_ATTACH_DEBOUNCE_MS		400

/* 48 kHz only; advertise S24_LE for SOF, use 16-bit SDW frames when host uses S16. */
#define SN622X_STEREO_RATES	SNDRV_PCM_RATE_48000
#define SN622X_FORMATS		(SNDRV_PCM_FMTBIT_S16_LE | \
				 SNDRV_PCM_FMTBIT_S24_LE)

int sn622x_sdca_init(struct device *dev, struct regmap *regmap,
		     struct sdw_slave *slave);

#endif /* __SN622X_SDCA_H__ */
