// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 MediaTek Inc.
 *
 *
 */

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/types.h>

#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-core.h>
#include <media/videobuf2-dma-contig.h>

#include "mtk_aie.h"

static const struct mtk_aie_variant *mtk_aie_get_variant(struct device *dev);

static struct clk_bulk_data aie_clks[] = {
	{ .id = "img-ipe" },
	{ .id = "ipe-fdvt" },
	{ .id = "ipe-smi-larb12" },
	{ .id = "ipe-top" },
};

#ifdef CONFIG_DEBUG_FS
#define AIE_DUMP_BUFFER_SIZE (1 * 1024 * 1024)
#define AIE_DEBUG_RAW_DATA_SIZE (1 * 640 * 480)
static unsigned char srcrawdata[AIE_DEBUG_RAW_DATA_SIZE];
static unsigned char dstrawdata[AIE_DEBUG_RAW_DATA_SIZE];
static struct debugfs_blob_wrapper srcdata, dstdata;
#endif

#define V4L2_CID_MTK_AIE_MAX 2

static const struct v4l2_pix_format_mplane mtk_aie_img_fmts[] = {
	{
		.pixelformat = V4L2_PIX_FMT_NV16M,
		.num_planes = 2,
	},
	{
		.pixelformat = V4L2_PIX_FMT_NV61M,
		.num_planes = 2,
	},
	{
		.pixelformat = V4L2_PIX_FMT_YUYV,
		.num_planes = 1,
	},
	{
		.pixelformat = V4L2_PIX_FMT_YVYU,
		.num_planes = 1,
	},
	{
		.pixelformat = V4L2_PIX_FMT_UYVY,
		.num_planes = 1,
	},
	{
		.pixelformat = V4L2_PIX_FMT_VYUY,
		.num_planes = 1,
	},
	{
		.pixelformat = V4L2_PIX_FMT_GREY,
		.num_planes = 1,
	},
	{
		.pixelformat = V4L2_PIX_FMT_NV12M,
		.num_planes = 2,
	},
	{
		.pixelformat = V4L2_PIX_FMT_NV12,
		.num_planes = 1,
	},
};

#define NUM_FORMATS ARRAY_SIZE(mtk_aie_img_fmts)

static inline struct mtk_aie_ctx *fh_to_ctx(struct v4l2_fh *fh)
{
	return container_of(fh, struct mtk_aie_ctx, fh);
}

static int mtk_aie_fill_init_param(struct mtk_aie_dev *fd,
				   struct v4l2_mtk_aie_init *user_init,
				   struct v4l2_ctrl_handler *hdl)
{
	struct v4l2_ctrl *ctrl;

	ctrl = v4l2_ctrl_find(hdl, V4L2_CID_MTK_AIE_INIT);
	if (!ctrl) {
		dev_err(fd->dev, "NO V4L2_CID_MTK_AIE_INIT!\n");
		return -EINVAL;
	}

	v4l2_ctrl_lock(ctrl);
	memcpy(user_init, ctrl->p_cur.p_u32, sizeof(*user_init));
	v4l2_ctrl_unlock(ctrl);
	dev_dbg(fd->dev, "init param: pyramid %ux%u, feature threshold %d\n",
		user_init->pyramid_width, user_init->pyramid_height,
		user_init->feature_threshold);

	return 0;
}

static int mtk_aie_hw_enable(struct mtk_aie_dev *fd)
{
	struct mtk_aie_ctx *ctx = fd->ctx;
	struct v4l2_mtk_aie_init user_init;
	int ret = -EINVAL;

	memset(&user_init, 0, sizeof(user_init));

	/* initial value */
	ret = mtk_aie_fill_init_param(fd, &user_init, &ctx->hdl);
	if (ret != 0)
		goto init_fail;

	ret = aie_init(fd, &user_init);

init_fail:
	return ret;
}

static void mtk_aie_hw_job_finish(struct mtk_aie_dev *fd,
				  enum vb2_buffer_state vb_state)
{
	struct mtk_aie_ctx *ctx = NULL;
	struct vb2_v4l2_buffer *src_vbuf = NULL, *dst_vbuf = NULL;

	pm_runtime_put_autosuspend(fd->dev);
	ctx = v4l2_m2m_get_curr_priv(fd->m2m_dev);
	if (!ctx) {
		dev_err(fd->dev, "Failed to do v4l2_m2m_get_curr_priv!\n");
	} else {
		src_vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
		dst_vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
		if (src_vbuf && dst_vbuf)
			v4l2_m2m_buf_copy_metadata(src_vbuf, dst_vbuf);
		if (src_vbuf)
			v4l2_m2m_buf_done(src_vbuf, vb_state);
		if (dst_vbuf)
			v4l2_m2m_buf_done(dst_vbuf, vb_state);
		if (src_vbuf && dst_vbuf)
			v4l2_m2m_job_finish(fd->m2m_dev, ctx->fh.m2m_ctx);
	}
	complete_all(&fd->fd_job_finished);
}

static int mtk_aie_hw_connect(struct mtk_aie_dev *fd)
{
	if (mtk_aie_hw_enable(fd))
		return -EINVAL;

	return 0;
}

static void mtk_aie_hw_disconnect(struct mtk_aie_dev *fd)
{
	aie_uninit(fd);
}

static int mtk_aie_hw_job_exec(struct mtk_aie_dev *fd)
{
	int ret;

	ret = pm_runtime_get_sync(fd->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(fd->dev);
		dev_err(fd->dev, "failed to enable power: %d\n", ret);
		return ret;
	}

	reinit_completion(&fd->fd_job_finished);
	schedule_delayed_work(&fd->job_timeout_work,
			      msecs_to_jiffies(MTK_FD_HW_TIMEOUT_IN_MSEC)
	);

	return 0;
}

static int mtk_aie_vb2_buf_out_validate(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *v4l2_buf = to_vb2_v4l2_buffer(vb);

	if (v4l2_buf->field == V4L2_FIELD_ANY)
		v4l2_buf->field = V4L2_FIELD_NONE;
	if (v4l2_buf->field != V4L2_FIELD_NONE)
		return -EINVAL;

	return 0;
}

static int mtk_aie_vb2_buf_prepare(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct vb2_queue *vq = vb->vb2_queue;
	struct mtk_aie_ctx *ctx = vb2_get_drv_priv(vq);
	struct device *dev = ctx->dev;
	struct v4l2_pix_format_mplane *pixfmt = NULL;
	int ret = 0;

	switch (vq->type) {
	case V4L2_BUF_TYPE_META_CAPTURE:
		if (vb2_plane_size(vb, 0) < ctx->dst_fmt.buffersize) {
			dev_err(dev, "meta size %lu is too small\n", vb2_plane_size(vb, 0));
			ret = -EINVAL;
		} else {
			vb2_set_plane_payload(vb, 0, ctx->dst_fmt.buffersize);
		}
		break;
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		pixfmt = &ctx->src_fmt;

		if (vbuf->field == V4L2_FIELD_ANY)
			vbuf->field = V4L2_FIELD_NONE;

		if (vb->num_planes > 2 || vbuf->field != V4L2_FIELD_NONE) {
			dev_dbg(dev,
				"plane %d or field %d not supported\n",
				vb->num_planes,
				vbuf->field
			);
			ret = -EINVAL;
		}

		if (vb2_plane_size(vb, 0) < pixfmt->plane_fmt[0].sizeimage) {
			dev_dbg(dev,
				"plane 0 %lu is too small than %x\n",
				vb2_plane_size(vb, 0),
				pixfmt->plane_fmt[0].sizeimage
			);
			ret = -EINVAL;
		} else {
			vb2_set_plane_payload(vb, 0, pixfmt->plane_fmt[0].sizeimage);
		}

		if (pixfmt->num_planes == 2 &&
		    vb2_plane_size(vb, 1) < pixfmt->plane_fmt[1].sizeimage) {
			dev_dbg(dev,
				"plane 1 %lu is too small than %x\n",
				vb2_plane_size(vb, 1),
				pixfmt->plane_fmt[1].sizeimage
			);
			ret = -EINVAL;
		} else {
			vb2_set_plane_payload(vb, 1, pixfmt->plane_fmt[1].sizeimage);
		}
		break;
	}

	return ret;
}

