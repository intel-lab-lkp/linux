// SPDX-License-Identifier: GPL-2.0-only
/*
 * DRM driver for e-paper panels on the Solomon SSD2677 controller
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/spi/spi.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modes.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#define SSD2677_PSR		0x00
#define SSD2677_POF		0x02
#define SSD2677_PON		0x04
#define SSD2677_BTST		0x06
#define SSD2677_DSLP		0x07
#define SSD2677_DTM		0x10
#define SSD2677_DRF		0x12
#define SSD2677_PLL		0x30
#define SSD2677_CDI		0x50
#define SSD2677_TRES		0x61
#define SSD2677_GSST		0x65
#define SSD2677_PTL		0x83
#define SSD2677_LUT_SEL		0xa5
#define SSD2677_CCSET		0xe0
#define SSD2677_TSSET		0xe6

/* Good Display GDEH0576T81 */
#define SSD2677_SOURCES		920
#define SSD2677_GATES		680
#define SSD2677_PIXELS		(SSD2677_SOURCES * SSD2677_GATES)

struct ssd2677 {
	struct drm_device drm;
	struct drm_plane plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct drm_display_mode mode;

	struct spi_device *spi;
	struct gpio_desc *reset;
	struct gpio_desc *dc;
	struct gpio_desc *busy;
	unsigned int rotation;

	/* pixels (0 black, 1 white), [gate][source] */
	u8 *cur;	/* on the panel */
	u8 *next;	/* to be shown */
	u8 *gray;	/* the damaged area as 8-bit grey */
	u8 *buf;	/* commands and their parameters */
	u8 *tx;		/* pixel data */
	bool valid;	/* cur matches the panel */
};

static struct ssd2677 *to_ssd2677(struct drm_device *drm)
{
	return container_of(drm, struct ssd2677, drm);
}

static int ssd2677_wait(struct ssd2677 *ssd, const char *what,
			unsigned int timeout_ms)
{
	int busy, ret;

	/* BUSY_N only goes low a moment after the command */
	ret = read_poll_timeout(gpiod_get_value_cansleep, busy, busy <= 0,
				1000, timeout_ms * 1000, true, ssd->busy);
	if (ret || busy < 0)
		drm_err(&ssd->drm, "%s: busy timeout\n", what);
	return ret ?: busy;
}

static int ssd2677_write(struct ssd2677 *ssd, u8 cmd, const u8 *data,
			 size_t len)
{
	int ret;

	ssd->buf[0] = cmd;
	gpiod_set_value_cansleep(ssd->dc, 0);
	ret = spi_write(ssd->spi, ssd->buf, 1);
	if (ret || !len)
		return ret;

	if (data != ssd->tx) {
		memcpy(ssd->buf, data, len);
		data = ssd->buf;
	}
	gpiod_set_value_cansleep(ssd->dc, 1);
	return spi_write(ssd->spi, data, len);
}

#define ssd2677_cmd(ssd, cmd, ...) ({					\
	static const u8 d[] = { __VA_ARGS__ };				\
	ssd2677_write(ssd, cmd, d, sizeof(d));				\
})

/* also the only way out of deep sleep */
static int ssd2677_reset(struct ssd2677 *ssd)
{
	gpiod_set_value_cansleep(ssd->reset, 1);
	msleep(20);
	gpiod_set_value_cansleep(ssd->reset, 0);
	msleep(20);
	return ssd2677_wait(ssd, "reset", 1000);
}

static int ssd2677_init(struct ssd2677 *ssd)
{
	return ssd2677_reset(ssd) ?:
	       ssd2677_cmd(ssd, SSD2677_PSR, 0x27, 0x0e) ?:
	       ssd2677_cmd(ssd, SSD2677_BTST, 0x0f, 0x8b, 0x9c, 0xc1) ?:
	       ssd2677_cmd(ssd, 0xe7, 0xc1) ?:
	       ssd2677_cmd(ssd, SSD2677_PLL, 0x08) ?:
	       ssd2677_cmd(ssd, SSD2677_TRES, SSD2677_SOURCES >> 8,
			   SSD2677_SOURCES & 0xff, SSD2677_GATES >> 8,
			   SSD2677_GATES & 0xff) ?:
	       ssd2677_cmd(ssd, 0x62, 0x98, 0x98, 0x98, 0x75, 0xca, 0xb2,
			   0x98, 0x7e) ?:
	       ssd2677_cmd(ssd, SSD2677_GSST, 0x00, 0x00, 0x00, 0x00) ?:
	       ssd2677_cmd(ssd, 0xe9, 0x01) ?:
	       /* waveform selected by TSSET */
	       ssd2677_cmd(ssd, SSD2677_CCSET, 0x02);
}

