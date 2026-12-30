// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S6E3FA3 and S6E3FA5 1080x1920 AMOLED DSI command mode panels,
 * as used in the OnePlus 3 and OnePlus 3T.
 *
 * Generated with linux-mdss-dsi-panel-driver-generator from the vendor
 * device tree.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include "panel-samsung-dsi.h"

struct s6e3fa5_desc {
	void (*init)(struct mipi_dsi_multi_context *dsi_ctx);
};

struct s6e3fa5 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	const struct s6e3fa5_desc *desc;
	struct regulator_bulk_data *supplies;
	struct gpio_desc *enable_gpio;
	struct gpio_desc *reset_gpio;
};

static const struct regulator_bulk_data s6e3fa5_supplies[] = {
	{ .supply = "vddio" },
	{ .supply = "vdda" },
};

static inline struct s6e3fa5 *to_s6e3fa5(struct drm_panel *panel)
{
	return container_of_const(panel, struct s6e3fa5, panel);
}

static void s6e3fa5_reset(struct s6e3fa5 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static void s6e3fa3_init(struct mipi_dsi_multi_context *dsi_ctx)
{
	samsung_dsi_test_key_on_lvl2(dsi_ctx);
	samsung_dsi_test_key_on_lvl3(dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb0, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xcc, 0x54, 0x4a);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb0, 0x06);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x02);
	samsung_dsi_test_key_off_lvl2(dsi_ctx);
	samsung_dsi_test_key_off_lvl3(dsi_ctx);
	mipi_dsi_dcs_set_tear_on_multi(dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	samsung_dsi_test_key_on_lvl3(dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf4, 0x00, 0x01);
	samsung_dsi_test_key_off_lvl3(dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x20);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_WRITE_POWER_SAVE, 0x00);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x57, 0x40);
}

static void s6e3fa5_init(struct mipi_dsi_multi_context *dsi_ctx)
{
	mipi_dsi_dcs_set_tear_on_multi(dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	samsung_dsi_test_key_on_lvl2(dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb0, 0x04);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb4, 0x06, 0x0c, 0x12);
	samsung_dsi_test_key_off_lvl2(dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x20);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_WRITE_POWER_SAVE, 0x00);
	samsung_dsi_test_key_on_lvl2(dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xc3, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb0, 0x18);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xc3, 0x00);
	samsung_dsi_test_key_off_lvl2(dsi_ctx);
}

static int s6e3fa5_on(struct s6e3fa5 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	ctx->desc->init(&dsi_ctx);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 96);

	return dsi_ctx.accum_err;
}

static int s6e3fa5_off(struct s6e3fa5 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 40);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 160);

	return dsi_ctx.accum_err;
}

static void s6e3fa5_power_off(struct s6e3fa5 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(s6e3fa5_supplies), ctx->supplies);
	gpiod_set_value_cansleep(ctx->enable_gpio, 0);
}

static int s6e3fa5_prepare(struct drm_panel *panel)
{
	struct s6e3fa5 *ctx = to_s6e3fa5(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(s6e3fa5_supplies), ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		return ret;
	}

	gpiod_set_value_cansleep(ctx->enable_gpio, 1);

	s6e3fa5_reset(ctx);

	ret = s6e3fa5_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		s6e3fa5_power_off(ctx);
		return ret;
	}

	return 0;
}

static int s6e3fa5_unprepare(struct drm_panel *panel)
{
	struct s6e3fa5 *ctx = to_s6e3fa5(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = s6e3fa5_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	s6e3fa5_power_off(ctx);

	return 0;
}

static const struct drm_display_mode s6e3fa5_mode = {
	.clock = (1080 + 120 + 19 + 70) * (1920 + 18 + 2 + 4) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 120,
	.hsync_end = 1080 + 120 + 19,
	.htotal = 1080 + 120 + 19 + 70,
	.vdisplay = 1920,
	.vsync_start = 1920 + 18,
	.vsync_end = 1920 + 18 + 2,
	.vtotal = 1920 + 18 + 2 + 4,
	.width_mm = 68,
	.height_mm = 122,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int s6e3fa5_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &s6e3fa5_mode);
}

static const struct drm_panel_funcs s6e3fa5_panel_funcs = {
	.prepare = s6e3fa5_prepare,
	.unprepare = s6e3fa5_unprepare,
	.get_modes = s6e3fa5_get_modes,
};

static int s6e3fa5_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	int ret;

	/*
	 * The DSI link may be off while the backlight is blanked. The
	 * brightness is sent again when the panel is enabled.
	 */
	if (backlight_is_blank(bl))
		return 0;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_set_display_brightness(dsi, brightness);
	if (ret < 0)
		return ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return 0;
}

static const struct backlight_ops s6e3fa5_bl_ops = {
	.update_status = s6e3fa5_bl_update_status,
};

static struct backlight_device *
s6e3fa5_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 255,
		.max_brightness = 255,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &s6e3fa5_bl_ops, &props);
}

static int s6e3fa5_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct s6e3fa5 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct s6e3fa5, panel,
				   &s6e3fa5_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->desc = device_get_match_data(dev);

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(s6e3fa5_supplies),
					    s6e3fa5_supplies, &ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->enable_gpio = devm_gpiod_get(dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->enable_gpio),
				     "Failed to get enable-gpios\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO_BURST | MIPI_DSI_MODE_VIDEO_HSE |
			  MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = s6e3fa5_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret)
		return ret;

	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");

	return 0;
}

static const struct s6e3fa5_desc s6e3fa3_desc = {
	.init = s6e3fa3_init,
};

static const struct s6e3fa5_desc s6e3fa5_desc = {
	.init = s6e3fa5_init,
};

static const struct of_device_id s6e3fa5_of_match[] = {
	{ .compatible = "samsung,s6e3fa3", .data = &s6e3fa3_desc },
	{ .compatible = "samsung,s6e3fa5", .data = &s6e3fa5_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, s6e3fa5_of_match);

static struct mipi_dsi_driver s6e3fa5_driver = {
	.probe = s6e3fa5_probe,
	.driver = {
		.name = "panel-samsung-s6e3fa5",
		.of_match_table = s6e3fa5_of_match,
	},
};
module_mipi_dsi_driver(s6e3fa5_driver);

MODULE_AUTHOR("Vladlen Grachev <webholt@gmail.com>");
MODULE_DESCRIPTION("DRM driver for Samsung S6E3FA3 and S6E3FA5 DSI panels");
MODULE_LICENSE("GPL");
