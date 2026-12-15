// SPDX-License-Identifier: GPL-2.0-only
/*
 * STM32 MDF digital filter driver for sigma-delta ADCs and microphones
 *
 * Copyright (C) 2023-2026, STMicroelectronics - All Rights Reserved
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/iio/backend.h>
#include <linux/iio/buffer.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>
#include <linux/int_log.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/types.h>

#include "stm32-mdf.h"

#define MDF_DMA_BUFFER_SIZE (4 * PAGE_SIZE)
#define STM32_MDF_ITF_MAX 8
#define STM32_MDF_DATA_RES 24
#define STM32_MDF_HPF_BYPASS -1
#define STM32_MDF_TIMEOUT_MS msecs_to_jiffies(100)
#define MDF_RSFLT_DECIM_RATIO 4
/*
 * Choose a default sampling ratio supported for all filter orders with RSFLT active. 32 is the
 * maximum decimation ratio for filter order 5, with RSFLT active.
 */
#define MDF_DEFAULT_DECIM_RATIO 32

#define MDF_IS_FILTER0(adc)			(!((adc)->fl_id))
#define MDF_IS_INTERLEAVED_FILT(adc)		((adc)->interleaved)
#define MDF_IS_INTERLEAVED_FILT_NOT_0(adc)                        \
	({                                                        \
		typeof(adc) x = (adc);                            \
		MDF_IS_INTERLEAVED_FILT(x) && !MDF_IS_FILTER0(x); \
	})

#define STM32_MDF_ERR_SCK_FREQ BIT(1)
#define STM32_MDF_ERR_MODE_RATIO BIT(2)
#define STM32_MDF_ERR_DECIM_RATIO BIT(3)

struct stm32_mdf_dev_data {
	int type;
	int (*init)(struct device *dev, struct iio_dev *indio_dev);
};

struct stm32_mdf_adc_chan {
	const char *channel_name;
	struct iio_backend *backend;
};

/*
 * struct stm32_mdf_adc - STM32 MDF ADC private data
 * @entry: pointer to serial interfaces list
 * @dev: pointer to filter device
 * @mdf: pointer to mdf common data
 * @regmap: regmap pointer for register read/write
 * @node: pointer to filter node
 * @dma_chan: filter dma channel pointer
 * @channels: pointer to channel descriptors array
 * @dev_data: mdf device data pointer
 * @sitf: pointer to serial interface feeding the filter
 * @completion: completion for conversion
 * @dma_buf: physical dma address
 * @phys_addr: mdf physical address
 * @cb: iio consumer callback function pointer
 * @cb_priv: pointer to consumer private structure
 * @sck_freq: serial interface frequency
 * @requested_sample_freq: requested sample frequency from IIO sysfs or from audio stream
 * @sample_freq: actual sampling frequency
 * @fl_id: filter index
 * @decim_ratio: total decimation ratio
 * @decim_cic: CIC filter decimation ratio
 * @stu: settling time in micro seconds
 * @nbdis: number of samples to discard
 * @bufi: dma buffer current position
 * @buf_sz: dma buffer size
 * @buffer: buffer pointer for raw conversion
 * @dflt_max: dflt maximum output
 * @cicmode: cic filter order
 * @hpf_cutoff: high pass filter cut-off frequency
 * @delay: microphone delay
 * @datsrc: data source path
 * @rx_buf: dma buffer pointer
 * @rsflt_bypass: reshape filter bypass flag
 * @synced: synchronous flag
 * @trgo: TRGO trigger flag
 * @interleaved: interleave flag
 */
