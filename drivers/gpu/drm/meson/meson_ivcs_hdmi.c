// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Wenjie Qiao <wenjie.qiao@amlogic.com>
 *
 * All registers and magic values are taken from Amlogic's GPL kernel sources:
 *   Copyright (C) 2026 Amlogic, Inc.
 */

#include <linux/component.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/hdmi.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pinctrl/consumer.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/media-bus-format.h>

#include <drm/display/drm_hdmi_helper.h>
#include <drm/display/drm_hdmi_state_helper.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_bridge.h>
#include <drm/drm_connector.h>
#include <drm/drm_device.h>
#include <drm/drm_edid.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_panel.h>
#include <sound/hdmi-codec.h>

#include "meson_ivcs_hdmi.h"

/*
 * A9 HDMI TX has two register regions: "top" at 0xfe300000 and
 * "core" at 0xfe310000.
 */
#define MESON_IVCS_HDMI_TOP_BASE    0x00000
#define MESON_IVCS_HDMI_TOP_SIZE    0x10000
#define MESON_IVCS_HDMI_CORE_BASE   0x00000
#define MESON_IVCS_HDMI_CORE_SIZE   0x10000
#define MESON_IVCS_HDMI_TOP_NAME    "top"
#define MESON_IVCS_HDMI_CORE_NAME   "core"

#define DDC_EDID_ADDR                0xA0
#define TPI_INFO_PACKET_SIZE         31
#define POLL_TIMEOUT_MS              10
#define AUD_PARA_MAX_NUM             14
#define MAX_OUTPUT_SEL_FORMATS       11
#define MAX_INPUT_SEL_FORMATS        3

#define bridge_to_meson_ivcs_hdmi(x) container_of(x, struct meson_ivcs_hdmi, bridge)

struct meson_ivcs_hdmi {
	struct device             *dev;
	struct regmap             *regmap_top;
	struct regmap             *regmap_core;
	struct pinctrl            *pinctrl;
	struct pinctrl_state      *pinctrl_default;
	struct phy                *phy;
	bool                       phy_is_on;
	struct drm_bridge          bridge;
	struct drm_bridge         *next_bridge;
	bool                       audio_muted;
	struct mutex               tpi_mutex;
	struct mutex               ddc_mutex;
};

enum hdmi_color_depth {
	COLORDEPTH_24B = 8,
	COLORDEPTH_30B = 10,
	COLORDEPTH_36B = 12,
	COLORDEPTH_48B = 16,
};

struct meson_ivcs_hdmi_audio_n_para {
	u32 tmds_clk;
	u32 n;
	u32 n_30bit;
	u32 n_36bit;
	u32 n_48bit;
};

struct meson_ivcs_hdmi_audio_fs_n {
	struct meson_ivcs_hdmi_audio_n_para array[AUD_PARA_MAX_NUM];
	u32 def_n;
};

static int meson_ivcs_hdmi_ddcm_write(struct meson_ivcs_hdmi *priv, u8 seg_index,
				      u8 slave_addr, u8 reg_addr, u8 data);

static const struct regmap_config meson_ivcs_hdmi_top_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = MESON_IVCS_HDMI_TOP_BASE + MESON_IVCS_HDMI_TOP_SIZE - 4,
};

static const struct regmap_config meson_ivcs_hdmi_core_regmap_config = {
	.reg_bits = 32,
	.val_bits = 8,
	.reg_stride = 1,
	.max_register = MESON_IVCS_HDMI_CORE_BASE + MESON_IVCS_HDMI_CORE_SIZE - 1,
};

/* Recommended N for 32kHz and multiples, keyed by the pixel clock (kHz) */
static const struct meson_ivcs_hdmi_audio_fs_n aud_32k_para = {
	.array[0] = { .tmds_clk = 25175,  .n = 4576,  .n_30bit = 9152, .n_36bit = 9152,
		      .n_48bit = 4576 },
	.array[1] = { .tmds_clk = 25200,  .n = 4096,  .n_30bit = 4096, .n_36bit = 4096,
		      .n_48bit = 4096 },
	.array[2] = { .tmds_clk = 27000,  .n = 4096,  .n_30bit = 4096, .n_36bit = 4096,
		      .n_48bit = 4096 },
	.array[3] = { .tmds_clk = 27027,  .n = 4096,  .n_30bit = 8192, .n_36bit = 8192,
		      .n_48bit = 4096 },
	.array[4] = { .tmds_clk = 54000,  .n = 4096,  .n_30bit = 4096, .n_36bit = 4096,
		      .n_48bit = 4096 },
	.array[5] = { .tmds_clk = 54054,  .n = 4096,  .n_30bit = 8192, .n_36bit = 4096,
		      .n_48bit = 4096 },
	.array[6] = { .tmds_clk = 74176,  .n = 11648,  .n_30bit = 11648, .n_36bit = 11648,
		      .n_48bit = 11648 },
	.array[7] = { .tmds_clk = 74250,  .n = 4096,  .n_30bit = 8192, .n_36bit = 4096,
		      .n_48bit = 4096 },
	.array[8] = { .tmds_clk = 148352,  .n = 11648,  .n_30bit = 11648, .n_36bit = 11648,
		      .n_48bit = 11648 },
	.array[9] = { .tmds_clk = 148500,  .n = 4096,  .n_30bit = 4096, .n_36bit = 4096,
		      .n_48bit = 4096 },
	.array[10] = { .tmds_clk = 296703,  .n = 5824,  .n_30bit = 5824, .n_36bit = 5824,
		       .n_48bit = 5824 },
	.array[11] = { .tmds_clk = 297000,  .n = 3072,  .n_30bit = 6144, .n_36bit = 4096,
		       .n_48bit = 3072 },
	.array[12] = { .tmds_clk = 593407, .n = 5824 },
	.array[13] = { .tmds_clk = 594000, .n = 3072 },
	.def_n = 4096,
};

/* Recommended N for 44.1kHz and multiples, keyed by the pixel clock (kHz) */
static const struct meson_ivcs_hdmi_audio_fs_n aud_44k1_para = {
	.array[0] = { .tmds_clk = 25175,  .n = 7007,  .n_30bit = 14014, .n_36bit = 7007,
		      .n_48bit = 7007 },
	.array[1] = { .tmds_clk = 25200,  .n = 6272,  .n_30bit = 6272, .n_36bit = 6272,
		      .n_48bit = 6272 },
	.array[2] = { .tmds_clk = 27000,  .n = 6272,  .n_30bit = 6272, .n_36bit = 6272,
		      .n_48bit = 6272 },
	.array[3] = { .tmds_clk = 27027,  .n = 6272,  .n_30bit = 12544, .n_36bit = 6272,
		      .n_48bit = 6272 },
	.array[4] = { .tmds_clk = 54000,  .n = 6272,  .n_30bit = 6272, .n_36bit = 6272,
		      .n_48bit = 6272 },
	.array[5] = { .tmds_clk = 54054,  .n = 6272,  .n_30bit = 6272, .n_36bit = 6272,
		      .n_48bit = 6272 },
	.array[6] = { .tmds_clk = 74176,  .n = 17836,  .n_30bit = 17836, .n_36bit = 17836,
		      .n_48bit = 17836 },
	.array[7] = { .tmds_clk = 74250,  .n = 6272,  .n_30bit = 6272, .n_36bit = 6272,
		      .n_48bit = 6272 },
	.array[8] = { .tmds_clk = 148352,  .n = 8918,  .n_30bit = 17836, .n_36bit = 17836,
		      .n_48bit = 8918 },
	.array[9] = { .tmds_clk = 148500,  .n = 6272,  .n_30bit = 6272, .n_36bit = 6272,
		      .n_48bit = 6272 },
	.array[10] = { .tmds_clk = 296703,  .n = 4459,  .n_30bit = 8918, .n_36bit = 8918,
		       .n_48bit = 4459 },
	.array[11] = { .tmds_clk = 297000,  .n = 4707,  .n_30bit = 4704, .n_36bit = 4704,
		       .n_48bit = 4704 },
	.array[12] = { .tmds_clk = 593407, .n = 8918 },
	.array[13] = { .tmds_clk = 594000, .n = 9408 },
	.def_n = 6272,
};

/* Recommended N for 48kHz and multiples, keyed by the pixel clock (kHz) */
static const struct meson_ivcs_hdmi_audio_fs_n aud_48k_para = {
	.array[0] = { .tmds_clk = 25175,  .n = 6864,  .n_30bit = 9152, .n_36bit = 9152,
		      .n_48bit = 6864 },
	.array[1] = { .tmds_clk = 25200,  .n = 6144,  .n_30bit = 6144, .n_36bit = 6144,
		      .n_48bit = 6144 },
	.array[2] = { .tmds_clk = 27000,  .n = 6144,  .n_30bit = 6144, .n_36bit = 6144,
		      .n_48bit = 6144 },
	.array[3] = { .tmds_clk = 27027,  .n = 6144,  .n_30bit = 8192, .n_36bit = 8192,
		      .n_48bit = 6144 },
	.array[4] = { .tmds_clk = 54000,  .n = 6144,  .n_30bit = 6144, .n_36bit = 6144,
		      .n_48bit = 6144 },
	.array[5] = { .tmds_clk = 54054,  .n = 6144,  .n_30bit = 8192, .n_36bit = 6144,
		      .n_48bit = 6144 },
	.array[6] = { .tmds_clk = 74176,  .n = 11648,  .n_30bit = 11648, .n_36bit = 11648,
		      .n_48bit = 11648 },
	.array[7] = { .tmds_clk = 74250,  .n = 6144,  .n_30bit = 12288, .n_36bit = 6144,
		      .n_48bit = 6144 },
	.array[8] = { .tmds_clk = 148352,  .n = 5824,  .n_30bit = 11648, .n_36bit = 11648,
		      .n_48bit = 5824 },
	.array[9] = { .tmds_clk = 148500,  .n = 6144,  .n_30bit = 6144, .n_36bit = 6144,
		      .n_48bit = 6144 },
	.array[10] = { .tmds_clk = 296703,  .n = 5824,  .n_30bit = 11648, .n_36bit = 5824,
		       .n_48bit = 5824 },
	.array[11] = { .tmds_clk = 297000,  .n = 5120,  .n_30bit = 5120, .n_36bit = 5120,
		       .n_48bit = 5120 },
	.array[12] = { .tmds_clk = 593407, .n = 5824 },
	.array[13] = { .tmds_clk = 594000, .n = 6144 },
	.def_n = 6144,
};

static void meson_ivcs_hdmi_reset_reg_bit(struct meson_ivcs_hdmi *priv, u32 addr, u32 bit_nr)
{
	if (bit_nr > 31)
		return;

	regmap_set_bits(priv->regmap_core, addr, BIT(bit_nr));
	regmap_clear_bits(priv->regmap_core, addr, BIT(bit_nr));
}

static int meson_ivcs_hdmi_bridge_attach(struct drm_bridge *bridge,
					 struct drm_encoder *encoder,
					 enum drm_bridge_attach_flags flags)
{
	struct meson_ivcs_hdmi *priv = bridge->driver_private;

	if (!(flags & DRM_BRIDGE_ATTACH_NO_CONNECTOR)) {
		drm_err(bridge->dev,
			"DRM_BRIDGE_ATTACH_NO_CONNECTOR flag is not set but needed\n");
		return -EINVAL;
	}

	if (!priv->next_bridge)
		return 0;

	return drm_bridge_attach(encoder, priv->next_bridge, bridge, flags);
}

