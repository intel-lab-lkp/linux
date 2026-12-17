// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * V4L2 stateful encoder interface.
 *
 * The OUTPUT queue takes linear NV12: Y plane of bytesperline x height
 * followed by the UV plane, both aligned as the firmware requires. The
 * CAPTURE queue returns one AV1 temporal unit (OBU stream, "Section 5" low
 * overhead format) per buffer.
 */

#include <linux/sizes.h>
#include <linux/slab.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-ioctl.h>

#include "av1e_core.h"
#include "av1e_session.h"
#include "av1e_vidc.h"

#define AV1E_DRV_NAME			"qcom-av1e"

/* Frame size limits and default format */
#define AV1E_DEF_MIN_DIM		128
#define AV1E_DEF_MAX_DIM		8192
#define AV1E_DEF_WIDTH			1280
#define AV1E_DEF_HEIGHT			720

/* Room for the temporal delimiter and sequence header added by the driver */
#define AV1E_BITS_HEADROOM		4096

/* Upper bound for a user supplied CAPTURE sizeimage */
#define AV1E_MAX_BITS_SIZE		SZ_32M

/*
 * struct av1e_inst - one open file
 *
 * @lock: serialises the ioctls.
 * @in_width/@in_height: OUTPUT format size, the height is the aligned Y
 *	scanline count.
 * @dst_min_size: CAPTURE sizeimage the FW needs for the OUTPUT format.
 */
struct av1e_inst {
	struct v4l2_fh fh;
	struct av1e_core *core;
	struct mutex lock;		/* see @lock */

	struct v4l2_pix_format_mplane fmt_src;
	struct v4l2_pix_format_mplane fmt_dst;
	u32 dst_min_size;
	u32 in_width;
	u32 in_height;
};

static struct av1e_inst *av1e_fh_to_inst(struct v4l2_fh *fh)
{
	return container_of(fh, struct av1e_inst, fh);
}

static struct av1e_inst *av1e_file_to_inst(struct file *filp)
{
	return av1e_fh_to_inst(file_to_v4l2_fh(filp));
}

/*
 * The firmware range narrows the driver one, a zero max means no limit. Both
 * ends are even for NV12, an empty range falls back to the driver defaults.
 */
static void av1e_dim_range(u32 fw_min, u32 fw_max, u32 *min, u32 *max)
{
	*min = ALIGN(max_t(u32, fw_min, AV1E_DEF_MIN_DIM), 2);
	*max = ALIGN_DOWN(min_t(u32, fw_max ?: AV1E_DEF_MAX_DIM, AV1E_DEF_MAX_DIM), 2);
	if (*min > *max) {
		*min = AV1E_DEF_MIN_DIM;
		*max = AV1E_DEF_MAX_DIM;
	}
}

static void av1e_dim_limits(struct av1e_core *core, u32 *min_w, u32 *max_w, u32 *min_h,
			    u32 *max_h)
{
	const struct av1e_codec_caps *caps = &core->caps;

	av1e_dim_range(caps->min_width, caps->max_width, min_w, max_w);
	av1e_dim_range(caps->min_height, caps->max_height, min_h, max_h);
}

/*
 * Compute the OUTPUT layout for @width x @height with the firmware buffer
 * requirements and the matching CAPTURE size.
 */
static int av1e_calc_fmt(struct av1e_inst *inst, u32 width, u32 height,
			 struct v4l2_pix_format_mplane *src, u32 *dst_size)
{
	struct av1e_session_prop prop = {
		.input_width = width,
		.input_height = height,
		.output_width = width,
		.output_height = height,
		.color_format = HFI_COLOR_FMT_NV12,
	};
	struct av1e_res_reqs r;
	u32 int_size[2], bits_size;
	int ret;

	ret = av1e_calc_buffer_reqs(&prop, &r, int_size, &bits_size);
	if (ret)
		return ret;

	src->width = width;
	/* Y scanlines, so that UV starts at bytesperline * height */
	src->height = r.height[1];
	src->pixelformat = V4L2_PIX_FMT_NV12;
	src->field = V4L2_FIELD_NONE;
	src->num_planes = 1;
	src->plane_fmt[0].bytesperline = r.stride[1];
	src->plane_fmt[0].sizeimage = r.size[1] + r.size[3];
	memset(src->plane_fmt[0].reserved, 0, sizeof(src->plane_fmt[0].reserved));

