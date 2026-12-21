// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (C) 2019-2020 Icenowy Zheng <icenowy@aosc.io>
 */

#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#include <video/mipi_display.h>

static const char * const regulator_names[] = {
	"dvdd",
	"avdd",
	"cvdd"
};

struct k101_im2ba02 {
	struct drm_panel	panel;
	struct mipi_dsi_device	*dsi;

	struct regulator_bulk_data supplies[ARRAY_SIZE(regulator_names)];
	struct gpio_desc	*reset;
};

static inline struct k101_im2ba02 *panel_to_k101_im2ba02(struct drm_panel *panel)
{
	return container_of(panel, struct k101_im2ba02, panel);
}

static void k101_im2ba02_init(struct mipi_dsi_multi_context *ctx)
{
	/* Switch to page 0 */
	mipi_dsi_dcs_write_seq_multi(ctx, 0xe0, 0x00);

	/* Seems to be some password */
	mipi_dsi_dcs_write_seq_multi(ctx, 0xe1, 0x93);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xe2, 0x65);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xe3, 0xf8);

	/* Lane number, 0x02 - 3 lanes, 0x03 - 4 lanes */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x80, 0x03);

	/* Sequence control */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x70, 0x02);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x71, 0x23);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x72, 0x06);

	/* Switch to page 1 */
	mipi_dsi_dcs_write_seq_multi(ctx, 0xe0, 0x01);

	/* Set VCOM */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x01, 0x66);
	/* Set VCOM_Reverse */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x03, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x04, 0x25);

	/* Set Gamma Power, VG[MS][PN] */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x17, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x18, 0x6d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x19, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1a, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1b, 0xbf); /* VGMN = -4.5V */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1c, 0x00);

	/* Set Gate Power */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1f, 0x3e); /* VGH_R = 15V */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x20, 0x28); /* VGL_R = -11V */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x21, 0x28); /* VGL_R2 = -11V */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x22, 0x0e); /* PA[6:4] = 0, PA[0] = 0 */

	/* Set Panel */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x37, 0x09); /* SS = 1, BGR = 1 */

	/* Set RGBCYC */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x38, 0x04); /* JDT = 100 column inversion */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x39, 0x08); /* RGB_N_EQ1 */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3a, 0x12); /* RGB_N_EQ2 */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3c, 0x78); /* set EQ3 for TE_H */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3d, 0xff); /* set CHGEN_ON */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3e, 0xff); /* set CHGEN_OFF */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3f, 0x7f); /* set CHGEN_OFF2 */

	/* Set TCON parameter */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x40, 0x06); /* RSO = 800 points */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x41, 0xa0); /* LN = 1280 lines */

	/* Set power voltage */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x55, 0x0f); /* DCDCM */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x56, 0x01);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x57, 0x69);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x58, 0x0a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x59, 0x0a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5a, 0x45);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5b, 0x15);

	/* Set gamma */
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5d, 0x7c);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5e, 0x65);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5f, 0x55);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x60, 0x49);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x61, 0x44);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x62, 0x35);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x63, 0x3a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x64, 0x23);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x65, 0x3d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x66, 0x3c);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x67, 0x3d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x68, 0x5d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x69, 0x4d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6a, 0x56);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6b, 0x48);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6c, 0x45);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6d, 0x38);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6e, 0x25);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6f, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x70, 0x7c);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x71, 0x65);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x72, 0x55);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x73, 0x49);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x74, 0x44);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x75, 0x35);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x76, 0x3a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x77, 0x23);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x78, 0x3d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x79, 0x3c);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7a, 0x3d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7b, 0x5d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7c, 0x4d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7d, 0x56);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7e, 0x48);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7f, 0x45);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x80, 0x38);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x81, 0x25);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x82, 0x00);

	/* Switch to page 2, for GIP */
	mipi_dsi_dcs_write_seq_multi(ctx, 0xe0, 0x02);

	mipi_dsi_dcs_write_seq_multi(ctx, 0x00, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x01, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x02, 0x41);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x03, 0x41);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x04, 0x43);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x05, 0x43);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x06, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x07, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x08, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x09, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x0a, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x0b, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x0c, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x0d, 0x47);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x0e, 0x47);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x0f, 0x45);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x10, 0x45);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x11, 0x4b);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x12, 0x4b);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x13, 0x49);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x14, 0x49);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x15, 0x1f);

	mipi_dsi_dcs_write_seq_multi(ctx, 0x16, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x17, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x18, 0x40);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x19, 0x40);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1a, 0x42);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1b, 0x42);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1c, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1d, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1e, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x1f, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x20, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x21, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x22, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x23, 0x46);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x24, 0x46);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x25, 0x44);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x26, 0x44);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x27, 0x4a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x28, 0x4a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x29, 0x48);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x2a, 0x48);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x2b, 0x1f);

	mipi_dsi_dcs_write_seq_multi(ctx, 0x2c, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x2d, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x2e, 0x42);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x2f, 0x42);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x30, 0x40);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x31, 0x40);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x32, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x33, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x34, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x35, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x36, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x37, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x38, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x39, 0x48);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3a, 0x48);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3b, 0x4a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3c, 0x4a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3d, 0x44);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3e, 0x44);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x3f, 0x46);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x40, 0x46);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x41, 0x1f);

	mipi_dsi_dcs_write_seq_multi(ctx, 0x42, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x43, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x44, 0x43);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x45, 0x43);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x46, 0x41);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x47, 0x41);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x48, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x49, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x4a, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x4b, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x4c, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x4d, 0x1e);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x4e, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x4f, 0x49);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x50, 0x49);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x51, 0x4b);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x52, 0x4b);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x53, 0x45);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x54, 0x45);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x55, 0x47);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x56, 0x47);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x57, 0x1f);

	mipi_dsi_dcs_write_seq_multi(ctx, 0x58, 0x10);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x59, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5a, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5b, 0x30);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5c, 0x02);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5d, 0x40);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5e, 0x01);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x5f, 0x02);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x60, 0x30);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x61, 0x01);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x62, 0x02);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x63, 0x6a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x64, 0x6a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x65, 0x05);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x66, 0x12);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x67, 0x74);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x68, 0x04);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x69, 0x6a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6a, 0x6a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6b, 0x08);

	mipi_dsi_dcs_write_seq_multi(ctx, 0x6c, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6d, 0x04);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6e, 0x04);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x6f, 0x88);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x70, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x71, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x72, 0x06);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x73, 0x7b);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x74, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x75, 0x07);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x76, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x77, 0x5d);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x78, 0x17);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x79, 0x1f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7a, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7b, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7c, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7d, 0x03);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x7e, 0x7b);

	mipi_dsi_dcs_write_seq_multi(ctx, 0xe0, 0x04);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x2b, 0x2b);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x2e, 0x44);

	mipi_dsi_dcs_write_seq_multi(ctx, 0xe0, 0x01);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x0e, 0x01);

	mipi_dsi_dcs_write_seq_multi(ctx, 0xe0, 0x03);
	mipi_dsi_dcs_write_seq_multi(ctx, 0x98, 0x2f);

	mipi_dsi_dcs_write_seq_multi(ctx, 0xe0, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xe6, 0x02);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xe7, 0x02);

	mipi_dsi_dcs_write_seq_multi(ctx, MIPI_DCS_EXIT_SLEEP_MODE, 0x00);
}