static u32 *
meson_ivcs_hdmi_bridge_atomic_get_output_bus_fmts(struct drm_bridge *bridge,
						  struct drm_bridge_state *bridge_state,
						  struct drm_crtc_state *crtc_state,
						  struct drm_connector_state *conn_state,
						  unsigned int *num_output_fmts)
{
	struct drm_connector *conn = conn_state->connector;
	struct drm_display_info *info = &conn->display_info;
	u8 max_bpc = conn_state->max_requested_bpc;
	unsigned int i = 0;
	u32 *output_fmts;

	*num_output_fmts = 0;

	output_fmts = kzalloc_objs(*output_fmts, MAX_OUTPUT_SEL_FORMATS);
	if (!output_fmts)
		return NULL;

	if (list_is_singular(&bridge->encoder->bridge_chain) ||
	    list_is_first(&bridge->chain_node, &bridge->encoder->bridge_chain)) {
		*num_output_fmts = 1;
		output_fmts[0] = MEDIA_BUS_FMT_FIXED;

		return output_fmts;
	}

	/*
	 * Order bus formats from 16bit to 8bit and from YUV422 to RGB
	 * if supported. In any case the default RGB888 format is added
	 */

	/* Default 8bit RGB fallback */
	output_fmts[i++] = MEDIA_BUS_FMT_RGB888_1X24;

	if (max_bpc >= 16 && info->bpc == 16) {
		if (info->color_formats & DRM_OUTPUT_COLOR_FORMAT_YCBCR444)
			output_fmts[i++] = MEDIA_BUS_FMT_YUV16_1X48;

		output_fmts[i++] = MEDIA_BUS_FMT_RGB161616_1X48;
	}

	if (max_bpc >= 12 && info->bpc >= 12) {
		if (info->color_formats & DRM_OUTPUT_COLOR_FORMAT_YCBCR422)
			output_fmts[i++] = MEDIA_BUS_FMT_UYVY12_1X24;

		if (info->color_formats & DRM_OUTPUT_COLOR_FORMAT_YCBCR444)
			output_fmts[i++] = MEDIA_BUS_FMT_YUV12_1X36;

		output_fmts[i++] = MEDIA_BUS_FMT_RGB121212_1X36;
	}

	if (max_bpc >= 10 && info->bpc >= 10) {
		if (info->color_formats & DRM_OUTPUT_COLOR_FORMAT_YCBCR422)
			output_fmts[i++] = MEDIA_BUS_FMT_UYVY10_1X20;

		if (info->color_formats & DRM_OUTPUT_COLOR_FORMAT_YCBCR444)
			output_fmts[i++] = MEDIA_BUS_FMT_YUV10_1X30;

		output_fmts[i++] = MEDIA_BUS_FMT_RGB101010_1X30;
	}

	if (info->color_formats & DRM_OUTPUT_COLOR_FORMAT_YCBCR422)
		output_fmts[i++] = MEDIA_BUS_FMT_UYVY8_1X16;

	if (info->color_formats & DRM_OUTPUT_COLOR_FORMAT_YCBCR444)
		output_fmts[i++] = MEDIA_BUS_FMT_YUV8_1X24;

	*num_output_fmts = i;

	return output_fmts;
}

static u32 *
meson_ivcs_hdmi_bridge_atomic_get_input_bus_fmts(struct drm_bridge *bridge,
						 struct drm_bridge_state *bridge_state,
						 struct drm_crtc_state *crtc_state,
						 struct drm_connector_state *conn_state,
						 u32 output_fmt,
						 unsigned int *num_input_fmts)
{
	u32 *input_fmts;
	unsigned int i = 0;
	*num_input_fmts = 0;
	input_fmts = kzalloc_objs(*input_fmts, MAX_INPUT_SEL_FORMATS);

	if (!input_fmts)
		return NULL;

	switch (output_fmt) {
	/* If MEDIA_BUS_FMT_FIXED is tested, return default bus format */
	case MEDIA_BUS_FMT_FIXED:
		input_fmts[i++] = MEDIA_BUS_FMT_RGB888_1X24;
		break;

	/* 8bit */
	case MEDIA_BUS_FMT_RGB888_1X24:
		input_fmts[i++] = MEDIA_BUS_FMT_RGB888_1X24;
		input_fmts[i++] = MEDIA_BUS_FMT_YUV8_1X24;
		input_fmts[i++] = MEDIA_BUS_FMT_UYVY8_1X16;
		break;
	case MEDIA_BUS_FMT_YUV8_1X24:
		input_fmts[i++] = MEDIA_BUS_FMT_YUV8_1X24;
		input_fmts[i++] = MEDIA_BUS_FMT_UYVY8_1X16;
		input_fmts[i++] = MEDIA_BUS_FMT_RGB888_1X24;
		break;
	case MEDIA_BUS_FMT_UYVY8_1X16:
		input_fmts[i++] = MEDIA_BUS_FMT_UYVY8_1X16;
		input_fmts[i++] = MEDIA_BUS_FMT_YUV8_1X24;
		input_fmts[i++] = MEDIA_BUS_FMT_RGB888_1X24;
		break;

	/* 10bit */
	case MEDIA_BUS_FMT_RGB101010_1X30:
		input_fmts[i++] = MEDIA_BUS_FMT_RGB101010_1X30;
		input_fmts[i++] = MEDIA_BUS_FMT_YUV10_1X30;
		input_fmts[i++] = MEDIA_BUS_FMT_UYVY10_1X20;
		break;
	case MEDIA_BUS_FMT_YUV10_1X30:
		input_fmts[i++] = MEDIA_BUS_FMT_YUV10_1X30;
		input_fmts[i++] = MEDIA_BUS_FMT_UYVY10_1X20;
		input_fmts[i++] = MEDIA_BUS_FMT_RGB101010_1X30;
		break;
	case MEDIA_BUS_FMT_UYVY10_1X20:
		input_fmts[i++] = MEDIA_BUS_FMT_UYVY10_1X20;
		input_fmts[i++] = MEDIA_BUS_FMT_YUV10_1X30;
		input_fmts[i++] = MEDIA_BUS_FMT_RGB101010_1X30;
		break;

	/* 12bit */
	case MEDIA_BUS_FMT_RGB121212_1X36:
		input_fmts[i++] = MEDIA_BUS_FMT_RGB121212_1X36;
		input_fmts[i++] = MEDIA_BUS_FMT_YUV12_1X36;
		input_fmts[i++] = MEDIA_BUS_FMT_UYVY12_1X24;
		break;
	case MEDIA_BUS_FMT_YUV12_1X36:
		input_fmts[i++] = MEDIA_BUS_FMT_YUV12_1X36;
		input_fmts[i++] = MEDIA_BUS_FMT_UYVY12_1X24;
		input_fmts[i++] = MEDIA_BUS_FMT_RGB121212_1X36;
		break;
	case MEDIA_BUS_FMT_UYVY12_1X24:
		input_fmts[i++] = MEDIA_BUS_FMT_UYVY12_1X24;
		input_fmts[i++] = MEDIA_BUS_FMT_YUV12_1X36;
		input_fmts[i++] = MEDIA_BUS_FMT_RGB121212_1X36;
		break;

	/* 16bit */
	case MEDIA_BUS_FMT_RGB161616_1X48:
		input_fmts[i++] = MEDIA_BUS_FMT_RGB161616_1X48;
		input_fmts[i++] = MEDIA_BUS_FMT_YUV16_1X48;
		break;
	case MEDIA_BUS_FMT_YUV16_1X48:
		input_fmts[i++] = MEDIA_BUS_FMT_YUV16_1X48;
		input_fmts[i++] = MEDIA_BUS_FMT_RGB161616_1X48;
		break;
	}

	*num_input_fmts = i;

	if (*num_input_fmts == 0) {
		kfree(input_fmts);
		input_fmts = NULL;
	}
	return input_fmts;
}

/*
 * GCP packet: merged into the packet stream for 8bpc or YUV422, sent
 * standalone for deep color modes as it carries the color depth.
 */
static void meson_ivcs_hdmi_config_gcp(struct meson_ivcs_hdmi *priv,
				       struct drm_connector_hdmi_state *hdmi)
{
	if (hdmi->output_format == DRM_OUTPUT_COLOR_FORMAT_YCBCR422 ||
	    hdmi->output_bpc == COLORDEPTH_24B)
		regmap_set_bits(priv->regmap_core, GCP_CNTL_IVCTX,
				GCP_CNTL_GCP_MERGE_EN);
	else
		regmap_clear_bits(priv->regmap_core, GCP_CNTL_IVCTX,
				  GCP_CNTL_GCP_MERGE_EN);
}

static void meson_ivcs_hdmi_config_i2c(struct meson_ivcs_hdmi *priv)
{
	regmap_write(priv->regmap_top, HDMITX_TOP_I2C_BUSY_CNT_MAX,
		     HDMITX_TOP_I2C_BUSY_CNT_MAX_VAL);
}

static void meson_ivcs_hdmi_soft_reset(struct meson_ivcs_hdmi *priv, u32 bits_nr)
{
	if (bits_nr & RESET_18OR10TO20) {
		/* 18or10to20 fifos Software reset */
		meson_ivcs_hdmi_reset_reg_bit(priv, PWD_SRST_IVCTX, 2);
	}

	if (bits_nr & RESET_SOFTWARE_LOGIC) {
		/* Software Reset. Reset all internal logic */
		meson_ivcs_hdmi_reset_reg_bit(priv, PWD_SRST_IVCTX, 0);
	}

	if (bits_nr & RESET_CIPHER_ENGINE) {
		/* reset for the cipher engine */
		meson_ivcs_hdmi_reset_reg_bit(priv, HDCP_CTRL_IVCTX, 2);
	}

	if (bits_nr & RESET_HW_TPI) {
		/* HW TPI State Machine Reset */
		meson_ivcs_hdmi_reset_reg_bit(priv, AON_CYP_CTL_IVCTX, 3);
	}

	if (bits_nr & RESET_HDCP2X_LOGIC) {
		/* Software Reset for hdcp2x logic only */
		meson_ivcs_hdmi_reset_reg_bit(priv, HDCP2X_TX_SRST_IVCTX, 5);
	}

	if (bits_nr & RESET_PFIFO) {
		/* PCLK to TCLK Video FIFO Software reset */
		meson_ivcs_hdmi_reset_reg_bit(priv, PWD_SRST_IVCTX, 1);

		/* clear pfifo intr */
		regmap_set_bits(priv->regmap_core, INTR2_SW_TPI_IVCTX, BIT_INTR2_SW_TCLK_STABLE);
	}
}

/*
 * A VPU hardware bit at the HDMITX input tells whether the video
 * content needs secure protection. When set, the video is overridden
 * with HDMITX_TOP_SEC_VIDEO_OVR until HDCP is authenticated: no
 * override below HDMITX_TOP_HDCP14_MIN_SIZE, until HDCP 1.4 or 2.2
 * between the two minimum sizes, until HDCP 2.2 at or above
 * HDMITX_TOP_HDCP22_MIN_SIZE. When clear, these registers are
 * don't care.
 */
static void meson_ivcs_hdmi_config_hdcp(struct meson_ivcs_hdmi *priv, u16 hdisplay, u16 vdisplay)
{
	regmap_write(priv->regmap_top, HDMITX_TOP_SEC_VIDEO_OVR,
		     SEC_VIDEO_OVR_TMDS2(0xEF) |
		     SEC_VIDEO_OVR_TMDS1(0xCD) |
		     SEC_VIDEO_OVR_TMDS0(0xAB));

	regmap_write(priv->regmap_top, HDMITX_TOP_HDCP14_MIN_SIZE, 0);
	regmap_write(priv->regmap_top, HDMITX_TOP_HDCP22_MIN_SIZE, 0);

	regmap_write(priv->regmap_top, HDMITX_TOP_HV_ACTIVE, HV_ACTIVE(vdisplay, hdisplay));
}

