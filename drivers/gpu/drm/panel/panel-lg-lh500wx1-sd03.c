// SPDX-License-Identifier: GPL-2.0-only
/*
 * LG LH500WX1-SD03 5.0" 720x1280 DSI panel, found in the NVIDIA SHIELD
 * Portable. The initialization sequence comes from the NVIDIA downstream
 * kernel (arch/arm/mach-tegra/board-roth-panel.c).
 */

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

static const struct regulator_bulk_data lg_lh500wx1_supplies[] = {
	{ .supply = "vdd" }, { .supply = "vcc" },
};

struct lg_lh500wx1 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data *supplies;
};

static inline struct lg_lh500wx1 *to_lg_lh500wx1(struct drm_panel *panel)
{
	return container_of(panel, struct lg_lh500wx1, panel);
}

static int lg_lh500wx1_init(struct lg_lh500wx1 *priv)
{
	struct mipi_dsi_multi_context ctx = { .dsi = priv->dsi };

	/* DSI interface configuration */
	mipi_dsi_generic_write_seq_multi(&ctx, 0xe0, 0x43, 0x00, 0x80, 0x00, 0x00);

	/* display control 1 and 2 */
	mipi_dsi_generic_write_seq_multi(&ctx, 0xb5, 0x34, 0x20, 0x40, 0x00, 0x20);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xb6, 0x04, 0x74, 0x0f, 0x16, 0x13);

	/* internal clock */
	mipi_dsi_generic_write_seq_multi(&ctx, 0xc0, 0x01, 0x08);

	/* power control 1, 3 and 4 */
	mipi_dsi_generic_write_seq_multi(&ctx, 0xc1, 0x00);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xc3, 0x00, 0x09, 0x10, 0x02, 0x00,
					 0x66, 0x00, 0x13, 0x00);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xc4, 0x23, 0x24, 0x12, 0x12, 0x60);

	/* positive and negative gamma for red, green and blue */
	mipi_dsi_generic_write_seq_multi(&ctx, 0xd0, 0x21, 0x25, 0x67, 0x36, 0x0a,
					 0x06, 0x61, 0x23, 0x03);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xd1, 0x31, 0x25, 0x66, 0x36, 0x05,
					 0x06, 0x61, 0x23, 0x03);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xd2, 0x41, 0x26, 0x56, 0x36, 0x0a,
					 0x06, 0x61, 0x23, 0x03);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xd3, 0x51, 0x26, 0x55, 0x36, 0x05,
					 0x06, 0x61, 0x23, 0x03);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xd4, 0x41, 0x26, 0x56, 0x36, 0x0a,
					 0x06, 0x61, 0x23, 0x03);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xd5, 0x51, 0x26, 0x55, 0x36, 0x05,
					 0x06, 0x61, 0x23, 0x03);

	/* horizontal and vertical flip, BGR order */
	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_SET_ADDRESS_MODE, 0x0b);

	/* OTP 2 */
	mipi_dsi_generic_write_seq_multi(&ctx, 0xf9, 0x00);

	/* power control 2, stepped up */
	mipi_dsi_generic_write_seq_multi(&ctx, 0xc2, 0x02);
	mipi_dsi_msleep(&ctx, 20);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xc2, 0x06);
	mipi_dsi_msleep(&ctx, 20);
	mipi_dsi_generic_write_seq_multi(&ctx, 0xc2, 0x4e);
	mipi_dsi_msleep(&ctx, 100);

	mipi_dsi_dcs_exit_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 140);

	mipi_dsi_generic_write_seq_multi(&ctx, 0xf9, 0x80);
	mipi_dsi_msleep(&ctx, 20);

	mipi_dsi_dcs_set_display_on_multi(&ctx);

	return ctx.accum_err;
}