static void mtk_aie_vb2_buf_queue(struct vb2_buffer *vb)
{
	struct mtk_aie_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, vbuf);
}

static int mtk_aie_vb2_queue_setup(struct vb2_queue *vq,
				   unsigned int *num_buffers,
				   unsigned int *num_planes,
				   unsigned int sizes[],
				   struct device *alloc_devs[])
{
	struct mtk_aie_ctx *ctx = vb2_get_drv_priv(vq);
	struct device *dev = ctx->dev;
	unsigned int size[2] = { 0, 0 };
	unsigned int plane = 0;

	switch (vq->type) {
	case V4L2_BUF_TYPE_META_CAPTURE:
		size[0] = ctx->dst_fmt.buffersize;
		break;
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		size[0] = ctx->src_fmt.plane_fmt[0].sizeimage;
		size[1] = ctx->src_fmt.plane_fmt[1].sizeimage;
		break;
	}

	dev_dbg(dev, "vq type =%d, size[0]=%d, size[1]=%d\n",
		vq->type, size[0], size[1]);

	if (*num_planes > 2)
		return -EINVAL;

	*num_buffers = clamp_val(*num_buffers, 1, VB2_MAX_FRAME);

	if (*num_planes == 0) {
		if (vq->type == V4L2_BUF_TYPE_META_CAPTURE) {
			sizes[0] = ctx->dst_fmt.buffersize;
			*num_planes = 1;
			return 0;
		}

		*num_planes = ctx->src_fmt.num_planes;
		if (*num_planes > 2)
			return -EINVAL;
		for (plane = 0; plane < *num_planes; plane++)
			sizes[plane] = ctx->src_fmt.plane_fmt[plane].sizeimage;

		return 0;
	}

	/*
	 * VIDIOC_CREATE_BUFS passes the plane count it intends to use, so the
	 * sizes have to be checked against the negotiated format here too.
	 */
	if (vq->type == V4L2_BUF_TYPE_META_CAPTURE) {
		if (*num_planes != 1 || sizes[0] < ctx->dst_fmt.buffersize)
			return -EINVAL;
		return 0;
	}

	if (*num_planes != ctx->src_fmt.num_planes)
		return -EINVAL;
	for (plane = 0; plane < *num_planes; plane++) {
		if (sizes[plane] < ctx->src_fmt.plane_fmt[plane].sizeimage)
			return -EINVAL;
	}

	return 0;
}

/* Return every buffer that was queued before streaming could be started. */
static void mtk_aie_return_all_buffers(struct mtk_aie_ctx *ctx,
				       enum vb2_buffer_state state)
{
	struct vb2_v4l2_buffer *vbuf;

	vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
	while (vbuf) {
		v4l2_m2m_buf_done(vbuf, state);
		vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
	}

	vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
	while (vbuf) {
		v4l2_m2m_buf_done(vbuf, state);
		vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
	}
}

static int mtk_aie_vb2_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct mtk_aie_ctx *ctx = vb2_get_drv_priv(vq);
	struct mtk_aie_dev *fd = NULL;
	int ret;

	if (!ctx)
		return -EINVAL;

	fd = ctx->fd_dev;

	if (vq->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return 0;

	fd->fd_stream_count++;
	if (fd->fd_stream_count > 1)
		return 0;

	ret = mtk_aie_hw_connect(fd);
	if (ret) {
		fd->fd_stream_count--;
		mtk_aie_return_all_buffers(ctx, VB2_BUF_STATE_QUEUED);
	}

	return ret;
}

#ifdef CONFIG_DEBUG_FS
static void aie_dumpinfo(struct mtk_aie_dev *fd)
{
	unsigned int i = 0;
	u32 *cfg_value = NULL;

	mutex_lock(&fd->tr_info.lock);
	fd->tr_info.dump_offset = 0;

	for (i = 0; i < 0x158; i = i + 4) {
		fd->tr_info.dump_offset +=
			scnprintf(fd->tr_info.dump_buffer + fd->tr_info.dump_offset,
				  fd->tr_info.dump_size - fd->tr_info.dump_offset,
				  "Reg: %x %x\n",
				  i,
				  readl(fd->fd_base + i)
			);
	}
	for (i = 0x200; i < 0x3F8; i = i + 4) {
		fd->tr_info.dump_offset +=
			scnprintf(fd->tr_info.dump_buffer + fd->tr_info.dump_offset,
				  fd->tr_info.dump_size - fd->tr_info.dump_offset,
				  "Dma Reg: %x %x\n",
				  i,
				  readl(fd->fd_base + i)
			);
	}
	if (fd->aie_cfg->sel_mode == FDMODE) {
		cfg_value = (u32 *)fd->base_para->fd_yuv2rgb_cfg_va;
		for (i = 0; i < fd->fd_yuv2rgb_cfg_size / 4; i++) {
			fd->tr_info.dump_offset +=
				scnprintf(fd->tr_info.dump_buffer + fd->tr_info.dump_offset,
					  fd->tr_info.dump_size - fd->tr_info.dump_offset,
					  "YUV config: %x, %x\n",
					  i,
					  cfg_value[i]
				);
		}
		cfg_value = (u32 *)fd->base_para->fd_rs_cfg_va;
		for (i = 0; i < fd->fd_rs_cfg_size / 4; i++) {
			fd->tr_info.dump_offset +=
				scnprintf(fd->tr_info.dump_buffer + fd->tr_info.dump_offset,
					  fd->tr_info.dump_size - fd->tr_info.dump_offset,
					  "RS config: %x, %x\n",
					  i,
					  cfg_value[i]
				);
		}
		cfg_value = (u32 *)fd->base_para->fd_fd_cfg_va;
		for (i = 0; i < fd->fd_fd_cfg_size / 4; i++) {
			fd->tr_info.dump_offset +=
				scnprintf(fd->tr_info.dump_buffer + fd->tr_info.dump_offset,
					  fd->tr_info.dump_size - fd->tr_info.dump_offset,
					  "FD config: %x, %x\n",
					  i,
					  cfg_value[i]
				);
		}
	}

	if (fd->aie_cfg->sel_mode == ATTRIBUTEMODE) {
		cfg_value = (u32 *)fd->base_para->attr_yuv2rgb_cfg_va[0];
		for (i = 0; i < fd->attr_yuv2rgb_cfg_size / 4; i++) {
			fd->tr_info.dump_offset +=
				scnprintf(fd->tr_info.dump_buffer + fd->tr_info.dump_offset,
					  fd->tr_info.dump_size - fd->tr_info.dump_offset,
					  "YUV config: %x, %x\n",
					  i,
					  cfg_value[i]
				);
		}
		cfg_value = (u32 *)fd->base_para->attr_fd_cfg_va[0];
		for (i = 0; i < fd->attr_fd_cfg_size / 4; i++) {
			fd->tr_info.dump_offset +=
				scnprintf(fd->tr_info.dump_buffer + fd->tr_info.dump_offset,
					  fd->tr_info.dump_size - fd->tr_info.dump_offset,
					  "FD config: %x, %x\n",
					  i,
					  cfg_value[i]
				);
		}
	}

	if (fd->tr_info.srcdata_size <= AIE_DEBUG_RAW_DATA_SIZE)
		memcpy(srcrawdata, fd->tr_info.srcdata_buf, fd->tr_info.srcdata_size);

	if (fd->tr_info.dstdata_size <= AIE_DEBUG_RAW_DATA_SIZE)
		memcpy(dstrawdata, fd->tr_info.dstdata_buf, fd->tr_info.dstdata_size);

	mutex_unlock(&fd->tr_info.lock);
}
#endif