/* Filter out invalid setups to avoid configuring SCDC and scrambling */
static bool meson_ivcs_hdmi_support_scdc(struct drm_display_info *display)
{
	if (!display->hdmi.scdc.supported ||
	    !display->hdmi.scdc.scrambling.supported)
		return false;

	if (!display->hdmi.scdc.scrambling.low_rates &&
	    display->max_tmds_clock <= 340000)
		return false;

	return true;
}

static void meson_ivcs_hdmi_set_scdc_div40(struct meson_ivcs_hdmi *priv,
					   bool div40)
{
	u8 data = 0;

	if (div40)
		data |= 0x3;

	meson_ivcs_hdmi_ddcm_write(priv, 0, DDC_SCDC_ADDR, DDC_SCDCDIV_ADDR,
				   data);
}

/* Configure TMDS clock pattern for div40 mode */
static void meson_ivcs_hdmi_set_top_div40(struct meson_ivcs_hdmi *priv, bool div40)
{
	if (div40) {
		regmap_write(priv->regmap_top, HDMITX_TOP_TMDS_CLK_PTTN_01, 0);

		regmap_write(priv->regmap_top, HDMITX_TOP_TMDS_CLK_PTTN_23,
			     HDMITX_TMDS_CLK_PTTN_23_HIGH(HDMITX_TMDS_CLK_PTTN_10BIT_MASK) |
			     HDMITX_TMDS_CLK_PTTN_23_LOW(HDMITX_TMDS_CLK_PTTN_10BIT_MASK));
	} else {
		regmap_write(priv->regmap_top, HDMITX_TOP_TMDS_CLK_PTTN_01,
			     HDMITX_TMDS_CLK_PTTN_01_HIGH(HDMITX_TMDS_CLK_PTTN_5BIT_PATTERN) |
			     HDMITX_TMDS_CLK_PTTN_01_LOW(HDMITX_TMDS_CLK_PTTN_5BIT_PATTERN));

		regmap_write(priv->regmap_top, HDMITX_TOP_TMDS_CLK_PTTN_23,
			     HDMITX_TMDS_CLK_PTTN_23_HIGH(HDMITX_TMDS_CLK_PTTN_5BIT_PATTERN) |
			     HDMITX_TMDS_CLK_PTTN_23_LOW(HDMITX_TMDS_CLK_PTTN_5BIT_PATTERN));
	}

	/* Load tmds_clk_pttn to HW */
	regmap_write(priv->regmap_top, HDMITX_TOP_TMDS_CLK_PTTN_CNTL,
		     HDMITX_TMDS_CLK_PTTN_CNTL_LOAD);

	/* Output normal TMDS data */
	regmap_write(priv->regmap_top, HDMITX_TOP_BIST_CNTL,
		     HDMITX_BIST_CNTL_TMDS_SEL_NORMAL);

	/* Enable shifting clk pattern when TMDS CLK rate = TMDS char rate / 4 */
	if (div40)
		regmap_write(priv->regmap_top, HDMITX_TOP_TMDS_CLK_PTTN_CNTL,
			     HDMITX_TMDS_CLK_PTTN_CNTL_SHIFT);
}

static void meson_ivcs_hdmi_scramble_ctrl(struct meson_ivcs_hdmi *priv,
					  u32 tmds_rate,
					  struct drm_display_info *display_info)
{
	bool div40 = tmds_rate > HDMI_1_3_TMDS_CHAR_RATE_MAX_HZ;

	if (meson_ivcs_hdmi_support_scdc(display_info))
		meson_ivcs_hdmi_set_scdc_div40(priv, div40);

	meson_ivcs_hdmi_set_top_div40(priv, div40);

	if (div40)
		regmap_set_bits(priv->regmap_core, SCRCTL_IVCTX,
				HSCRCTL_IVCTX_SCRAMBLER_ON);
	else
		regmap_clear_bits(priv->regmap_core, SCRCTL_IVCTX,
				  HSCRCTL_IVCTX_SCRAMBLER_ON);

	regmap_set_bits(priv->regmap_core, SCRCTL_IVCTX, HSCRCTL_IVCTX_HDMI2_ON);
}

static void meson_ivcs_hdmi_set_output_mapping(struct meson_ivcs_hdmi *priv,
					       enum drm_output_color_format cs)
{
	u16 mapping;
	u8 mask;

	if (cs == DRM_OUTPUT_COLOR_FORMAT_YCBCR422) {
		mapping = FIELD_PREP(VP_OUTPUT_MAPPING_IVCTX_SELECT_CR_MASK,
				     VP_OUTPUT_MAPPING_SEL_CR) |
			  FIELD_PREP(VP_OUTPUT_MAPPING_IVCTX_SELECT_CB_MASK,
				     VP_OUTPUT_MAPPING_SEL_CR_LO_Y_LO_CB_LO) |
			  FIELD_PREP(VP_OUTPUT_MAPPING_IVCTX_SELECT_Y_MASK,
				     VP_OUTPUT_MAPPING_SEL_Y);

		mask = FIELD_PREP(VP_OUTPUT_MASK_IVCTX_DISABLE_LSBS_CR_MASK,
				  VP_OUTPUT_MASK_LSBS_8BIT) |
		       FIELD_PREP(VP_OUTPUT_MASK_IVCTX_DISABLE_LSBS_CB_MASK,
				  VP_OUTPUT_MASK_LSBS_8BIT) |
		       FIELD_PREP(VP_OUTPUT_MASK_IVCTX_DISABLE_LSBS_Y_MASK,
				  VP_OUTPUT_MASK_LSBS_8BIT);
	} else {
		mapping = FIELD_PREP(VP_OUTPUT_MAPPING_IVCTX_SELECT_CR_MASK,
				     VP_OUTPUT_MAPPING_SEL_CR) |
			  FIELD_PREP(VP_OUTPUT_MAPPING_IVCTX_SELECT_CB_MASK,
				     VP_OUTPUT_MAPPING_SEL_CB) |
			  FIELD_PREP(VP_OUTPUT_MAPPING_IVCTX_SELECT_Y_MASK,
				     VP_OUTPUT_MAPPING_SEL_Y);

		mask = FIELD_PREP(VP_OUTPUT_MASK_IVCTX_DISABLE_LSBS_CR_MASK,
				  VP_OUTPUT_MASK_LSBS_12BIT);
	}

	regmap_write(priv->regmap_core, VP_OUTPUT_MAPPING_IVCTX, mapping & 0xff);
	regmap_write(priv->regmap_core, VP_OUTPUT_MAPPING_IVCTX + 1,
		     (mapping >> 8) & 0xff);
	regmap_write(priv->regmap_core, VP_OUTPUT_MASK_IVCTX, mask);
}

static void meson_ivcs_hdmi_config_pkt_send(struct meson_ivcs_hdmi *priv)
{
	/* Configure the VTEM and GEN5 packet control */
	regmap_write(priv->regmap_core, VTEM_CTRL_IVCTX,
		     FIELD_PREP(VTEM_CTRL_IVCTX_CTRL_MASK, 1));
	regmap_write(priv->regmap_core, GEN5_CTRL_IVCTX,
		     FIELD_PREP(GEN5_CTRL_IVCTX_CTRL_MASK, 1));

	/* Set the TX hs_int h_cnt for the DRM and EMP packets */
	regmap_write(priv->regmap_top, HDMITX_TOP_HS_INTR_CNTL,
		     FIELD_PREP(HDMITX_TOP_HS_INTR_CNTL_HS_LATENCY_MASK, 0x10));
}

static void meson_ivcs_hdmi_set_hw(struct meson_ivcs_hdmi *priv,
				   struct drm_display_mode *adjusted_mode,
				   struct drm_display_info *display_info,
				   struct drm_connector_hdmi_state *hdmi)
{
	enum drm_output_color_format output_color_format;
	u8 color_depth;

	output_color_format = hdmi->output_format;
	color_depth = (output_color_format == DRM_OUTPUT_COLOR_FORMAT_YCBCR422) ?
		      COLORDEPTH_24B : hdmi->output_bpc;
	dev_dbg(priv->dev, "configure HDMI TX 2.x\n");

	/* Reset the TOP block */
	regmap_write(priv->regmap_top, HDMITX_TOP_SW_RESET, 0);

	/* Scrambling control */
	meson_ivcs_hdmi_scramble_ctrl(priv, hdmi->tmds_char_rate, display_info);

	/* Setup HPD Filter */
	regmap_write(priv->regmap_top, HDMITX_TOP_HPD_FILTER, (0x8 << 28) | (0x7 << 12));

	/* Configure the pixel to TMDS path */
	regmap_write(priv->regmap_core, P2T_CTRL_IVCTX,
		     FIELD_PREP(REG_PACK_MODE_MASK, color_depth) |
		     FIELD_PREP(P2T_CTRL_IVCTX_DC_PKT_EN,
				color_depth != COLORDEPTH_24B));

	/* Software reset */
	regmap_write(priv->regmap_core, SW_RST_IVCTX, 0);

	regmap_write(priv->regmap_core, CLK_DIV_CNTRL_IVCTX, 0);

	regmap_write(priv->regmap_core, CLKPWD_IVCTX, 0xf4);

	regmap_write(priv->regmap_core, SOC_FUNC_SEL_IVCTX, SOC_FUNC_SEL_IVCTX_HDMI_EN);

	/* enable hdmi */
	regmap_write(priv->regmap_core, TEST_TXCTRL_IVCTX, TEST_TXCTRL_IVCTX_HDMI_MODE_EN);

	regmap_write(priv->regmap_core, CLKRATIO_IVCTX, CLKRATIO_IVCTX_CLKRATIO_SW_EN |
						       CLKRATIO_IVCTX_PCLKNX2PCLK_RATIO(2) |
						       CLKRATIO_IVCTX_IDCK2PCLK_RATIO(2));

	/* Send packets in fixed slots */
	regmap_set_bits(priv->regmap_core, P2T_CTRL_IVCTX, P2T_CTRL_IVCTX_NULL_PKT_EN);
	regmap_set_bits(priv->regmap_core, TMDS_CTRL4_IVCTX, TMDS_CTRL4_IVCTX_DIS_NULL);

	meson_ivcs_hdmi_set_output_mapping(priv, hdmi->output_format);

	meson_ivcs_hdmi_config_pkt_send(priv);

	meson_ivcs_hdmi_config_hdcp(priv, adjusted_mode->hdisplay, adjusted_mode->vdisplay);

	meson_ivcs_hdmi_soft_reset(priv, RESET_18OR10TO20 | RESET_PFIFO);

	if (display_info->is_hdmi) {
		regmap_set_bits(priv->regmap_core, TPI_SC_IVCTX,
				TPI_SC_IVCTX_OUTPUT_MODE);
	} else {
		regmap_clear_bits(priv->regmap_core, TPI_SC_IVCTX,
				  TPI_SC_IVCTX_OUTPUT_MODE);
	}
}

/*
 * Check the h_total for the given color depth. For example, VIC4
 * (720p60Hz) has an h_total of 1650 at 8bpc, 2062.5 at 10bpc and 2475
 * at 12bpc under TMDS, which results in a fractional value. In such a
 * case the GCP phase will be a dynamic value.
 */
