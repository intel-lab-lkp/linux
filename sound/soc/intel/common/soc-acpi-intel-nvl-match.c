// SPDX-License-Identifier: GPL-2.0-only
/*
 * soc-acpi-intel-nvl-match.c - tables and support for NVL ACPI enumeration.
 *
 * Copyright (c) 2025, Intel Corporation.
 *
 */

#include <sound/soc-acpi.h>
#include <sound/soc-acpi-intel-match.h>
#include <sound/soc-acpi-intel-ssp-common.h>
#include "sof-function-topology-lib.h"
#include "soc-acpi-intel-sdw-mockup-match.h"

static const struct snd_soc_acpi_codecs nvl_essx_83x6 = {
	.num_codecs = 3,
	.codecs = { "ESSX8316", "ESSX8326", "ESSX8336"},
};

static const struct snd_soc_acpi_codecs nvl_lt6911_hdmi = {
	.num_codecs = 1,
	.codecs = {"INTC10B0"}
};

static const struct snd_soc_acpi_codecs nvl_rt5682_rt5682s_hp = {
	.num_codecs = 2,
	.codecs = {RT5682_ACPI_HID, RT5682S_ACPI_HID},
};

struct snd_soc_acpi_mach snd_soc_acpi_intel_nvl_machines[] = {
	{
		.comp_ids = &nvl_essx_83x6,
		.drv_name = "nvl_es83x6_c1_h02",
		.machine_quirk = snd_soc_acpi_codec_list,
		.quirk_data = &nvl_lt6911_hdmi,
		.sof_tplg_filename = "sof-nvl-es83x6-ssp1-hdmi-ssp02.tplg",
	},
	{
		.comp_ids = &nvl_essx_83x6,
		.drv_name = "sof-essx8336",
		.sof_tplg_filename = "sof-nvl-es8336", /* the tplg suffix is added at run time */
		.tplg_quirk_mask = SND_SOC_ACPI_TPLG_INTEL_SSP_NUMBER |
					SND_SOC_ACPI_TPLG_INTEL_SSP_MSB |
					SND_SOC_ACPI_TPLG_INTEL_DMIC_NUMBER,
	},
	{
		.comp_ids = &nvl_rt5682_rt5682s_hp,
		.drv_name = "nvl_rt5682_c1_h02",
		.machine_quirk = snd_soc_acpi_codec_list,
		.quirk_data = &nvl_lt6911_hdmi,
		.sof_tplg_filename = "sof-nvl-rt5682-ssp1-hdmi-ssp02.tplg",
	},
	{
		.comp_ids = &nvl_rt5682_rt5682s_hp,
		.drv_name = "nvl_rt5682_def",
		.sof_tplg_filename = "sof-nvl", /* the tplg suffix is added at run time */
		.tplg_quirk_mask = SND_SOC_ACPI_TPLG_INTEL_AMP_NAME |
					SND_SOC_ACPI_TPLG_INTEL_CODEC_NAME,
	},
	/* place amp/hdmi-in only boards in the end of table */
	{
		.id = "INTC10B0",
		.drv_name = "nvl_lt6911_hdmi_ssp",
		.sof_tplg_filename = "sof-nvl-hdmi-ssp02.tplg",
	},
	{},
};
EXPORT_SYMBOL_GPL(snd_soc_acpi_intel_nvl_machines);

/*
 * Senary SN622x on NVL: speaker + DMIC (headphone mux external).
 * Same SDW part_id rules as PTL/codec_info (0x184c/0x6220, 0x1850/0x6224).
 * Codec on SoundWire link 0, _ADR version nibble 0x3 (like SN624x on MTL).
 */
static const struct snd_soc_acpi_endpoint sn622x_endpoints[] = {
	{
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{
		.num = 1,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

#define NVL_SN622X_SINGLE_ADR(_sym, _adr)				\
static const struct snd_soc_acpi_adr_device _sym[] = {			\
	{								\
		.adr = (_adr),						\
		.num_endpoints = ARRAY_SIZE(sn622x_endpoints),		\
		.endpoints = sn622x_endpoints,				\
		.name_prefix = "sn622x",				\
	},								\
}

#define NVL_SN622X_LINK(_sym, _adr_arr)				\
static const struct snd_soc_acpi_link_adr _sym[] = {			\
	{								\
		.mask = BIT(0),						\
		.num_adr = ARRAY_SIZE(_adr_arr),			\
		.adr_d = _adr_arr,					\
	},								\
	{}								\
}

NVL_SN622X_SINGLE_ADR(nvl_sn6220_184c_adr, 0x0000300496184c01ull);
NVL_SN622X_SINGLE_ADR(nvl_sn6220_6220_adr, 0x0000300496622001ull);
NVL_SN622X_SINGLE_ADR(nvl_sn6224_1850_adr, 0x0000300496185001ull);
NVL_SN622X_SINGLE_ADR(nvl_sn6224_6224_adr, 0x0000300496622401ull);

NVL_SN622X_LINK(nvl_link_sn6220_184c, nvl_sn6220_184c_adr);
NVL_SN622X_LINK(nvl_link_sn6220_6220, nvl_sn6220_6220_adr);
NVL_SN622X_LINK(nvl_link_sn6224_1850, nvl_sn6224_1850_adr);
NVL_SN622X_LINK(nvl_link_sn6224_6224, nvl_sn6224_6224_adr);

/* this table is used when there is no I2S codec present */
struct snd_soc_acpi_mach snd_soc_acpi_intel_nvl_sdw_machines[] = {
	/* mockup tests need to be first */
	{
		.link_mask = GENMASK(3, 0),
		.links = sdw_mockup_headset_2amps_mic,
		.drv_name = "sof_sdw",
		.sof_tplg_filename = "sof-nvl-rt711-rt1308-rt715.tplg",
	},
	{
		.link_mask = BIT(0) | BIT(1) | BIT(3),
		.links = sdw_mockup_headset_1amp_mic,
		.drv_name = "sof_sdw",
		.sof_tplg_filename = "sof-nvl-rt711-rt1308-mono-rt715.tplg",
	},
	{
		.link_mask = GENMASK(2, 0),
		.links = sdw_mockup_mic_headset_1amp,
		.drv_name = "sof_sdw",
		.sof_tplg_filename = "sof-nvl-rt715-rt711-rt1308-mono.tplg",
	},
	{
		.link_mask = BIT(0),
		.links = nvl_link_sn6220_184c,
		.drv_name = "sof_sdw",
		.sof_tplg_filename = "sof-nvl-dummy.tplg",
		.get_function_tplg_files = sof_sdw_get_tplg_files,
	},
	{
		.link_mask = BIT(0),
		.links = nvl_link_sn6220_6220,
		.drv_name = "sof_sdw",
		.sof_tplg_filename = "sof-nvl-dummy.tplg",
		.get_function_tplg_files = sof_sdw_get_tplg_files,
	},
	{
		.link_mask = BIT(0),
		.links = nvl_link_sn6224_1850,
		.drv_name = "sof_sdw",
		.sof_tplg_filename = "sof-nvl-dummy.tplg",
		.get_function_tplg_files = sof_sdw_get_tplg_files,
	},
	{
		.link_mask = BIT(0),
		.links = nvl_link_sn6224_6224,
		.drv_name = "sof_sdw",
		.sof_tplg_filename = "sof-nvl-dummy.tplg",
		.get_function_tplg_files = sof_sdw_get_tplg_files,
	},
	{},
};
EXPORT_SYMBOL_GPL(snd_soc_acpi_intel_nvl_sdw_machines);