struct stm32_mdf_adc {
	struct list_head entry;
	struct device *dev;
	struct stm32_mdf *mdf;
	struct regmap *regmap;
	struct fwnode_handle *node;
	struct dma_chan *dma_chan;
	struct stm32_mdf_adc_chan *channels;
	const struct stm32_mdf_dev_data *dev_data;
	struct stm32_mdf_sitf *sitf;
	struct completion completion;
	dma_addr_t dma_buf;
	phys_addr_t phys_addr;
	int (*cb)(const void *data, size_t size, void *cb_priv);
	void *cb_priv;
	unsigned long sck_freq;
	unsigned long requested_sample_freq;
	unsigned long sample_freq;
	unsigned int fl_id;
	unsigned int decim_ratio;
	unsigned int decim_cic;
	unsigned int stu;
	unsigned int nbdis;
	unsigned int bufi;
	unsigned int buf_sz;
	unsigned int dflt_max;
	u32 *buffer;
	u32 cicmode;
	u32 hpf_cutoff;
	u32 delay;
	u32 datsrc;
	u8 *rx_buf;
	bool rsflt_bypass;
	bool synced;
	bool trgo;
	bool interleaved;
};

struct stm32_mdf_scales {
	unsigned int scale;
	int gain_db;
	int gain_lin;
};

enum stm32_mdf_converter_type {
	STM32_MDF_AUDIO,
	STM32_MDF_IIO,
};

enum stm32_mdf_data_src_type {
	STM32_MDF_DATSRC_BSMX,
	STM32_MDF_DATSRC_UNSUPPORTED,
	STM32_MDF_DATSRC_ADCITF1,
	STM32_MDF_DATSRC_ADCITF2,
	STM32_MDF_DATSRC_NB,
};

enum stm32_mdf_acq_mode {
	STM32_MDF_ACQ_MODE_ASYNC_CONT,
	STM32_MDF_ACQ_MODE_ASYNC_SINGLE_SHOT,
	STM32_MDF_ACQ_MODE_SYNC_CONT,
	STM32_MDF_ACQ_MODE_SYNC_SINGLE_SHOT,
	STM32_MDF_ACQ_MODE_WINDOW_CONT,
	STM32_MDF_ACQ_MODE_SYNC_SNAPSHOT,
	STM32_MDF_ACQ_MODE_NB,
};

enum stm32_trig_type {
	STM32_MDF_TRGSRC_TRGO,
	STM32_MDF_TRGSRC_OLD,
	STM32_MDF_TRGSRC_EXT,
	STM32_MDF_TRGSRC_NB,
};

static const unsigned int stm32_mdf_hpf_cutoff_ratio[] = {
	625, 1250, 2500, 9500
};

/*
 * The CIC output data resolution cannot exceed 26 bits.
 * Output data resolution: D = N * ln(D) / ln(2) + 1 (for serial interface data),
 * where N is filter order and D the CIC decimation factor.
 * Following table gives the maximum decimation ratio for filter order [0..5].
 */
static const unsigned int stm32_mdf_cic_max_decim_sitf[] = {
512, 512, 512, 322, 76, 32
};

/* Gain (dB) x 10 according to scale value in hex */
static const struct stm32_mdf_scales stm32_mdf_scale_table[] = {
	{0x20, -482, -2558},
	{0x21, -446, -1706},
	{0x22, -421, -1280},
	{0x23, -386, -853},
	{0x24, -361, -640},
	{0x25, -326, -427},
	{0x26, -301, -320},
	{0x27, -266, -213},
	{0x28, -241, -160},
	{0x29, -206, -107},
	{0x2A, -181, -80},
	{0x2B, -145, -53},
	{0x2C, -120, -40},
	{0x2D, -85,  -27},
	{0x2E, -60,  -20},
	{0x2F, -25,  -13},
	{0x00, 0,    10},
	{0x01, 35,   15},
	{0x02, 60,   20},
	{0x03, 95,   30},
	{0x04, 120,  40},
	{0x05, 156,  60},
	{0x06, 181,  80},
	{0x07, 216,  120},
	{0x08, 241,  160},
	{0x09, 276,  240},
	{0x0A, 301,  320},
	{0x0B, 336,  480},
	{0x0C, 361,  640},
	{0x0D, 396,  960},
	{0x0E, 421,  1280},
	{0x0F, 457,  1920},
	{0x10, 482,  2560},
	{0x11, 517,  3840},
	{0x12, 542,  5120},
	{0x13, 577,  7680},
	{0x14, 602,  10240},
	{0x15, 637,  15360},
	{0x16, 662,  20480},
	{0x17, 697,  30720},
	{0x18, 722,  40960},
};

