// SPDX-License-Identifier: GPL-2.0 or MIT
/*
 * Copyright (c) 2025-2026 Francesco Valla <francesco@valla.it>
 */

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/efi-bgrt.h>
#include <linux/firmware.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/iosys-map.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <acpi/actbl1.h>

#include <video/bmp.h>

#include <drm/drm_client.h>
#include <drm/drm_drv.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_mode.h>
#include <drm/drm_plane.h>
#include <drm/drm_print.h>

#include "drm_client_internal.h"
#include "drm_draw_internal.h"
#include "drm_internal.h"

/**
 * DOC: overview
 *
 * This is a simple graphic bootsplash, able to display either a plain color or
 * a static image. It draws once the display driver has registered, and again
 * on every hotplug, on the outputs there are then, until userspace takes the
 * display over; when userspace lets it go, the splash is shown again.
 *
 * It is selected with ``drm_client_lib.active=splash`` or
 * CONFIG_DRM_CLIENT_DEFAULT_SPLASH. A device has a single in-kernel client, so
 * with the splash there is no fbdev emulation: no ``/dev/fb0`` and no
 * framebuffer console.
 *
 * Image sources
 * -------------
 *
 * The image is a BMP with a BITMAPINFOHEADER, or its V4 or V5 extension,
 * 24 bits per pixel and no compression. It comes from the first of these that
 * is present, each built in with its CONFIG_DRM_CLIENT_SPLASH_SRC_* option; if
 * that one then fails to load, only the background is drawn:
 *
 * 1. a node compatible with "boot-logo" under ``/chosen`` in the device tree,
 *    carrying the BMP itself or pointing at a reserved memory region the
 *    bootloader loaded it into, if that region can be mapped (see
 *    Documentation/devicetree/bindings/display/boot-logo.yaml);
 * 2. the EFI BGRT, the image the firmware showed;
 * 3. the BMP named by CONFIG_DRM_CLIENT_SPLASH_BMP_NAME, ``drm_splash.bmp`` by
 *    default, loaded as firmware, for instance built into the kernel with
 *    CONFIG_EXTRA_FIRMWARE.
 *
 * With none of them, only the background is drawn.
 *
 * A reserved memory region keeps its contents across a reset, and may even
 * across a short power cycle, and the kernel cannot tell a stale image from a
 * fresh one: a bootloader that loads no image there disables the node, or
 * removes it.
 *
 * Placement
 * ---------
 *
 * Everything is given as the screen is seen: once turned as its connector
 * needs, for a panel mounted turned (the panel's orientation) or as asked
 * with video=...,rotate=. The plane turns it in hardware when it can, and the
 * splash turns its buffer in software otherwise, as fbdev does with the
 * console. A panel mounted turned is described on the panel, not here.
 *
 * The image is placed at a position in pixels, where -1 centres it on that
 * axis, and an offset is added afterwards; the result is clamped so that the
 * whole image stays on screen. A rotation of 90, 180 or 270 degrees counter
 * clockwise turns the image and not the screen: position and offset stay in
 * the same pixels, and a quarter turn only swaps how much room the image
 * takes up.
 *
 * A device tree image is placed and turned as its node says, and any other
 * image is centred and upright. A BGRT image is the exception to the above: it
 * is drawn at the table offsets on the screen the firmware drew it on,
 * unturned but for the table's orientation bits.
 *
 * Background
 * ----------
 *
 * The rest of the screen is filled with the node's "background-color" for a
 * device tree image, and with CONFIG_DRM_CLIENT_SPLASH_BACKGROUND_COLOR
 * otherwise.
 */

/*
 * Where the image comes from. drm_splash_pick_source() sets the order of
 * preference; NONE is zero, so that a new splash starts without a source.
 */
enum drm_splash_source {
	DRM_SPLASH_SRC_NONE,
	DRM_SPLASH_SRC_DT,
	DRM_SPLASH_SRC_BGRT,
	DRM_SPLASH_SRC_BMP,
};

struct drm_splash_scanout {
	int id;
	/* Modesets scanning this buffer out, by position in the list */
	u32 modesets;
	u32 format;
	unsigned int width;
	unsigned int height;
	/*
	 * What the connector needs turned to be seen upright (panel orientation
	 * and video=...,rotate=), and the part of it the plane does not do in
	 * hardware, which is then done here.
	 */
	unsigned int conn_rot, sw_rot;
	struct drm_client_buffer *buffer;
	bool bg_drawn;
	bool img_drawn;
};

struct drm_splash {
	struct drm_client_dev client;
	u32 preferred_format;

	/* Draws what is missing and shows it, queued when there is news */
	struct work_struct work;

	/*
	 * Serialises the work against hotplug events, which set the scanouts
	 * up again, suspend and resume, and the firmware callback
	 */
	struct mutex lock;
	/* Suspended, and whether the work was held back meanwhile */
	bool suspended, work_skipped;
	/* The source is picked at the first hotplug that finds an output */
	bool source_picked;

	u32 n_scanout;
	struct drm_splash_scanout *scanout;
	/*
	 * The scanouts a hotplug replaced, kept on screen until the work has
	 * committed the new ones, so that the outputs do not go dark meanwhile
	 */
	u32 n_old_scanout;
	struct drm_splash_scanout *old_scanout;

	/* A request was made, and fw_done tells when its callback is over */
	bool fw_requested;
	struct completion fw_done;
	/*
	 * The image is kept for as long as the splash is there, so that an
	 * output plugged in later gets it too
	 */
	const struct firmware *fw;
	void *map_data;
	/* The device tree node, and where in it or in its region the image is */
	struct device_node *dt_np;
	const u8 *dt_data;
	size_t dt_len;

	enum drm_splash_source src;

	/*
	 * Where the image goes, in pixels as the screen is seen: a coordinate
	 * of -1 centres it on that axis, and the offset is added afterwards.
	 * Only the device tree asks for anything but the centre; a BGRT image
	 * goes at the table offsets, on the firmware's screen.
	 */
	s32 pos_x, pos_y;
	s32 off_x, off_y;
	/*
	 * One of DRM_MODE_ROTATE_*: turns the image as it is seen, whichever
	 * way the panel is mounted.
	 */
	unsigned int rotation;
	/* What the BGRT bits ask for: the turn of the firmware's own picture */
	unsigned int bgrt_rot;
	/* RGB888, from the image source or the kernel's default */
	u32 bg_color;
};

