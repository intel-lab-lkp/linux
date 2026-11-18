// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * This file is part of STM32 MDF driver
 *
 * Copyright (C) 2023-2026, STMicroelectronics - All Rights Reserved
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/iio/backend.h>
#include <linux/iio/buffer.h>
#include <linux/iio/hw-consumer.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include "stm32-mdf.h"

#define MDF_DMA_BUFFER_SIZE (4 * PAGE_SIZE)
#define STM32_MDF_ITF_MAX 8
#define STM32_MDF_DATA_RES 24
#define STM32_MDF_HPF_BYPASS -1
#define STM32_MDF_TIMEOUT_MS msecs_to_jiffies(100)
/*
 * Choose a default sampling ratio supported for all filter orders with RSFLT active.
 * 32 is the maximum decimation ratio for filter order 5, with RSFLT active.
 */
#define MDF_DEFAULT_DECIM_RATIO 32

#define MDF_IS_FILTER0(adc)			(!((adc)->fl_id))
#define MDF_IS_INTERLEAVED_FILT(adc)		((adc)->interleaved)
#define MDF_IS_INTERLEAVED_FILT_NOT_0(adc)	({ typeof(adc) x = (adc);\
						MDF_IS_INTERLEAVED_FILT(x) && !MDF_IS_FILTER0(x); })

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