static bool stm32_mdf_adc_readable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MDF_BSMXCR_REG:
	case MDF_DFLTCR_REG:
	case MDF_DFLTCICR_REG:
	case MDF_DFLTRSFR_REG:
	case MDF_DFLTINTR_REG:
	case MDF_OLDCR_REG:
	case MDF_OLDTHLR_REG:
	case MDF_OLDTHHR_REG:
	case MDF_DLYCR_REG:
	case MDF_SCDCR_REG:
	case MDF_DFLTIER_REG:
	case MDF_DFLTISR_REG:
	case MDF_OECCR_REG:
	case MDF_SNPSDR:
	case MDF_DFLTDR_REG:
		return true;
	default:
		return false;
	}
}

static bool stm32_mdf_adc_volatile_reg(struct device *dev, unsigned int reg)
{
	/*
	 * In MDF_DFLTCR_REG register only DFLTACTIVE & DFLTRUN bits are volatile. MDF_DFLTCR_REG is
	 * not marked as volatible to ease the suspend/resume case, and benefit from the regcache
	 * API. Access to volatile bits is managed specifically instead.
	 */
	switch (reg) {
	case MDF_DFLTISR_REG:
	case MDF_SNPSDR:
	case MDF_DFLTDR_REG:
		return true;
	default:
		return false;
	}
}

static bool stm32_mdf_adc_writeable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case MDF_BSMXCR_REG:
	case MDF_DFLTCR_REG:
	case MDF_DFLTCICR_REG:
	case MDF_DFLTRSFR_REG:
	case MDF_DFLTINTR_REG:
	case MDF_OLDCR_REG:
	case MDF_OLDTHLR_REG:
	case MDF_OLDTHHR_REG:
	case MDF_DLYCR_REG:
	case MDF_SCDCR_REG:
	case MDF_DFLTIER_REG:
	case MDF_DFLTISR_REG:
	case MDF_OECCR_REG:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config stm32_mdf_regmap_cfg = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = sizeof(u32),
	.max_register = MDF_DFLTDR_REG,
	.readable_reg = stm32_mdf_adc_readable_reg,
	.volatile_reg = stm32_mdf_adc_volatile_reg,
	.writeable_reg = stm32_mdf_adc_writeable_reg,
	.num_reg_defaults_raw = MDF_DFLTDR_REG / sizeof(u32) + 1,
	.cache_type = REGCACHE_FLAT,
	.fast_io = true,
};

static struct stm32_mdf_adc *stm32_mdf_get_filter_by_handle(struct stm32_mdf *mdf,
							    struct fwnode_handle *node)
{
	struct stm32_mdf_adc *adc;

	/* Look for filter data from filter node handle */
	list_for_each_entry(adc, &mdf->filter_list, entry) {
		if (adc->node == node)
			return adc;
	}
	return NULL;
}