static struct drm_splash *client_to_drm_splash(struct drm_client_dev *client)
{
	return container_of_const(client, struct drm_splash, client);
}

static struct drm_splash_scanout *
get_scanout_from_tile_group(struct drm_splash *splash, int id)
{
	int j;

	for (j = 0; j < splash->n_scanout; j++)
		if (splash->scanout[j].id == id)
			return &splash->scanout[j];

	return NULL;
}

static void drm_splash_queue(struct drm_splash *splash)
{
	queue_work(system_power_efficient_wq, &splash->work);
}

#if IS_ENABLED(CONFIG_DRM_CLIENT_SPLASH_SRC_BMP)
static int drm_splash_fw_load(struct drm_splash *splash, const u8 **data,
			      size_t *size)
{
	const struct firmware *fw = splash->fw;

	/* Under the lock, which the firmware callback takes to hand it over */
	if (!fw)
		return -ENOENT;

	*data = fw->data;
	*size = fw->size;

	return 0;
}

static void drm_splash_fw_callback(const struct firmware *fw, void *context)
{
	struct drm_splash *splash = context;
	struct drm_client_dev *client = &splash->client;

	if (!fw || !fw->data) {
		/* The firmware loader has said why already */
		drm_dbg(client->dev, "splash: no firmware\n");
		release_firmware(fw);
		fw = NULL;
	}

	scoped_guard(mutex, &splash->lock)
		splash->fw = fw;

	/* Even without it: a background that failed to draw gets another go */
	drm_splash_queue(splash);

	/* Last: once this is seen, unregister may free the splash */
	complete(&splash->fw_done);
}

static int drm_splash_fw_request_bmp(struct drm_splash *splash)
{
	struct drm_client_dev *client = &splash->client;

	drm_dbg(client->dev, "splash: request %s as firmware\n",
		CONFIG_DRM_CLIENT_SPLASH_BMP_NAME);

	return request_firmware_nowait(THIS_MODULE, FW_ACTION_UEVENT,
				       CONFIG_DRM_CLIENT_SPLASH_BMP_NAME,
				       client->dev->dev, GFP_KERNEL,
				       splash, drm_splash_fw_callback);
}
#else
static int drm_splash_fw_load(struct drm_splash *splash, const u8 **data,
			      size_t *size)
{
	return -EOPNOTSUPP;
}

static int drm_splash_fw_request_bmp(struct drm_splash *splash)
{
	return -EOPNOTSUPP;
}
#endif // CONFIG_DRM_CLIENT_SPLASH_SRC_BMP

#if IS_ENABLED(CONFIG_DRM_CLIENT_SPLASH_SRC_DT)
#define DRM_SPLASH_DT_COMPATIBLE "boot-logo"

/*
 * The boot logo node, if the device tree has a usable one. Only a child of
 * /chosen is considered, not anything compatible anywhere in the tree: the
 * image is configuration handed over by the firmware, not a device.
 */
static struct device_node *drm_splash_dt_node(struct drm_splash *splash)
{
	struct drm_client_dev *client = &splash->client;
	struct device_node *np;
	bool image, region;

	np = of_get_compatible_child(of_chosen, DRM_SPLASH_DT_COMPATIBLE);
	if (!np)
		return NULL;

	if (!of_device_is_available(np))
		goto out_put;

	image = of_property_present(np, "logo-image");
	region = of_property_present(np, "memory-region");
	if (image == region) {
		drm_warn(client->dev,
			 "splash: %pOF needs exactly one of logo-image or memory-region\n",
			 np);
		goto out_put;
	}

	/* Without it the region can never be read: let the other sources go */
	if (region && !IS_ENABLED(CONFIG_OF_RESERVED_MEM)) {
		drm_warn(client->dev,
			 "splash: %pOF needs CONFIG_OF_RESERVED_MEM for memory-region\n",
			 np);
		goto out_put;
	}

	return np;

out_put:
	of_node_put(np);
	return NULL;
}

/* An X and Y pair; anything but two cells from @min to @max is reported */
static void drm_splash_dt_pair(struct drm_splash *splash,
			       struct device_node *np, const char *name,
			       s32 min, s32 max, s32 *x, s32 *y)
{
	u32 val[2];

	if (!of_property_present(np, name))
		return;

	if (of_property_count_u32_elems(np, name) != 2 ||
	    of_property_read_u32_array(np, name, val, 2) ||
	    (s32)val[0] < min || (s32)val[0] > max ||
	    (s32)val[1] < min || (s32)val[1] > max) {
		drm_warn(splash->client.dev, "splash: %pOF: invalid %s\n",
			 np, name);
		return;
	}

	*x = val[0];
	*y = val[1];
}

/* The optional properties of the node, read once */
static void drm_splash_dt_props(struct drm_splash *splash,
				struct device_node *np)
{
	u32 val;

	/* The colour travels with the image; a bad one is reported */
	if (of_property_present(np, "background-color")) {
		if (of_property_count_u32_elems(np, "background-color") != 1 ||
		    of_property_read_u32(np, "background-color", &val) ||
		    val > 0xffffff)
			drm_warn(splash->client.dev, "splash: %pOF: invalid %s\n",
				 np, "background-color");
		else
			splash->bg_color = val;
	}

	drm_splash_dt_pair(splash, np, "logo-position", -1, 65535,
			   &splash->pos_x, &splash->pos_y);
	drm_splash_dt_pair(splash, np, "logo-offset", -65535, 65535,
			   &splash->off_x, &splash->off_y);

	/* Degrees counter clockwise, as for panels, and as DRM counts them */
	if (!of_property_read_u32(np, "rotation", &val)) {
		switch (val) {
		case 0:
			splash->rotation = DRM_MODE_ROTATE_0;
			break;
		case 90:
			splash->rotation = DRM_MODE_ROTATE_90;
			break;
		case 180:
			splash->rotation = DRM_MODE_ROTATE_180;
			break;
		case 270:
			splash->rotation = DRM_MODE_ROTATE_270;
			break;
		default:
			drm_warn(splash->client.dev,
				 "splash: %pOF: unsupported rotation %u\n",
				 np, val);
		}
	}
}