struct stm32_mdf_log10 {
	unsigned int raw;
	unsigned int log;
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

/* Prime number 1000 x log10 table */
static const struct stm32_mdf_log10 stm32_mdf_log_table[] = {
	{2, 301}, {3, 477}, {5, 699}, {7, 845}, {11, 1041}, {13, 1114}, {17, 1230}, {19, 1279},
	{23, 1362}, {29, 1462}, {31, 1491}, {37, 1568}, {41, 1613}, {43, 1633}, {47, 1672},
	{53, 1724}, {59, 1771}, {61, 1785}, {67, 1826}, {71, 1851}, {73, 1863}, {79, 1898},
	{83, 1919}, {89, 1949}, {97, 1987}, {101, 2004}, {103, 2013}, {107, 2029}, {109, 2037},
	{113, 2053}, {127, 2104}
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
	 * In MDF_DFLTCR_REG register only DFLTACTIVE & DFLTRUN bits are volatile.
	 * MDF_DFLTCR_REG is not marked as volatible to ease the suspend/resume case, and benefit
	 * from the regcache API. Access to volatile bits is managed specifically instead.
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

static int stm32_mdf_adc_compute_scale(struct device *dev, unsigned int decim,
				       unsigned int order, unsigned int data_size)
{
	unsigned long max = ARRAY_SIZE(stm32_mdf_log_table);
	unsigned int prime_factors[16];
	unsigned int num, div, logd = 0;
	int i, j, scale;

	/* Decompose decimation ratio D, as prime number factors, to compute log10(D) */
	j = 0;
	num = decim;
	while (num > 1) {
		i = 0;
		while (i < max) {
			div = stm32_mdf_log_table[i].raw;
			if (!(num % div)) {
				prime_factors[j] = stm32_mdf_log_table[i].log;
				num = num / div;
				j++;
				break;
			}
			i++;
		}
		if (i == max) {
			dev_warn(dev, "Failed to set scale. Output signal may saturate.\n");
			return 0;
		}
	}

	for (i = 0; i < j; i++)
		logd += prime_factors[i];

	/* scale = 20 * ((DS - 1) * log10(2) - NF * log10(D)) */
	scale = 20 * ((data_size - 1) * stm32_mdf_log_table[0].log - order * logd);

	return scale;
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

				stm32_mdf_adc_apply_filters_config(adc_inter, scale);
				cnt++;
			}
		}
		if (cnt != adc->mdf->nb_interleave - 1) {
			dev_err(adc->dev, "Interleaved filter number [%d] / expected [%d]\n",
				cnt, adc->mdf->nb_interleave - 1);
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
	msk = MDF_SITFCR_SCKSRC_MASK | MDF_DFLTCICR_CICMOD_MASK |
	      MDF_DFLTCICR_MCICD_MASK | MDF_DFLTCICR_SCALE_MASK;
	val = FIELD_PREP(MDF_SITFCR_SCKSRC_MASK, adc->datsrc) |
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

static int stm32_mdf_adc_set_filters_config(struct iio_dev *indio_dev, unsigned int decim)
{
	struct stm32_mdf_adc *adc = iio_priv(indio_dev);
	struct device *dev = &indio_dev->dev;
	unsigned int decim_cic, decim_rsflt = 1;
	unsigned int data_size = STM32_MDF_DATA_RES, order = adc->cicmode;
	u64 max;
	int i, d, log, scale, max_scale, gain_lin;

	if (!adc->rsflt_bypass) {
		decim_rsflt = 4;
		data_size -= 2;

		/* Check if total decimation factor is a multiple of reshape filter decimation */
		if (decim % decim_rsflt) {
			dev_err(dev, "Total decimation factor [%d] not multiple of [%d]\n",
				decim, decim_rsflt);
			return -EINVAL;
		}
	}

	decim_cic = DIV_ROUND_CLOSEST(decim, decim_rsflt);
	if (decim_cic < MDF_DFLTCICR_MCICD_MIN ||
	    decim_cic > stm32_mdf_cic_max_decim_sitf[order]) {
		dev_err(dev, "Decimation factor [%d] out of range for CIC filter order [%d]\n",
			decim_cic, adc->cicmode);
		return -EINVAL;
	}

	/*
	 * Compute scaling:
	 * max scale = 20 * log10( 2 exp DS / D exp NF )
	 * - DS = max data size at scale output (RSFLT on: DS = 22 / RSFLT off: DS = 24)
	 * - NF = Main CIC filter order
	 */
	if (is_power_of_2(decim_cic)) {
		/*
		 * Decimation ratio is a power of 2: D = 2 exp n
		 * max scale = 20 * (DS - n * NF) * log10(2)
		 */
		log = stm32_mdf_log_table[0].log;

		/* Compute max scale (dB) * 1000 */
		max_scale = (20 * (data_size - 1 - (order * (fls(decim_cic) - 1))) * log);
	} else {
		/*
		 * Decimation ratio is not a power of 2
		 * max scale = 20 * ((DS - 1) * log10(2) - NF * log10(D))
		 */
		max_scale = stm32_mdf_adc_compute_scale(dev, decim_cic, order, data_size);
	}

	dev_dbg(dev, "Filter order [%d], decimation [%d], data size [%d], max scale [%d]\n",
		order, decim_cic, data_size, max_scale / 1000);

	/*
	 * Find scale register setting.
	 * Limit max_scale accuracy to first decimal for comparison with scale table values.
	 */
	max_scale = DIV_ROUND_CLOSEST(max_scale, 100);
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
	 * - RSFLT off:			K = 1, d = decim
	 * - RSFLT on:			K = 2.98, d = decim_cic
	 * N = CIC filter order, decim = total decimation ratio, decim_cic = CIC decimation ratio
	 * gain_lin is multiplied by a 10 factor in stm32_mdf_scale_table, and K with a 100 factor.
	 */
	if (adc->rsflt_bypass) {
		d = decim;
		max = 100;
	} else {
		d = decim_cic;
		max = 298;
	}

	if (order) {
		i = 0;
		while (i < order) {
			max *= d;
			i++;
		}
	} else {
		max *= 2 * d * d;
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

static int stm32_mdf_adc_check_clock_config(struct stm32_mdf_adc *adc, unsigned long *sck_freq)
{
	unsigned long cck_expected_freq;
	unsigned int ratio, cic_ratio;
	int ret, error = 0;

	/*
	 * The CCK rate is requested by its consumer through the clock framework.
	 * The serial interface clock sck (aka cck) is derived from MDF kernel clock frequency.
	 * The kernel clock rate may have been changed by another consumer, or MDF dividers
	 * may have been updated through clk_get_rate() call.
	 * Ensure that kernel clock rate and MDF dividers, still provide the right sck/cck rate
	 */
	cck_expected_freq = stm32_mdf_core_get_cck(adc->mdf);
	if (*sck_freq != cck_expected_freq) {
		dev_dbg(adc->dev, "Wrong sck_freq [%lu]Hz. Expected [%lu]Hz.\n",
			*sck_freq, cck_expected_freq);
		error |= STM32_MDF_ERR_SCK_FREQ;
	}

	/*
	 * Mode SPI:    check Fproc >= 4 * Fsck
	 * Mode LF SPI: check Fproc >= 2 * Fsck
	 */
	ratio = DIV_ROUND_CLOSEST(adc->mdf->fproc, *sck_freq);
	if ((adc->sitf->mode == STM32_MDF_MODE_SPI && ratio <= 4) ||
	    (adc->sitf->mode == STM32_MDF_MODE_LF_SPI && ratio <= 2)) {
		dev_dbg(adc->dev, "Wrong Fproc/Fsck ratio [%d]. sitf mode [%d], RSFLT [%s]\n",
			ratio, adc->sitf->mode, adc->rsflt_bypass ? "off" : "on");
		error |= STM32_MDF_ERR_MODE_RATIO;
	}

	/* RSFLT enabled: check Fproc > 24 * Fsck / (MCICD+1) */
	cic_ratio = DIV_ROUND_CLOSEST(24, adc->decim_cic);
	if (!adc->rsflt_bypass && ratio <= cic_ratio)
		error |= STM32_MDF_ERR_DECIM_RATIO;

	/* If we found an error, try to restore clocks initial settings */
	if (error) {
		ret = stm32_mdf_core_restore_cck(adc->mdf);
		if (ret < 0)
			goto err;

		*sck_freq = clk_get_rate(adc->sitf->sck);
		if (!*sck_freq) {
			ret = -EINVAL;
			goto err;
		}
	}

	return 0;

err:
	dev_err(adc->dev, "Wrong clock configuration [0x%x]. Clock recovering returned [%d]\n",
		error, ret);

	return ret;
}

static int __maybe_unused mdf_adc_set_samp_freq(struct iio_dev *indio_dev)
{
	struct stm32_mdf_adc *adc = iio_priv(indio_dev);
	struct device *dev = &indio_dev->dev;
	unsigned int decim_ratio;
	unsigned long delta, delta_ppm, sck_freq, sample_freq = adc->requested_sample_freq;
	u64 nbdis;
	int ret;

	sck_freq = clk_get_rate(adc->sitf->sck);
	if (!sck_freq) {
		dev_err(dev, "Unexpected serial clock frequency: 0Hz\n");
		ret = -EINVAL;
		goto err;
	}

	/*
	 * In analog use cases, the sampling frequency may not be already set in IIO sysfs.
	 * (In audio use cases, the sampling frequency is always provided on stream startup)
	 * If requested sampling frequency is 0, set a default frequency.
	 * The default frequency is computed from the default decimation ratio.
	 * This ensures that a filter configuration can be found whatever the selected filter
	 * order. (Most constrained case is order 5)
	 */
	if (!sample_freq)
		sample_freq = sck_freq / MDF_DEFAULT_DECIM_RATIO;

	ret = stm32_mdf_adc_check_clock_config(adc, &sck_freq);
	if (ret)
		goto err;

	decim_ratio = DIV_ROUND_CLOSEST(sck_freq, sample_freq);

	delta = abs(sck_freq - (decim_ratio * sample_freq));
	delta_ppm = (1000000 * delta) / sck_freq;
	if (delta_ppm > 1000)
		dev_warn(dev, "Sample rate deviation [%lu] ppm: [%lu] vs [%lu] Hz\n",
			 delta_ppm, sck_freq / decim_ratio, sample_freq);
	else if (delta)
		dev_dbg(dev, "Sample rate deviation [%lu] ppm: [%lu] vs [%lu] Hz\n",
			delta_ppm, sck_freq / decim_ratio, sample_freq);

	/*
	 * Convert settling time into a minimum number of output sample to discard before releasing
	 * the data. This allows to drop the samples affected by the impulse response of the
	 * filter and wait for stable data.
	 */
	nbdis = DIV_ROUND_UP_ULL((u64)adc->stu * sample_freq, 1000000);
	if (nbdis > MDF_DFLTCR_NBDIS_MAX) {
		dev_warn(dev, "NBDIS [%llu] too large. Force to [%lu]\n",
			 nbdis, MDF_DFLTCR_NBDIS_MAX);
		adc->nbdis = MDF_DFLTCR_NBDIS_MAX;
	} else {
		adc->nbdis = nbdis;
		dev_dbg(dev, "Settling time [%u] us. NBDIS set to [%u] samples\n",
			adc->stu, adc->nbdis);
	}

	ret = stm32_mdf_adc_set_filters_config(indio_dev, decim_ratio);
	if (ret < 0)
		goto err;

	adc->sample_freq = DIV_ROUND_CLOSEST(sck_freq, decim_ratio);
	adc->decim_ratio = decim_ratio;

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

static int stm32_mdf_adc_parse_of(struct platform_device *pdev, struct stm32_mdf_adc *adc)
{
	struct device *dev = &pdev->dev;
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

	if (device_property_present(&pdev->dev, "st,sync")) {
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

	if (device_property_present(&pdev->dev, "st,delay")) {
		ret = device_property_read_u32(dev, "st,delay", &val);
		if (ret) {
			dev_err(dev, "Could not get filter delay: %d\n", ret);
			return ret;
		}
		adc->delay = val;
	}

	/*
	 * In interleave mode the filters in range [1..n] share their configuration with filter 0.
	 * In this case, use config from filter 0, instead of parsing DT.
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

	/* Retrieve sitf data from sitf node phanle */
	ret = stm32_mdf_get_sitf(dev, adc, sitf_node);
	fwnode_handle_put(sitf_node);
	if (ret)
		return ret;

	bsmx = adc->sitf->id * 2 + stream;

	dev_dbg(dev, "Digital filter [%d] linked to sitf [%d]\n", adc->fl_id, adc->sitf->id);

	/* Only support BSMX filter source right now */
	adc->datsrc = STM32_MDF_DATSRC_BSMX;

	list_add(&adc->entry, &adc->mdf->filter_list);

	/* Configure BSMXCR */
	regmap_update_bits(adc->regmap, MDF_BSMXCR_REG,
			   MDF_BSMXCR_BSSEL_MASK, FIELD_PREP(MDF_BSMXCR_BSSEL_MASK, bsmx));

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

	ret = stm32_mdf_adc_parse_of(pdev, adc);
	if (ret < 0)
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
