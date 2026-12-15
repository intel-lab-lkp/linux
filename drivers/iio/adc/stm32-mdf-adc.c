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