/*
 * Find the image when the source is picked, and keep it for the outputs
 * plugged in later. A node whose image cannot be had leaves the other
 * sources their turn.
 */
static bool drm_splash_dt_open(struct drm_splash *splash)
{
	struct drm_client_dev *client = &splash->client;
	struct device_node *np;
	struct resource res;
	const void *prop;
	int len, ret;

	np = drm_splash_dt_node(splash);
	if (!np)
		return false;

	/*
	 * An image in the node is used in place, with nothing to copy: the
	 * node is held until the image is cleaned up.
	 */
	prop = of_get_property(np, "logo-image", &len);
	if (prop) {
		splash->dt_data = prop;
		splash->dt_len = len;
		goto out_keep;
	}

	/* Otherwise the bootloader loaded it into a reserved region */
	ret = of_reserved_mem_region_to_resource(np, 0, &res);
	if (ret) {
		drm_warn(client->dev, "splash: %pOF: no usable memory-region: %d\n",
			 np, ret);
		goto out_put;
	}

	splash->map_data = memremap(res.start, resource_size(&res),
				    MEMREMAP_WB);
	if (!splash->map_data) {
		drm_warn(client->dev, "splash: failed to map %pR\n", &res);
		goto out_put;
	}

	/* The BMP header, checked against this size, says how much is image */
	splash->dt_data = splash->map_data;
	splash->dt_len = resource_size(&res);

out_keep:
	splash->dt_np = np;
	return true;

out_put:
	of_node_put(np);
	return false;
}

static int drm_splash_dt_load(struct drm_splash *splash, const u8 **data,
			      size_t *size)
{
	*data = splash->dt_data;
	*size = splash->dt_len;
	return 0;
}
#else
static bool drm_splash_dt_open(struct drm_splash *splash)
{
	return false;
}

static void drm_splash_dt_props(struct drm_splash *splash,
				struct device_node *np)
{
}

static int drm_splash_dt_load(struct drm_splash *splash,
			      const u8 **data, size_t *size)
{
	return -EOPNOTSUPP;
}
#endif // CONFIG_DRM_CLIENT_SPLASH_SRC_DT

static bool drm_splash_bgrt_available(struct drm_splash *splash)
{
	struct drm_client_dev *client = &splash->client;

	if (!IS_ENABLED(CONFIG_DRM_CLIENT_SPLASH_SRC_BGRT))
		return false;

	if (!efi_bgrt_has_image()) {
		drm_dbg(client->dev, "splash: no BGRT found\n");
		return false;
	}

	return true;
}

static int drm_splash_bgrt_load(struct drm_splash *splash, const u8 **data,
				size_t *size)
{
	struct drm_client_dev *client = &splash->client;
	phys_addr_t addr = efi_bgrt_image_address();
	size_t len = efi_bgrt_image_size();

	if (!drm_splash_bgrt_available(splash))
		return -ENOENT;

	/* Mapped once, and kept for the outputs plugged in later */
	if (!splash->map_data) {
		drm_dbg(client->dev, "splash: BGRT image is at %pa, size=%zX\n",
			&addr, len);

		splash->map_data = memremap(addr, len, MEMREMAP_WB);
		if (!splash->map_data) {
			drm_warn(client->dev,
				 "splash: failed to map BGRT image memory\n");
			return -ENOMEM;
		}
	}

	*data = splash->map_data;
	*size = len;

	return 0;
}

/*
 * Since ACPI 6.2, bits 1-2 of the BGRT status say that the image is not
 * pre-rotated for a panel mounted turned, and by how much it has to be
 * turned to show upright on it: 0, 90, 180 or 270 degrees, which firmware
 * and userspace (Plymouth) apply counter clockwise, as DRM counts them.
 */
static unsigned int drm_splash_bgrt_rotation(void)
{
	switch ((efi_bgrt_status() & ACPI_BGRT_ORIENTATION_OFFSET) >> 1) {
	case 1:
		return DRM_MODE_ROTATE_90;
	case 2:
		return DRM_MODE_ROTATE_180;
	case 3:
		return DRM_MODE_ROTATE_270;
	default:
		return DRM_MODE_ROTATE_0;
	}
}

static u32 drm_splash_find_usable_format(struct drm_plane *plane,
					 u32 preferred_format)
{
	unsigned int i;

	/* Dumb buffers are linear: the plane must take the format so */
	if (drm_draw_can_convert_from_xrgb8888(preferred_format) &&
	    drm_plane_has_format(plane, preferred_format, DRM_FORMAT_MOD_LINEAR))
		return preferred_format;

	/* Otherwise, find the first format that can be converted from XRGB8888 */
	for (i = 0; i < plane->format_count; i++) {
		u32 format = plane->format_types[i];

		if (drm_draw_can_convert_from_xrgb8888(format) &&
		    drm_plane_has_format(plane, format, DRM_FORMAT_MOD_LINEAR))
			return format;
	}

	return DRM_FORMAT_INVALID;
}

static void drm_splash_fill(struct iosys_map *map, unsigned int dst_pitch,
			    unsigned int height, unsigned int width,
			    const struct drm_format_info *format, u32 color)
{
	switch (drm_format_info_bpp(format, 0)) {
	case 16:
		drm_draw_fill16(map, dst_pitch, height, width, color);
		break;
	case 24:
		drm_draw_fill24(map, dst_pitch, height, width, color);
		break;
	case 32:
		drm_draw_fill32(map, dst_pitch, height, width, color);
		break;
	default:
		WARN_ONCE(1, "Can't fill %p4cc\n", &format->format);
	}
}