	if (dst_size)
		*dst_size = bits_size + AV1E_BITS_HEADROOM;

	return 0;
}

static int av1e_set_src_fmt(struct av1e_inst *inst, u32 width, u32 height)
{
	struct v4l2_pix_format_mplane *dst = &inst->fmt_dst;
	u32 dst_size;
	int ret;

	ret = av1e_calc_fmt(inst, width, height, &inst->fmt_src, &dst_size);
	if (ret)
		return ret;

	inst->fmt_src.colorspace = inst->fmt_src.colorspace ?: V4L2_COLORSPACE_REC709;
	inst->in_width = inst->fmt_src.width;
	inst->in_height = inst->fmt_src.height;

	dst->width = inst->in_width;
	dst->height = inst->in_height;
	dst->pixelformat = V4L2_PIX_FMT_AV1;
	dst->field = V4L2_FIELD_NONE;
	dst->num_planes = 1;
	dst->plane_fmt[0].bytesperline = 0;
	dst->plane_fmt[0].sizeimage = dst_size;
	inst->dst_min_size = dst_size;
	dst->colorspace = inst->fmt_src.colorspace;
	dst->xfer_func = inst->fmt_src.xfer_func;
	dst->ycbcr_enc = inst->fmt_src.ycbcr_enc;
	dst->quantization = inst->fmt_src.quantization;

	return 0;
}

static int av1e_querycap(struct file *filp, void *fh, struct v4l2_capability *cap)
{
	strscpy(cap->driver, AV1E_DRV_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Qualcomm AV1 encoder", sizeof(cap->card));

	return 0;
}

static int av1e_enum_fmt_vid_out(struct file *filp, void *fh, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_NV12;

	return 0;
}

static int av1e_enum_fmt_vid_cap(struct file *filp, void *fh, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_AV1;
	f->flags = V4L2_FMT_FLAG_COMPRESSED;

	return 0;
}

static int av1e_g_fmt(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);

	mutex_lock(&inst->lock);
	f->fmt.pix_mp = V4L2_TYPE_IS_OUTPUT(f->type) ? inst->fmt_src : inst->fmt_dst;
	mutex_unlock(&inst->lock);

	return 0;
}

static int av1e_try_fmt_out(struct av1e_inst *inst, struct v4l2_format *f, u32 *width,
			    u32 *height)
{
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	u32 min_w, max_w, min_h, max_h;
	int ret;

	av1e_dim_limits(inst->core, &min_w, &max_w, &min_h, &max_h);
	/* Clamp first, ALIGN() of a huge size wraps */
	*width = ALIGN(clamp(pix->width, min_w, max_w), 2);
	*height = ALIGN(clamp(pix->height, min_h, max_h), 2);

	ret = av1e_calc_fmt(inst, *width, *height, pix, NULL);
	if (ret)
		return ret;

	if (pix->colorspace == V4L2_COLORSPACE_DEFAULT)
		pix->colorspace = V4L2_COLORSPACE_REC709;
	pix->flags = 0;
	memset(pix->reserved, 0, sizeof(pix->reserved));

	return 0;
}

static void av1e_try_fmt_cap(struct av1e_inst *inst, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	u32 sizeimage = min_t(u32, pix->plane_fmt[0].sizeimage, AV1E_MAX_BITS_SIZE);

	*pix = inst->fmt_dst;
	/* Bigger than the FW minimum is fine, never smaller */
	pix->plane_fmt[0].sizeimage = max(sizeimage, inst->dst_min_size);
}

static int av1e_try_fmt_vid_out(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	u32 width, height;
	int ret;

	mutex_lock(&inst->lock);
	ret = av1e_try_fmt_out(inst, f, &width, &height);
	mutex_unlock(&inst->lock);

	return ret;
}

static int av1e_try_fmt_vid_cap(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);

	mutex_lock(&inst->lock);
	av1e_try_fmt_cap(inst, f);
	mutex_unlock(&inst->lock);

	return 0;
}