static void mtk_aie_job_timeout_work(struct work_struct *work)
{
	struct mtk_aie_dev *fd =
		container_of(work, struct mtk_aie_dev, job_timeout_work.work);
	u32 __maybe_unused irq_status;

	dev_err(fd->dev, "FD Job timeout!");

	dev_dbg(fd->dev,
		"%s result result1: %x, %x, %x",
		__func__,
		readl(fd->fd_base + AIE_RESULT_0_REG),
		readl(fd->fd_base + AIE_RESULT_1_REG),
		readl(fd->fd_base + AIE_DMA_CTL_REG)
	);

#ifdef CONFIG_DEBUG_FS
	irq_status = readl(fd->fd_base + AIE_INT_EN_REG);
	if (irq_status & 0x00010000 || irq_status & 0x00100000 ||
	    irq_status & 0x01000000)
		aie_dumpinfo(fd);
#endif

	aie_irqhandle(fd);
	aie_reset(fd);
	/* The completion worker may have finished the job first. */
	if (atomic_dec_if_positive(&fd->num_composing) < 0)
		return;
	mtk_aie_hw_job_finish(fd, VB2_BUF_STATE_ERROR);
	wake_up(&fd->flushing_waitq);
}

static int mtk_aie_job_wait_finish(struct mtk_aie_dev *fd)
{
	return wait_for_completion_timeout(&fd->fd_job_finished, msecs_to_jiffies(1000));
}

static void mtk_aie_vb2_stop_streaming(struct vb2_queue *vq)
{
	struct mtk_aie_ctx *ctx = vb2_get_drv_priv(vq);
	struct mtk_aie_dev *fd = ctx->fd_dev;
	struct vb2_v4l2_buffer *vb = NULL;
	struct v4l2_m2m_ctx *m2m_ctx = ctx->fh.m2m_ctx;
	struct v4l2_m2m_queue_ctx *queue_ctx;

	/*
	 * The hardware may still be reading the buffers; wait for it to stop
	 * before they are returned and the clocks are dropped.
	 */
	if (!mtk_aie_job_wait_finish(fd))
		dev_warn(fd->dev, "job still running on stream off\n");

	/* The completion worker must be done before the buffers are freed. */
	if (fd->frame_done_wq)
		drain_workqueue(fd->frame_done_wq);

	if (vq->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
		fd->fd_stream_count--;
		if (fd->fd_stream_count > 0)
			dev_dbg(fd->dev, "stop: fd_stream_count = %d\n",
				fd->fd_stream_count);
		else
			mtk_aie_hw_disconnect(fd);
	}

	queue_ctx = V4L2_TYPE_IS_OUTPUT(vq->type) ? &m2m_ctx->out_q_ctx :
						    &m2m_ctx->cap_q_ctx;
	while ((vb = v4l2_m2m_buf_remove(queue_ctx)))
		v4l2_m2m_buf_done(vb, VB2_BUF_STATE_ERROR);
}

static void mtk_aie_vb2_request_complete(struct vb2_buffer *vb)
{
	struct mtk_aie_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_ctrl_request_complete(vb->req_obj.req, &ctx->hdl);
}

static int mtk_aie_querycap(struct file *file, void *fh,
			    struct v4l2_capability *cap)
{
	struct mtk_aie_dev *fd = video_drvdata(file);
	struct device *dev = fd->dev;

	strscpy(cap->driver, dev_driver_string(dev), sizeof(cap->driver));
	strscpy(cap->card, dev_driver_string(dev), sizeof(cap->card));

	cap->device_caps = V4L2_CAP_VIDEO_OUTPUT_MPLANE |
			   V4L2_CAP_STREAMING | V4L2_CAP_META_CAPTURE;
	cap->capabilities = V4L2_CAP_DEVICE_CAPS | cap->device_caps;

	return 0;
}

static int mtk_aie_enum_fmt_out_mp(struct file *file, void *fh,
				   struct v4l2_fmtdesc *f)
{
	if (f->index >= NUM_FORMATS)
		return -EINVAL;

	f->pixelformat = mtk_aie_img_fmts[f->index].pixelformat;
	return 0;
}

static void mtk_aie_fill_pixfmt_mp(struct v4l2_pix_format_mplane *dfmt,
				   const struct v4l2_pix_format_mplane *sfmt)
{
	dfmt->field = V4L2_FIELD_NONE;
	dfmt->colorspace = V4L2_COLORSPACE_BT2020;
	dfmt->num_planes = sfmt->num_planes;
	dfmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	dfmt->quantization = V4L2_QUANTIZATION_DEFAULT;
	dfmt->xfer_func = V4L2_MAP_XFER_FUNC_DEFAULT(dfmt->colorspace);
	dfmt->pixelformat = sfmt->pixelformat;

	/* Keep user setting as possible */
	dfmt->width = clamp(dfmt->width, MTK_FD_OUTPUT_MIN_WIDTH,
			    MTK_FD_OUTPUT_MAX_WIDTH);
	dfmt->height = clamp(dfmt->height, MTK_FD_OUTPUT_MIN_HEIGHT,
			     MTK_FD_OUTPUT_MAX_HEIGHT);

	dfmt->plane_fmt[0].bytesperline = ALIGN(dfmt->width, 16);
	dfmt->plane_fmt[1].bytesperline = ALIGN(dfmt->width, 16);

	if (sfmt->num_planes == 2) {
		dfmt->plane_fmt[0].sizeimage =
			dfmt->height * dfmt->plane_fmt[0].bytesperline;
		if (sfmt->pixelformat == V4L2_PIX_FMT_NV12M)
			dfmt->plane_fmt[1].sizeimage =
				dfmt->height * dfmt->plane_fmt[1].bytesperline /
				2;
		else
			dfmt->plane_fmt[1].sizeimage =
				dfmt->height * dfmt->plane_fmt[1].bytesperline;
	} else {
		if (sfmt->pixelformat == V4L2_PIX_FMT_NV12)
			dfmt->plane_fmt[0].sizeimage =
				dfmt->height * dfmt->plane_fmt[0].bytesperline *
				3 / 2;
		else
			dfmt->plane_fmt[0].sizeimage =
				dfmt->height * dfmt->plane_fmt[0].bytesperline;
	}
}