static int drm_splash_fill_solid_color(struct drm_client_buffer *buffer,
				       u32 color)
{
	struct drm_client_dev *client = buffer->client;
	struct drm_framebuffer *fb = buffer->fb;
	struct drm_rect r = DRM_RECT_INIT(0, 0, fb->width, fb->height);
	struct iosys_map map;
	int ret;

	ret = drm_client_buffer_vmap_local(buffer, &map);
	if (ret) {
		drm_err(client->dev, "splash: cannot vmap buffer: %d\n", ret);
		return ret;
	}

	drm_splash_fill(&map, fb->pitches[0], drm_rect_height(&r),
			drm_rect_width(&r), fb->format, color);

	drm_client_buffer_vunmap_local(buffer);

	return drm_client_buffer_flush(buffer, &r);
}

#if IS_ENABLED(CONFIG_DRM_CLIENT_SPLASH_BMP_SUPPORT)
/* Two DRM_MODE_ROTATE_* turns, one after the other */
static unsigned int drm_splash_rotate_add(unsigned int a, unsigned int b)
{
	return BIT((ilog2(a) + ilog2(b)) & 3);
}

/*
 * Place the image along one axis of the screen. @pos is the coordinate asked
 * for, or -1 to centre on that axis, and @off is added afterwards. Both may
 * come from the device tree, so the sum is done wide enough not to wrap, and
 * the result keeps the whole image on the screen: the blitters do not clip.
 */
static unsigned int drm_splash_place_axis(s32 pos, s32 off, unsigned int span,
					  unsigned int size)
{
	s64 last = (s64)span - size;
	s64 coord;

	if (last <= 0)
		return 0;

	coord = pos == -1 ? last / 2 : pos;

	return clamp_t(s64, coord + off, 0, last);
}

/*
 * The pixels of a 24 bpp BMP, whose rows go bottom up or top down, into
 * XRGB8888, turned by @rotation, one of DRM_MODE_ROTATE_*, which count
 * counter clockwise. A quarter turn swaps width and height in @dst.
 *
 * Each source pixel is three bytes read on their own, since a BMP row is
 * only padded to four bytes as a whole and the image need not be aligned.
 */
static void drm_splash_bmp_decode(u32 *dst, const u8 *sbuf8, unsigned int spitch,
				  unsigned int width, unsigned int height,
				  bool invert_y, unsigned int rotation)
{
	bool quarter = rotation & (DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_270);
	unsigned int dw = quarter ? height : width;
	unsigned int dh = quarter ? width : height;
	/* A positive BMP height stores the rows bottom up */
	ptrdiff_t down = invert_y ? -(ptrdiff_t)spitch : spitch;
	const u8 *first = sbuf8 + (invert_y ? (height - 1) * spitch : 0);
	const u8 *last = first + (height - 1) * down;
	ptrdiff_t step_x, step_y;
	const u8 *src, *p;
	unsigned int x, y;

	/*
	 * Where the source pixel for the top left of the turned image is, and
	 * how far one step right and one step down in it move in the source
	 */
	switch (rotation) {
	case DRM_MODE_ROTATE_90:
		src = first + 3 * (width - 1);
		step_x = down;
		step_y = -3;
		break;
	case DRM_MODE_ROTATE_180:
		src = last + 3 * (width - 1);
		step_x = -3;
		step_y = -down;
		break;
	case DRM_MODE_ROTATE_270:
		src = last;
		step_x = -down;
		step_y = 3;
		break;
	default:
		src = first;
		step_x = 3;
		step_y = down;
		break;
	}

	for (y = 0; y < dh; y++, src += step_y)
		for (x = 0, p = src; x < dw; x++, p += step_x)
			*dst++ = get_unaligned_le24(p);
}

/* An XRGB8888 image into a buffer of another format, at x0, y0 */
static void drm_splash_blit(struct iosys_map *map, unsigned int dpitch,
			    const struct drm_format_info *format,
			    unsigned int x0, unsigned int y0, const u32 *src,
			    unsigned int width, unsigned int height)
{
	unsigned int bpp = drm_format_info_bpp(format, 0);
	unsigned int x, y, off;
	u32 c;

	for (y = 0; y < height; y++) {
		off = (y0 + y) * dpitch + x0 * bpp / 8;

		switch (bpp) {
		case 16:
			for (x = 0; x < width; x++, off += 2) {
				c = drm_draw_color_from_xrgb8888(*src++, format->format);
				iosys_map_wr(map, off, u16, c);
			}
			break;
		case 24:
			for (x = 0; x < width; x++, off += 3) {
				c = drm_draw_color_from_xrgb8888(*src++, format->format);
				iosys_map_wr(map, off, u8, c & 0xff);
				iosys_map_wr(map, off + 1, u8, (c >> 8) & 0xff);
				iosys_map_wr(map, off + 2, u8, (c >> 16) & 0xff);
			}
			break;
		case 32:
			for (x = 0; x < width; x++, off += 4) {
				c = drm_draw_color_from_xrgb8888(*src++, format->format);
				iosys_map_wr(map, off, u32, c);
			}
			break;
		}
	}
}

static int drm_splash_bmp_to_scanout(struct drm_splash *splash,
				     struct drm_splash_scanout *scanout,
				     const u8 *data, size_t data_len)