/* panel position of framebuffer pixel (x, y) */
static void ssd2677_map(struct ssd2677 *ssd, unsigned int x, unsigned int y,
			unsigned int *s, unsigned int *g)
{
	switch (ssd->rotation) {
	case 0:
		*s = x;
		*g = y;
		break;
	case 90:
		*s = y;
		*g = SSD2677_GATES - 1 - x;
		break;
	case 180:
		*s = SSD2677_SOURCES - 1 - x;
		*g = SSD2677_GATES - 1 - y;
		break;
	default:
		*s = SSD2677_SOURCES - 1 - y;
		*g = x;
		break;
	}
}

/*
 * Update the panel area [s1, s2) x [g1, g2) from cur to next with the fast
 * differential waveform (2 bits per pixel: old, new). When the panel content
 * is unknown, the whole panel is updated with the slower 4-grey waveform,
 * which also clears the ghosting left by differential updates.
 */
static void ssd2677_update(struct ssd2677 *ssd, unsigned int s1,
			   unsigned int s2, unsigned int g1, unsigned int g2)
{
	bool full = !ssd->valid;
	unsigned int s, g, n = 0;
	u8 cdi, temp;
	int ret;

	/* until the update has completed */
	ssd->valid = false;

	for (g = g1; g < g2; g++) {
		const u8 *o = &ssd->cur[g * SSD2677_SOURCES];
		const u8 *v = &ssd->next[g * SSD2677_SOURCES];

		for (s = s1; s < s2; s += 4, n++) {
			u8 b = 0;
			int i;

			for (i = 0; i < 4; i++)
				b = b << 2 | (full ? v[s + i] * 3
						   : o[s + i] << 1 | v[s + i]);
			ssd->tx[n] = b;
		}
	}

	/*
	 * The waveforms are selected by a temperature value: 1Ah (26 degC) for
	 * the differential one and F1h for the 4-grey one, both for a panel at
	 * room temperature. With the internal sensor instead, differential
	 * updates after a 4-grey one can keep the 4-grey waveform.
	 */
	cdi = full ? 0x77 : 0x97;
	temp = full ? 0xf1 : 0x1a;
	ret = ssd2677_write(ssd, SSD2677_CDI, &cdi, 1) ?:
	      ssd2677_write(ssd, SSD2677_TSSET, &temp, 1) ?:
	      ssd2677_cmd(ssd, SSD2677_LUT_SEL) ?:
	      ssd2677_wait(ssd, "mode", 2000);
	if (!ret && !full) {
		u8 win[] = {
			s1 >> 8, s1 & 0xff, (s2 - 1) >> 8, (s2 - 1) & 0xff,
			g1 >> 8, g1 & 0xff, (g2 - 1) >> 8, (g2 - 1) & 0xff,
			0x01,
		};

		ret = ssd2677_write(ssd, SSD2677_PTL, win, sizeof(win));
	}
	ret = ret ?: ssd2677_write(ssd, SSD2677_DTM, ssd->tx, n) ?:
	      ssd2677_cmd(ssd, SSD2677_DRF, 0x00) ?:
	      ssd2677_wait(ssd, "refresh", 10000);
	if (ret)
		return;

	for (g = g1; g < g2; g++)
		memcpy(&ssd->cur[g * SSD2677_SOURCES + s1],
		       &ssd->next[g * SSD2677_SOURCES + s1], s2 - s1);
	ssd->valid = true;
}