static const struct v4l2_pix_format_mplane *mtk_aie_find_fmt(u32 format)
{
	unsigned int i = 0;

	for (i = 0; i < NUM_FORMATS; i++) {
		if (mtk_aie_img_fmts[i].pixelformat == format)
			return &mtk_aie_img_fmts[i];
	}

	return NULL;
}

static int mtk_aie_try_fmt_out_mp(struct file *file, void *fh,
				  struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *pix_mp = &f->fmt.pix_mp;
	const struct v4l2_pix_format_mplane *fmt = NULL;

	fmt = mtk_aie_find_fmt(pix_mp->pixelformat);
	if (!fmt)
		fmt = &mtk_aie_img_fmts[0]; /* Get default img fmt */

	mtk_aie_fill_pixfmt_mp(pix_mp, fmt);
	return 0;
}

static int mtk_aie_g_fmt_out_mp(struct file *file, void *fh,
				struct v4l2_format *f)
{
	struct mtk_aie_ctx *ctx = fh_to_ctx(fh);

	f->fmt.pix_mp = ctx->src_fmt;

	return 0;
}

static int mtk_aie_s_fmt_out_mp(struct file *file, void *fh,
				struct v4l2_format *f)
{
	struct mtk_aie_ctx *ctx = fh_to_ctx(fh);
	struct vb2_queue *vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);
	struct mtk_aie_dev *fd = NULL;
	const struct v4l2_pix_format_mplane *fmt = NULL;

	if (!ctx)
		return -EINVAL;

	fd = ctx->fd_dev;

	/* Not allowed once buffers are allocated or streaming. */
	if (vb2_is_busy(vq))
		return -EBUSY;

	fmt = mtk_aie_find_fmt(f->fmt.pix_mp.pixelformat);
	if (!fmt)
		fmt = &mtk_aie_img_fmts[0]; /* Get default img fmt */
	else if (&fd->ctx->fh != file->private_data)
		return -EBUSY;
	if (fd->ctx != ctx)
		fd->ctx = ctx;

	mtk_aie_fill_pixfmt_mp(&f->fmt.pix_mp, fmt);
	ctx->src_fmt = f->fmt.pix_mp;

	return 0;
}

static int mtk_aie_enum_fmt_meta_cap(struct file *file, void *fh,
				     struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	strscpy(f->description, "Face detection result",
		sizeof(f->description));

	f->pixelformat = V4L2_META_FMT_MTFD_RESULT;
	f->flags = 0;

	return 0;
}

static int mtk_aie_g_fmt_meta_cap(struct file *file, void *fh,
				  struct v4l2_format *f)
{
	f->fmt.meta.dataformat = V4L2_META_FMT_MTFD_RESULT;
	f->fmt.meta.buffersize = sizeof(struct v4l2_mtk_aie_result);

	return 0;
}

static const struct vb2_ops mtk_aie_vb2_ops = {
	.queue_setup = mtk_aie_vb2_queue_setup,
	.buf_out_validate = mtk_aie_vb2_buf_out_validate,
	.buf_prepare = mtk_aie_vb2_buf_prepare,
	.buf_queue = mtk_aie_vb2_buf_queue,
	.start_streaming = mtk_aie_vb2_start_streaming,
	.stop_streaming = mtk_aie_vb2_stop_streaming,
	.buf_request_complete = mtk_aie_vb2_request_complete,
};

static const struct v4l2_ioctl_ops mtk_aie_v4l2_video_out_ioctl_ops = {
	.vidioc_querycap = mtk_aie_querycap,
	.vidioc_enum_fmt_vid_out = mtk_aie_enum_fmt_out_mp,
	.vidioc_g_fmt_vid_out_mplane = mtk_aie_g_fmt_out_mp,
	.vidioc_s_fmt_vid_out_mplane = mtk_aie_s_fmt_out_mp,
	.vidioc_try_fmt_vid_out_mplane = mtk_aie_try_fmt_out_mp,
	.vidioc_enum_fmt_meta_cap = mtk_aie_enum_fmt_meta_cap,
	.vidioc_g_fmt_meta_cap = mtk_aie_g_fmt_meta_cap,
	.vidioc_s_fmt_meta_cap = mtk_aie_g_fmt_meta_cap,
	.vidioc_try_fmt_meta_cap = mtk_aie_g_fmt_meta_cap,
	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,
	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static int mtk_aie_queue_init(void *priv, struct vb2_queue *src_vq,
			      struct vb2_queue *dst_vq)
{
	struct mtk_aie_ctx *ctx = priv;
	int ret = -EINVAL;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->supports_requests = true;
	src_vq->drv_priv = ctx;
	src_vq->ops = &mtk_aie_vb2_ops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &ctx->fd_dev->vfd_lock;
	src_vq->dev = ctx->fd_dev->v4l2_dev.dev;

	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->type = V4L2_BUF_TYPE_META_CAPTURE;
	dst_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	dst_vq->drv_priv = ctx;
	dst_vq->ops = &mtk_aie_vb2_ops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &ctx->fd_dev->vfd_lock;
	dst_vq->dev = ctx->fd_dev->v4l2_dev.dev;

	return vb2_queue_init(dst_vq);
}

static struct v4l2_ctrl_config mtk_aie_controls[] = {
	{
		.id = V4L2_CID_MTK_AIE_INIT,
		.name = "FD detection init",
		.type = V4L2_CTRL_TYPE_U32,
		.min = 0,
		.max = 0xffffffff,
		.step = 1,
		.def = 0,
		.dims = { sizeof(struct v4l2_mtk_aie_init) / 4 },
	},
	{
		.id = V4L2_CID_MTK_AIE_PARAM,
		.name = "FD detection param",
		.type = V4L2_CTRL_TYPE_U32,
		.min = 0,
		.max = 0xffffffff,
		.step = 1,
		.def = 0,
		.dims = { sizeof(struct v4l2_mtk_aie_param) / 4 },
	},
};

static int mtk_aie_ctrls_setup(struct mtk_aie_ctx *ctx)
{
	struct v4l2_ctrl_handler *hdl = &ctx->hdl;
	int i;

	v4l2_ctrl_handler_init(hdl, V4L2_CID_MTK_AIE_MAX);
	if (hdl->error)
		return hdl->error;

	for (i = 0; i < ARRAY_SIZE(mtk_aie_controls); i++) {
		v4l2_ctrl_new_custom(hdl, &mtk_aie_controls[i], ctx);
		if (hdl->error) {
			v4l2_ctrl_handler_free(hdl);
			dev_err(ctx->dev, "Failed to register controls:%d", i);
			return hdl->error;
		}
	}

	ctx->fh.ctrl_handler = &ctx->hdl;
	v4l2_ctrl_handler_setup(hdl);

	return 0;
}

static void init_ctx_fmt(struct mtk_aie_ctx *ctx)
{
	struct v4l2_pix_format_mplane *src_fmt = &ctx->src_fmt;
	struct v4l2_meta_format *dst_fmt = &ctx->dst_fmt;

	/* Initialize M2M source fmt */
	src_fmt->width = MTK_FD_OUTPUT_MAX_WIDTH;
	src_fmt->height = MTK_FD_OUTPUT_MAX_HEIGHT;
	mtk_aie_fill_pixfmt_mp(src_fmt, &mtk_aie_img_fmts[0]);

	/* Initialize M2M destination fmt */
	dst_fmt->buffersize = sizeof(struct v4l2_mtk_aie_result);
	dst_fmt->dataformat = V4L2_META_FMT_MTFD_RESULT;
}

/*
 * V4L2 file operations.
 */
static int mtk_vfd_open(struct file *filp)
{
	struct mtk_aie_dev *fd = video_drvdata(filp);
	struct video_device *vdev = video_devdata(filp);
	struct mtk_aie_ctx *ctx = NULL;
	int ret = -EINVAL;

	mutex_lock(&fd->dev_lock);

	if (fd->fd_state & STATE_OPEN) {
		dev_info(fd->dev, "vfd_open again");
		ret =  -EBUSY;
		goto err_unlock;
	}

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		ret =  -ENOMEM;
		goto err_unlock;
	}

	ctx->fd_dev = fd;
	ctx->dev = fd->dev;
	fd->ctx = ctx;

	v4l2_fh_init(&ctx->fh, vdev);
	filp->private_data = &ctx->fh;

	init_ctx_fmt(ctx);

	ret = mtk_aie_ctrls_setup(ctx);
	if (ret) {
		dev_err(ctx->dev, "Failed to set up controls:%d\n", ret);
		goto err_fh_exit;
	}
	ctx->fh.m2m_ctx =
		v4l2_m2m_ctx_init(fd->m2m_dev, ctx, &mtk_aie_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		goto err_free_ctrl_handler;
	}
	v4l2_fh_add(&ctx->fh, filp);
	fd->fd_state |= STATE_OPEN;

	mutex_unlock(&fd->dev_lock);

	return 0;
err_free_ctrl_handler:
	v4l2_ctrl_handler_free(&ctx->hdl);
err_fh_exit:
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
err_unlock:
	mutex_unlock(&fd->dev_lock);

	return ret;
}

