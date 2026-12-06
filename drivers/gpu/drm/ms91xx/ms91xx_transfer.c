// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2026 Ho Jie Feng <hjf3108@gmail.com>
 */

#include <asm/byteorder.h>
#include <linux/align.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/dma-direction.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/iosys-map.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/usb.h>

#include <drm/drm_drv.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_rect.h>

#include "ms91xx.h"

#define MS91XX_BULK_TIMEOUT_MS	5000

static void ms91xx_reset(struct ms91xx_device *ms91xx, int error)
{
	if (atomic_xchg(&ms91xx->needs_reset, 1))
		return;

	drm_err(&ms91xx->drm, "USB transfer failed: %d, resetting adapter\n",
		error);
	usb_queue_reset_device(ms91xx->intf);
}

static void ms91xx_urb_complete(struct urb *urb)
{
	struct ms91xx_transfer *transfer = urb->context;

	switch (urb->status) {
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
		break;
	case 0:
		if (urb->actual_length == urb->transfer_buffer_length)
			break;
		fallthrough;
	default:
		ms91xx_reset(transfer->ms91xx, urb->status ?: -EIO);
		break;
	}

	complete(&transfer->done);
}

static struct ms91xx_transfer *
ms91xx_get_next_urb(struct ms91xx_device *ms91xx)
{
	struct ms91xx_transfer *transfer =
		&ms91xx->transfers[ms91xx->next_transfer];

	if (atomic_read(&ms91xx->needs_reset))
		return ERR_PTR(-EIO);

	if (!wait_for_completion_timeout(&transfer->done,
					 msecs_to_jiffies(MS91XX_BULK_TIMEOUT_MS))) {
		ms91xx_reset(ms91xx, -ETIMEDOUT);
		return ERR_PTR(-ETIMEDOUT);
	}

	if (atomic_read(&ms91xx->needs_reset)) {
		complete(&transfer->done);
		return ERR_PTR(-EIO);
	}

	ms91xx->next_transfer =
		(ms91xx->next_transfer + 1) % MS91XX_NUM_URBS;

	return transfer;
}

static int ms91xx_submit_urb(struct ms91xx_transfer *transfer, size_t len)
{
	int ret;

	transfer->urb->transfer_buffer_length = len;
	ret = usb_submit_urb(transfer->urb, GFP_KERNEL);
	if (ret) {
		ms91xx_reset(transfer->ms91xx, ret);
		complete(&transfer->done);
	}

	return ret;
}

void ms91xx_stop_io(struct ms91xx_device *ms91xx)
{
	unsigned int i;

	for (i = 0; i < MS91XX_NUM_URBS; i++)
		usb_kill_urb(ms91xx->transfers[i].urb);
}

void ms91xx_free_urbs(struct ms91xx_device *ms91xx)
{
	unsigned int i;

	for (i = 0; i < MS91XX_NUM_URBS; i++) {
		usb_kill_urb(ms91xx->transfers[i].urb);
		usb_free_urb(ms91xx->transfers[i].urb);
		ms91xx->transfers[i].urb = NULL;
	}
}

int ms91xx_alloc_urbs(struct ms91xx_device *ms91xx)
{
	struct usb_device *udev = interface_to_usbdev(ms91xx->intf);
	struct ms91xx_transfer *transfer;
	struct urb *urb;
	void *buf;
	unsigned int i;

	ms91xx->next_transfer = 0;
	atomic_set(&ms91xx->needs_reset, 0);

	for (i = 0; i < MS91XX_NUM_URBS; i++) {
		transfer = &ms91xx->transfers[i];
		transfer->ms91xx = ms91xx;
		init_completion(&transfer->done);
		complete(&transfer->done);

		urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!urb)
			goto err_free_urbs;
		transfer->urb = urb;

		buf = kmalloc(MS91XX_URB_BUF_SIZE, GFP_KERNEL);
		if (!buf)
			goto err_free_urbs;

		usb_fill_bulk_urb(urb, udev, ms91xx->bulk_pipe, buf,
				  MS91XX_URB_BUF_SIZE, ms91xx_urb_complete,
				  transfer);
		urb->transfer_flags |= URB_FREE_BUFFER;
	}

	return 0;