static int stm32_mdf_adc_apply_filters_config(struct stm32_mdf_adc *adc, unsigned int scale)
{
	struct stm32_mdf_adc *adc_inter;
	u32 msk, val;
	int ret, cnt = 0;

	/* Apply conf from filter0 to interleaved filters if any */
	if (MDF_IS_FILTER0(adc) && adc->mdf->nb_interleave) {
		list_for_each_entry(adc_inter, &adc->mdf->filter_list, entry) {
			if (MDF_IS_INTERLEAVED_FILT_NOT_0(adc_inter)) {
				adc_inter->datsrc = adc->datsrc;
				adc_inter->cicmode = adc->cicmode;
				adc_inter->decim_cic = adc->decim_cic;
				adc_inter->nbdis = adc->nbdis;
				adc_inter->hpf_cutoff = adc->hpf_cutoff;
				adc_inter->rsflt_bypass = adc->rsflt_bypass;

				ret = stm32_mdf_adc_apply_filters_config(adc_inter, scale);
				if (ret)
					return ret;
				cnt++;
			}
		}
		if (cnt != adc->mdf->nb_interleave - 1) {
			dev_err(adc->dev, "Interleaved filter number [%d] / expected [%d]\n", cnt,
				adc->mdf->nb_interleave - 1);
			return -EINVAL;
		}
	}

	/* Configure delay */
	ret = regmap_update_bits(adc->regmap, MDF_DLYCR_REG, MDF_DLYCR_SKPDLY_MASK, adc->delay);
	if (ret)
		return ret;

	/* Configure NBDIS */
	if (adc->nbdis) {
		ret = regmap_update_bits(adc->regmap, MDF_DFLTCR_REG, MDF_DFLTCR_NBDIS_MASK,
					 FIELD_PREP(MDF_DFLTCR_NBDIS_MASK, adc->nbdis));
		if (ret)
			return ret;
	}

	/* Configure CICR */
	msk = MDF_DFLTCICR_DATSRC_MASK | MDF_DFLTCICR_CICMOD_MASK |
	      MDF_DFLTCICR_MCICD_MASK | MDF_DFLTCICR_SCALE_MASK;
	val = FIELD_PREP(MDF_DFLTCICR_DATSRC_MASK, adc->datsrc) |
	      FIELD_PREP(MDF_DFLTCICR_CICMOD_MASK, adc->cicmode) |
	      FIELD_PREP(MDF_DFLTCICR_MCICD_MASK, adc->decim_cic - 1) |
	      FIELD_PREP(MDF_DFLTCICR_SCALE_MASK, scale);

	ret = regmap_update_bits(adc->regmap, MDF_DFLTCICR_REG, msk, val);
	if (ret)
		return ret;

	/* Configure RSFR & HPF */
	if (adc->hpf_cutoff == STM32_MDF_HPF_BYPASS)
		val = MDF_DFLTRSFR_HPFBYP;
	else
		val = FIELD_PREP(MDF_DFLTRSFR_HPFC_MASK, adc->hpf_cutoff);
	val |= adc->rsflt_bypass ? MDF_DFLTRSFR_RSFLTBYP : 0;
	msk = MDF_DFLTRSFR_RSFLTBYP | MDF_DFLTRSFR_HPFBYP | MDF_DFLTRSFR_HPFC_MASK;

	return regmap_update_bits(adc->regmap, MDF_DFLTRSFR_REG, msk, val);
}

static int stm32_mdf_adc_get_cic_decim(struct stm32_mdf_adc *adc, unsigned int decim)
{
	unsigned int decim_cic = decim;

	if (!adc->rsflt_bypass) {
		/* Check if total decimation factor is a multiple of reshape filter decimation */
		if (decim % MDF_RSFLT_DECIM_RATIO) {
			dev_err(adc->dev, "Total decimation factor [%u] not a multiple of %u\n",
				decim, MDF_RSFLT_DECIM_RATIO);
			return -EINVAL;
		}
		decim_cic = decim / MDF_RSFLT_DECIM_RATIO;
	}

	if (decim_cic < MDF_DFLTCICR_MCICD_MIN ||
	    decim_cic > stm32_mdf_cic_max_decim_sitf[adc->cicmode]) {
		dev_err(adc->dev, "Decimation factor [%u] out of range for CIC filter order [%u]\n",
			decim_cic, adc->cicmode);
		return -EINVAL;
	}

	return decim_cic;
}