{
	struct drm_client_buffer *buffer = scanout->buffer;
	struct drm_client_dev *client = buffer->client;
	struct drm_framebuffer *fb = buffer->fb;
	const struct bmp_file_header *file_header;
	const struct bmp_dib_header *dib_header;
	u32 dib_header_size;
	u16 bmp_id, bmp_bpp, bmp_planes;
	u32 bmp_compression, bmp_pitch;
	s32 bmp_width, bmp_height;
	bool bmp_invert_y;
	u32 bitmap_offset;
	size_t row_len, pixels_len, end;
	bool bgrt = splash->src == DRM_SPLASH_SRC_BGRT;
	unsigned int x_pad, y_pad, img_w, img_h;
	unsigned int frame, rot, vw, vh, x, y, w, h;
	const u8 *image_data;
	bool quarter;
	struct iosys_map map;
	struct drm_rect r;
	u32 *img;
	int ret;

	if (data_len < (sizeof(*file_header) + sizeof(*dib_header))) {
		drm_err(client->dev, "splash: BMP file too short\n");
		return -EINVAL;
	}

	file_header = (const struct bmp_file_header *)data;

	bmp_id = get_unaligned_le16(&file_header->id);
	if (bmp_id != BMP_FILE_MAGIC_ID) {
		drm_err(client->dev, "splash: invalid BMP magic 0x%04X\n", bmp_id);
		return -EINVAL;
	}

	bitmap_offset = get_unaligned_le32(&file_header->bitmap_offset);

	dib_header = (const struct bmp_dib_header *)(data + sizeof(*file_header));

	dib_header_size = get_unaligned_le32(&dib_header->dib_header_size);

	bmp_width = (s32)get_unaligned_le32(&dib_header->width);
	bmp_height = (s32)get_unaligned_le32(&dib_header->height);
	bmp_planes = get_unaligned_le16(&dib_header->planes);
	bmp_bpp = get_unaligned_le16(&dib_header->bpp);
	bmp_compression = get_unaligned_le32(&dib_header->compression);

	/*
	 * Restrict supported format to uncompressed, 24bit RGB888. The V4 and
	 * V5 headers only add fields after these, and bitmap_offset finds the
	 * pixels.
	 */
	if (dib_header_size < 40 || bmp_width <= 0 || bmp_height == 0 ||
	    bmp_height == S32_MIN || bmp_planes != 1 ||
	    bmp_compression != 0 || bmp_bpp != 24) {
		drm_err(client->dev, "splash: invalid BMP format\n");
		return -EINVAL;
	}

	/* A positive height means bottom-to-top scan direction */
	bmp_invert_y = (bmp_height > 0);
	bmp_height = abs(bmp_height);

	/*
	 * Every field comes from the image, which the firmware or the device
	 * tree supplied, so check the arithmetic before trusting the result:
	 * rows are padded to four bytes, and the pixels must end within the
	 * data.
	 */
	if (check_mul_overflow((size_t)bmp_width, (size_t)3, &row_len) ||
	    check_add_overflow(row_len, (size_t)3, &row_len) ||
	    check_mul_overflow(row_len & ~(size_t)3, (size_t)bmp_height,
			       &pixels_len) ||
	    check_add_overflow((size_t)bitmap_offset, pixels_len, &end) ||
	    end > data_len) {
		drm_err(client->dev, "splash: invalid BMP size\n");
		return -EINVAL;
	}
	bmp_pitch = row_len & ~(size_t)3;

	/*
	 * Work as the screen is seen, then move the result into the buffer,
	 * which is turned from what is seen by whatever the connector needs
	 * and the plane does not do. A BGRT image is seen as the firmware drew
	 * it: on the unturned screen, but for the table's own orientation
	 * bits, where its offsets are given and where a logo for a panel
	 * mounted turned comes already turned unless the bits say otherwise.
	 */
	frame = bgrt ? BIT((ilog2(splash->bgrt_rot) + ilog2(scanout->sw_rot) -
			    ilog2(scanout->conn_rot)) & 3) : scanout->sw_rot;
	rot = drm_splash_rotate_add(splash->rotation, frame);
	quarter = frame & (DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_270);
	vw = quarter ? scanout->height : scanout->width;
	vh = quarter ? scanout->width : scanout->height;

	/* The room the image takes up as seen, once turned */
	if (splash->rotation & (DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_270)) {
		w = bmp_height;
		h = bmp_width;
	} else {
		w = bmp_width;
		h = bmp_height;
	}

	if (w > vw || h > vh) {
		drm_err(client->dev, "splash: BMP image is too big for the screen\n");
		return -EINVAL;
	}

	/* A BGRT image goes where the table says, on the firmware's screen */
	if (bgrt) {
		unsigned int xo = efi_bgrt_image_offset_x();
		unsigned int yo = efi_bgrt_image_offset_y();

		if (xo > vw - w || yo > vh - h) {
			drm_err(client->dev, "splash: BGRT image would overflow\n");
			return -EINVAL;
		}

#ifdef CONFIG_X86
		/*
		 * BGRT sanity check, taken from efifb.c:
		 *
		 * Some firmware on x86 uses a non-native resolution for the
		 * display if it has shown some text messages, while the BGRT
		 * still describes the image for the native resolution. If
		 * that image still fits, it ends up very close to the right
		 * edge of the display, looking quite bad.
		 */

		if (xo != (vw - w) / 2) {
			drm_err(client->dev, "splash: BGRT sanity check failed\n");
			return -EINVAL;
		}
#endif

		x = xo;
		y = yo;
	} else {
		x = drm_splash_place_axis(splash->pos_x, splash->off_x, vw, w);
		y = drm_splash_place_axis(splash->pos_y, splash->off_y, vh, h);
	}

	/* Into the buffer: turn the rectangle as the buffer is turned */
	switch (frame) {
	case DRM_MODE_ROTATE_90:
		x_pad = y;
		y_pad = vw - x - w;
		break;
	case DRM_MODE_ROTATE_180:
		x_pad = vw - x - w;
		y_pad = vh - y - h;
		break;
	case DRM_MODE_ROTATE_270:
		x_pad = vh - y - h;
		y_pad = x;
		break;
	default:
		x_pad = x;
		y_pad = y;
		break;
	}
	img_w = quarter ? h : w;
	img_h = quarter ? w : h;

	image_data = data + bitmap_offset;

	/* First the image turned in XRGB8888, then into the buffer's format */
	img = kvmalloc_array(bmp_width, bmp_height * sizeof(*img), GFP_KERNEL);
	if (!img)
		return -ENOMEM;
	drm_splash_bmp_decode(img, image_data, bmp_pitch, bmp_width, bmp_height,
			      bmp_invert_y, rot);

	ret = drm_client_buffer_vmap_local(buffer, &map);
	if (ret) {
		drm_err(client->dev, "splash: cannot vmap buffer: %d\n", ret);
		kvfree(img);
		return ret;
	}

	r = DRM_RECT_INIT(x_pad, y_pad, img_w, img_h);
	drm_splash_blit(&map, fb->pitches[0], fb->format, x_pad, y_pad, img,
			img_w, img_h);

	kvfree(img);
	drm_client_buffer_vunmap_local(buffer);

	return drm_client_buffer_flush(buffer, &r);
}
#else
static int drm_splash_bmp_to_scanout(struct drm_splash *splash,
				     struct drm_splash_scanout *scanout,
				     const u8 *data, size_t data_len)
{
	return -EOPNOTSUPP;
}
#endif