static bool meson_ivcs_hdmi_is_deep_htotal_frac(u32 h_total,
						enum drm_output_color_format cs,
						int cd)
{
	bool ret = false;

	if (cs == DRM_OUTPUT_COLOR_FORMAT_YCBCR420) {
		if (cd == COLORDEPTH_24B) {
			if (h_total % 2)
				ret = true;
		} else if (cd == COLORDEPTH_30B) {
			if (h_total * 5 % 8)
				ret = true;
		} else if (cd == COLORDEPTH_36B) {
			if (h_total * 3 % 4)
				ret = true;
		}
	} else if (cs == DRM_OUTPUT_COLOR_FORMAT_YCBCR444 || cs == DRM_OUTPUT_COLOR_FORMAT_RGB444) {
		if (cd == COLORDEPTH_24B) {
			ret = false;
		} else if (cd == COLORDEPTH_30B) {
			if (h_total * 5 % 4)
				ret = true;
		} else if (cd == COLORDEPTH_36B) {
			if (h_total * 3 % 2)
				ret = true;
		}
	} else if (cs == DRM_OUTPUT_COLOR_FORMAT_YCBCR422) {
		ret = false;
	}

	return ret;
}

static bool meson_ivcs_hdmi_is_deep_phase_unstable(struct meson_ivcs_hdmi *priv,
						   enum drm_output_color_format cs, int cd)
{
	unsigned int gcp_cur_st;

	/* Read the current GCP phase status */
	regmap_read(priv->regmap_core, GCP_CUR_STAT_IVCTX, &gcp_cur_st);
	gcp_cur_st = FIELD_GET(GCP_CUR_STAT_DC_PHASE_ST, gcp_cur_st);
	dev_dbg(priv->dev, "gcp_cur_st %d\n", gcp_cur_st);

	if (cs == DRM_OUTPUT_COLOR_FORMAT_YCBCR422) {
		if (gcp_cur_st != GCP_CUR_STAT_422_STABLE)
			return true;
	} else {
		if (cd == COLORDEPTH_36B) {
			if (gcp_cur_st != GCP_CUR_STAT_12BIT_STABLE)
				return true;
		} else {
			if (gcp_cur_st != GCP_CUR_STAT_10BIT_STABLE)
				return true;
		}
	}

	return false;
}

static void meson_ivcs_hdmi_phase_check(struct meson_ivcs_hdmi *priv,
					enum drm_output_color_format cs,
					int cd, unsigned int h_total)
{
	bool h_unstable;
	unsigned int rd_data;
	int loop = 20;

	h_unstable = meson_ivcs_hdmi_is_deep_htotal_frac(h_total, cs, cd);
	dev_dbg(priv->dev, "htotal %d cs %d cd %d h_unstable %d\n",
		h_total, cs, cd, h_unstable);

	if (h_unstable)
		return;

	while (loop--) {
		regmap_read_poll_timeout(priv->regmap_core, SYS_STAT_IVCTX, rd_data,
					 (rd_data & SYS_STAT_P_STABLE) ==
					 SYS_STAT_P_STABLE,
					 10,
					 POLL_TIMEOUT_MS * USEC_PER_MSEC);

		if (!meson_ivcs_hdmi_is_deep_phase_unstable(priv, cs, cd))
			break;

		meson_ivcs_hdmi_soft_reset(priv, RESET_PFIFO);
	}

	if (loop < 0)
		dev_dbg(priv->dev, "phase is still unstable\n");
}

static void meson_ivcs_hdmi_setup(struct meson_ivcs_hdmi *priv,
				  struct drm_crtc_state *crtc_state,
				  struct drm_display_info *display_info,
				  struct drm_connector_hdmi_state *hdmi)
{
	struct phy *phy;

	meson_ivcs_hdmi_config_gcp(priv, hdmi);

	meson_ivcs_hdmi_config_i2c(priv);

	meson_ivcs_hdmi_soft_reset(priv, RESET_SOFTWARE_LOGIC | RESET_CIPHER_ENGINE |
					 RESET_HW_TPI | RESET_HDCP2X_LOGIC);

	meson_ivcs_hdmi_set_hw(priv, &crtc_state->adjusted_mode, display_info, hdmi);

	if (priv->phy) {
		phy = priv->phy;
		phy_set_mode(phy, PHY_MODE_HDMI);
	}

	meson_ivcs_hdmi_phase_check(priv, hdmi->output_format, hdmi->output_bpc,
				    crtc_state->adjusted_mode.htotal);
}

static void meson_ivcs_hdmi_bridge_atomic_enable(struct drm_bridge *bridge,
						 struct drm_atomic_commit *state)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;
	struct drm_connector *connector;

	connector = drm_atomic_get_new_connector_for_encoder(state,
							     bridge->encoder);
	if (WARN_ON(!connector))
		return;

	conn_state = drm_atomic_get_new_connector_state(state, connector);
	if (WARN_ON(!conn_state))
		return;

	crtc_state = drm_atomic_get_new_crtc_state(state, conn_state->crtc);
	if (WARN_ON(!crtc_state))
		return;

	drm_atomic_helper_connector_hdmi_update_infoframes(connector, state);

	meson_ivcs_hdmi_setup(priv, crtc_state, &connector->display_info,
			      &conn_state->hdmi);

	if (!priv->phy_is_on) {
		int ret;

		ret = phy_power_on(priv->phy);
		if (ret)
			drm_err(bridge->dev, "Failed to turn on PHY\n");
		else
			priv->phy_is_on = true;
	}
}

static void meson_ivcs_hdmi_bridge_atomic_disable(struct drm_bridge *bridge,
						  struct drm_atomic_commit *state)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);

	if (priv->phy_is_on) {
		int ret;

		ret = phy_power_off(priv->phy);
		if (ret) {
			drm_err(bridge->dev, "Failed to turn off PHY\n");
			return;
		}

		priv->phy_is_on = false;
	}
}

static enum drm_connector_status
meson_ivcs_hdmi_get_hpd_status(struct meson_ivcs_hdmi *priv)
{
	unsigned int hpd;
	enum drm_connector_status result;
	int ret;

	ret = regmap_read(priv->regmap_core, TPI_HPD_RSEN_SW_TPI_IVCTX, &hpd);
	if (ret)
		return connector_status_unknown;

	hpd = (hpd & TPI_HPD_RSEN_SW_TPI_IVCTX_HPD_STATE) >> 1;

	switch (hpd) {
	case HDMITX_IVCS_CONNECT:
		result = connector_status_connected;
		break;
	case HDMITX_IVCS_DISCONNECT:
		result = connector_status_disconnected;
		break;
	case HDMITX_IVCS_MEASURING:
	default:
		result = connector_status_unknown;
		break;
	}

	return result;
}

static enum drm_connector_status meson_ivcs_hdmi_bridge_detect(struct drm_bridge *bridge,
							       struct drm_connector *connector)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);
	enum drm_connector_status result;

	result = meson_ivcs_hdmi_get_hpd_status(priv);

	return result;
}

/*
 * Force-recover the DDC bus from a stuck/error state.
 *
 * Sequence: enable HW DDC master -> abort transaction -> clk reset
 * -> disable HW DDC master, leaving the HW in a clean idle state.
 */
static void meson_ivcs_hdmi_ddc_tx_ddc_error_reset(struct meson_ivcs_hdmi *priv)
{
	/* Enable HW DDC master so abort/reset commands are accepted */
	regmap_set_bits(priv->regmap_core, TPI_DDC_MASTER_EN_IVCTX, TPI_DDC_MASTER_EN_HW_EN);

	/* Abort the pending transaction */
	regmap_write(priv->regmap_core, DDC_CMD_IVCTX, DDC_CMD_ABORT_TRANSACTION);

	/* Let the abort take effect before resetting the clock */
	usleep_range(1, 2);

	/* Reset DDC clock to release a stuck SCL/SDA */
	regmap_write(priv->regmap_core, DDC_CMD_IVCTX, DDC_CMD_CLK_RESET);

	/* Disable HW DDC master, back to idle */
	regmap_clear_bits(priv->regmap_core, TPI_DDC_MASTER_EN_IVCTX, TPI_DDC_MASTER_EN_HW_EN);
}

/*
 * Return: non-zero if a DDC transfer is in progress, 0 if idle.
 */
static u8 meson_ivcs_hdmi_ddc_tx_busy_check(struct meson_ivcs_hdmi *priv)
{
	unsigned int data;
	int ret;

	ret = regmap_read(priv->regmap_core, DDC_STATUS_IVCTX, &data);
	if (ret)
		/* treat as busy on read failure */
		return DDC_STATUS_INPROG;

	return data & DDC_STATUS_INPROG;
}

/*
 * Wait until the DDC master becomes idle, retrying with a hard
 * reset if it stays busy.
 *
 * Return: true if free, false on timeout.
 */
static bool meson_ivcs_hdmi_ddc_wait_free(struct meson_ivcs_hdmi *priv)
{
	/* Inner poll rounds and outer reset retries */
	int tmo1 = 5;
	int tmo2 = 2;
	u8 val;

	while (tmo2--) {
		tmo1 = 5;
		while (tmo1--) {
			val = meson_ivcs_hdmi_ddc_tx_busy_check(priv);
			if (!val)
				return true;
			usleep_range(2000, 2500);
		}
		/* Still busy: force bus/clock reset and retry */
		meson_ivcs_hdmi_ddc_tx_ddc_error_reset(priv);
		usleep_range(2000, 2500);
	}
	return false;
}

static void meson_ivcs_hdmi_ddc_tx_scdc_clr(struct meson_ivcs_hdmi *priv, u8 val)
{
	/* stall hdcp and SCDC auto reply as well */
	if (val)
		regmap_clear_bits(priv->regmap_core, SCDC_CTL_IVCTX, SCDC_CTL_REG_DDC_STALL_REQ);
}

static u8 meson_ivcs_hdmi_ddc_tx_hdcp2x_check(struct meson_ivcs_hdmi *priv)
{
	unsigned int val = 0;

	/* Check whether HDCP 2.x is enabled */
	regmap_read(priv->regmap_core, HDCP2X_CTL_0_IVCTX, &val);
	val &= HDCP2X_CTL_0_EN;

	/* stall hdcp and SCDC auto reply as well */
	if (val)
		regmap_set_bits(priv->regmap_core, SCDC_CTL_IVCTX, SCDC_CTL_REG_DDC_STALL_REQ);

	return val;
}

static void meson_ivcs_hdmi_ddc_tx_en(struct meson_ivcs_hdmi *priv, u8 seg_index,
				      u8 slave_addr, u8 reg_addr)
{
	/* Write 1 to enable DDC master access in HW TPI mode */
	regmap_set_bits(priv->regmap_core, TPI_DDC_MASTER_EN_IVCTX, TPI_DDC_MASTER_EN_HW_EN);

	/* Write target Slave address */
	regmap_write(priv->regmap_core, DDC_ADDR_IVCTX, slave_addr & DDC_ADDR_REG);

	/* Write target Segment address */
	regmap_write(priv->regmap_core, DDC_SEGM_IVCTX, seg_index);

	/* Write target slave register offset */
	regmap_write(priv->regmap_core, DDC_OFFSET_IVCTX, reg_addr);
}