static int stm32_mdf_adc_set_filters_config(struct iio_dev *indio_dev, unsigned int decim_cic)
{
	struct stm32_mdf_adc *adc = iio_priv(indio_dev);
	struct device *dev = &indio_dev->dev;
	unsigned int data_size = adc->rsflt_bypass ? STM32_MDF_DATA_RES : STM32_MDF_DATA_RES - 2;
	unsigned int order = adc->cicmode;
	s64 log2 = intlog10(2);
	s64 log_decim, log_gain;
	u64 max;
	int i, scale, max_scale, gain_lin;

	/* CIC gain: D^N for Sinc order N, 2 * D^2 for FastSinc. */
	log_decim = intlog10(decim_cic);
	log_gain = order ? order * log_decim : log2 + 2 * log_decim;

	/*
	 * Max scale = 20 * log10(2^(DS - 1) / CIC gain).
	 * Keep Q24 precision until rounding to tenths of a dB for the scale table.
	 */
	max_scale = DIV_ROUND_CLOSEST(200 * ((data_size - 1) * log2 - log_gain), 1 << 24);

	dev_dbg(dev, "Filter order [%d], decimation [%d], data size [%d], max scale [%d]\n", order,
		decim_cic, data_size, max_scale / 10);

	/* Find scale register setting. */
	i = ARRAY_SIZE(stm32_mdf_scale_table) - 1;
	while (i > 0) {
		if (stm32_mdf_scale_table[i].gain_db < max_scale)
			break;
		i--;
	};
	scale = stm32_mdf_scale_table[i].scale;
	gain_lin = stm32_mdf_scale_table[i].gain_lin;

	dev_dbg(dev, "Set scale to [%d]dB: [0x%x]\n", stm32_mdf_scale_table[i].gain_db / 10, scale);

	adc->decim_cic = decim_cic;

	/*
	 * Calculate maximum DFLT output filter
	 * max = K * G
	 * - Fastsinc (order 0):	G = 2 * d^2 * gain_lin
	 * - Sinc order 1 to 5:		G = d^N * gain_lin
	 * - RSFLT off:			K = 1
	 * - RSFLT on:			K = 2.98
	 * N = CIC filter order, d = CIC decimation ratio
	 * gain_lin is multiplied by a 10 factor in stm32_mdf_scale_table, and K with a 100 factor.
	 */
	max = adc->rsflt_bypass ? 100 : 298;

	if (order) {
		i = 0;
		while (i < order) {
			max *= decim_cic;
			i++;
		}
	} else {
		max *= 2 * decim_cic * decim_cic;
	}

	if (gain_lin > 0) {
		max *= gain_lin;
		max = DIV_ROUND_CLOSEST_ULL(max, 1000);
	}
	if (gain_lin < 0) {
		max = DIV_ROUND_CLOSEST_ULL(max, -gain_lin);
		max = DIV_ROUND_CLOSEST_ULL(max,  10);
	}

	adc->dflt_max = max;

	dev_dbg(dev, "DFLT maximum output [%d]\n", adc->dflt_max);

	return stm32_mdf_adc_apply_filters_config(adc, scale);
}

static int stm32_mdf_adc_check_clock_config(struct stm32_mdf_adc *adc, unsigned long sck_freq,
					    unsigned int decim_cic)
{
	unsigned long fproc;
	int error = 0, ret;

	ret = stm32_mdf_core_get_fproc(adc->mdf, &fproc);
	if (ret)
		return ret;

	/*
	 * Mode SPI:    check Fproc >= 4 * Fsck
	 * Mode LF SPI: check Fproc >= 2 * Fsck
	 */
	if ((adc->sitf->mode == STM32_MDF_MODE_SPI && fproc < 4ULL * sck_freq) ||
	    (adc->sitf->mode == STM32_MDF_MODE_LF_SPI && fproc < 2ULL * sck_freq)) {
		dev_dbg(adc->dev, "Wrong Fproc/Fsck ratio [%lu/%lu]. SITF mode [%u]\n", fproc,
			sck_freq, adc->sitf->mode);
		error |= STM32_MDF_ERR_MODE_RATIO;
	}

	/* RSFLT enabled: check Fproc > 24 * Fsck / (MCICD+1) */
	if (!adc->rsflt_bypass && (u64)fproc * decim_cic <= 24ULL * sck_freq)
		error |= STM32_MDF_ERR_DECIM_RATIO;

	return error;
}