static int mtk_vfd_release(struct file *filp)
{
	struct mtk_aie_ctx *ctx =
		container_of(filp->private_data, struct mtk_aie_ctx, fh);
	struct mtk_aie_dev *fd = video_drvdata(filp);

	mutex_lock(&fd->dev_lock);

	fd->fd_state &= ~STATE_OPEN;

	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	v4l2_ctrl_handler_free(&ctx->hdl);
	v4l2_fh_del(&ctx->fh, filp);
	v4l2_fh_exit(&ctx->fh);

	kfree(ctx);

	mutex_unlock(&fd->dev_lock);

	return 0;
}

static __poll_t mtk_vfd_fop_poll(struct file *file, poll_table *wait)
{
	/*
	 * poll() must not sleep; completion is reported through the queue's
	 * own wait queue by v4l2_m2m_fop_poll().
	 */
	return v4l2_m2m_fop_poll(file, wait);
}

static const struct v4l2_file_operations fd_video_fops = {
	.owner = THIS_MODULE,
	.open = mtk_vfd_open,
	.release = mtk_vfd_release,
	.poll = mtk_vfd_fop_poll,
	.unlocked_ioctl = video_ioctl2,
	.mmap = v4l2_m2m_fop_mmap,
};

static int mtk_aie_fill_user_param(struct mtk_aie_dev *fd,
				   struct v4l2_mtk_aie_param *user_param,
				   struct v4l2_ctrl_handler *hdl)
{
	struct v4l2_ctrl *ctrl;

	ctrl = v4l2_ctrl_find(hdl, V4L2_CID_MTK_AIE_PARAM);
	if (!ctrl) {
		dev_err(fd->dev, "NO V4L2_CID_MTK_AIE_PARAM!\n");
		return -EINVAL;
	}

	v4l2_ctrl_lock(ctrl);
	memcpy(user_param, ctrl->p_cur.p_u32, sizeof(*user_param));
	v4l2_ctrl_unlock(ctrl);

	return 0;
}

/* Hardware code of the source image format negotiated on the output queue */
static int mtk_aie_hw_src_fmt(u32 pixelformat)
{
	switch (pixelformat) {
	case V4L2_PIX_FMT_NV16M:
		return FMT_YUV_2P;
	case V4L2_PIX_FMT_NV61M:
		return FMT_YVU_2P;
	case V4L2_PIX_FMT_YUYV:
		return FMT_YUYV;
	case V4L2_PIX_FMT_YVYU:
		return FMT_YVYU;
	case V4L2_PIX_FMT_UYVY:
		return FMT_UYVY;
	case V4L2_PIX_FMT_VYUY:
		return FMT_VYUY;
	case V4L2_PIX_FMT_GREY:
		return FMT_MONO;
	case V4L2_PIX_FMT_NV12M:
		return FMT_YUV420_2P;
	case V4L2_PIX_FMT_NV12:
		return FMT_YUV420_1P;
	default:
		return -EINVAL;
	}
}

/*
 * Build the driver's view of one request from the control values and the
 * format of the output queue. Called from device_run() with the controls of
 * the request already applied.
 */
static int mtk_aie_prepare_job(struct mtk_aie_ctx *ctx,
			       struct vb2_v4l2_buffer *src_buf,
			       struct v4l2_mtk_aie_result **result)
{
	struct mtk_aie_dev *fd = ctx->fd_dev;
	struct v4l2_pix_format_mplane *sfmt = &ctx->src_fmt;
	struct v4l2_mtk_aie_param param;
	struct aie_enq_info *cfg = &fd->cfg;
	struct vb2_v4l2_buffer *dst_buf;
	int hw_fmt, ret;

	ret = mtk_aie_fill_user_param(fd, &param, &ctx->hdl);
	if (ret)
		return ret;

	hw_fmt = mtk_aie_hw_src_fmt(sfmt->pixelformat);
	if (hw_fmt < 0)
		return hw_fmt;

	dst_buf = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	*result = vb2_plane_vaddr(&dst_buf->vb2_buf, 0);
	if (!*result) {
		dev_err(fd->dev, "Failed to get result buffer address\n");
		return -EINVAL;
	}
	/* The metadata buffer is sized for the whole result union. */
	memset(*result, 0, sizeof(**result));

	memset(cfg, 0, sizeof(*cfg));
	cfg->sel_mode = param.mode;
	/*
	 * The parameters carry the source image description, which is how the
	 * existing userspace drives the device. Fall back to the format
	 * negotiated on the output queue when userspace leaves them unset.
	 */
	cfg->src_img_fmt = param.src_img_fmt ? param.src_img_fmt : hw_fmt;
	cfg->src_img_width = param.src_img_width ? param.src_img_width :
						   sfmt->width;
	cfg->src_img_height = param.src_img_height ? param.src_img_height :
						     sfmt->height;
	cfg->src_img_stride = param.src_img_stride ? param.src_img_stride :
						     sfmt->plane_fmt[0].bytesperline;
	cfg->pyramid_base_width = param.pyramid_base_width;
	cfg->pyramid_base_height = param.pyramid_base_height;
	cfg->number_of_pyramid = param.number_of_pyramid;
	cfg->rotate_degree = param.rotate_degree;
	cfg->en_roi = param.en_roi;
	cfg->src_roi = param.src_roi;
	cfg->en_padding = param.en_padding;
	cfg->src_padding = param.src_padding;
	cfg->freq_level = param.freq_level;
	cfg->fld_face_num = param.fld_face_num;
	memcpy(cfg->fld_input, param.fld_input, sizeof(cfg->fld_input));