static int av1e_s_fmt_vid_out(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	u32 width, height;
	int ret;

	mutex_lock(&inst->lock);
	ret = av1e_try_fmt_out(inst, f, &width, &height);
	if (ret)
		goto unlock;

	inst->fmt_src.colorspace = pix->colorspace;
	inst->fmt_src.xfer_func = pix->xfer_func;
	inst->fmt_src.ycbcr_enc = pix->ycbcr_enc;
	inst->fmt_src.quantization = pix->quantization;
	ret = av1e_set_src_fmt(inst, width, height);
	if (!ret)
		*pix = inst->fmt_src;
unlock:
	mutex_unlock(&inst->lock);

	return ret;
}

static int av1e_s_fmt_vid_cap(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);

	mutex_lock(&inst->lock);
	av1e_try_fmt_cap(inst, f);
	inst->fmt_dst = f->fmt.pix_mp;
	mutex_unlock(&inst->lock);

	return 0;
}

static int av1e_enum_framesizes(struct file *filp, void *fh, struct v4l2_frmsizeenum *fsize)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	u32 min_w, max_w, min_h, max_h;

	if (fsize->index)
		return -EINVAL;

	if (fsize->pixel_format != V4L2_PIX_FMT_NV12 && fsize->pixel_format != V4L2_PIX_FMT_AV1)
		return -EINVAL;

	av1e_dim_limits(inst->core, &min_w, &max_w, &min_h, &max_h);
	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise.min_width = min_w;
	fsize->stepwise.max_width = max_w;
	fsize->stepwise.step_width = 2;
	fsize->stepwise.min_height = min_h;
	fsize->stepwise.max_height = max_h;
	fsize->stepwise.step_height = 2;

	return 0;
}

static int av1e_open(struct file *filp)
{
	struct av1e_core *core = video_drvdata(filp);
	u32 min_w, max_w, min_h, max_h;
	struct av1e_inst *inst;
	int ret;

	ret = av1e_core_init(core);
	if (ret) {
		dev_err(core->dev, "core init failed %d\n", ret);
		return ret;
	}

	inst = kzalloc_obj(*inst);
	if (!inst)
		return -ENOMEM;

	inst->core = core;
	mutex_init(&inst->lock);

	v4l2_fh_init(&inst->fh, video_devdata(filp));

	av1e_dim_limits(core, &min_w, &max_w, &min_h, &max_h);
	ret = av1e_set_src_fmt(inst, clamp(AV1E_DEF_WIDTH, min_w, max_w),
			       clamp(AV1E_DEF_HEIGHT, min_h, max_h));
	if (ret)
		goto err_fh_exit;

	v4l2_fh_add(&inst->fh, filp);

	return 0;

err_fh_exit:
	v4l2_fh_exit(&inst->fh);
	mutex_destroy(&inst->lock);
	kfree(inst);

	return ret;
}

static int av1e_close(struct file *filp)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);

	v4l2_fh_del(&inst->fh, filp);
	v4l2_fh_exit(&inst->fh);
	mutex_destroy(&inst->lock);
	kfree(inst);

	return 0;
}

const struct v4l2_file_operations av1e_v4l2_file_ops = {
	.owner = THIS_MODULE,
	.open = av1e_open,
	.release = av1e_close,
	.unlocked_ioctl = video_ioctl2,
};

const struct v4l2_ioctl_ops av1e_v4l2_ioctl_ops_enc = {
	.vidioc_querycap = av1e_querycap,
	.vidioc_enum_fmt_vid_out = av1e_enum_fmt_vid_out,
	.vidioc_enum_fmt_vid_cap = av1e_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_out_mplane = av1e_g_fmt,
	.vidioc_g_fmt_vid_cap_mplane = av1e_g_fmt,
	.vidioc_try_fmt_vid_out_mplane = av1e_try_fmt_vid_out,
	.vidioc_try_fmt_vid_cap_mplane = av1e_try_fmt_vid_cap,
	.vidioc_s_fmt_vid_out_mplane = av1e_s_fmt_vid_out,
	.vidioc_s_fmt_vid_cap_mplane = av1e_s_fmt_vid_cap,
	.vidioc_enum_framesizes = av1e_enum_framesizes,
};