static int __maybe_unused mdf_adc_set_samp_freq(struct iio_dev *indio_dev)
{
	struct stm32_mdf_adc *adc = iio_priv(indio_dev);
	struct device *dev = &indio_dev->dev;
	unsigned long decim_ratio;
	unsigned long delta, delta_ppm, sck_freq, sample_freq;
	unsigned long cck_expected_freq = stm32_mdf_core_get_cck(adc->mdf);
	bool restored = false;
	u64 nbdis;
	int decim_cic, ret;

retry:
	sck_freq = clk_get_rate(adc->sitf->sck);
	if (!sck_freq) {
		dev_err(dev, "Unexpected serial clock frequency: 0Hz\n");
		ret = -EINVAL;
		goto err;
	}

	/* A changed CCK can make an otherwise valid sample rate unusable. */
	if (cck_expected_freq && sck_freq != cck_expected_freq) {
		dev_dbg(dev, "Wrong sck_freq [%lu]Hz. Expected [%lu]Hz.\n",
			sck_freq, cck_expected_freq);
		ret = STM32_MDF_ERR_SCK_FREQ;
		goto restore_cck;
	}

	/*
	 * In analog use cases, the sampling frequency may not be already set in IIO sysfs.
	 * (In audio use cases, the sampling frequency is always provided on stream startup)
	 * If requested sampling frequency is 0, set a default frequency. The default frequency is
	 * computed from the default decimation ratio. This ensures that a filter configuration can
	 * be found whatever the selected filter order. (Most constrained case is order 5)
	 */
	sample_freq = adc->requested_sample_freq;
	if (!sample_freq)
		sample_freq = sck_freq / MDF_DEFAULT_DECIM_RATIO;

	if (!sample_freq || sample_freq > sck_freq) {
		dev_err(dev, "Invalid sample frequency %lu Hz for serial clock %lu Hz\n",
			sample_freq, sck_freq);
		return -EINVAL;
	}

	decim_ratio = DIV_ROUND_CLOSEST(sck_freq, sample_freq);
	if (decim_ratio > UINT_MAX)
		return -EINVAL;

	decim_cic = stm32_mdf_adc_get_cic_decim(adc, decim_ratio);
	if (decim_cic < 0)
		return decim_cic;

	ret = stm32_mdf_adc_check_clock_config(adc, sck_freq, decim_cic);
	if (ret < 0)
		return ret;

	if (ret)
		goto restore_cck;

	delta = abs(sck_freq - (decim_ratio * sample_freq));
	delta_ppm = (1000000 * delta) / sck_freq;
	if (delta_ppm > 1000)
		dev_warn(dev, "Sample rate deviation [%lu] ppm: [%lu] vs [%lu] Hz\n", delta_ppm,
			 sck_freq / decim_ratio, sample_freq);
	else if (delta)
		dev_dbg(dev, "Sample rate deviation [%lu] ppm: [%lu] vs [%lu] Hz\n", delta_ppm,
			sck_freq / decim_ratio, sample_freq);

	/*
	 * Convert settling time into a minimum number of output sample to discard before releasing
	 * the data. This allows to drop the samples affected by the impulse response of the filter
	 * and wait for stable data.
	 */
	nbdis = DIV_ROUND_UP_ULL((u64)adc->stu * sample_freq, 1000000);
	if (nbdis > MDF_DFLTCR_NBDIS_MAX) {
		dev_warn(dev, "NBDIS [%llu] too large. Force to [%lu]\n",
			 nbdis, MDF_DFLTCR_NBDIS_MAX);
		adc->nbdis = MDF_DFLTCR_NBDIS_MAX;
	} else {
		adc->nbdis = nbdis;
		dev_dbg(dev, "Settling time [%u] us. NBDIS set to [%u] samples\n", adc->stu,
			adc->nbdis);
	}

	ret = stm32_mdf_adc_set_filters_config(indio_dev, decim_cic);
	if (ret < 0)
		goto err;

	adc->sample_freq = DIV_ROUND_CLOSEST(sck_freq, decim_ratio);
	adc->decim_ratio = decim_ratio;

	return 0;

restore_cck:
	if (restored) {
		dev_err(dev, "Wrong clock configuration after recovery [0x%x]\n", ret);
		return -EINVAL;
	}

	ret = stm32_mdf_core_restore_cck(adc->mdf);
	if (!ret) {
		restored = true;
		goto retry;
	}

err:
	return ret;
}

static int stm32_mdf_get_sitf(struct device *dev, struct stm32_mdf_adc *adc,
			      struct fwnode_handle *sitf_node)
{
	struct stm32_mdf_sitf *sitf;