static int lg_lh500wx1_prepare(struct drm_panel *panel)
{
	struct lg_lh500wx1 *priv = to_lg_lh500wx1(panel);
	int ret;
	struct device *dev = panel->dev;

	ret = regulator_bulk_enable(ARRAY_SIZE(lg_lh500wx1_supplies), priv->supplies);
	if (ret < 0) {
		dev_err(dev, "failed to enable power supplies: %d\n", ret);
		return ret;
	}

	msleep(20);

	gpiod_direction_output(priv->reset_gpio, 1);
	msleep(20);

	gpiod_set_value_cansleep(priv->reset_gpio, 0);
	msleep(20);

	ret = lg_lh500wx1_init(priv);
	if (ret) {
		gpiod_set_value_cansleep(priv->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(lg_lh500wx1_supplies), priv->supplies);
		return ret;
	}

	return 0;
}

static int lg_lh500wx1_unprepare(struct drm_panel *panel)
{
	struct lg_lh500wx1 *priv = to_lg_lh500wx1(panel);
	struct mipi_dsi_multi_context ctx = { .dsi = priv->dsi };

	mipi_dsi_dcs_set_display_off_multi(&ctx);
	mipi_dsi_dcs_enter_sleep_mode_multi(&ctx);
	msleep(100);

	gpiod_set_value_cansleep(priv->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(lg_lh500wx1_supplies), priv->supplies);

	return 0;
}

static const struct drm_display_mode lg_lh500wx1_mode = {
	.clock = 67000,
	.hdisplay = 720,
	.hsync_start = 720 + 12,
	.hsync_end = 720 + 12 + 4,
	.htotal = 720 + 12 + 4 + 112,
	.vdisplay = 1280,
	.vsync_start = 1280 + 8,
	.vsync_end = 1280 + 8 + 4,
	.vtotal = 1280 + 8 + 4 + 12,
	.width_mm = 62,
	.height_mm = 110,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int lg_lh500wx1_get_modes(struct drm_panel *panel,
				 struct drm_connector *connector)
{
	connector->display_info.bpc = 8;

	return drm_connector_helper_get_modes_fixed(connector, &lg_lh500wx1_mode);
}

static const struct drm_panel_funcs lg_lh500wx1_panel_funcs = {
	.prepare = lg_lh500wx1_prepare,
	.unprepare = lg_lh500wx1_unprepare,
	.get_modes = lg_lh500wx1_get_modes,
};

static int lg_lh500wx1_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct lg_lh500wx1 *priv;
	int ret;

	priv = devm_drm_panel_alloc(dev, struct lg_lh500wx1, panel,
				    &lg_lh500wx1_panel_funcs,
				    DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(priv))
		return PTR_ERR(priv);

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(lg_lh500wx1_supplies),
					    lg_lh500wx1_supplies, &priv->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to get supplies\n");

	ret = drm_panel_of_backlight(&priv->panel);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get backlight\n");

	/* keep the panel the bootloader left running until prepare() */
	priv->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(priv->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->reset_gpio),
				     "failed to get reset gpio\n");

	priv->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, priv);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO;

	drm_panel_add(&priv->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&priv->panel);
		return dev_err_probe(dev, ret, "failed to attach to DSI host\n");
	}

	return 0;
}

static void lg_lh500wx1_remove(struct mipi_dsi_device *dsi)
{
	struct lg_lh500wx1 *priv = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&priv->panel);
}

static const struct of_device_id lg_lh500wx1_of_match[] = {
	{ .compatible = "lg,lh500wx1-sd03" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, lg_lh500wx1_of_match);

static struct mipi_dsi_driver lg_lh500wx1_driver = {
	.probe = lg_lh500wx1_probe,
	.remove = lg_lh500wx1_remove,
	.driver = {
		.name = "panel-lg-lh500wx1",
		.of_match_table = lg_lh500wx1_of_match,
	},
};
module_mipi_dsi_driver(lg_lh500wx1_driver);

MODULE_AUTHOR("Alexandre Hamamdjian <azkali.limited@gmail.com>");
MODULE_DESCRIPTION("LG LH500WX1-SD03 DSI panel driver");
MODULE_LICENSE("GPL");
