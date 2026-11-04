// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2026 Ho Jie Feng <hjf3108@gmail.com>
 */

#include <asm/byteorder.h>
#include <linux/align.h>
#include <linux/completion.h>
#include <linux/container_of.h>
#include <linux/dma-direction.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/highmem.h>
#include <linux/iosys-map.h>
#include <linux/jiffies.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include <drm/drm_drv.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_rect.h>

#include "ms91xx.h"

static void ms91xx_request_timeout(struct timer_list *t)
{
	struct ms91xx_usb_request *request = timer_container_of(request, t, timer);

	usb_sg_cancel(&request->sgr);
}

static void ms91xx_request_work(struct work_struct *work)
{
	struct ms91xx_usb_request *request =
		container_of(work, struct ms91xx_usb_request, work);
	struct ms91xx_device *ms91xx = request->ms91xx;
	struct usb_device *usbdev = interface_to_usbdev(ms91xx->intf);
	struct usb_sg_request *sgr = &request->sgr;
	struct sg_table *transfer_sgt = &request->transfer_sgt;
	int idx, ret;

	if (!drm_dev_enter(&ms91xx->drm, &idx)) {
		ret = -ENODEV;
		goto complete;
	}

	ret = usb_sg_init(sgr, usbdev, ms91xx->bulk_pipe, 0, transfer_sgt->sgl,
			  transfer_sgt->nents, request->transfer_len,
			  GFP_KERNEL);
	if (ret)
		goto dev_exit;

	mod_timer(&request->timer, jiffies + msecs_to_jiffies(5000));
	usb_sg_wait(sgr);

	if (!timer_delete_sync(&request->timer))
		ret = -ETIMEDOUT;
	else if (sgr->status < 0)
		ret = sgr->status;
	else if (sgr->bytes != request->transfer_len)
		ret = -EIO;

dev_exit:
	drm_dev_exit(idx);
complete:
	if (ret < 0 && ret != -ENODEV)
		drm_err_ratelimited(&ms91xx->drm,
				    "failed to send framebuffer: %d\n", ret);
	complete(&request->done);
}

void ms91xx_free_request(struct ms91xx_usb_request *request)
{
	if (!request->transfer_buffer)
		return;

	timer_shutdown_sync(&request->timer);
	sg_free_table(&request->transfer_sgt);
	vfree(request->transfer_buffer);
	request->transfer_buffer = NULL;
}

int ms91xx_init_request(struct ms91xx_device *ms91xx,
			struct ms91xx_usb_request *request, size_t len)
{
	int ret;
	unsigned int i, num_pages;
	void *data;
	struct page **pages;
	void *ptr;

	data = vmalloc_32(len);
	if (!data)
		return -ENOMEM;

	num_pages = DIV_ROUND_UP(len, PAGE_SIZE);
	pages = kmalloc_array(num_pages, sizeof(struct page *), GFP_KERNEL);
	if (!pages) {
		ret = -ENOMEM;
		goto err_vfree;
	}

	for (i = 0, ptr = data; i < num_pages; i++, ptr += PAGE_SIZE)
		pages[i] = vmalloc_to_page(ptr);
	ret = sg_alloc_table_from_pages(&request->transfer_sgt, pages,
					num_pages, 0, len, GFP_KERNEL);
	kfree(pages);
	if (ret)
		goto err_vfree;

	request->transfer_buffer = data;
	request->ms91xx = ms91xx;

	init_completion(&request->done);
	complete(&request->done);
	timer_setup(&request->timer, ms91xx_request_timeout, 0);
	INIT_WORK(&request->work, ms91xx_request_work);
	return 0;

err_vfree:
	vfree(data);
	return ret;
}

static const u8 ms91xx_end_of_buffer[] = { 0xff, 0xc0, 0x00, 0x00,
				    0x00, 0x00, 0x00, 0x00 };

static void ms91xx_fb_xrgb8888_to_yuv422(void *dst,
					 const struct iosys_map *src,
					 struct drm_framebuffer *fb,
					 const struct drm_rect *rect,
					 struct drm_format_conv_state *fmtcnv_state)
{
	struct ms91xx_frame_update_header *header = dst;
	struct iosys_map dst_map;
	u32 position, dimensions;
	int x, y1, width;

	y1 = rect->y1;
	x = rect->x1;
	width = drm_rect_width(rect);

	header->marker = cpu_to_be16(0xff00);
	position = ((x & 0xfff) << 12) | (y1 & 0xfff);
	dimensions = ((width & 0xfff) << 12) |
		     (drm_rect_height(rect) & 0xfff);
	put_unaligned_be24(position, header->position);
	put_unaligned_be24(dimensions, header->dimensions);
	dst += sizeof(*header);

	iosys_map_set_vaddr(&dst_map, dst);
	drm_fb_xrgb8888_to_uyvy(&dst_map, NULL, src, fb, rect, fmtcnv_state);
	dst += width * drm_rect_height(rect) * 2;

	memcpy(dst, ms91xx_end_of_buffer, sizeof(ms91xx_end_of_buffer));
}

int ms91xx_fb_send_rect(struct drm_framebuffer *fb, const struct iosys_map *map,
			struct drm_format_conv_state *fmtcnv_state,
			struct drm_rect *rect)
{
	int ret = 0, idx;
	struct ms91xx_device *ms91xx = to_ms91xx(fb->dev);
	struct drm_device *drm = &ms91xx->drm;
	struct ms91xx_usb_request *current_request;
	int x, width;

	/* UYVY stores pixels in pairs. Expand damage to a complete pair. */
	x = rect->x1;
	width = ALIGN(min_t(int, rect->x2, fb->width) - x, 2);
	if (x + width > fb->width)
		width -= 2;
	rect->x2 = x + width;
	rect->y2 = min_t(unsigned int, rect->y2, fb->height);
	current_request = &ms91xx->requests[ms91xx->current_request];

	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;

	/* Transfer buffer still in use, drop this frame. */
	if (!wait_for_completion_timeout(&current_request->done,
					 msecs_to_jiffies(10))) {
		ret = -ETIMEDOUT;
		goto dev_exit;
	}

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret < 0)
		goto request_complete;

	ms91xx_fb_xrgb8888_to_yuv422(current_request->transfer_buffer,
				     map, fb, rect, fmtcnv_state);
	current_request->transfer_len =
		width * 2 * drm_rect_height(rect) + MS91XX_FRAME_OVERHEAD;
	flush_kernel_vmap_range(current_request->transfer_buffer,
				current_request->transfer_len);

	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);

	queue_work(ms91xx->workqueue, &current_request->work);
	ms91xx->current_request = 1 - ms91xx->current_request;
	goto dev_exit;

request_complete:
	complete(&current_request->done);
dev_exit:
	drm_dev_exit(idx);
	return ret;
}