/* After fifo clear, need some delay */
static void meson_ivcs_hdmi_ddc_tx_read(struct meson_ivcs_hdmi *priv, u16 length, u8 read_cmd)
{
	/* Clear DDC FIFO before starting a new read */
	regmap_write(priv->regmap_core, DDC_CMD_IVCTX, DDC_CMD_CLR_FIFO);

	/* Set read byte count */
	regmap_write(priv->regmap_core, DDC_DIN_CNT2_IVCTX, (u8)(length >> 8));
	regmap_write(priv->regmap_core, DDC_DIN_CNT1_IVCTX, (u8)length);

	/* Issue DDC read command to start the transfer */
	regmap_write(priv->regmap_core, DDC_CMD_IVCTX, read_cmd);
}

static void meson_ivcs_hdmi_ddc_tx_write(struct meson_ivcs_hdmi *priv, u8 data)
{
	regmap_write(priv->regmap_core, DDC_CMD_IVCTX, DDC_CMD_CLR_FIFO |
				       DDC_CMD_DDC_FLT_EN | DDC_CMD_SDA_DEL_EN);
	regmap_write(priv->regmap_core, DDC_DIN_CNT2_IVCTX, 0);
	regmap_write(priv->regmap_core, DDC_DIN_CNT1_IVCTX, 1);
	regmap_write(priv->regmap_core, DDC_DATA_AON_IVCTX, data);
	regmap_write(priv->regmap_core, DDC_CMD_IVCTX, DDC_CMD_SEQ_RW_IGNORE_ACK |
				       DDC_CMD_DDC_FLT_EN | DDC_CMD_SDA_DEL_EN);
}

static u8 meson_ivcs_hdmi_ddc_tx_fifo_size_read(struct meson_ivcs_hdmi *priv)
{
	unsigned int data;

	regmap_read(priv->regmap_core, DDC_DOUT_CNT_IVCTX, &data);

	return data & DDC_DOUT_CNT_DATA_OUT_CNT;
}

/* Return: true if a DDC error (bus low or NACK) was detected and cleared */
static bool meson_ivcs_hdmi_ddc_tx_err_check(struct meson_ivcs_hdmi *priv)
{
	bool check_failed = false;
	unsigned int ddc_status;

	regmap_read(priv->regmap_core, DDC_STATUS_IVCTX, &ddc_status);

	/* Check for bus-low or NACK errors */
	if (ddc_status & (DDC_STATUS_BUSLOW | DDC_STATUS_NACK)) {
		/* Clear the error status bits after detection */
		regmap_write(priv->regmap_core, DDC_STATUS_IVCTX, 0x00);
		check_failed = true;
	}

	return check_failed;
}

static void meson_ivcs_hdmi_ddc_tx_fifo_read(struct meson_ivcs_hdmi *priv, u8 *buf, u16 fifo_size)
{
	int i;
	unsigned int val;

	if (!buf)
		return;

	/* Read fifo_size bytes from DDC data register into buf */
	for (i = 0; i < fifo_size; i++) {
		regmap_read(priv->regmap_core, DDC_DATA_AON_IVCTX, &val);
		buf[i] = (u8)val;
	}
}

static void meson_ivcs_hdmi_ddc_tx_disable(struct meson_ivcs_hdmi *priv)
{
	/* Write 0 to disable DDC master access in HW TPI mode */
	regmap_clear_bits(priv->regmap_core, TPI_DDC_MASTER_EN_IVCTX, TPI_DDC_MASTER_EN_HW_EN);
}

static void meson_ivcs_hdmi_ddc_tx_error_check(struct meson_ivcs_hdmi *priv, int val)
{
	if (!val)
		return;
	/*
	 * On DDC error, abort the current transaction and reset
	 * the DDC clock to recover the bus from a stuck state.
	 */
	regmap_write(priv->regmap_core, DDC_CMD_IVCTX, DDC_CMD_ABORT_TRANSACTION);
	regmap_write(priv->regmap_core, DDC_CMD_IVCTX, DDC_CMD_CLK_RESET);
}

static int meson_ivcs_hdmi_ddcm_write(struct meson_ivcs_hdmi *priv, u8 seg_index,
				      u8 slave_addr, u8 reg_addr, u8 data)
{
	u8 val = meson_ivcs_hdmi_ddc_tx_hdcp2x_check(priv);
	int ret = 0;

	mutex_lock(&priv->ddc_mutex);
	if (!meson_ivcs_hdmi_ddc_wait_free(priv)) {
		meson_ivcs_hdmi_ddc_tx_scdc_clr(priv, val);
		mutex_unlock(&priv->ddc_mutex);
		return -EINVAL;
	}

	meson_ivcs_hdmi_ddc_tx_en(priv, seg_index, slave_addr, reg_addr);
	meson_ivcs_hdmi_ddc_tx_write(priv, data);

	usleep_range(2000, 3000);
	if (meson_ivcs_hdmi_ddc_tx_err_check(priv)) {
		mutex_unlock(&priv->ddc_mutex);
		ret = -EINVAL;
	}

	meson_ivcs_hdmi_ddc_tx_scdc_clr(priv, val);
	meson_ivcs_hdmi_ddc_tx_error_check(priv, ret);

	meson_ivcs_hdmi_ddc_tx_disable(priv);

	mutex_unlock(&priv->ddc_mutex);

	return ret;
}

/*
 * meson_ivcs_hdmi_get_edid_block - Read one EDID block over DDC
 *
 * @data: driver private data (struct meson_ivcs_hdmi)
 * @buf  : output buffer to store the EDID bytes
 * @block: EDID block index (0 = base block, 1..n = extension blocks)
 * @len  : number of bytes to read, at most one EDID block (128 bytes)
 *
 * EDID block -> DDC mapping:
 *   block 0/1 -> segment 0, offset 0x00/0x80
 *   block 2/3 -> segment 1, offset 0x00/0x80
 *   ...
 *
 * Return: 0 on success, negative errno on failure.
 */
static int meson_ivcs_hdmi_get_edid_block(void *data, u8 *buf, unsigned int block, size_t len)
{
	struct meson_ivcs_hdmi *priv = data;
	int ret = 0;
	u16 fifo_size;
	u16 timeout_ms;
	u8 val = meson_ivcs_hdmi_ddc_tx_hdcp2x_check(priv);
	u8 seg_index;

	/* One EDID block is 128 bytes; reject anything larger */
	if (len > 128)
		return -EINVAL;

	mutex_lock(&priv->ddc_mutex);
	do {
		if (len == 0 || !buf)
			break;

		/* Wait until the DDC master is idle before starting */
		if (!meson_ivcs_hdmi_ddc_wait_free(priv)) {
			/*
			 * need to clr DDC_STALL_REQ, otherwise
			 * DDC will always be occupied by SCDC
			 */
			meson_ivcs_hdmi_ddc_tx_scdc_clr(priv, val);

			mutex_unlock(&priv->ddc_mutex);
			return -EINVAL;
		}

		/* Map EDID block to DDC segment and in-segment offset */
		seg_index = block >> 1;
		meson_ivcs_hdmi_ddc_tx_en(priv, seg_index, DDC_EDID_ADDR,
					  (block * EDID_LENGTH) & 0xff);

		/* Kick off an enhanced DDC read of len bytes */
		meson_ivcs_hdmi_ddc_tx_read(priv, len, DDC_CMD_ENHANCED_DDC_READ);

		/* Rough timeout budget: ~1.2 ms per byte */
		timeout_ms = (u16)(len * 12 / 10);
		usleep_range(2000, 3000);

		/* Drain FIFO until all bytes are read or timeout */
		do {
			fifo_size = meson_ivcs_hdmi_ddc_tx_fifo_size_read(priv);

			if (fifo_size) {
				/* FIFO reports more than requested: HW error */
				if (fifo_size > len) {
					ret = -EINVAL;
					break;
				/* FIFO exceeds HW limit: HW error */
				} else if (fifo_size > LEN_TPI_DDC_FIFO_SIZE) {
					ret = -EINVAL;
					break;
				}

				meson_ivcs_hdmi_ddc_tx_fifo_read(priv, buf, fifo_size);

				len -= fifo_size;
				buf += fifo_size;
			} else {
				/* FIFO empty: wait and check for NACK/bus-low */
				usleep_range(1000, 1500);
				timeout_ms--;
				if (meson_ivcs_hdmi_ddc_tx_err_check(priv)) {
					ret = -EINVAL;
					break;
				}
			}
		} while (len && timeout_ms);

		/* A partial EDID must not be reported as success */
		if (!ret && len)
			ret = -EIO;

		/* Stop on any error */
		if (ret)
			break;
	} while (false);

	/* Clear SCDC stall request if it was set */
	meson_ivcs_hdmi_ddc_tx_scdc_clr(priv, val);

	/* Abort/reset the DDC bus if any error was hit */
	meson_ivcs_hdmi_ddc_tx_error_check(priv, ret);

	/* disable the DDC master */
	meson_ivcs_hdmi_ddc_tx_disable(priv);

	mutex_unlock(&priv->ddc_mutex);

	return ret;
}

static const struct drm_edid *meson_ivcs_hdmi_bridge_edid_read(struct drm_bridge *bridge,
							       struct drm_connector *connector)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);
	const struct drm_edid *drm_edid;

	drm_edid = drm_edid_read_custom(connector,
					meson_ivcs_hdmi_get_edid_block, priv);
	if (!drm_edid) {
		drm_dbg(priv->bridge.dev, "Failed to get EDID\n");
		return NULL;
	}

	return drm_edid;
}

static enum drm_mode_status
meson_ivcs_hdmi_tmds_char_rate_valid(const struct drm_bridge *bridge,
				     const struct drm_display_mode *mode,
				     unsigned long long tmds_rate)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);

	/* Max TMDS char rate is 600MHz */
	if (tmds_rate > HDMI_2_0_TMDS_CHAR_RATE_MAX_HZ) {
		dev_dbg(priv->dev, "TMDS char rate too high: %lld\n", tmds_rate);
		return MODE_CLOCK_HIGH;
	}

	/* HDMI TMDS char rate min: 25MHz */
	if (tmds_rate < HDMI_TMDS_CHAR_RATE_MIN_HZ) {
		dev_dbg(priv->dev, "TMDS char rate too low: %lld\n", tmds_rate);
		return MODE_CLOCK_LOW;
	}

	return MODE_OK;
}

static void tpi_info_send(struct meson_ivcs_hdmi *priv, u8 sel,
			  const u8 *data, u8 len)
{
	int i;

	mutex_lock(&priv->tpi_mutex);

	/* Buffer selection */
	regmap_write(priv->regmap_core, TPI_INFO_FSEL_IVCTX, sel);
	if (!data) {
		for (i = 0; i < TPI_INFO_PACKET_SIZE; i++)
			regmap_write(priv->regmap_core, TPI_INFO_B0_IVCTX + i, 0);

		regmap_write(priv->regmap_core, TPI_INFO_EN_IVCTX, 0);
		mutex_unlock(&priv->tpi_mutex);
		return;
	}

	/* Write the packet body and pad to 31 bytes to clear dirty data */
	for (i = 0; i < len; i++)
		regmap_write(priv->regmap_core, TPI_INFO_B0_IVCTX + i, data[i]);
	for (i = len; i < TPI_INFO_PACKET_SIZE; i++)
		regmap_write(priv->regmap_core, TPI_INFO_B0_IVCTX + i, 0);

	regmap_write(priv->regmap_core, TPI_INFO_EN_IVCTX, TPI_INFO_EN_IVCTX_EN);
	mutex_unlock(&priv->tpi_mutex);
}

