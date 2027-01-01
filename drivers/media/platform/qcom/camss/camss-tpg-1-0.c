// SPDX-License-Identifier: GPL-2.0
/*
 * Qualcomm MSM Camera Subsystem - TPG (Test Pattern Generator) 1.0 Module
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/spinlock.h>

#include "camss-tpg.h"
#include "camss.h"

#define TPG_HW_VERSION		0x00
# define HW_VERSION_STEPPING		GENMASK(15, 0)
# define HW_VERSION_REVISION		GENMASK(27, 16)
# define HW_VERSION_GENERATION		GENMASK(31, 28)

#define TPG_CTRL		0x60
# define TPG_CTRL_TEST_EN		BIT(0)
# define TPG_CTRL_FS_PKT_EN		BIT(1)
# define TPG_CTRL_FE_PKT_EN		BIT(2)
# define TPG_CTRL_NUM_ACTIVE_LANES	GENMASK(5, 4)

#define TPG_VC_CFG0		0x64

#define TPG_VC_CFG1		0x68
# define TPG_VC_CFG1_H_BLANKING_COUNT	GENMASK(11, 0)
# define TPG_VC_CFG1_V_BLANKING_COUNT	GENMASK(23, 12)

#define TPG_LFSR_SEED		0x6c

#define TPG_DT_0_CFG_0		0x70
# define TPG_DT_CFG_0_FRAME_HEIGHT	GENMASK(15, 0)
# define TPG_DT_CFG_0_FRAME_WIDTH	GENMASK(31, 16)

#define TPG_DT_0_CFG_1		0x80
# define TPG_DT_CFG_1_DATA_TYPE		GENMASK(5, 0)

#define TPG_DT_0_CFG_2		0x90
# define TPG_DT_CFG_2_PAYLOAD_MODE	GENMASK(3, 0)
# define TPG_DT_CFG_2_USER_PAYLOAD	GENMASK(15, 4)
# define TPG_DT_CFG_2_ENCODE_FORMAT	GENMASK(19, 16)

#define TPG_COLOR_BAR_CFG	0xa0

#define TPG_COMMON_GEN_CFG	0xa4
# define TPG_COMMON_GEN_CFG_PIX_PATTERN	GENMASK(2, 0)
# define PIX_PATTERN_RGGB		0
# define PIX_PATTERN_GRBG		1
# define PIX_PATTERN_BGGR		2
# define PIX_PATTERN_GBRG		3

#define TPG_VBI_CFG		0xa8

/* Feeds the CSID inputs from the TPG instead of the CSIPHY, in the "top" region */
#define CAMSS_TOP_TPG_MUX_SEL	0x1c

#define TPG_H_BLANKING_DEFAULT		500
#define TPG_V_BLANKING_DEFAULT		600
#define TPG_VBI_DEFAULT			0xafff
#define TPG_LFSR_SEED_DEFAULT		0x12345678
#define TPG_USER_PAYLOAD_DEFAULT	0xbe

/* The other payload modes generate no data in this version */
static const char * const testgen_payload_modes[] = {
	[TPG_PAYLOAD_MODE_DISABLED]		= "Disabled",
	[TPG_PAYLOAD_MODE_INCREMENTING]		= "Incrementing",
	[TPG_PAYLOAD_MODE_RANDOM]		= "Pseudo-random Data",
	[TPG_PAYLOAD_MODE_USER_SPECIFIED]	= "User Specified",
	[TPG_PAYLOAD_MODE_COLOR_BARS]		= "Color bars",
};

static u32 tpg_pix_pattern(u32 code)
{
	switch (code) {
	case MEDIA_BUS_FMT_SGRBG8_1X8:
	case MEDIA_BUS_FMT_SGRBG10_1X10:
	case MEDIA_BUS_FMT_SGRBG12_1X12:
		return PIX_PATTERN_GRBG;
	case MEDIA_BUS_FMT_SBGGR8_1X8:
	case MEDIA_BUS_FMT_SBGGR10_1X10:
	case MEDIA_BUS_FMT_SBGGR12_1X12:
		return PIX_PATTERN_BGGR;
	case MEDIA_BUS_FMT_SGBRG8_1X8:
	case MEDIA_BUS_FMT_SGBRG10_1X10:
	case MEDIA_BUS_FMT_SGBRG12_1X12:
		return PIX_PATTERN_GBRG;
	default:
		return PIX_PATTERN_RGGB;
	}
}

static void tpg_set_mux(struct tpg_device *tpg, bool enable)
{
	struct camss *camss = tpg->camss;
	u32 val;

	guard(spinlock)(&camss->top_lock);

	val = readl(camss->top_base + CAMSS_TOP_TPG_MUX_SEL);
	if (enable)
		val |= BIT(tpg->id);
	else
		val &= ~BIT(tpg->id);
	writel(val, camss->top_base + CAMSS_TOP_TPG_MUX_SEL);
}