	/* Look for sitf interface from node handle */
	list_for_each_entry(sitf, &adc->mdf->sitf_list, entry) {
		if (sitf->node == sitf_node) {
			adc->sitf = sitf;
			break;
		}
	}

	if (!adc->sitf) {
		dev_err(dev, "Serial interface not configured\n");
		return -EINVAL;
	}

	return 0;
}

static int stm32_mdf_get_filters_config(struct device *dev, struct stm32_mdf_adc *adc)
{
	int i, ret;
	u32 val;

	ret = device_property_read_u32(dev, "st,cic-mode", &val);
	if (ret) {
		dev_err(dev, "Could not get cic filter mode: %d\n", ret);
		return ret;
	}
	adc->cicmode = val;

	adc->rsflt_bypass = device_property_present(dev, "st,rs-filter-bypass");

	adc->hpf_cutoff = STM32_MDF_HPF_BYPASS;
	if (device_property_present(dev, "st,hpf-filter-cutoff-bp")) {
		ret = device_property_read_u32(dev, "st,hpf-filter-cutoff-bp", &val);
		if (ret) {
			dev_err(dev, "Could not read HPF cut-off frequency: %d\n", ret);
			return ret;
		}

		for (i = 0; i < ARRAY_SIZE(stm32_mdf_hpf_cutoff_ratio); i++) {
			if (stm32_mdf_hpf_cutoff_ratio[i] == val) {
				adc->hpf_cutoff = i;
				break;
			}
		}

		if (adc->hpf_cutoff == STM32_MDF_HPF_BYPASS) {
			dev_err(dev, "Unknown HPF cut-off frequency ratio: %d\n", val);
			return -EINVAL;
		}
	}

	dev_dbg(dev, "Filter [%d] config: cic mode [%d], rsflt [%s], hpf [%s]\n", adc->fl_id,
		adc->cicmode, adc->rsflt_bypass ? "off" : "on",
		adc->hpf_cutoff == STM32_MDF_HPF_BYPASS ? "off" : "on");

	return 0;
}

static int stm32_mdf_adc_parse_properties(struct device *dev, struct stm32_mdf_adc *adc)
{
	struct stm32_mdf_adc *adcm;
	struct fwnode_handle *sitf_node;
	struct fwnode_handle *filt_node;
	struct fwnode_reference_args args;
	int ret, stream, buf_size = 1;
	u32 idx, bsmx, val;

	ret = device_property_read_u32(dev, "reg", &idx);
	if (ret) {
		dev_err(dev, "Could not get filter index: %d\n", ret);
		return ret;
	}

	if ((idx - 4) % 0x80) {
		dev_err(dev, "Unexpected reg property value [%x]\n", idx);
		return -EINVAL;
	}

	adc->fl_id = (idx >> 7) - 1;
	if (adc->fl_id >= adc->mdf->nbf) {
		dev_err(dev, "Wrong filter index [%d]\n", adc->fl_id);
		return -EINVAL;
	}
	adc->node = dev_fwnode(dev);

	if (device_property_present(dev, "st,sync")) {
		filt_node = fwnode_find_reference(dev_fwnode(dev), "st,sync", 0);
		if (IS_ERR(filt_node)) {
			dev_err(dev, "Failed to get filter sync handle %ld\n", PTR_ERR(filt_node));
			return PTR_ERR(filt_node);
		}
		adc->synced = true;

		adcm = stm32_mdf_get_filter_by_handle(adc->mdf, filt_node);
		fwnode_handle_put(filt_node);
		if (!adcm)
			return dev_err_probe(dev, -EPROBE_DEFER, "Failed to get filter synchro\n");

		/* The Synchronized master filter is the TRGO trigger source */
		adcm->trgo = true;
	}

	if (device_property_present(dev, "st,delay")) {
		ret = device_property_read_u32(dev, "st,delay", &val);
		if (ret) {
			dev_err(dev, "Could not get filter delay: %d\n", ret);
			return ret;
		}
		adc->delay = val;
	}

	/*
	 * In interleave mode, filters [1..n] reuse filter 0's configuration instead of parsing
	 * their own filter properties.
	 */
	if (!MDF_IS_FILTER0(adc) && adc->fl_id < adc->mdf->nb_interleave) {
		adc->interleaved = true;
	} else {
		ret = stm32_mdf_get_filters_config(dev, adc);
		if (ret)
			return ret;

		if (MDF_IS_FILTER0(adc) && adc->mdf->nb_interleave) {
			/* Filter 0 is the TRGO trigger source in interleave mode */
			adc->trgo = true;
			adc->interleaved = true;
			buf_size = adc->mdf->nb_interleave;
		}
	}

	adc->buffer = devm_kcalloc(dev, buf_size, sizeof(u32), GFP_KERNEL);
	if (!adc->buffer)
		return -ENOMEM;

	/* Retrieve serial interface */
	ret = fwnode_property_get_reference_args(dev_fwnode(dev), "st,sitf", NULL, 1, 0, &args);
	if (ret) {
		dev_err(dev, "Serial interface node not found: %d\n", ret);
		return ret;
	}
	sitf_node = args.fwnode;

	/* Get stream index */
	if (args.nargs != 1) {
		dev_err(dev, "Failed to get stream index in st,sitf property\n");
		fwnode_handle_put(sitf_node);
		return -EINVAL;
	}
	stream = args.args[0];

	/* Retrieve SITF data from the firmware node. */
	ret = stm32_mdf_get_sitf(dev, adc, sitf_node);
	fwnode_handle_put(sitf_node);
	if (ret)
		return ret;

	bsmx = adc->sitf->id * 2 + stream;

	dev_dbg(dev, "Digital filter [%d] linked to sitf [%d]\n", adc->fl_id, adc->sitf->id);

	/* Only support BSMX filter source right now */
	adc->datsrc = STM32_MDF_DATSRC_BSMX;

	/* Configure BSMXCR */
	ret = regmap_update_bits(adc->regmap, MDF_BSMXCR_REG, MDF_BSMXCR_BSSEL_MASK,
				 FIELD_PREP(MDF_BSMXCR_BSSEL_MASK, bsmx));
	if (ret)
		return ret;

	list_add(&adc->entry, &adc->mdf->filter_list);

	return 0;
}