static int tpi_infoframe_wrrd(struct meson_ivcs_hdmi *priv, u16 info_type,
			      const u8 *body, u8 len)
{
	u8 sel;

	if (len > HDMI_MAX_INFOFRAME_SIZE)
		return -EINVAL;

	/* the bank index is fixed */
	switch (info_type) {
	case HDMI_INFOFRAME_TYPE_AVI:
		sel = 0;
		break;
	case HDMI_INFOFRAME_TYPE_AUDIO:
		sel = 2;
		break;
	case HDMI_INFOFRAME_TYPE_SPD:
		sel = 3;
		break;
	case HDMI_INFOFRAME_TYPE_VENDOR:
		sel = 5;
		break;
	case HDMI_INFOFRAME_TYPE_DRM:
		sel = 6;
		break;
	default:
		dev_dbg(priv->dev, "wrong info_type %d\n", info_type);
		return -EINVAL;
	}

	if (!body) {
		tpi_info_send(priv, sel, NULL, len);
		return 0;
	}

	tpi_info_send(priv, sel, body, len);

	return 0;
}

static int meson_ivcs_hdmi_infoframe_set(struct drm_bridge *bridge, u16 info_type,
					 const u8 *buffer, size_t len,
					 bool enable)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);
	int ret;

	if (!enable)
		ret = tpi_infoframe_wrrd(priv, info_type, NULL, len);
	else
		ret = tpi_infoframe_wrrd(priv, info_type, buffer, len);

	return ret;
}

static int meson_ivcs_hdmi_clear_audio_infoframe(struct drm_bridge *bridge)
{
	u8 buffer[HDMI_MAX_INFOFRAME_SIZE] = { 0 };

	return meson_ivcs_hdmi_infoframe_set(bridge, HDMI_INFOFRAME_TYPE_AUDIO,
					     buffer, HDMI_MAX_INFOFRAME_SIZE, false);
}

static int meson_ivcs_hdmi_write_audio_infoframe(struct drm_bridge *bridge,
						 const u8 *buffer, size_t len)
{
	return meson_ivcs_hdmi_infoframe_set(bridge, HDMI_INFOFRAME_TYPE_AUDIO,
					     buffer, len, true);
}

static int meson_ivcs_hdmi_clear_avi_infoframe(struct drm_bridge *bridge)
{
	u8 buffer[HDMI_MAX_INFOFRAME_SIZE] = { 0 };

	return meson_ivcs_hdmi_infoframe_set(bridge, HDMI_INFOFRAME_TYPE_AVI,
					     buffer, HDMI_MAX_INFOFRAME_SIZE, false);
}

static int meson_ivcs_hdmi_write_avi_infoframe(struct drm_bridge *bridge,
					       const u8 *buffer, size_t len)
{
	return meson_ivcs_hdmi_infoframe_set(bridge, HDMI_INFOFRAME_TYPE_AVI,
					     buffer, len, true);
}

static int meson_ivcs_hdmi_clear_spd_infoframe(struct drm_bridge *bridge)
{
	u8 buffer[HDMI_MAX_INFOFRAME_SIZE] = { 0 };

	return meson_ivcs_hdmi_infoframe_set(bridge, HDMI_INFOFRAME_TYPE_SPD,
					     buffer, HDMI_MAX_INFOFRAME_SIZE, false);
}

static int meson_ivcs_hdmi_write_spd_infoframe(struct drm_bridge *bridge,
					       const u8 *buffer, size_t len)
{
	return meson_ivcs_hdmi_infoframe_set(bridge, HDMI_INFOFRAME_TYPE_SPD,
					     buffer, len, true);
}

static int meson_ivcs_hdmi_clear_hdmi_infoframe(struct drm_bridge *bridge)
{
	u8 buffer[HDMI_MAX_INFOFRAME_SIZE] = { 0 };

	return meson_ivcs_hdmi_infoframe_set(bridge, HDMI_INFOFRAME_TYPE_VENDOR,
					     buffer, HDMI_MAX_INFOFRAME_SIZE, false);
}

static int meson_ivcs_hdmi_write_hdmi_infoframe(struct drm_bridge *bridge,
						const u8 *buffer, size_t len)
{
	return meson_ivcs_hdmi_infoframe_set(bridge, HDMI_INFOFRAME_TYPE_VENDOR,
					     buffer, len, true);
}

/*
 * Get the recommended ACR N value for the given sample rate, color depth
 * and pixel clock (kHz), ports the vendor hdmitx_hw_get_audio_n_paras().
 * The CTS value is generated automatically by the HW from N and the
 * measured TMDS clock, so only the N values of the tables are kept here.
 */
static u32 meson_ivcs_hdmi_audio_get_n_paras(unsigned int sample_rate,
					     unsigned int bpc, u32 tmds_clk)
{
	const struct meson_ivcs_hdmi_audio_fs_n *p;
	const struct meson_ivcs_hdmi_audio_n_para *para;
	unsigned int n_multiples = 1;
	unsigned int i;
	u32 n;

	switch (sample_rate) {
	case 32000:
		p = &aud_32k_para;
		break;
	case 44100:
		p = &aud_44k1_para;
		break;
	case 88200:
		p = &aud_44k1_para;
		n_multiples = 2;
		break;
	case 176400:
		p = &aud_44k1_para;
		n_multiples = 4;
		break;
	case 48000:
		p = &aud_48k_para;
		break;
	case 96000:
		p = &aud_48k_para;
		n_multiples = 2;
		break;
	case 192000:
		p = &aud_48k_para;
		n_multiples = 4;
		break;
	default:
		p = &aud_48k_para;
		break;
	}

	for (i = 0; i < AUD_PARA_MAX_NUM; i++) {
		if (tmds_clk == p->array[i].tmds_clk ||
		    (tmds_clk + 1) == p->array[i].tmds_clk ||
		    (tmds_clk - 1) == p->array[i].tmds_clk)
			break;
	}

	if (i < AUD_PARA_MAX_NUM) {
		para = &p->array[i];
		if (bpc == COLORDEPTH_24B)
			n = para->n ? : p->def_n;
		else if (bpc == COLORDEPTH_30B)
			n = para->n_30bit ? : p->def_n;
		else if (bpc == COLORDEPTH_36B)
			n = para->n_36bit ? : p->def_n;
		else if (bpc == COLORDEPTH_48B)
			n = para->n_48bit ? : p->def_n;
		else
			n = para->n ? : p->def_n;
	} else {
		n = p->def_n;
	}

	return n * n_multiples;
}

/*
 * ACR configuration, ports the vendor set_aud_acr_pkt(). The N tables
 * are keyed by the pixel clock: it equals the TMDS char rate for
 * YUV422, is scaled by 16/bpc for YUV420 and by 8/bpc for RGB/YUV444.
 * N must be a multiple of 4 for Dolby Digital Plus, but the audio
 * codec type is not conveyed by the DRM bridge audio API, so that
 * case is skipped.
 */
static void meson_ivcs_hdmi_audio_set_acr(struct meson_ivcs_hdmi *priv,
					  unsigned int sample_rate,
					  enum drm_output_color_format cs,
					  unsigned int bpc,
					  unsigned long long tmds_char_rate)
{
	unsigned long long pixel_freq = tmds_char_rate;
	u32 n;

	/* CTS is generated from the measured TMDS clock, no FRL */
	regmap_clear_bits(priv->regmap_core, ACR_CTS_CLK_DIV_IVCTX,
			  ACR_CTS_CLK_DIV_IVCTX_FRL_SEL);

	if (cs == DRM_OUTPUT_COLOR_FORMAT_YCBCR420)
		/* half of the pixels are carried by the TMDS link */
		pixel_freq = tmds_char_rate * 16 / bpc;
	else if (cs != DRM_OUTPUT_COLOR_FORMAT_YCBCR422)
		pixel_freq = tmds_char_rate * 8 / bpc;

	if (cs == DRM_OUTPUT_COLOR_FORMAT_YCBCR422)
		n = meson_ivcs_hdmi_audio_get_n_paras(sample_rate,
						      COLORDEPTH_24B,
						      pixel_freq / 1000);
	else if (cs == DRM_OUTPUT_COLOR_FORMAT_YCBCR420)
		n = meson_ivcs_hdmi_audio_get_n_paras(sample_rate, bpc,
						      pixel_freq / 2 / 1000);
	else
		n = meson_ivcs_hdmi_audio_get_n_paras(sample_rate, bpc,
						      pixel_freq / 1000);

	/* reg_aud_n is a 24 bits value, programmed as 3 bytes, little endian */
	regmap_write(priv->regmap_core, N_SVAL1_IVCTX, n & 0xff);
	regmap_write(priv->regmap_core, N_SVAL2_IVCTX, (n >> 8) & 0xff);
	regmap_write(priv->regmap_core, N_SVAL3_IVCTX, (n >> 16) & 0xff);
}

/*
 * Mute/unmute the HDMI audio stream:
 * gate the AIP packet generation and set the GCP/TPI mute bits.
 */
static void meson_ivcs_hdmi_audio_mute_op(struct meson_ivcs_hdmi *priv,
					  bool mute)
{
	if (mute) {
		regmap_clear_bits(priv->regmap_core, AUD_EN_IVCTX,
				  AUD_EN_IVCTX_AUD_PKT_EN);
		regmap_set_bits(priv->regmap_core, AUDP_TXCTRL_IVCTX,
				AUDP_TXCTRL_IVCTX_AUD_MUTE_EN);
		regmap_set_bits(priv->regmap_core, TPI_AUD_CONFIG_IVCTX,
				TPI_AUD_CONFIG_IVCTX_AUD_MUTE);
	} else {
		regmap_set_bits(priv->regmap_core, AUD_EN_IVCTX,
				AUD_EN_IVCTX_AUD_PKT_EN);
		regmap_clear_bits(priv->regmap_core, AUDP_TXCTRL_IVCTX,
				  AUDP_TXCTRL_IVCTX_AUD_MUTE_EN);
		regmap_clear_bits(priv->regmap_core, TPI_AUD_CONFIG_IVCTX,
				  TPI_AUD_CONFIG_IVCTX_AUD_MUTE);
	}
}

/*
 * Audio path configuration: hold the AIP in reset during the reconfiguration,
 * configure the selected input interface (I2S or S/PDIF), enable the path,
 * release the reset and restore the mute state.
 */
static void meson_ivcs_hdmi_audio_set_interface(struct meson_ivcs_hdmi *priv,
						struct hdmi_codec_daifmt *fmt,
						struct hdmi_codec_params *hparms,
						struct drm_connector_hdmi_state *hdmi)
{
	bool is_i2s = fmt->fmt != HDMI_SPDIF;
	bool hbr_audio = is_i2s &&
			 fmt->bit_fmt == SNDRV_PCM_FORMAT_IEC958_SUBFRAME_LE &&
			 hparms->channels == 8;
	u8 aud_mode = 0;
	unsigned int channels = hparms->channels;
	int i;

	/* Hold the audio input path in reset during the reconfiguration */
	regmap_set_bits(priv->regmap_core, AIP_RST_IVCTX,
			AIP_RST_IVCTX_AIP_SOFT_RST);

	regmap_clear_bits(priv->regmap_core, SPDIF_SSMPL2_IVCTX,
			  SPDIF_SSMPL2_IVCTX_SPDIF_MODE2);

	/*
	 * aud_mclk_sel: select which clock is used for the ACR
	 * measurement, 0 = i2s_mclk, 1 = spdif_clk.
	 */
	regmap_update_bits(priv->regmap_top, HDMITX_TOP_CLK_CNTL,
			   HDMITX_TOP_AUD_MCLK_SEL,
			   is_i2s ? 0 : HDMITX_TOP_AUD_MCLK_SEL);