static int tpg_stream_on(struct tpg_device *tpg)
{
	const struct tpg_format_info *format;
	u8 payload_mode;
	u32 val;

	format = tpg_get_fmt_entry(tpg->res->formats->formats,
				   tpg->res->formats->nformats,
				   tpg->fmt.code);
	if (IS_ERR(format))
		return PTR_ERR(format);

	payload_mode = tpg->testgen.mode > TPG_PAYLOAD_MODE_DISABLED ?
		       tpg->testgen.mode - 1 : 0;

	writel(TPG_LFSR_SEED_DEFAULT, tpg->base + TPG_LFSR_SEED);

	/* One data type, virtual channel 0, no limit on the number of frames */
	writel(0, tpg->base + TPG_VC_CFG0);

	val = FIELD_PREP(TPG_VC_CFG1_H_BLANKING_COUNT, TPG_H_BLANKING_DEFAULT) |
	      FIELD_PREP(TPG_VC_CFG1_V_BLANKING_COUNT, TPG_V_BLANKING_DEFAULT);
	writel(val, tpg->base + TPG_VC_CFG1);
	writel(TPG_VBI_DEFAULT, tpg->base + TPG_VBI_CFG);

	val = FIELD_PREP(TPG_DT_CFG_0_FRAME_HEIGHT, tpg->fmt.height) |
	      FIELD_PREP(TPG_DT_CFG_0_FRAME_WIDTH, tpg->fmt.width);
	writel(val, tpg->base + TPG_DT_0_CFG_0);

	val = FIELD_PREP(TPG_DT_CFG_1_DATA_TYPE, format->data_type);
	writel(val, tpg->base + TPG_DT_0_CFG_1);

	val = FIELD_PREP(TPG_DT_CFG_2_PAYLOAD_MODE, payload_mode) |
	      FIELD_PREP(TPG_DT_CFG_2_USER_PAYLOAD, TPG_USER_PAYLOAD_DEFAULT) |
	      FIELD_PREP(TPG_DT_CFG_2_ENCODE_FORMAT, format->encode_format);
	writel(val, tpg->base + TPG_DT_0_CFG_2);

	writel(0, tpg->base + TPG_COLOR_BAR_CFG);

	val = FIELD_PREP(TPG_COMMON_GEN_CFG_PIX_PATTERN, tpg_pix_pattern(tpg->fmt.code));
	writel(val, tpg->base + TPG_COMMON_GEN_CFG);

	tpg_set_mux(tpg, true);

	val = TPG_CTRL_TEST_EN | TPG_CTRL_FS_PKT_EN | TPG_CTRL_FE_PKT_EN |
	      FIELD_PREP(TPG_CTRL_NUM_ACTIVE_LANES, tpg->res->lane_cnt - 1);
	writel(val, tpg->base + TPG_CTRL);

	return 0;
}

static int tpg_reset(struct tpg_device *tpg)
{
	writel(0, tpg->base + TPG_CTRL);

	return 0;
}

static int tpg_configure_stream(struct tpg_device *tpg, u8 enable)
{
	if (enable)
		return tpg_stream_on(tpg);

	tpg_reset(tpg);
	tpg_set_mux(tpg, false);

	return 0;
}

static int tpg_configure_testgen_pattern(struct tpg_device *tpg, s32 val)
{
	if (val >= 0 && val <= TPG_PAYLOAD_MODE_COLOR_BARS)
		tpg->testgen.mode = val;

	return 0;
}

static u32 tpg_hw_version(struct tpg_device *tpg)
{
	u32 hw_version = readl(tpg->base + TPG_HW_VERSION);

	tpg->hw_version = hw_version;
	dev_dbg(tpg->camss->dev, "tpg HW Version = %u.%u.%u\n",
		(u32)FIELD_GET(HW_VERSION_GENERATION, hw_version),
		(u32)FIELD_GET(HW_VERSION_REVISION, hw_version),
		(u32)FIELD_GET(HW_VERSION_STEPPING, hw_version));

	return hw_version;
}

static void tpg_subdev_init(struct tpg_device *tpg)
{
	tpg->testgen.modes = testgen_payload_modes;
	tpg->testgen.nmodes = TPG_PAYLOAD_MODE_COLOR_BARS;
}

const struct tpg_hw_ops tpg_ops_1_0 = {
	.configure_stream = tpg_configure_stream,
	.configure_testgen_pattern = tpg_configure_testgen_pattern,
	.hw_version = tpg_hw_version,
	.reset = tpg_reset,
	.subdev_init = tpg_subdev_init,
};
