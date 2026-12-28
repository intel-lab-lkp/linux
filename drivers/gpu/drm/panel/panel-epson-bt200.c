// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/backlight.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>

#include <linux/spi/spi.h>

#include <drm/drm_connector.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#define BT200_POWER_REG 0xa
#define BT200_POWER_OFF 0
#define BT200_POWER_ON 1

#define NVMEM_DISPLAY_INIT_LEN 256

static const struct drm_display_mode default_mode = {
	/*
	 * Vendor kernel uses 41600 together with a larger
	 * HFP value in omap_video_timings. 36800
	 * justifies the vendor TC358762 PLL setting with an input colck
	 * of 19.2 Mhz.
	 */
	.clock			= 36800,	/* kHz */
	.hdisplay		= 960,
	/*
	 * 33 in mentioned in the vendor kernel as HFP and the TC358762
	 * is configured accordingly, 176 is passed in omap_video_timings
	 * randomly missing lines are seen with
	 * - clock = 41600 HFP = 33 both in TC358762 config and display mode
	 * - clock = 41600 HFP = 176 both in TC368762 config and display mode
	 *
	 * Stable picture was seen with
	 * - clock = 41600 HFP = 33 in TC358762 config and 176 in display mode
	 * - clock = 41600 HFP = 33 both in TC358762 config and display mode
	 *   and TC358762 PLL setting adjusted
	 * - clock = 36800 HFP = 33 bath in TC358762 config and display mode
	 *   and vendor TC358762 PLL setting
	 */
	.hsync_start		= 960 + 33,
	.hsync_end		= 960 + 33 + 20,
	.htotal			= 960 + 33 + 20 + 86,
	.vdisplay		= 540,
	.vsync_start		= 540 + 9,
	.vsync_end		= 540 + 9 + 3,
	.vtotal			= 540 + 9 + 3 + 12,
	.flags			= 0,
};

struct bt200_panel {
	struct drm_panel panel;
	struct spi_device *spi;
	u8 *nvmem_display_init;
};

static int bt200_panel_write(struct bt200_panel *ctx, u8 addr, u8 data)
{
	u8 val[2];

	val[0] = addr;
	val[1] = data;

	return spi_write(ctx->spi, val, sizeof(val));
}

static int bt200_panel_write_block(struct bt200_panel *ctx, u8 start, const u8 *data, u8 len)
{
	int r;

	for (u8 i = 0; i < len; i++) {
		r = bt200_panel_write(ctx, start + i, data[i]);
		if (r)
			return r;
	}

	return 0;
}

static inline struct bt200_panel *panel_to_bt200(struct drm_panel *panel)
{
	return container_of(panel, struct bt200_panel, panel);
}

static int bt200_disable(struct drm_panel *panel)
{
	struct bt200_panel *ctx = panel_to_bt200(panel);

	bt200_panel_write(ctx, BT200_POWER_REG, BT200_POWER_OFF);
	return 0;
}

static int bt200_unprepare(struct drm_panel *panel)
{
	return 0;
}