err_free_urbs:
	ms91xx_free_urbs(ms91xx);
	return -ENOMEM;
}

static const u8 ms91xx_end_of_buffer[] = { 0xff, 0xc0, 0x00, 0x00,
				    0x00, 0x00, 0x00, 0x00 };

static void ms91xx_fb_xrgb8888_to_yuv422(void *dst,
					 const struct iosys_map *src,
					 struct drm_framebuffer *fb,
					 const struct drm_rect *rect,
					 struct drm_format_conv_state *fmtcnv_state)
{
	struct iosys_map dst_map;

	iosys_map_set_vaddr(&dst_map, dst);
	drm_fb_xrgb8888_to_uyvy(&dst_map, NULL, src, fb, rect, fmtcnv_state);
}

int ms91xx_fb_send_rect(struct drm_framebuffer *fb, const struct iosys_map *map,
			struct drm_format_conv_state *fmtcnv_state,
			const struct drm_rect *rect, const struct drm_rect *src)
{
	struct ms91xx_device *ms91xx = to_ms91xx(fb->dev);
	struct ms91xx_frame_update_header *header;
	struct ms91xx_transfer *transfer;
	struct drm_rect clip;
	struct iosys_map fb_map;
	size_t len;
	u32 position, dimensions;
	unsigned int width, row_len;
	int idx, ret, x1, x2, height, y, lines;

	/* UYVY stores pixels in pairs. Expand damage to a complete pair. */
	x1 = ALIGN_DOWN(rect->x1 - src->x1, 2);
	x2 = ALIGN(rect->x2 - src->x1, 2);
	width = x2 - x1;
	height = drm_rect_height(rect);
	row_len = width * 2;

	if (!drm_dev_enter(&ms91xx->drm, &idx))
		return -ENODEV;

	if (!drm_format_conv_state_reserve(fmtcnv_state, width * sizeof(u32),
					   GFP_KERNEL)) {
		ret = -ENOMEM;
		goto dev_exit;
	}

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret)
		goto dev_exit;

	transfer = ms91xx_get_next_urb(ms91xx);
	if (IS_ERR(transfer)) {
		ret = PTR_ERR(transfer);
		goto end_cpu_access;
	}

	header = transfer->urb->transfer_buffer;
	header->marker = cpu_to_be16(0xff00);
	position = (x1 << 12) | (rect->y1 - src->y1);
	dimensions = ((width & 0xfff) << 12) | (height & 0xfff);
	put_unaligned_be24(position, header->position);
	put_unaligned_be24(dimensions, header->dimensions);
	len = sizeof(*header);

	fb_map = IOSYS_MAP_INIT_OFFSET(map, rect->y1 * fb->pitches[0] +
				     src->x1 * sizeof(u32));
	drm_rect_init(&clip, x1, 0, width, height);
	for (y = 0; y < height; y += lines) {
		lines = min_t(int, height - y, (MS91XX_URB_BUF_SIZE - len) / row_len);
		clip.y1 = y;
		clip.y2 = y + lines;
		ms91xx_fb_xrgb8888_to_yuv422(transfer->urb->transfer_buffer + len,
					     &fb_map, fb, &clip, fmtcnv_state);
		len += lines * row_len;

		ret = ms91xx_submit_urb(transfer, len);
		if (ret)
			goto end_cpu_access;
		transfer = ms91xx_get_next_urb(ms91xx);
		if (IS_ERR(transfer)) {
			ret = PTR_ERR(transfer);
			goto end_cpu_access;
		}
		len = 0;
	}

	memcpy(transfer->urb->transfer_buffer, ms91xx_end_of_buffer,
	       sizeof(ms91xx_end_of_buffer));
	ret = ms91xx_submit_urb(transfer, sizeof(ms91xx_end_of_buffer));

end_cpu_access:
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
dev_exit:
	drm_dev_exit(idx);
	return ret;
}