static void ssd2677_fb_dirty(struct ssd2677 *ssd, struct drm_framebuffer *fb,
			     const struct iosys_map *vmap, struct drm_rect *rect,
			     struct drm_format_conv_state *fmtcnv)
{
	unsigned int w = drm_rect_width(rect), x, y, s, g, s1, s2, g1, g2;
	unsigned int pitch = w;
	struct iosys_map dst;
	int ret;

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret)
		return;
	iosys_map_set_vaddr(&dst, ssd->gray);
	drm_fb_xrgb8888_to_gray8(&dst, &pitch, vmap, fb, rect, fmtcnv);
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);

	for (y = rect->y1; y < rect->y2; y++) {
		const u8 *src = &ssd->gray[(y - rect->y1) * pitch];

		for (x = rect->x1; x < rect->x2; x++) {
			ssd2677_map(ssd, x, y, &s, &g);
			ssd->next[g * SSD2677_SOURCES + s] = src[x - rect->x1] >> 7;
		}
	}

	if (!ssd->valid) {
		ssd2677_update(ssd, 0, SSD2677_SOURCES, 0, SSD2677_GATES);
		return;
	}

	/* the panel window of two opposite corners */
	ssd2677_map(ssd, rect->x1, rect->y1, &s1, &g1);
	ssd2677_map(ssd, rect->x2 - 1, rect->y2 - 1, &s2, &g2);
	if (s1 > s2)
		swap(s1, s2);
	if (g1 > g2)
		swap(g1, g2);

	/* the window starts and ends on whole bytes of the source data */
	ssd2677_update(ssd, round_down(s1, 8), round_up(s2 + 1, 8), g1, g2 + 1);
}

static int ssd2677_plane_atomic_check(struct drm_plane *plane,
				      struct drm_atomic_commit *state)
{
	struct drm_plane_state *plane_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state = NULL;

	if (plane_state->crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state,
							   plane_state->crtc);

	return drm_atomic_helper_check_plane_state(plane_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING,
						   false, false);
}

static void ssd2677_plane_atomic_update(struct drm_plane *plane,
					struct drm_atomic_commit *state)
{
	struct drm_plane_state *old_state =
		drm_atomic_get_old_plane_state(state, plane);
	struct drm_plane_state *plane_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow =
		to_drm_shadow_plane_state(plane_state);
	struct ssd2677 *ssd = to_ssd2677(plane->dev);
	struct drm_rect rect;
	int idx;

	if (!plane_state->fb || !plane_state->visible)
		return;

	if (!drm_dev_enter(&ssd->drm, &idx))
		return;

	if (drm_atomic_helper_damage_merged(old_state, plane_state, &rect))
		ssd2677_fb_dirty(ssd, plane_state->fb, shadow->data, &rect,
				 &shadow->fmtcnv_state);

	drm_dev_exit(idx);
}

static const struct drm_plane_helper_funcs ssd2677_plane_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = ssd2677_plane_atomic_check,
	.atomic_update = ssd2677_plane_atomic_update,
};

static const struct drm_plane_funcs ssd2677_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
};

static enum drm_mode_status ssd2677_mode_valid(struct drm_crtc *crtc,
					       const struct drm_display_mode *mode)
{
	struct ssd2677 *ssd = to_ssd2677(crtc->dev);

	return drm_crtc_helper_mode_valid_fixed(crtc, mode, &ssd->mode);
}

static int ssd2677_crtc_atomic_check(struct drm_crtc *crtc,
				     struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);

	if (!crtc_state->enable)
		return 0;

	return drm_atomic_helper_check_crtc_primary_plane(crtc_state);
}

static void ssd2677_crtc_atomic_enable(struct drm_crtc *crtc,
				       struct drm_atomic_commit *state)
{
	struct ssd2677 *ssd = to_ssd2677(crtc->dev);
	int idx;

	if (!drm_dev_enter(&ssd->drm, &idx))
		return;

	if (!ssd2677_init(ssd) && !ssd2677_cmd(ssd, SSD2677_PON))
		ssd2677_wait(ssd, "power on", 10000);
	/* start with a full update */
	ssd->valid = false;