/* found this table in vendor kernel */
static const struct {
	u8 addr;
	u8 data;
} lcddr_init[] = {
	{0x01, 0x00}, {0x02, 0x00}, {0x03, 0x00}, {0x05, 0x01},
	{0x07, 0x00}, {BT200_POWER_REG, BT200_POWER_OFF},
	{0x10, 0x03}, {0x11, 0x44},
	{0x12, 0x44}, {0x13, 0x55}, {0x14, 0x03}, {0x15, 0x00},
	{0x16, 0x2A}, {0x17, 0x20}, {0x18, 0x00}, {0x19, 0x10},
	{0x1A, 0x12}, {0x1B, 0x0E}, {0x1C, 0x0F}, {0x1D, 0x10},
	{0x1E, 0x0F}, {0x1F, 0x1B}, {0x20, 0x0F}, {0x21, 0x00},
	{0x22, 0x00}, {0x23, 0x00}, {0x24, 0x00}, {0x28, 0x14},
	{0x29, 0x19}, {0x2A, 0x17}, {0x2B, 0x2B}, {0x2C, 0x99},
	{0x2D, 0x13}, {0x2E, 0x2A}, {0x30, 0x0B}, {0x31, 0x00},
	{0x32, 0x00}, {0x33, 0x01}, {0x34, 0x00}, {0x35, 0x0B},
	{0x36, 0x04}, {0x37, 0x21}, {0x38, 0x00}, {0x39, 0x46},
	{0x3A, 0x01}, {0x3B, 0x06}, {0x3C, 0x03}, {0x3D, 0x00},
	{0x3E, 0x06}, {0x3F, 0x04}, {0x40, 0x00}, {0x41, 0x0D},
	{0x42, 0x00}, {0x43, 0x2E}, {0x45, 0x08}, {0x46, 0x00},
	{0x47, 0x01}, {0x48, 0x00}, {0x49, 0x00}, {0x4A, 0x0B},
	{0x4B, 0x38}, {0x4C, 0x03}, {0x4D, 0x04}, {0x50, 0x0F},
	{0x51, 0x04}, {0x52, 0x01}, {0x53, 0x0E}, {0x54, 0x11},
	{0x55, 0x9F}, {0x56, 0x36}, {0x57, 0x00}, {0x58, 0x68},
	{0x59, 0x01}, {0x5A, 0xE0}, {0x5B, 0x00}, {0x5C, 0x00},
	{0x5D, 0x10}, {0x5E, 0x36}, {0x5F, 0x36}, {0x60, 0x00},
	{0x61, 0x04}, {0x62, 0x12}, {0x63, 0x00}, {0x64, 0x80},
	{0x65, 0x00}, {0x66, 0x80}, {0x67, 0x1C}, {0x68, 0x00},
	{0x69, 0x00}, {0x6A, 0x00}, {0x6B, 0x00}, {0x6C, 0x00},
	{0xF1, 0x00}, {0xF2, 0x00}, {0xF3, 0x00}
};

/* these look like some correction tables (R, G, B) */
static const u8 calib70[] = {
	0x00, 0x55, 0x44, 0x33, 0x22, 0x33, 0x22, 0x22,
	0x33, 0x22, 0x44, 0x55, 0x00
};

static const u8 calib80[] = {
	0x00, 0x66, 0x22, 0x33, 0x22, 0x33, 0x22, 0x22,
	0x33, 0x44, 0x44, 0x44, 0x00
};

static const u8 calib90[] = {
	0x00, 0x77, 0x66, 0x33, 0x11, 0x33, 0x22, 0x22,
	0x44, 0x44, 0x33, 0x44, 0x00
};

static const u8 caliba0[] = {
	0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88,
	0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88,
	0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88,
	0x88, 0x88, 0x88, 0xa6, 0x88, 0x88, 0x88, 0x88,
	0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88,
	0x88, 0x88
};

/* another set of correction, with a curve going high -> low -> high */
static const u8 calibd0[] = {
	0x36, 0x26, 0x21, 0x1f, 0x17, 0x15, 0x13, 0x10,
	0x08, 0x08, 0x18, 0x1d, 0x1f, 0x27, 0x29, 0x2b,
	0x2e, 0x36
};

static int init_lcd(struct bt200_panel *ctx)
{
	int r;

	r = spi_setup(ctx->spi);
	if (r < 0)
		return r;

	if (ctx->nvmem_display_init) {
		for (u16 i = 0; i < NVMEM_DISPLAY_INIT_LEN; i++) {
			if (ctx->nvmem_display_init[i] == 0xff)
				continue;

			r = bt200_panel_write(ctx, i, ctx->nvmem_display_init[i]);
			if (r) {
				dev_err(ctx->panel.dev,
					"failed to write initial config: %d\n", r);
				return r;
			}
		}
		return 0;
	}

	for (int i = 0; i < ARRAY_SIZE(lcddr_init); ++i) {
		r = bt200_panel_write(ctx, (u16)lcddr_init[i].addr,
				      lcddr_init[i].data);
		if (r) {
			dev_err(ctx->panel.dev, "failed to write initial config (write) %d\n", i);
			return r;
		}
	}

	r = bt200_panel_write_block(ctx, 0x70, calib70, sizeof(calib70));
	if (r)
		return r;

	r = bt200_panel_write_block(ctx, 0x80, calib80, sizeof(calib80));
	if (r)
		return r;

	r = bt200_panel_write_block(ctx, 0x90, calib90, sizeof(calib90));
	if (r)
		return r;

	r = bt200_panel_write_block(ctx, 0xa0, caliba0, sizeof(caliba0));
	if (r)
		return r;

	return bt200_panel_write_block(ctx, 0xd0, calibd0, sizeof(calibd0));
}