static int stm32_mdf_adc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct stm32_mdf_adc *adc;
	struct iio_dev *iio;
	struct resource *res;
	void __iomem *base;
	int ret;

	iio = devm_iio_device_alloc(dev, sizeof(*adc));
	if (!iio) {
		dev_err(dev, "Failed to allocate IIO device\n");
		return -ENOMEM;
	}
	iio->modes = INDIO_DIRECT_MODE;

	adc = iio_priv(iio);
	adc->mdf = dev_get_drvdata(dev->parent);

	platform_set_drvdata(pdev, iio);

	base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(base))
		return dev_err_probe(dev, PTR_ERR(base), "Failed to get resource\n");
	adc->phys_addr = res->start;

	adc->regmap = stm32_mdf_regmap_init(dev, adc->mdf->kclk, base, &stm32_mdf_regmap_cfg);
	if (IS_ERR(adc->regmap))
		return dev_err_probe(dev, PTR_ERR(adc->regmap), "Failed to init regmap\n");

	ret = stm32_mdf_adc_parse_properties(dev, adc);
	if (ret)
		return ret;

	adc->dev = dev;

	return 0;
}

static void stm32_mdf_adc_remove(struct platform_device *pdev)
{
	struct iio_dev *indio_dev = platform_get_drvdata(pdev);
	struct stm32_mdf_adc *adc = iio_priv(indio_dev);

	if (!MDF_IS_INTERLEAVED_FILT_NOT_0(adc))
		iio_device_unregister(indio_dev);

	list_del(&adc->entry);
}

static struct platform_driver stm32_mdf_adc_driver = {
	.driver = {
		.name = "stm32-mdf-adc",
	},
	.probe = stm32_mdf_adc_probe,
	.remove = stm32_mdf_adc_remove,
};
module_platform_driver(stm32_mdf_adc_driver);

MODULE_DESCRIPTION("STM32 MDF sigma delta ADC");
MODULE_AUTHOR("Olivier Moysan <olivier.moysan@foss.st.com>");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_BACKEND");