	drm_dev_exit(idx);
}

static void ssd2677_crtc_atomic_disable(struct drm_crtc *crtc,
					struct drm_atomic_commit *state)
{
	struct ssd2677 *ssd = to_ssd2677(crtc->dev);
	int idx;

	if (!drm_dev_enter(&ssd->drm, &idx))
		return;

	if (!ssd2677_cmd(ssd, SSD2677_POF, 0x00) &&
	    !ssd2677_wait(ssd, "power off", 1000))
		ssd2677_cmd(ssd, SSD2677_DSLP, 0xa5);

	drm_dev_exit(idx);
}

static const struct drm_crtc_helper_funcs ssd2677_crtc_helper_funcs = {
	.mode_valid = ssd2677_mode_valid,
	.atomic_check = ssd2677_crtc_atomic_check,
	.atomic_enable = ssd2677_crtc_atomic_enable,
	.atomic_disable = ssd2677_crtc_atomic_disable,
};

static const struct drm_crtc_funcs ssd2677_crtc_funcs = {
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.destroy = drm_crtc_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
};

static const struct drm_encoder_funcs ssd2677_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static int ssd2677_get_modes(struct drm_connector *connector)
{
	struct ssd2677 *ssd = to_ssd2677(connector->dev);

	return drm_connector_helper_get_modes_fixed(connector, &ssd->mode);
}

static const struct drm_connector_helper_funcs ssd2677_connector_helper_funcs = {
	.get_modes = ssd2677_get_modes,
};

static const struct drm_connector_funcs ssd2677_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_create_state = drm_atomic_helper_connector_create_state,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs ssd2677_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

/* wake the controller up before the plane update */
static const struct drm_mode_config_helper_funcs ssd2677_mode_config_helper_funcs = {
	.atomic_commit_tail = drm_atomic_helper_commit_tail_rpm,
};

DEFINE_DRM_GEM_FOPS(ssd2677_fops);

static const struct drm_driver ssd2677_drm_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &ssd2677_fops,
	.name = "ssd2677",
	.desc = "Solomon SSD2677 e-paper",
	.major = 1,
	.minor = 0,
	DRM_GEM_SHMEM_DRIVER_OPS,
	DRM_FBDEV_SHMEM_DRIVER_OPS,
};

static const u32 ssd2677_formats[] = { DRM_FORMAT_XRGB8888 };