	cfg->src_img_addr = vb2_dma_contig_plane_dma_addr(&src_buf->vb2_buf, 0);
	if (sfmt->num_planes == 2)
		cfg->src_img_addr_uv =
			vb2_dma_contig_plane_dma_addr(&src_buf->vb2_buf, 1);
	else if (hw_fmt == FMT_YUV420_1P)
		cfg->src_img_addr_uv = cfg->src_img_addr +
				       cfg->src_img_stride * cfg->src_img_height;

	fd->aie_cfg = cfg;

	return aie_prepare(fd, cfg);
}

static void mtk_aie_device_run(void *priv)
{
	struct mtk_aie_ctx *ctx = priv;
	struct mtk_aie_dev *fd = ctx->fd_dev;
	struct vb2_v4l2_buffer *src_vbuf, *dst_vbuf;
	int ret;

	if (!(fd->fd_state & (STATE_INIT | STATE_OPEN))) {
		dev_err(fd->dev, "%s fd state fail: %d\n", __func__,
			fd->fd_state);
		goto err_job_finish;
	}

	src_vbuf = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);

	/* Apply the controls of the request this job belongs to */
	v4l2_ctrl_request_setup(src_vbuf->vb2_buf.req_obj.req, &ctx->hdl);

	mutex_lock(&fd->fd_lock);
	ret = mtk_aie_prepare_job(ctx, src_vbuf, &fd->result);
	mutex_unlock(&fd->fd_lock);

	v4l2_ctrl_request_complete(src_vbuf->vb2_buf.req_obj.req, &ctx->hdl);

	if (ret) {
		dev_err(fd->dev, "Failed to prepare aie setting: %d\n", ret);
		goto err_job_finish;
	}

	atomic_inc(&fd->num_composing);
	ret = mtk_aie_hw_job_exec(fd);
	if (ret) {
		atomic_dec(&fd->num_composing);
		goto err_job_finish;
	}
	aie_execute(fd, fd->aie_cfg);
	return;

err_job_finish:
	src_vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
	dst_vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
	if (src_vbuf)
		v4l2_m2m_buf_done(src_vbuf, VB2_BUF_STATE_ERROR);
	if (dst_vbuf)
		v4l2_m2m_buf_done(dst_vbuf, VB2_BUF_STATE_ERROR);
	v4l2_m2m_job_finish(fd->m2m_dev, ctx->fh.m2m_ctx);
}

static struct v4l2_m2m_ops fd_m2m_ops = {
	.device_run = mtk_aie_device_run,
};

static const struct media_device_ops fd_m2m_media_ops = {
	.req_validate = vb2_request_validate,
	.req_queue = v4l2_m2m_request_queue,
};

static int mtk_aie_video_device_register(struct mtk_aie_dev *fd)
{
	struct video_device *vfd = &fd->vfd;
	struct v4l2_m2m_dev *m2m_dev = fd->m2m_dev;
	struct device *dev = fd->dev;
	int ret = -EINVAL;

	vfd->fops = &fd_video_fops;
	vfd->release = video_device_release_empty;
	vfd->lock = &fd->vfd_lock;
	vfd->v4l2_dev = &fd->v4l2_dev;
	vfd->vfl_dir = VFL_DIR_M2M;
	vfd->device_caps = V4L2_CAP_STREAMING | V4L2_CAP_VIDEO_OUTPUT_MPLANE |
			   V4L2_CAP_META_CAPTURE;
	vfd->ioctl_ops = &mtk_aie_v4l2_video_out_ioctl_ops;

	strscpy(vfd->name, dev_driver_string(dev), sizeof(vfd->name));

	video_set_drvdata(vfd, fd);

	ret = video_register_device(vfd, VFL_TYPE_VIDEO, 0);
	if (ret) {
		dev_err(dev, "Failed to register video device\n");
		goto err_free_dev;
	}
#ifdef CONFIG_MEDIA_CONTROLLER
	ret = v4l2_m2m_register_media_controller(m2m_dev, vfd, MEDIA_ENT_F_PROC_VIDEO_STATISTICS);
	if (ret) {
		dev_err(dev, "Failed to init mem2mem media controller\n");
		goto err_unreg_video;
	}
#endif
	return 0;
#ifdef CONFIG_MEDIA_CONTROLLER
err_unreg_video:
	video_unregister_device(vfd);
#endif
err_free_dev:
	return ret;
}

static int mtk_aie_dev_v4l2_init(struct mtk_aie_dev *fd)
{
#ifdef CONFIG_MEDIA_CONTROLLER
	struct media_device *mdev = &fd->mdev;
#endif
	struct device *dev = fd->dev;
	int ret = -EINVAL;

	ret = v4l2_device_register(dev, &fd->v4l2_dev);
	if (ret) {
		dev_err(dev, "Failed to register v4l2 device\n");
		return ret;
	}

	fd->m2m_dev = v4l2_m2m_init(&fd_m2m_ops);
	if (IS_ERR(fd->m2m_dev)) {
		dev_err(dev, "Failed to init mem2mem device\n");
		ret = PTR_ERR(fd->m2m_dev);
		goto err_unreg_v4l2_dev;
	}
#ifdef CONFIG_MEDIA_CONTROLLER
	mdev->dev = dev;
	strscpy(mdev->model, dev_driver_string(dev), sizeof(mdev->model));
	media_device_init(mdev);
	mdev->ops = &fd_m2m_media_ops;
	fd->v4l2_dev.mdev = mdev;
#endif

	ret = mtk_aie_video_device_register(fd);
	if (ret)
		goto err_cleanup_mdev;

#ifdef CONFIG_MEDIA_CONTROLLER
	ret = media_device_register(mdev);
	if (ret) {
		dev_err(dev, "Failed to register mem2mem media device\n");
		goto err_unreg_vdev;
	}
#endif
	return 0;

#ifdef CONFIG_MEDIA_CONTROLLER
err_unreg_vdev:
	v4l2_m2m_unregister_media_controller(fd->m2m_dev);
	video_unregister_device(&fd->vfd);
#endif
err_cleanup_mdev:
#ifdef CONFIG_MEDIA_CONTROLLER
	media_device_cleanup(mdev);
#endif
	v4l2_m2m_release(fd->m2m_dev);
err_unreg_v4l2_dev:
	v4l2_device_unregister(&fd->v4l2_dev);
	return ret;
}

static void mtk_aie_video_device_unregister(struct mtk_aie_dev *fd)
{
#ifdef CONFIG_MEDIA_CONTROLLER
	v4l2_m2m_unregister_media_controller(fd->m2m_dev);
#endif
	video_unregister_device(&fd->vfd);
#ifdef CONFIG_MEDIA_CONTROLLER
	media_device_unregister(&fd->mdev);
	media_device_cleanup(&fd->mdev);
#endif
	v4l2_m2m_release(fd->m2m_dev);
	v4l2_device_unregister(&fd->v4l2_dev);
}