static int k101_im2ba02_prepare(struct drm_panel *panel)
{
	struct k101_im2ba02 *ctx = panel_to_k101_im2ba02(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret)
		return ret;

	msleep(30);

	gpiod_set_value(ctx->reset, 1);
	msleep(50);

	gpiod_set_value(ctx->reset, 0);
	msleep(50);

	gpiod_set_value(ctx->reset, 1);
	msleep(200);

	k101_im2ba02_init(&dsi_ctx);
	if (dsi_ctx.accum_err)
		goto powerdown;

	return 0;

powerdown:
	gpiod_set_value(ctx->reset, 0);
	msleep(50);
	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);

	return dsi_ctx.accum_err;
}

static int k101_im2ba02_enable(struct drm_panel *panel)
{
	struct k101_im2ba02 *ctx = panel_to_k101_im2ba02(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_msleep(&dsi_ctx, 150);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 50);
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);

	return dsi_ctx.accum_err;
}

static int k101_im2ba02_disable(struct drm_panel *panel)
{
	struct k101_im2ba02 *ctx = panel_to_k101_im2ba02(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);

	return dsi_ctx.accum_err;
}

static int k101_im2ba02_unprepare(struct drm_panel *panel)
{
	struct k101_im2ba02 *ctx = panel_to_k101_im2ba02(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);

	/* Attempt to enter sleep mode even if display off failed. */
	dsi_ctx.accum_err = 0;
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);

	msleep(200);

	gpiod_set_value(ctx->reset, 0);
	msleep(20);

	return regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
}