	/* Default AIP configuration, values from the vendor audio flow */
	regmap_write(priv->regmap_core, AIP_HDMI2MHL_IVCTX, 0x00);
	regmap_write(priv->regmap_core, PKT_FILTER_0_IVCTX,
		     PKT_FILTER_0_IVCTX_AUD_VAL);
	regmap_write(priv->regmap_core, ASRC_IVCTX, 0x00);
	regmap_write(priv->regmap_core, VP_INPUT_SYNC_ADJUST_CONFIG_IVCTX,
		     VP_INPUT_SYNC_ADJUST_CONFIG_IVCTX_SYNC_ADJUST_VAL);

	/*
	 * Audio packet layout: layout 1 for multi-channel LPCM, no layout
	 * for HBR (see HDMI 1.4 spec table 5-28) and for S/PDIF.
	 */
	regmap_update_bits(priv->regmap_core, AUDP_TXCTRL_IVCTX,
			   AUDP_TXCTRL_IVCTX_LAYOUT |
			   AUDP_TXCTRL_IVCTX_AUD_MUTE_EN,
			   (!hbr_audio && is_i2s && channels > 2) ?
			   AUDP_TXCTRL_IVCTX_LAYOUT : 0);

	meson_ivcs_hdmi_audio_set_acr(priv, hparms->sample_rate,
				      hdmi->output_format, hdmi->output_bpc,
				      hdmi->tmds_char_rate);

	/* mclk = 128 * Fs */
	regmap_write(priv->regmap_core, FREQ_SVAL_IVCTX,
		     FREQ_SVAL_IVCTX_MCLK_128FS);

	/*
	 * S/PDIF sample size fixed to 24-bit, the sample mute bit is
	 * controlled by ->hdmi_audio_mute_stream().
	 */
	regmap_write(priv->regmap_core, TPI_AUD_CONFIG_IVCTX,
		     FIELD_PREP(TPI_AUD_CONFIG_IVCTX_SPDIF_SAMPLE_SIZE_MASK,
				TPI_AUD_CONFIG_IVCTX_SPDIF_SAMPLE_SIZE_24BIT));

	if (is_i2s) {
		/*
		 * I2S input slots mapping, slot n is fed by SDn; the ALSA
		 * layer packs the channels on SD0..SDn in order, so the
		 * default mapping is always correct.
		 */
		regmap_write(priv->regmap_core, I2S_IN_MAP_IVCTX,
			     I2S_IN_MAP_IVCTX_I2S_MAP_DEFAULT);
		regmap_write(priv->regmap_core, I2S_IN_CTRL_IVCTX,
			     I2S_IN_CTRL_IVCTX_I2S_IN_EN);
		regmap_write(priv->regmap_core, I2S_IN_SIZE_IVCTX,
			     I2S_IN_SIZE_IVCTX_I2S_IN_SIZE);

		/*
		 * IEC60958 channel status, the audio module only notifies
		 * 4 bytes, the 5th is a padding byte.
		 */
		for (i = 0; i < I2S_CHST_NUM; i++)
			regmap_write(priv->regmap_core, I2S_CHST0_IVCTX + i,
				     hparms->iec.status[i]);
	}

	/* aud_err_thresh and i2s2dsd_en */
	regmap_write(priv->regmap_core, SPDIF_ERTH_IVCTX, 0);

	/*
	 * [7:4] I2S_EN SD0~SD3: enable the used lines only once the path
	 * is configured, otherwise initial junk data will be sent.
	 */
	if (is_i2s) {
		switch (channels) {
		case 7 ... 8:
			aud_mode |= AUD_MODE_IVCTX_I2S_EN_SD3;
			fallthrough;
		case 5 ... 6:
			aud_mode |= AUD_MODE_IVCTX_I2S_EN_SD2;
			fallthrough;
		case 3 ... 4:
			aud_mode |= AUD_MODE_IVCTX_I2S_EN_SD1;
			fallthrough;
		default:
			aud_mode |= AUD_MODE_IVCTX_I2S_EN_SD0;
			break;
		}

		if (hbr_audio)
			aud_mode |= AUD_MODE_IVCTX_HBRA_EN;
	} else {
		aud_mode = AUD_MODE_IVCTX_SPDIF_EN;
	}

	regmap_write(priv->regmap_core, AUD_MODE_IVCTX, aud_mode);
	regmap_write(priv->regmap_core, AUD_EN_IVCTX,
		     AUD_EN_IVCTX_AUD_IN_EN | AUD_EN_IVCTX_AUD_PKT_EN);

	/* Release the audio input path from reset */
	regmap_clear_bits(priv->regmap_core, AIP_RST_IVCTX,
			  AIP_RST_IVCTX_AIP_SOFT_RST);

	/* Restore the mute state */
	meson_ivcs_hdmi_audio_mute_op(priv, priv->audio_muted);
}

static int meson_ivcs_hdmi_audio_prepare(struct drm_bridge *bridge,
					 struct drm_connector *connector,
					 struct hdmi_codec_daifmt *fmt,
					 struct hdmi_codec_params *hparms)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);
	struct drm_connector_hdmi_state *hdmi = &connector->state->hdmi;

	/* N/CTS generation needs an active TMDS clock */
	if (!priv->phy_is_on || !hdmi->tmds_char_rate)
		return -ENODEV;

	/* The audio input is a clock consumer, only slave mode is supported */
	if (fmt->bit_clk_provider || fmt->frame_clk_provider) {
		dev_err(priv->dev, "unsupported clock settings\n");
		return -EINVAL;
	}

	meson_ivcs_hdmi_audio_set_interface(priv, fmt, hparms, hdmi);

	drm_atomic_helper_connector_hdmi_update_audio_infoframe(connector,
								&hparms->cea);

	return 0;
}

static int meson_ivcs_hdmi_audio_mute_stream(struct drm_bridge *bridge,
					     struct drm_connector *connector,
					     bool enable, int direction)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);

	if (direction != SNDRV_PCM_STREAM_PLAYBACK)
		return -EINVAL;

	/* Track the mute state, the vendor flow keeps it across reconfig */
	priv->audio_muted = enable;
	meson_ivcs_hdmi_audio_mute_op(priv, enable);

	return 0;
}

static int meson_ivcs_hdmi_audio_startup(struct drm_bridge *bridge,
					 struct drm_connector *connector)
{
	return 0;
}

static void meson_ivcs_hdmi_audio_shutdown(struct drm_bridge *bridge,
					   struct drm_connector *connector)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);

	drm_atomic_helper_connector_hdmi_clear_audio_infoframe(connector);

	/*
	 * Mute the audio sample: the path stays configured and is fully
	 * reconfigured by the next ->hdmi_audio_prepare().
	 */
	priv->audio_muted = true;
	meson_ivcs_hdmi_audio_mute_op(priv, true);
}

/* before setup irq, clear all irq */
static void meson_ivcs_intr_status_init_clear(struct meson_ivcs_hdmi *priv)
{
	unsigned int st_data;

	regmap_read(priv->regmap_top, HDMITX_TOP_INTR_STAT, &st_data);

	regmap_write(priv->regmap_top, HDMITX_TOP_INTR_STAT_CLR, st_data);
}

static void meson_ivcs_hdmi_enable_hpd(struct drm_bridge *bridge)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);

	/* Clear the pending interrupts before enabling */
	meson_ivcs_intr_status_init_clear(priv);

	/* Enable the HDMI TX HPD rise/fall interrupts */
	regmap_update_bits(priv->regmap_top, HDMITX_TOP_INTR_MASKN,
			   HDMITX_TOP_INTR_HPD_RISE | HDMITX_TOP_INTR_HPD_FALL,
			   HDMITX_TOP_INTR_HPD_RISE | HDMITX_TOP_INTR_HPD_FALL);
}

static void meson_ivcs_hdmi_disable_hpd(struct drm_bridge *bridge)
{
	struct meson_ivcs_hdmi *priv = bridge_to_meson_ivcs_hdmi(bridge);

	/* Mask the HPD rise/fall interrupts */
	regmap_update_bits(priv->regmap_top, HDMITX_TOP_INTR_MASKN,
			   HDMITX_TOP_INTR_HPD_RISE | HDMITX_TOP_INTR_HPD_FALL,
			   0);
}

static const struct drm_bridge_funcs meson_ivcs_hdmi_bridge_funcs = {
	.atomic_create_state = drm_atomic_helper_bridge_create_state,
	.atomic_duplicate_state = drm_atomic_helper_bridge_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_bridge_destroy_state,
	.attach = meson_ivcs_hdmi_bridge_attach,
	.atomic_get_output_bus_fmts = meson_ivcs_hdmi_bridge_atomic_get_output_bus_fmts,
	.atomic_get_input_bus_fmts = meson_ivcs_hdmi_bridge_atomic_get_input_bus_fmts,
	.atomic_enable = meson_ivcs_hdmi_bridge_atomic_enable,
	.atomic_disable = meson_ivcs_hdmi_bridge_atomic_disable,
	.detect = meson_ivcs_hdmi_bridge_detect,
	.hpd_enable = meson_ivcs_hdmi_enable_hpd,
	.hpd_disable = meson_ivcs_hdmi_disable_hpd,
	.edid_read = meson_ivcs_hdmi_bridge_edid_read,
	.hdmi_tmds_char_rate_valid = meson_ivcs_hdmi_tmds_char_rate_valid,
	.hdmi_clear_audio_infoframe = meson_ivcs_hdmi_clear_audio_infoframe,
	.hdmi_write_audio_infoframe = meson_ivcs_hdmi_write_audio_infoframe,
	.hdmi_clear_avi_infoframe = meson_ivcs_hdmi_clear_avi_infoframe,
	.hdmi_write_avi_infoframe = meson_ivcs_hdmi_write_avi_infoframe,
	.hdmi_clear_spd_infoframe = meson_ivcs_hdmi_clear_spd_infoframe,
	.hdmi_write_spd_infoframe = meson_ivcs_hdmi_write_spd_infoframe,
	.hdmi_clear_hdmi_infoframe = meson_ivcs_hdmi_clear_hdmi_infoframe,
	.hdmi_write_hdmi_infoframe = meson_ivcs_hdmi_write_hdmi_infoframe,
	.hdmi_audio_prepare = meson_ivcs_hdmi_audio_prepare,
	.hdmi_audio_mute_stream = meson_ivcs_hdmi_audio_mute_stream,
	.hdmi_audio_startup = meson_ivcs_hdmi_audio_startup,
	.hdmi_audio_shutdown = meson_ivcs_hdmi_audio_shutdown,
};

static int meson_ivcs_hdmi_hw_init(struct meson_ivcs_hdmi *priv,
				   struct device *dev)
{
	int ret;

	/* Bring out of reset */
	regmap_write(priv->regmap_top, HDMITX_TOP_SW_RESET, 0);

	/* Enable access to the core registers */
	regmap_write(priv->regmap_top, HDMITX_TOP_SEC_SCRATCH, 1);

	/*
	 * Right after coming out of reset, the IP registers cannot be
	 * written to unless register access is enabled.
	 */
	regmap_write(priv->regmap_core, INTR3_MASK_IVCTX, 0xff);

	/* Clear all interrupts */
	regmap_write(priv->regmap_top, HDMITX_TOP_INTR_STAT_CLR, 0x1ff);

	regmap_write(priv->regmap_top, HDMITX_TOP_CLK_CNTL,
		     HDMITX_TOP_PIX_CLK_EN | HDMITX_TOP_TMDS_CLK_EN |
		     HDMITX_TOP_SPDIF_CLK_EN | HDMITX_TOP_I2S_CLK_EN);