static void mtk_aie_frame_done_worker(struct work_struct *work)
{
	struct mtk_aie_req_work *req_work = (struct mtk_aie_req_work *)work;
	struct mtk_aie_dev *fd = (struct mtk_aie_dev *)req_work->fd_dev;

	if (fd->reg_cfg.fd_mode == FDMODE) {
		fd->reg_cfg.hw_result = readl(fd->fd_base + AIE_RESULT_0_REG);
		fd->reg_cfg.hw_result1 = readl(fd->fd_base + AIE_RESULT_1_REG);
	}

	mutex_lock(&fd->fd_lock);

	switch (fd->aie_cfg->sel_mode) {
	case FDMODE:
		aie_get_fd_result(fd, fd->aie_cfg, fd->result);
		break;
	case ATTRIBUTEMODE:
		aie_get_attr_result(fd, fd->result);
		break;
	case FLDMODE:
		if (fd->fld_available)
			aie_get_fld_result(fd, fd->aie_cfg, fd->result);
		break;
	default:
		dev_dbg(fd->dev, "Wrong sel_mode\n");
		break;
	}

	mutex_unlock(&fd->fd_lock);

#ifdef CONFIG_DEBUG_FS
	if (fd->tr_info.trigger_dump[0] != '0') {
		cancel_delayed_work(&fd->job_timeout_work);
		aie_irqhandle(fd);
		aie_reset(fd);
		if (atomic_dec_if_positive(&fd->num_composing) < 0)
			return;
		/* Dump while the hardware is still powered. */
		aie_dumpinfo(fd);
		fd->tr_info.trigger_dump[0] = '0';
		mtk_aie_hw_job_finish(fd, VB2_BUF_STATE_ERROR);
		wake_up(&fd->flushing_waitq);
		return;
	}
#endif
	if (!cancel_delayed_work(&fd->job_timeout_work))
		return;

	/*
	 * The timeout work may have won the race before the cancel above
	 * took effect; only the first of the two may finish the job.
	 */
	if (atomic_dec_if_positive(&fd->num_composing) < 0)
		return;

	mtk_aie_hw_job_finish(fd, VB2_BUF_STATE_DONE);
	wake_up(&fd->flushing_waitq);
}

#ifdef CONFIG_DEBUG_FS
static ssize_t aie_dbg_dump_read(struct file *file, char __user *buf,
				 size_t len, loff_t *ppos)
{
	struct mtk_aie_dev *fd = file->private_data;
	ssize_t ret_size = 0;

	mutex_lock(&fd->tr_info.lock);
	ret_size = simple_read_from_buffer(buf, len, ppos,
					   fd->tr_info.dump_buffer,
					   fd->tr_info.dump_offset);
	mutex_unlock(&fd->tr_info.lock);

	return ret_size;
}

static const struct file_operations aie_debug_dump_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = aie_dbg_dump_read,
};

static ssize_t aie_dbg_trigger_write(struct file *file, const char __user *buf,
				     size_t len, loff_t *ppos)
{
	struct mtk_aie_dev *fd = file->private_data;
	size_t ret = -EINVAL;

	if (*ppos > sizeof(fd->tr_info.trigger_dump))
		return -EINVAL;

	ret = simple_write_to_buffer(fd->tr_info.trigger_dump,
				     sizeof(fd->tr_info.trigger_dump), ppos,
				     buf, len);

	return ret;
}

static ssize_t aie_dbg_trigger_read(struct file *file, char __user *buf,
				    size_t len, loff_t *ppos)
{
	struct mtk_aie_dev *fd = file->private_data;

	return simple_read_from_buffer(buf, len, ppos,
				       fd->tr_info.trigger_dump,
				       sizeof(fd->tr_info.trigger_dump));
}

static const struct file_operations aie_debug_trigger_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = aie_dbg_trigger_write,
	.read = aie_dbg_trigger_read,
};

/*
 * Only the root is needed: debugfs_remove_recursive() below tears down
 * everything created under it.
 */
static struct dentry *aie_debugfs_root;
#endif

#ifdef CONFIG_DEBUG_FS
static int mtk_aie_debugfs_init(struct mtk_aie_dev *fd)
{
	aie_debugfs_root = debugfs_create_dir("mtk_aie", NULL);

	/* No need to check return value - debugfs is designed to gracefully handle errors */
	debugfs_create_file("dumpinfo", 0444, aie_debugfs_root, fd,
			    &aie_debug_dump_fops);

	debugfs_create_file("trigger_dump", 0444, aie_debugfs_root, fd,
			    &aie_debug_trigger_fops);

	srcdata.data = (void *)srcrawdata;
	srcdata.size = AIE_DEBUG_RAW_DATA_SIZE;

	debugfs_create_blob("srcdata.raw", 0444, aie_debugfs_root, &srcdata);

	dstdata.data = (void *)dstrawdata;
	dstdata.size = AIE_DEBUG_RAW_DATA_SIZE;

	debugfs_create_blob("dstdata.raw", 0444, aie_debugfs_root, &dstdata);

	mutex_init(&fd->tr_info.lock);
	fd->tr_info.dump_size = AIE_DUMP_BUFFER_SIZE;
	fd->tr_info.dump_buffer = kvmalloc(fd->tr_info.dump_size, GFP_KERNEL);
	if (!fd->tr_info.dump_buffer) {
		debugfs_remove_recursive(aie_debugfs_root);
		aie_debugfs_root = NULL;
		return -ENOMEM;
	}

	fd->tr_info.trigger_dump[0] = '0';
	fd->tr_info.trigger_dump[1] = '\n';
	fd->tr_info.trigger_dump[2] = '\0';

	return 0;
}

static void mtk_aie_debugfs_free(struct platform_device *pdev)
{
	struct mtk_aie_dev *fd = dev_get_drvdata(&pdev->dev);

	debugfs_remove_recursive(aie_debugfs_root);
	aie_debugfs_root = NULL;

	kvfree(fd->tr_info.dump_buffer);
	fd->tr_info.dump_buffer = NULL;
	mutex_destroy(&fd->tr_info.lock);
}
#else
static int mtk_aie_debugfs_init(struct mtk_aie_dev *fd)
{
	return 0;
}

static void mtk_aie_debugfs_free(struct platform_device *pdev)
{
}
#endif

static int mtk_aie_resource_init(struct mtk_aie_dev *fd)
{
	mutex_init(&fd->vfd_lock);
	mutex_init(&fd->dev_lock);
	mutex_init(&fd->fd_lock);

	init_completion(&fd->fd_job_finished);
	complete_all(&fd->fd_job_finished);
	INIT_DELAYED_WORK(&fd->job_timeout_work, mtk_aie_job_timeout_work);
	init_waitqueue_head(&fd->flushing_waitq);
	atomic_set(&fd->num_composing, 0);
	fd->fd_stream_count = 0;

	/*
	 * Not WQ_FREEZABLE: mtk_aie_suspend() waits for the completion worker
	 * to finish, and a frozen worker would never get there.
	 */
	fd->frame_done_wq = alloc_ordered_workqueue(dev_name(fd->dev),
						    WQ_HIGHPRI);
	if (!fd->frame_done_wq) {
		dev_err(fd->dev, "failed to alloc frame_done workqueue\n");
		mutex_destroy(&fd->vfd_lock);
		mutex_destroy(&fd->dev_lock);
		mutex_destroy(&fd->fd_lock);
		return -ENOMEM;
	}

	INIT_WORK(&fd->req_work.work, mtk_aie_frame_done_worker);
	fd->req_work.fd_dev = fd;

	return 0;
}