static const struct drm_display_mode k101_im2ba02_default_mode = {
	.clock = 70000,

	.hdisplay = 800,
	.hsync_start = 800 + 20,
	.hsync_end = 800 + 20 + 20,
	.htotal = 800 + 20 + 20 + 20,

	.vdisplay = 1280,
	.vsync_start = 1280 + 16,
	.vsync_end = 1280 + 16 + 4,
	.vtotal = 1280 + 16 + 4 + 4,

	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
	.width_mm	= 136,
	.height_mm	= 217,
};

static int k101_im2ba02_get_modes(struct drm_panel *panel,
				  struct drm_connector *connector)
{
	struct k101_im2ba02 *ctx = panel_to_k101_im2ba02(panel);
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &k101_im2ba02_default_mode);
	if (!mode) {
		dev_err(&ctx->dsi->dev, "failed to add mode %ux%u@%u\n",
			k101_im2ba02_default_mode.hdisplay,
			k101_im2ba02_default_mode.vdisplay,
			drm_mode_vrefresh(&k101_im2ba02_default_mode));
		return -ENOMEM;
	}

	drm_mode_set_name(mode);

	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	connector->display_info.width_mm = mode->width_mm;
	connector->display_info.height_mm = mode->height_mm;
	drm_mode_probed_add(connector, mode);

	return 1;
}

static const struct drm_panel_funcs k101_im2ba02_funcs = {
	.disable = k101_im2ba02_disable,
	.unprepare = k101_im2ba02_unprepare,
	.prepare = k101_im2ba02_prepare,
	.enable = k101_im2ba02_enable,
	.get_modes = k101_im2ba02_get_modes,
};

static int k101_im2ba02_dsi_probe(struct mipi_dsi_device *dsi)
{
	struct k101_im2ba02 *ctx;
	unsigned int i;
	int ret;

	ctx = devm_drm_panel_alloc(&dsi->dev, struct k101_im2ba02, panel,
				   &k101_im2ba02_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	mipi_dsi_set_drvdata(dsi, ctx);
	ctx->dsi = dsi;

	for (i = 0; i < ARRAY_SIZE(ctx->supplies); i++)
		ctx->supplies[i].supply = regulator_names[i];

	ret = devm_regulator_bulk_get(&dsi->dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret < 0)
		return dev_err_probe(&dsi->dev, ret, "Couldn't get regulators\n");

	ctx->reset = devm_gpiod_get(&dsi->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(&dsi->dev, PTR_ERR(ctx->reset),
				     "Couldn't get our reset GPIO\n");

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return ret;

	ret = devm_drm_panel_add(&dsi->dev, &ctx->panel);
	if (ret)
		return ret;

	dsi->mode_flags = MIPI_DSI_MODE_VIDEO;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->lanes = 4;

	ret = devm_mipi_dsi_attach(&dsi->dev, dsi);
	if (ret < 0)
		return ret;

	return 0;
}

static const struct of_device_id k101_im2ba02_of_match[] = {
	{ .compatible = "feixin,k101-im2ba02", },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, k101_im2ba02_of_match);

static struct mipi_dsi_driver k101_im2ba02_driver = {
	.probe = k101_im2ba02_dsi_probe,
	.driver = {
		.name = "feixin-k101-im2ba02",
		.of_match_table = k101_im2ba02_of_match,
	},
};
module_mipi_dsi_driver(k101_im2ba02_driver);

MODULE_AUTHOR("Icenowy Zheng <icenowy@aosc.io>");
MODULE_DESCRIPTION("Feixin K101 IM2BA02 MIPI-DSI LCD panel");
MODULE_LICENSE("GPL");