	/* Configure the E-DDC interface */
	regmap_write(priv->regmap_top, HDMITX_TOP_INFILTER,
		     FIELD_PREP(HDMITX_TOP_INFILTER_DDC_CLK_DIV_MASK, 1));
	regmap_write(priv->regmap_core, AON_CYP_CTL_IVCTX,
		     FIELD_PREP(AON_CYP_CTL_IVCTX_OCLKDIV_MASK, 2));

	/* Original DE generation logic */
	regmap_clear_bits(priv->regmap_core, PCLK2TMDS_MISC0_IVCTX,
			  PCLK2TMDS_MISC0_TMDS_EN_DE_LOG_MASK);

	/* Control signals for the repeat count */
	regmap_update_bits(priv->regmap_core, HBLANK_REKEY_CONTROL_IVCTX,
			   HBLANK_REKEY_REG_CTRL_EN_MASK,
			   FIELD_PREP(HBLANK_REKEY_REG_CTRL_EN_MASK,
				      HBLANK_REKEY_REG_CTRL_EN));

	/*
	 * For the 480i/576i DDP case, the internal circuit detects the
	 * HSYNC polarity: use the legacy Tx logic.
	 */
	regmap_clear_bits(priv->regmap_core, HDPLL_FIX0_IVCTX,
			  HDPLL_FIX0_LEGACY_DEV_SUP);

	regmap_set_bits(priv->regmap_core, GCP_CNTL_IVCTX, GCP_CNTL_GCP_MERGE_EN);

	regmap_update_bits(priv->regmap_core, GCP_AUTO_GEN_IVCTX,
			   GCP_AUTO_GEN_CP_AV_MUTE_CLEAR |
			   GCP_AUTO_GEN_CP_AV_MUTE_SET,
			   GCP_AUTO_GEN_CP_AV_MUTE_CLEAR);

	ret = phy_init(priv->phy);
	if (ret) {
		dev_err(dev, "Failed to initialize the PHY: %d\n", ret);
		return ret;
	}

	return 0;
}

static void meson_ivcs_hdmi_hw_exit(struct meson_ivcs_hdmi *priv)
{
	phy_exit(priv->phy);

	regmap_write(priv->regmap_core, INTR3_MASK_IVCTX, 0);

	mutex_destroy(&priv->tpi_mutex);
	mutex_destroy(&priv->ddc_mutex);
}

static int meson_ivcs_init_reg_map(struct platform_device *pdev,
				   struct meson_ivcs_hdmi *priv)
{
	struct device *dev = &pdev->dev;
	void __iomem *base;
	struct regmap *regmap;
	unsigned int i;
	int ret;

	const struct {
		const char	*name;
		struct regmap	**regmap;
	} regions[] = {
		{ MESON_IVCS_HDMI_TOP_NAME,  &priv->regmap_top },
		{ MESON_IVCS_HDMI_CORE_NAME, &priv->regmap_core },
	};

	static const struct regmap_config * const regmap_configs[] = {
		&meson_ivcs_hdmi_top_regmap_config,
		&meson_ivcs_hdmi_core_regmap_config,
	};

	for (i = 0; i < ARRAY_SIZE(regions); i++) {
		base = devm_platform_ioremap_resource_byname(pdev, regions[i].name);
		if (IS_ERR(base)) {
			return dev_err_probe(dev, PTR_ERR(base),
					     "Failed to ioremap %s\n",
					     regions[i].name);
		}

		regmap = devm_regmap_init_mmio(dev, base, regmap_configs[i]);
		if (IS_ERR(regmap)) {
			ret = PTR_ERR(regmap);
			return dev_err_probe(dev, ret,
					     "Failed to initialize %s regmap\n",
					     regions[i].name);
		}
		*regions[i].regmap = regmap;
	}

	return 0;
}

static irqreturn_t meson_ivcs_hdmi_irq(int irq, void *dev_id)
{
	struct meson_ivcs_hdmi *priv = dev_id;
	enum drm_connector_status status;

	status = meson_ivcs_hdmi_get_hpd_status(priv);

	if (status != connector_status_unknown) {
		dev_dbg(priv->dev, "EVENT=%s\n",
			status == connector_status_connected ?
			"plugin" : "plugout");

		drm_bridge_hpd_notify(&priv->bridge, status);
	}
	return IRQ_HANDLED;
}

static irqreturn_t meson_ivcs_hdmi_hardirq(int irq, void *dev_id)
{
	struct meson_ivcs_hdmi *priv = dev_id;
	unsigned int top_intr_state;

	/* Get the interrupt status firstly */
	regmap_read(priv->regmap_top, HDMITX_TOP_INTR_STAT, &top_intr_state);

	/* unexpected irq, clear the interrupts and return IRQ_NONE */
	if (!(top_intr_state & (HDMITX_TOP_INTR_HPD_FALL |
				HDMITX_TOP_INTR_HPD_RISE |
				HDMITX_TOP_INTR_CORE))) {
		/* Clear the interrupts */
		meson_ivcs_intr_status_init_clear(priv);
		return IRQ_NONE;
	}

	/* Clear the interrupts */
	meson_ivcs_intr_status_init_clear(priv);

	/* Get the interrupt status again */
	regmap_read(priv->regmap_top, HDMITX_TOP_INTR_STAT, &top_intr_state);

	/*
	 * If the TX controller interrupt shadowing is set, an interrupt
	 * is not cleared/handled, so handle it before exiting the
	 * interrupt handler.
	 */
	if (top_intr_state & (HDMITX_TOP_INTR_HPD_FALL |
			      HDMITX_TOP_INTR_HPD_RISE |
			      HDMITX_TOP_INTR_CORE))
		dev_dbg(priv->dev, "interrupt not cleared, re-handle intr 0x%x\n",
			top_intr_state);

	return IRQ_WAKE_THREAD;
}

static int meson_ivcs_hdmi_bind(struct device *dev, struct device *master,
				void *data)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct meson_ivcs_hdmi *priv;
	int irq;
	int ret;

	priv = devm_drm_bridge_alloc(dev, struct meson_ivcs_hdmi, bridge,
				     &meson_ivcs_hdmi_bridge_funcs);
	if (IS_ERR(priv))
		return dev_err_probe(dev, PTR_ERR(priv),
				     "Failed to allocate bridge\n");

	priv->dev = dev;

	platform_set_drvdata(pdev, priv);

	priv->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(priv->pinctrl))
		return dev_err_probe(dev, PTR_ERR(priv->pinctrl),
				     "Failed to get hdmitx pinctrl\n");

	priv->pinctrl_default = pinctrl_lookup_state(priv->pinctrl, "hdmitx-pinctrl");
	if (IS_ERR(priv->pinctrl_default))
		return dev_err_probe(dev, PTR_ERR(priv->pinctrl_default),
				     "Failed to lookup hdmitx-pinctrl state\n");

	ret = pinctrl_select_state(priv->pinctrl, priv->pinctrl_default);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to select hdmitx-pinctrl state\n");

	ret = meson_ivcs_init_reg_map(pdev, priv);
	if (ret)
		return ret;

	priv->phy = devm_phy_get(dev, "hdmi");
	if (IS_ERR(priv->phy))
		return dev_err_probe(dev, PTR_ERR(priv->phy),
				     "Failed to get the HDMI PHY\n");

	priv->next_bridge = devm_drm_of_get_bridge(dev, dev->of_node, 1, 0);
	if (IS_ERR(priv->next_bridge)) {
		/*
		 * No panel/bridge behind port@1 (e.g. only an hdmi-connector
		 * node). This bridge itself provides detect/EDID/HPD/HDMI ops,
		 * so it can be the end of the chain: DRM core will create a
		 * bridge connector for it.
		 */
		dev_warn(dev, "No next bridge from port@1, use bridge connector");
		priv->next_bridge = NULL;
	}

	mutex_init(&priv->tpi_mutex);
	mutex_init(&priv->ddc_mutex);

	ret = meson_ivcs_hdmi_hw_init(priv, dev);
	if (ret)
		return ret;

	meson_ivcs_intr_status_init_clear(priv);

	irq = platform_get_irq(pdev, 0);
	if (irq < 0) {
		ret = irq;
		goto err_hw_exit;
	}

	ret = devm_request_threaded_irq(dev, irq, meson_ivcs_hdmi_hardirq,
					meson_ivcs_hdmi_irq, IRQF_SHARED,
					dev_name(dev), priv);
	if (ret)
		goto err_hw_exit;

	priv->bridge.of_node = dev->of_node;
	priv->bridge.driver_private = priv;
	priv->bridge.ops = DRM_BRIDGE_OP_DETECT | DRM_BRIDGE_OP_EDID |
			   DRM_BRIDGE_OP_HPD | DRM_BRIDGE_OP_HDMI |
			   DRM_BRIDGE_OP_HDMI_AUDIO;
	priv->bridge.type = DRM_MODE_CONNECTOR_HDMIA;
	priv->bridge.interlace_allowed = true;
	priv->bridge.max_bpc = 12;
	priv->bridge.supported_formats = BIT(HDMI_COLORSPACE_RGB) |
					 BIT(HDMI_COLORSPACE_YUV422) |
					 BIT(HDMI_COLORSPACE_YUV444) |
					 BIT(HDMI_COLORSPACE_YUV420);
	priv->bridge.vendor = "Amlogic";
	priv->bridge.product = "IVCS-HDMI";
	priv->bridge.hdmi_audio_dev = dev;
	priv->bridge.hdmi_audio_max_i2s_playback_channels = 8;
	priv->bridge.hdmi_audio_spdif_playback = 1;
	priv->bridge.hdmi_audio_dai_port = 2;

	drm_bridge_add(&priv->bridge);

	return 0;

err_hw_exit:
	meson_ivcs_hdmi_hw_exit(priv);
	return ret;
}

static void meson_ivcs_hdmi_unbind(struct device *dev, struct device *master,
				   void *data)
{
	struct meson_ivcs_hdmi *priv = dev_get_drvdata(dev);

	meson_ivcs_hdmi_disable_hpd(&priv->bridge);

	drm_bridge_remove(&priv->bridge);

	meson_ivcs_hdmi_hw_exit(priv);
}

static const struct component_ops meson_ivcs_hdmi_ops = {
	.bind   = meson_ivcs_hdmi_bind,
	.unbind = meson_ivcs_hdmi_unbind,
};

static int meson_ivcs_hdmi_probe(struct platform_device *pdev)
{
	return component_add(&pdev->dev, &meson_ivcs_hdmi_ops);
}

static void meson_ivcs_hdmi_remove(struct platform_device *pdev)
{
	component_del(&pdev->dev, &meson_ivcs_hdmi_ops);
}

static const struct of_device_id meson_ivcs_hdmi_of_table[] = {
	{ .compatible = "amlogic,a9-hdmi-tx" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, meson_ivcs_hdmi_of_table);

static struct platform_driver meson_ivcs_hdmi_platform_driver = {
	.probe  = meson_ivcs_hdmi_probe,
	.remove = meson_ivcs_hdmi_remove,
	.driver = {
		.name           = "meson-ivcs-hdmi",
		.of_match_table = meson_ivcs_hdmi_of_table,
	},
};
module_platform_driver(meson_ivcs_hdmi_platform_driver);

MODULE_AUTHOR("wenjie qiao <wenjie.qiao@amlogic.com>");
MODULE_DESCRIPTION("Amlogic IVCS HDMI 2.x TX driver");
MODULE_LICENSE("GPL");
