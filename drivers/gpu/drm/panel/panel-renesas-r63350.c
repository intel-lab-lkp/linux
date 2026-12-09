// SPDX-License-Identifier: GPL-2.0-only
/*
 * DRM driver for Renesas R63350 based MIPI-DSI panels
 *
 * Copyright (c) 2026 Devon Openheim <devopenm@proton.me>
 *
 * Based on vendor device tree data.
 */

#include <linux/delay.h>
#include <linux/device-id/of.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct r63350_panel_desc {
	const struct drm_display_mode *mode;
	unsigned int lanes;
	enum mipi_dsi_pixel_format format;
	unsigned long mode_flags;
	void (*init_sequence)(struct mipi_dsi_multi_context *dsi_ctx);
};

struct r63350_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	const struct r63350_panel_desc *desc;
	struct regulator_bulk_data *supplies;
	struct gpio_desc *reset_gpio;
};

static const struct regulator_bulk_data r63350_supplies[] = {
	{ .supply = "vddio" },
	{ .supply = "vsp" },
	{ .supply = "vsn" },
};

static inline struct r63350_panel *to_r63350_panel(struct drm_panel *panel)
{
	return container_of_const(panel, struct r63350_panel, panel);
}

static void r63350_reset(struct r63350_panel *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(20);
}

static void motorola_montana_tianma_init_sequence(struct mipi_dsi_multi_context *dsi_ctx)
{
	mipi_dsi_generic_write_seq_multi(dsi_ctx, 0xb0, 0x00);
	mipi_dsi_generic_write_seq_multi(dsi_ctx, 0xd6, 0x01);
	mipi_dsi_generic_write_seq_multi(dsi_ctx, 0xc2,
					 0x31, 0xf7, 0x80, 0x0a, 0x06, 0x00,
					 0x00, 0x08);
	mipi_dsi_generic_write_seq_multi(dsi_ctx, 0xd3,
					 0x1b, 0x33, 0xbb, 0xbb);
	mipi_dsi_generic_write_seq_multi(dsi_ctx, 0xce,
					 0x24, 0x40, 0x49, 0x53, 0x59, 0x5e,
					 0x63, 0x68, 0x6e, 0x74, 0x7e, 0x8a,
					 0x98, 0xa8, 0xbb, 0xd0, 0xff, 0x04,
					 0x00, 0x02, 0x02);
	mipi_dsi_generic_write_seq_multi(dsi_ctx, 0xb0, 0x03);
	mipi_dsi_dcs_set_display_on_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 20);
	mipi_dsi_dcs_set_display_brightness_multi(dsi_ctx, 0x00cc);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x2c);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_WRITE_POWER_SAVE, 0x01);
	mipi_dsi_dcs_exit_sleep_mode_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 80);
}

static int r63350_on(struct r63350_panel *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->desc->init_sequence(&dsi_ctx);

	return dsi_ctx.accum_err;
}

static int r63350_off(struct r63350_panel *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 80);

	return dsi_ctx.accum_err;
}

static int r63350_prepare(struct drm_panel *panel)
{
	struct r63350_panel *ctx = to_r63350_panel(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(r63350_supplies), ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		return ret;
	}

	r63350_reset(ctx);

	ret = r63350_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(r63350_supplies), ctx->supplies);
		return ret;
	}

	return 0;
}

static int r63350_unprepare(struct drm_panel *panel)
{
	struct r63350_panel *ctx = to_r63350_panel(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = r63350_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(r63350_supplies), ctx->supplies);

	return 0;
}

static const struct drm_display_mode motorola_montana_tianma_mode = {
	.clock = (1080 + 120 + 20 + 120) * (1920 + 14 + 2 + 8) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 120,
	.hsync_end = 1080 + 120 + 20,
	.htotal = 1080 + 120 + 20 + 120,
	.vdisplay = 1920,
	.vsync_start = 1920 + 14,
	.vsync_end = 1920 + 14 + 2,
	.vtotal = 1920 + 14 + 2 + 8,
	.width_mm = 65,
	.height_mm = 115,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int r63350_get_modes(struct drm_panel *panel,
			    struct drm_connector *connector)
{
	struct r63350_panel *ctx = to_r63350_panel(panel);

	return drm_connector_helper_get_modes_fixed(connector, ctx->desc->mode);
}

static const struct drm_panel_funcs r63350_panel_funcs = {
	.prepare = r63350_prepare,
	.unprepare = r63350_unprepare,
	.get_modes = r63350_get_modes,
};

static int r63350_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct r63350_panel *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct r63350_panel, panel,
				   &r63350_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->desc = device_get_match_data(dev);
	if (!ctx->desc)
		return -ENODEV;

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(r63350_supplies),
					    r63350_supplies, &ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;

	dsi->lanes = ctx->desc->lanes;
	dsi->format = ctx->desc->format;
	dsi->mode_flags = ctx->desc->mode_flags;

	ctx->panel.prepare_prev_first = true;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get backlight\n");

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to add panel\n");

	return devm_mipi_dsi_attach(dev, dsi);
}

static const struct r63350_panel_desc motorola_montana_tianma_desc = {
	.mode = &motorola_montana_tianma_mode,
	.lanes = 4,
	.format = MIPI_DSI_FMT_RGB888,
	.mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
		      MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM,
	.init_sequence = motorola_montana_tianma_init_sequence,
};

static const struct of_device_id r63350_of_match[] = {
	{
		.compatible = "motorola,montana-r63350-tianma",
		.data = &motorola_montana_tianma_desc,
	},
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, r63350_of_match);

static struct mipi_dsi_driver r63350_driver = {
	.probe = r63350_probe,
	.driver = {
		.name = "panel-renesas-r63350",
		.of_match_table = r63350_of_match,
	},
};
module_mipi_dsi_driver(r63350_driver);

MODULE_AUTHOR("Devon Openheim <devopenm@proton.me>");
MODULE_DESCRIPTION("Renesas R63350 MIPI-DSI panel driver");
MODULE_LICENSE("GPL");
