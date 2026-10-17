// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 Lu Chen <tianshi12127@gmail.com>
// Generated with linux-mdss-dsi-panel-driver-generator from vendor device tree:
//   Copyright (c) 2013, The Linux Foundation. All rights reserved.

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct smartisan_td4362 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator_bulk_data *supplies;
	struct gpio_desc *reset_gpio;
};

static const struct regulator_bulk_data smartisan_td4362_supplies[] = {
	{ .supply = "vddio" },
	{ .supply = "lab" },
	{ .supply = "ibb" },
};

static inline struct smartisan_td4362 *to_smartisan_td4362(struct drm_panel *panel)
{
	return container_of(panel, struct smartisan_td4362, panel);
}

static void smartisan_td4362_reset(struct smartisan_td4362 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 10100);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(10000, 10100);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 10100);
}

static int smartisan_td4362_on(struct smartisan_td4362 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
				     0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x24);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_POWER_SAVE, 0x82);
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_set_column_address_multi(&dsi_ctx, 0x0000, 0x0437);
	mipi_dsi_dcs_set_page_address_multi(&dsi_ctx, 0x0000, 0x08c1);
	mipi_dsi_dcs_set_tear_scanline_multi(&dsi_ctx, 0x07fa);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 80);

	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xb0, 0x04);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xb9,
					 0x9b, 0x51, 0x07, 0xe6, 0x00, 0x10,
					 0x00);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xba,
					 0xbb, 0x2f, 0x1d, 0xbe, 0x00, 0x10,
					 0x04);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xce,
					 0x5d, 0x40, 0x60, 0x78, 0x87, 0x94,
					 0x9e, 0xab, 0xb8, 0xc4, 0xcd, 0xd6,
					 0xde, 0xe5, 0xec, 0xf3, 0xfd, 0xff,
					 0x04, 0x28, 0x04, 0x04, 0x42, 0x00,
					 0x69, 0x5a, 0x40, 0x01, 0xf4, 0x00,
					 0x00, 0x04, 0xfa, 0x00);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xca,
					 0x1d, 0xfc, 0xfc, 0xfc, 0x00, 0x07,
					 0x07, 0x00, 0x00, 0x00, 0xeb, 0xe7,
					 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
					 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
					 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
					 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
					 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
					 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
					 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
					 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xf9, 0x64);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xb0, 0x03);

	return dsi_ctx.accum_err;
}

static int smartisan_td4362_off(struct smartisan_td4362 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_usleep_range(&dsi_ctx, 16000, 17000);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 64);

	return dsi_ctx.accum_err;
}

static int smartisan_td4362_prepare(struct drm_panel *panel)
{
	struct smartisan_td4362 *ctx = to_smartisan_td4362(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(smartisan_td4362_supplies),
				    ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		return ret;
	}

	msleep(100);

	smartisan_td4362_reset(ctx);

	ret = smartisan_td4362_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(smartisan_td4362_supplies),
				       ctx->supplies);
		return ret;
	}

	return 0;
}

static int smartisan_td4362_unprepare(struct drm_panel *panel)
{
	struct smartisan_td4362 *ctx = to_smartisan_td4362(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = smartisan_td4362_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(smartisan_td4362_supplies),
			       ctx->supplies);

	return 0;
}

static const struct drm_display_mode smartisan_td4362_mode = {
	.clock = (1080 + 44 + 2 + 60) * (2242 + 8 + 2 + 100) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 44,
	.hsync_end = 1080 + 44 + 2,
	.htotal = 1080 + 44 + 2 + 60,
	.vdisplay = 2242,
	.vsync_start = 2242 + 8,
	.vsync_end = 2242 + 8 + 2,
	.vtotal = 2242 + 8 + 2 + 100,
	.width_mm = 64,
	.height_mm = 117,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int smartisan_td4362_get_modes(struct drm_panel *panel,
				      struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector,
						    &smartisan_td4362_mode);
}

static const struct drm_panel_funcs smartisan_td4362_panel_funcs = {
	.prepare = smartisan_td4362_prepare,
	.unprepare = smartisan_td4362_unprepare,
	.get_modes = smartisan_td4362_get_modes,
};

static int smartisan_td4362_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct smartisan_td4362 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct smartisan_td4362, panel,
				   &smartisan_td4362_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ret = devm_regulator_bulk_get_const(dev,
					    ARRAY_SIZE(smartisan_td4362_supplies),
					    smartisan_td4362_supplies,
					    &ctx->supplies);
	if (ret < 0)
		return ret;

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_CLOCK_NON_CONTINUOUS;

	ctx->panel.prepare_prev_first = true;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get backlight\n");

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	return 0;
}

static void smartisan_td4362_remove(struct mipi_dsi_device *dsi)
{
	struct smartisan_td4362 *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id smartisan_td4362_of_match[] = {
	{ .compatible = "smartisan,td4362" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, smartisan_td4362_of_match);

static struct mipi_dsi_driver smartisan_td4362_driver = {
	.probe = smartisan_td4362_probe,
	.remove = smartisan_td4362_remove,
	.driver = {
		.name = "panel-smartisan-td4362",
		.of_match_table = smartisan_td4362_of_match,
	},
};
module_mipi_dsi_driver(smartisan_td4362_driver);

MODULE_AUTHOR("Lu Chen <tianshi12127@gmail.com>");
MODULE_DESCRIPTION("DRM driver for Smartisan TD4362 1080p command mode DSI panel");
MODULE_LICENSE("GPL");