static int drm_splash_image_load(struct drm_splash *splash, const u8 **img_data,
				 size_t *img_data_len)
{
	switch (splash->src) {
	case DRM_SPLASH_SRC_DT:
		return drm_splash_dt_load(splash, img_data, img_data_len);
	case DRM_SPLASH_SRC_BGRT:
		return drm_splash_bgrt_load(splash, img_data, img_data_len);
	case DRM_SPLASH_SRC_BMP:
		return drm_splash_fw_load(splash, img_data, img_data_len);
	case DRM_SPLASH_SRC_NONE:
		break;
	}

	return -ENOENT;
}

/*
 * Pick the one source the image will come from. A device tree node is only
 * there if someone put it there for this board, so it goes first; the BGRT
 * is whatever the firmware shows, and the BMP loaded as firmware is the
 * fallback. With none of them, only the background colour is drawn.
 */
static enum drm_splash_source drm_splash_pick_source(struct drm_splash *splash)
{
	/* Unless the source says otherwise, the kernel's default colour */
	splash->bg_color = CONFIG_DRM_CLIENT_SPLASH_BACKGROUND_COLOR;

	if (drm_splash_dt_open(splash)) {
		drm_splash_dt_props(splash, splash->dt_np);
		return DRM_SPLASH_SRC_DT;
	}

	if (drm_splash_bgrt_available(splash)) {
		splash->bgrt_rot = drm_splash_bgrt_rotation();
		return DRM_SPLASH_SRC_BGRT;
	}

	if (IS_ENABLED(CONFIG_DRM_CLIENT_SPLASH_SRC_BMP))
		return DRM_SPLASH_SRC_BMP;

	return DRM_SPLASH_SRC_NONE;
}

/* At unregister, once nothing else can use the image */
static void drm_splash_image_cleanup(struct drm_splash *splash)
{
	memunmap(splash->map_data);
	splash->map_data = NULL;
	of_node_put(splash->dt_np);
	splash->dt_np = NULL;
	release_firmware(splash->fw);
	splash->fw = NULL;
}

/* Delete the buffers of an array of scanouts, and the array */
static void drm_splash_delete_scanouts(struct drm_splash_scanout **scanout,
				       u32 *n_scanout)
{
	unsigned int i;

	for (i = 0; i < *n_scanout; i++)
		drm_client_buffer_delete((*scanout)[i].buffer);

	kfree(*scanout);
	*scanout = NULL;
	*n_scanout = 0;
}

static void drm_splash_work(struct work_struct *work)
{
	struct drm_splash *splash = container_of(work, struct drm_splash, work);
	struct drm_client_dev *client = &splash->client;
	const u8 *img_data = NULL;
	size_t img_data_len = 0;
	bool img_loaded;
	unsigned int i;
	int ret;

	guard(mutex)(&splash->lock);

	/*
	 * Not while the device sleeps, not even drawing, which flushes the
	 * buffers to the hardware: resume queues the work again
	 */
	if (splash->suspended) {
		splash->work_skipped = true;
		return;
	}

	if (!splash->n_scanout)
		return;

	/* A BMP loaded as firmware may not be there yet: its callback requeues */
	img_loaded = !drm_splash_image_load(splash, &img_data, &img_data_len);

	for (i = 0; i < splash->n_scanout; i++) {
		struct drm_splash_scanout *scanout = &splash->scanout[i];

		/* Its outputs are off: init_client could not create it */
		if (!scanout->buffer)
			continue;

		if (!scanout->bg_drawn) {
			u32 color = drm_draw_color_from_xrgb8888(splash->bg_color,
								 scanout->format);

			/* Only success marks it done: a later pass retries */
			ret = drm_splash_fill_solid_color(scanout->buffer, color);
			scanout->bg_drawn = !ret;
			/* The fill covers the image too */
			scanout->img_drawn = false;
		}

		if (img_loaded && !scanout->img_drawn) {
			/* A failure leaves the background alone */
			ret = drm_splash_bmp_to_scanout(splash, scanout, img_data,
							img_data_len);
			scanout->img_drawn = !ret;
		}
	}

	/*
	 * With another master, the display is not the splash's to show; the
	 * buffers stay drawn for when restore hands it back.
	 */
	ret = drm_client_modeset_commit(client);
	if (ret) {
		/* What a hotplug replaced is still on screen: it stays */
		drm_dbg(client->dev, "splash: commit: %d\n", ret);
		return;
	}

	/* Whatever a hotplug replaced is no longer on screen */
	drm_splash_delete_scanouts(&splash->old_scanout, &splash->n_old_scanout);
}

/* No mode and no connectors: a commit switches the output off */
static void drm_splash_modeset_off(struct drm_device *dev,
				   struct drm_mode_set *modeset)
{
	unsigned int k;

	for (k = 0; k < modeset->num_connectors; k++) {
		drm_connector_put(modeset->connectors[k]);
		modeset->connectors[k] = NULL;
	}
	modeset->num_connectors = 0;
	drm_mode_destroy(dev, modeset->mode);
	modeset->mode = NULL;
	modeset->fb = NULL;
}

/*
 * What the connector needs turned to be seen upright, and the part of it
 * left for the splash to do. As fbdev: only an atomic commit turns the
 * plane, and a reflection, which is not drawn here, means no turn at all.
 */
static void drm_splash_rotation(struct drm_client_dev *client,
				struct drm_mode_set *modeset,
				unsigned int *conn_rot, unsigned int *sw_rot)
{
	unsigned int rot = DRM_MODE_ROTATE_0;
	bool hw = drm_client_rotation(modeset, &rot) &&
		  drm_drv_uses_atomic_modeset(client->dev);

	if (!hw && (rot & ~DRM_MODE_ROTATE_MASK))
		rot = DRM_MODE_ROTATE_0;

	*conn_rot = rot & DRM_MODE_ROTATE_MASK;
	*sw_rot = hw ? DRM_MODE_ROTATE_0 : *conn_rot;
}