static int bt200_prepare(struct drm_panel *panel)
{
	int r;
	struct bt200_panel *ctx = panel_to_bt200(panel);

	r = init_lcd(ctx);
	if (r)
		return r;

	msleep(50);
	return 0;
}

static int bt200_enable(struct drm_panel *panel)
{
	struct bt200_panel *ctx = panel_to_bt200(panel);

	return bt200_panel_write(ctx, BT200_POWER_REG, BT200_POWER_ON);
}

static int bt200_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &default_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, mode);

	return 1;
}

static const struct drm_panel_funcs bt200_panel_funcs = {
	.disable = bt200_disable,
	.unprepare = bt200_unprepare,
	.prepare = bt200_prepare,
	.enable = bt200_enable,
	.get_modes = bt200_get_modes,
};

static void bt200_free_nvmem(void *data)
{
	kfree(data);
}

static u8 *get_nvmem_data(struct device *dev, struct nvmem_cell *cell)
{
	u8 *data;
	size_t len;
	bool found_data;

	data = nvmem_cell_read(cell, &len);
	if (IS_ERR(data))
		return NULL;

	if (len != NVMEM_DISPLAY_INIT_LEN) {
		kfree(data);
		return NULL;
	}

	for (size_t i = 0; i < len; i++)
		if (data[i] != 0xff)
			found_data = true;

	if (!found_data) {
		kfree(data);
		return NULL;
	}

	devm_add_action_or_reset(dev, bt200_free_nvmem, data);
	return data;
}

static int bt200_probe(struct spi_device *spi)
{
	struct bt200_panel *ctx;
	struct nvmem_cell *cell;
	int ret;

	ctx = devm_drm_panel_alloc(&spi->dev, struct bt200_panel, panel,
				   &bt200_panel_funcs, DRM_MODE_CONNECTOR_DPI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	cell = nvmem_cell_get(&spi->dev, NULL);
	if (IS_ERR(cell)) {
		if (PTR_ERR(cell) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
	} else {
		ctx->nvmem_display_init = get_nvmem_data(&spi->dev, cell);
		if (ctx->nvmem_display_init)
			dev_info(&spi->dev, "using EEPROM values for display init\n");
		else
			dev_info(&spi->dev, "using default values for display init\n");

		nvmem_cell_put(cell);
	}

	spi_set_drvdata(spi, ctx);
	ctx->spi = spi;
	ctx->panel.prepare_prev_first = true;

	spi->bits_per_word = 8;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(&spi->dev, ret, "failed to get backlight\n");

	drm_panel_add(&ctx->panel);
	return 0;
}

static void bt200_remove(struct spi_device *dsi)
{
	struct bt200_panel *ctx = spi_get_drvdata(dsi);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id bt200_of_match[] = {
	{ .compatible = "epson,panel-bt200", },
	{ }
};

MODULE_DEVICE_TABLE(of, bt200_of_match);

static const struct spi_device_id bt200_ids[] = {
	{ "panel-bt200" },
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(spi, bt200_ids);

static struct spi_driver bt200_driver = {
	.probe = bt200_probe,
	.remove = bt200_remove,
	.id_table = bt200_ids,
	.driver = {
		.name = "panel-bt200",
		.of_match_table = bt200_of_match,
	},
};

module_spi_driver(bt200_driver);

MODULE_AUTHOR("Andreas Kemnade <andreas@kemnade.info>");
MODULE_DESCRIPTION("bt200 panel driver");
MODULE_LICENSE("GPL");