static int ssd2677_probe(struct spi_device *spi)
{
	const struct drm_display_mode landscape = {
		DRM_SIMPLE_MODE(SSD2677_SOURCES, SSD2677_GATES, 118, 87)
	};
	struct device *dev = &spi->dev;
	struct drm_device *drm;
	struct ssd2677 *ssd;
	int ret;

	ssd = devm_drm_dev_alloc(dev, &ssd2677_drm_driver, struct ssd2677, drm);
	if (IS_ERR(ssd))
		return PTR_ERR(ssd);
	drm = &ssd->drm;
	ssd->spi = spi;
	spi_set_drvdata(spi, ssd);

	ssd->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ssd->reset))
		return PTR_ERR(ssd->reset);
	ssd->dc = devm_gpiod_get(dev, "dc", GPIOD_OUT_LOW);
	if (IS_ERR(ssd->dc))
		return PTR_ERR(ssd->dc);
	ssd->busy = devm_gpiod_get(dev, "busy", GPIOD_IN);
	if (IS_ERR(ssd->busy))
		return PTR_ERR(ssd->busy);

	ssd->buf = drmm_kmalloc(drm, 16, GFP_KERNEL);
	if (!ssd->buf)
		return -ENOMEM;

	/* check that the controller responds, then leave it asleep */
	ret = ssd2677_reset(ssd) ?: ssd2677_cmd(ssd, SSD2677_DSLP, 0xa5);
	if (ret)
		return dev_err_probe(dev, ret, "no response from the controller\n");

	device_property_read_u32(dev, "rotation", &ssd->rotation);
	ssd->mode = landscape;
	if (ssd->rotation == 90 || ssd->rotation == 270) {
		swap(ssd->mode.hdisplay, ssd->mode.vdisplay);
		swap(ssd->mode.hsync_start, ssd->mode.vsync_start);
		swap(ssd->mode.hsync_end, ssd->mode.vsync_end);
		swap(ssd->mode.htotal, ssd->mode.vtotal);
		swap(ssd->mode.width_mm, ssd->mode.height_mm);
	}

	ssd->cur = drmm_kmalloc(drm, SSD2677_PIXELS, GFP_KERNEL);
	ssd->next = drmm_kmalloc(drm, SSD2677_PIXELS, GFP_KERNEL);
	ssd->gray = drmm_kmalloc(drm, SSD2677_PIXELS, GFP_KERNEL);
	ssd->tx = drmm_kmalloc(drm, SSD2677_PIXELS / 4, GFP_KERNEL);
	if (!ssd->cur || !ssd->next || !ssd->gray || !ssd->tx)
		return -ENOMEM;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.funcs = &ssd2677_mode_config_funcs;
	drm->mode_config.helper_private = &ssd2677_mode_config_helper_funcs;
	drm->mode_config.min_width = ssd->mode.hdisplay;
	drm->mode_config.max_width = ssd->mode.hdisplay;
	drm->mode_config.min_height = ssd->mode.vdisplay;
	drm->mode_config.max_height = ssd->mode.vdisplay;

	ret = drm_universal_plane_init(drm, &ssd->plane, 0, &ssd2677_plane_funcs,
				       ssd2677_formats,
				       ARRAY_SIZE(ssd2677_formats), NULL,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&ssd->plane, &ssd2677_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(&ssd->plane);

	ret = drm_crtc_init_with_planes(drm, &ssd->crtc, &ssd->plane, NULL,
					&ssd2677_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&ssd->crtc, &ssd2677_crtc_helper_funcs);

	ret = drm_encoder_init(drm, &ssd->encoder, &ssd2677_encoder_funcs,
			       DRM_MODE_ENCODER_NONE, NULL);
	if (ret)
		return ret;
	ssd->encoder.possible_crtcs = drm_crtc_mask(&ssd->crtc);

	ret = drm_connector_init(drm, &ssd->connector, &ssd2677_connector_funcs,
				 DRM_MODE_CONNECTOR_SPI);
	if (ret)
		return ret;
	drm_connector_helper_add(&ssd->connector,
				 &ssd2677_connector_helper_funcs);
	drm_connector_attach_encoder(&ssd->connector, &ssd->encoder);

	ret = drm_mode_config_create_initial_state(drm);
	if (ret)
		return ret;

	ret = drm_dev_register(drm, 0);
	if (ret)
		return ret;

	drm_client_setup(drm, NULL);

	return 0;
}

static void ssd2677_remove(struct spi_device *spi)
{
	struct ssd2677 *ssd = spi_get_drvdata(spi);

	drm_dev_unplug(&ssd->drm);
	drm_atomic_helper_shutdown(&ssd->drm);
}

static void ssd2677_shutdown(struct spi_device *spi)
{
	struct ssd2677 *ssd = spi_get_drvdata(spi);

	drm_atomic_helper_shutdown(&ssd->drm);
}

static const struct of_device_id ssd2677_of_match[] = {
	{ .compatible = "gooddisplay,gdeh0576t81" },
	{ }
};
MODULE_DEVICE_TABLE(of, ssd2677_of_match);

static const struct spi_device_id ssd2677_spi_id[] = {
	{ "gdeh0576t81" },
	{ }
};
MODULE_DEVICE_TABLE(spi, ssd2677_spi_id);

static struct spi_driver ssd2677_spi_driver = {
	.driver = {
		.name = "ssd2677",
		.of_match_table = ssd2677_of_match,
	},
	.id_table = ssd2677_spi_id,
	.probe = ssd2677_probe,
	.remove = ssd2677_remove,
	.shutdown = ssd2677_shutdown,
};
module_spi_driver(ssd2677_spi_driver);

MODULE_DESCRIPTION("DRM driver for Solomon SSD2677 e-paper panels");
MODULE_LICENSE("GPL");