static int drm_splash_init_client(struct drm_splash *splash)
{
	struct drm_client_dev *client = &splash->client;
	struct drm_mode_set *modeset;
	unsigned int conn_rot, sw_rot;
	unsigned int fb_count = 0;
	unsigned int i, k;
	int err = -ENODEV;

	if (drm_client_modeset_probe(client, 0, 0))
		return -EIO;

	mutex_lock(&client->modeset_mutex);

	/*
	 * Collect one scanout per usable modeset, or per tile group. Each
	 * scanout records the modesets it feeds by their position in the
	 * list, so that the second pass below can find them again whatever
	 * was skipped in between.
	 */
	i = 0;
	drm_client_for_each_modeset(modeset, client) {
		struct drm_splash_scanout *tmp;
		struct drm_splash_scanout *scanout;
		unsigned int idx = i++;
		u32 format;
		int id = -1;

		if (WARN_ON_ONCE(idx >= 32))
			break;

		/* Skip modesets without a mode */
		if (!modeset->mode)
			continue;

		if (modeset->connectors[0]->has_tile) {
			struct drm_splash_scanout *tiled;
			int new_id = modeset->connectors[0]->tile_group->id;

			/*
			 * Tiled modesets contribute to a single framebuffer,
			 * which reaches the far edge of the last tile, whatever
			 * order the tiles come in.
			 */
			tiled = get_scanout_from_tile_group(splash, new_id);
			if (tiled) {
				/* Left off unless its plane takes the group's format */
				if (!drm_plane_has_format(modeset->crtc->primary,
							  tiled->format,
							  DRM_FORMAT_MOD_LINEAR)) {
					drm_warn(client->dev,
						 "splash: tile plane can't take %p4cc\n",
						 &tiled->format);
					continue;
				}
				tiled->width = max(tiled->width, modeset->x +
						   modeset->mode->hdisplay);
				tiled->height = max(tiled->height, modeset->y +
						    modeset->mode->vdisplay);
				tiled->modesets |= BIT(idx);

				/*
				 * One buffer cannot suit tiles that need different
				 * turns: as fbdev, turn none of them in software
				 */
				drm_splash_rotation(client, modeset, &conn_rot, &sw_rot);
				if (conn_rot != tiled->conn_rot || sw_rot != tiled->sw_rot) {
					tiled->conn_rot = DRM_MODE_ROTATE_0;
					tiled->sw_rot = DRM_MODE_ROTATE_0;
				}
				continue;
			}

			/* New tile group, save its ID for later */
			id = new_id;
		}

		format = drm_splash_find_usable_format(modeset->crtc->primary,
						       splash->preferred_format);
		if (format == DRM_FORMAT_INVALID) {
			drm_warn(client->dev,
				 "splash: can't find a usable format for modeset\n");
			continue;
		}

		tmp = krealloc(splash->scanout,
			       (splash->n_scanout + 1) * sizeof(*splash->scanout),
			       GFP_KERNEL);
		if (!tmp) {
			drm_warn(client->dev,
				 "splash: can't reallocate the scanout array\n");
			break;
		}

		splash->scanout = tmp;
		scanout = &splash->scanout[splash->n_scanout];
		splash->n_scanout++;

		memset(scanout, 0, sizeof(*scanout));
		scanout->id = id;
		scanout->modesets = BIT(idx);
		scanout->format = format;
		scanout->width = modeset->x + modeset->mode->hdisplay;
		scanout->height = modeset->y + modeset->mode->vdisplay;
		drm_splash_rotation(client, modeset, &scanout->conn_rot,
				    &scanout->sw_rot);
		drm_dbg(client->dev, "splash: scanout %u: connector turned %u, here %u\n",
			splash->n_scanout - 1, 90 * ilog2(scanout->conn_rot),
			90 * ilog2(scanout->sw_rot));
	}

	/* Now that the sizes are known, allocate one buffer per scanout */
	for (k = 0; k < splash->n_scanout; k++) {
		struct drm_splash_scanout *scanout = &splash->scanout[k];
		struct drm_client_buffer *buffer;

		buffer = drm_client_buffer_create_dumb(client, scanout->width,
						       scanout->height,
						       scanout->format);
		if (IS_ERR(buffer)) {
			err = PTR_ERR(buffer);
			drm_warn(client->dev,
				 "splash: can't create dumb buffer %d %d %p4cc: %pe\n",
				 scanout->width, scanout->height, &scanout->format,
				 buffer);
			continue;
		}

		drm_dbg(client->dev, "splash: created dumb buffer %d %d %p4cc\n",
			scanout->width, scanout->height, &scanout->format);

		scanout->buffer = buffer;
		fb_count++;
	}

	/*
	 * And point every modeset at the buffer of its scanout. One left
	 * without, whatever the reason, is switched off: a mode without a
	 * framebuffer fails the commit, and with it every other output.
	 * Never the old one: a probe without connectors leaves it there.
	 */
	i = 0;
	drm_client_for_each_modeset(modeset, client) {
		unsigned int idx = i++;

		modeset->fb = NULL;
		for (k = 0; idx < 32 && k < splash->n_scanout; k++) {
			struct drm_splash_scanout *scanout = &splash->scanout[k];

			if (scanout->buffer && (scanout->modesets & BIT(idx))) {
				modeset->fb = scanout->buffer->fb;
				break;
			}
		}

		if (!modeset->fb)
			drm_splash_modeset_off(client->dev, modeset);
	}

	mutex_unlock(&client->modeset_mutex);

	/* No scanout at all is not an error; scanouts without buffers are */
	return fb_count ? 0 : err;
}

static void drm_splash_free_scanout(struct drm_client_dev *client)
{
	struct drm_splash *splash = client_to_drm_splash(client);
	struct drm_mode_set *modeset;

	/*
	 * The modesets must not point at the framebuffers freed below, nor
	 * keep a mode without one, which would fail every later commit
	 */
	mutex_lock(&client->modeset_mutex);
	drm_client_for_each_modeset(modeset, client)
		drm_splash_modeset_off(client->dev, modeset);
	mutex_unlock(&client->modeset_mutex);

	drm_splash_delete_scanouts(&splash->scanout, &splash->n_scanout);
}