static void mtk_aie_resource_free(struct platform_device *pdev)
{
	struct mtk_aie_dev *fd = dev_get_drvdata(&pdev->dev);

	if (fd->frame_done_wq)
		destroy_workqueue(fd->frame_done_wq);
	fd->frame_done_wq = NULL;
	mutex_destroy(&fd->vfd_lock);
	mutex_destroy(&fd->dev_lock);
	mutex_destroy(&fd->fd_lock);
}

static irqreturn_t mtk_aie_irq(int irq, void *data)
{
	struct mtk_aie_dev *fd = (struct mtk_aie_dev *)data;
	u32 status;

	status = readl(fd->fd_base + AIE_INT_REG);
	if (!status)
		return IRQ_NONE;

	aie_irqhandle(fd);

	queue_work(fd->frame_done_wq, &fd->req_work.work);

	return IRQ_HANDLED;
}

static int mtk_aie_probe(struct platform_device *pdev)
{
	struct mtk_aie_dev *fd = NULL;
	struct device *dev = &pdev->dev;

	int irq = -1;
	int ret = -EINVAL;

	fd = devm_kzalloc(&pdev->dev, sizeof(struct mtk_aie_dev), GFP_KERNEL);
	if (!fd)
		return -ENOMEM;

	fd->variant = mtk_aie_get_variant(dev);
	if (!fd->variant)
		return -ENODEV;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(34));
	if (ret) {
		dev_err(dev, "%s: No suitable DMA available\n", __func__);
		return ret;
	}

	dev_set_drvdata(dev, fd);
	fd->dev = dev;

	fd->fd_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(fd->fd_base)) {
		dev_err(dev, "Failed to get fd reg base\n");
		return PTR_ERR(fd->fd_base);
	}

	fd->aie_clk.clk_num = ARRAY_SIZE(aie_clks);
	fd->aie_clk.clks = aie_clks;
	ret = devm_clk_bulk_get(&pdev->dev, fd->aie_clk.clk_num, fd->aie_clk.clks);
	if (ret) {
		dev_err(dev, "failed to get raw clock:%d\n", ret);
		return ret;
	}

	ret = mtk_aie_debugfs_init(fd);
	if (ret)
		return ret;

	ret = mtk_aie_resource_init(fd);
	if (ret)
		goto err_debugfs_free;

	/* The handler touches fd_base and the workqueue, so map and set up first. */
	irq = platform_get_irq(pdev, 0);
	if (irq < 0) {
		ret = irq;
		goto err_resource_free;
	}

	ret = devm_request_irq(dev, irq, mtk_aie_irq, IRQF_SHARED,
			       dev_driver_string(dev), fd);
	if (ret) {
		dev_err(dev, "Failed to request irq\n");
		goto err_resource_free;
	}
	fd->irq = irq;

	pm_runtime_set_autosuspend_delay(dev, 100);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);

	ret = mtk_aie_dev_v4l2_init(fd);
	if (ret)
		goto err_pm_disable;

	dev_info(dev, "AIE : Success to %s\n", __func__);

	return 0;

err_pm_disable:
	pm_runtime_disable(&pdev->dev);
	goto err_resource_free;
err_resource_free:
	mtk_aie_resource_free(pdev);
	goto err_debugfs_free;
err_debugfs_free:
	mtk_aie_debugfs_free(pdev);

	return ret;
}

static void mtk_aie_remove(struct platform_device *pdev)
{
	struct mtk_aie_dev *fd = dev_get_drvdata(&pdev->dev);

	disable_irq(fd->irq);
	cancel_delayed_work_sync(&fd->job_timeout_work);
	if (fd->frame_done_wq)
		drain_workqueue(fd->frame_done_wq);
	mtk_aie_video_device_unregister(fd);
	pm_runtime_disable(&pdev->dev);
	mtk_aie_debugfs_free(pdev);
	mtk_aie_resource_free(pdev);
}

static int mtk_aie_suspend(struct device *dev)
{
	struct mtk_aie_dev *fd = dev_get_drvdata(dev);
	int ret = -EINVAL, num = 0;

	if (pm_runtime_suspended(dev))
		return 0;

	num = atomic_read(&fd->num_composing);
	dev_info(dev, "%s: suspend aie job start, num(%d)\n", __func__, num);

	ret = wait_event_timeout(fd->flushing_waitq,
				 !(num = atomic_read(&fd->num_composing)),
				 msecs_to_jiffies(MTK_FD_HW_TIMEOUT_IN_MSEC)
		);
	if (!ret && num) {
		dev_dbg(dev,
			"%s: flushing aie job timeout num %d\n",
			__func__,
			num
		);

		return -EBUSY;
	}

	dev_info(dev, "%s: suspend aie job end num(%d)\n", __func__, num);

	ret = pm_runtime_force_suspend(dev);
	if (ret)
		return ret;

	return 0;
}

static int mtk_aie_resume(struct device *dev)
{
	int ret = -EINVAL;

	dev_info(dev, "%s: resume aie job start)\n", __func__);

	if (pm_runtime_suspended(dev)) {
		dev_info(dev,
			 "%s: pm_runtime_suspended is true, no action\n",
			 __func__
		);
		return 0;
	}

	ret = pm_runtime_force_resume(dev);
	if (ret)
		return ret;

	dev_info(dev, "%s: resume aie job end)\n", __func__);
	return 0;
}

static int mtk_aie_runtime_suspend(struct device *dev)
{
	struct mtk_aie_dev *fd = dev_get_drvdata(dev);

	clk_bulk_disable_unprepare(fd->aie_clk.clk_num, fd->aie_clk.clks);

	return 0;
}

static int mtk_aie_runtime_resume(struct device *dev)
{
	struct mtk_aie_dev *fd = dev_get_drvdata(dev);
	int ret = -EINVAL;

	ret = clk_bulk_prepare_enable(fd->aie_clk.clk_num, fd->aie_clk.clks);
	if (ret) {
		dev_err(dev, "failed to enable clock:%d\n", ret);
		return ret;
	}

	return 0;
}

static const struct dev_pm_ops mtk_aie_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(mtk_aie_suspend, mtk_aie_resume)
	RUNTIME_PM_OPS(mtk_aie_runtime_suspend, mtk_aie_runtime_resume, NULL)
};

static const struct mtk_aie_variant aie_31_drvdata = {
	.hw_version = 31,
	.fld_enable = 1,
	.y2r_cfg_size = 34,
	.rs_cfg_size = 30,
	.fd_cfg_size = 56,
};

static const struct of_device_id mtk_aie_of_ids[] = {
	{
		.compatible = "mediatek,mt8188-aie",
		.data = &aie_31_drvdata,
	},
	{ /* end of list */ },
};
MODULE_DEVICE_TABLE(of, mtk_aie_of_ids);

static const struct mtk_aie_variant *mtk_aie_get_variant(struct device *dev)
{
	const struct of_device_id *match;

	match = of_match_node(mtk_aie_of_ids, dev->of_node);
	if (match)
		return (const struct mtk_aie_variant *)match->data;

	return &aie_31_drvdata;
}

static struct platform_driver mtk_aie_driver = {
	.probe = mtk_aie_probe,
	.remove = mtk_aie_remove,
	.driver = {
			.name = "mtk-aie",
			.of_match_table = mtk_aie_of_ids,
			.pm = pm_ptr(&mtk_aie_pm_ops),
	}
};

module_platform_driver(mtk_aie_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Mediatek AIE driver");