static int drm_splash_client_hotplug(struct drm_client_dev *client)
{
	struct drm_splash *splash = client_to_drm_splash(client);
	int ret;

	guard(mutex)(&splash->lock);

	/*
	 * Every hotplug starts over, with the outputs there are now. The
	 * scanouts on screen stay there until the work or restore has
	 * committed the new ones; with some still waiting for that, the
	 * current ones were never committed and can go.
	 */
	if (splash->old_scanout) {
		drm_splash_free_scanout(client);
	} else {
		splash->old_scanout = splash->scanout;
		splash->n_old_scanout = splash->n_scanout;
		splash->scanout = NULL;
		splash->n_scanout = 0;
	}

	ret = drm_splash_init_client(splash);
	if (ret) {
		/*
		 * It may have set up scanouts before failing to get buffers.
		 * Those on screen stay there, for the next hotplug to replace.
		 */
		drm_splash_free_scanout(client);
		if (ret == -ENODEV)
			drm_dbg(client->dev, "splash: no usable modeset\n");
		else
			drm_err(client->dev,
				"splash: failed to init client: %d\n", ret);

		/* An error would stop the hotplug events: let the next one retry */
		return 0;
	}

	if (!splash->source_picked) {
		splash->source_picked = true;
		splash->src = drm_splash_pick_source(splash);

		/* The BMP loaded as firmware is the only source that arrives later */
		if (splash->src == DRM_SPLASH_SRC_BMP) {
			ret = drm_splash_fw_request_bmp(splash);
			splash->fw_requested = !ret;
			if (ret)
				drm_err(client->dev,
					"splash: failed to kick image load: %d\n", ret);
		}
	}

	drm_splash_queue(splash);

	return 0;
}

/* An output without a buffer has no mode either: the commit switches it off */
static int drm_splash_client_restore(struct drm_client_dev *client, bool force)
{
	struct drm_splash *splash = client_to_drm_splash(client);
	int ret;

	guard(mutex)(&splash->lock);

	/* Not while the device sleeps: resume runs the work, which commits */
	if (splash->suspended) {
		splash->work_skipped = true;
		return 0;
	}

	if (force)
		ret = drm_client_modeset_commit_locked(client);
	else
		ret = drm_client_modeset_commit(client);

	/* Whatever a hotplug replaced is no longer on screen */
	if (!ret)
		drm_splash_delete_scanouts(&splash->old_scanout,
					   &splash->n_old_scanout);

	return ret;
}

static void drm_splash_client_unregister(struct drm_client_dev *client)
{
	struct drm_splash *splash = client_to_drm_splash(client);

	/*
	 * A firmware request cannot be cancelled, and its callback uses the
	 * splash and queues the work: let it finish first. It is usually over
	 * already; at worst this waits for the firmware fallback timeout.
	 */
	if (splash->fw_requested)
		wait_for_completion(&splash->fw_done);

	/* Hotplug events no longer come, so nothing queues the work again */
	cancel_work_sync(&splash->work);
	drm_splash_free_scanout(client);
	drm_splash_delete_scanouts(&splash->old_scanout, &splash->n_old_scanout);
	drm_splash_image_cleanup(splash);
	mutex_destroy(&splash->lock);

	/* Last: it ends up in drm_splash_client_free(), which frees splash */
	drm_client_release(client);
}

static void drm_splash_client_free(struct drm_client_dev *client)
{
	struct drm_splash *splash = client_to_drm_splash(client);
	struct drm_device *dev = client->dev;

	kfree(splash);

	drm_dbg(dev, "Freed drm splash\n");
}

static int drm_splash_client_suspend(struct drm_client_dev *client)
{
	struct drm_splash *splash = client_to_drm_splash(client);

	guard(mutex)(&splash->lock);
	splash->suspended = true;

	return 0;
}

static int drm_splash_client_resume(struct drm_client_dev *client)
{
	struct drm_splash *splash = client_to_drm_splash(client);

	guard(mutex)(&splash->lock);
	splash->suspended = false;
	if (splash->work_skipped) {
		splash->work_skipped = false;
		drm_splash_queue(splash);
	}

	return 0;
}

static const struct drm_client_funcs drm_splash_client_funcs = {
	.owner		= THIS_MODULE,
	.hotplug	= drm_splash_client_hotplug,
	.restore	= drm_splash_client_restore,
	.unregister	= drm_splash_client_unregister,
	.free		= drm_splash_client_free,
	.suspend	= drm_splash_client_suspend,
	.resume		= drm_splash_client_resume,
};

/**
 * drm_splash_register() - Register a drm device to drm_splash
 * @dev: the drm device to register.
 * @format: drm device preferred format.
 */
void drm_splash_register(struct drm_device *dev,
			 const struct drm_format_info *format)
{
	struct drm_splash *splash;

	splash = kzalloc_obj(*splash);
	if (!splash)
		goto err_warn;

	INIT_WORK(&splash->work, drm_splash_work);
	mutex_init(&splash->lock);
	init_completion(&splash->fw_done);

	/* Centred and upright unless the image source asks otherwise */
	splash->pos_x = -1;
	splash->pos_y = -1;
	splash->rotation = DRM_MODE_ROTATE_0;

	if (format && format->num_planes == 1) {
		splash->preferred_format = format->format;
	} else {
		unsigned int mode = dev->mode_config.preferred_depth;

		/* As fbdev: 32 bits per pixel, unless the driver wants fewer */
		if (!mode || mode == 24)
			mode = 32;
		splash->preferred_format =
			drm_driver_color_mode_format(dev, mode);
	}

	if (drm_client_init(dev, &splash->client, "drm_splash",
			    &drm_splash_client_funcs))
		goto err_free;

	drm_client_register(&splash->client);
	drm_dbg(dev, "Registered with drm splash\n");

	return;

err_free:
	mutex_destroy(&splash->lock);
	kfree(splash);
err_warn:
	drm_warn(dev, "Failed to register with drm splash\n");
}
