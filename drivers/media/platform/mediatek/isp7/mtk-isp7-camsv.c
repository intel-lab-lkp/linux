// SPDX-License-Identifier: GPL-2.0-only
/* MT6983 ISP7.1 CAMSV capture, based on MediaTek's CAMSV register definitions. */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <media/media-device.h>
#include <media/v4l2-async.h>
#include <media/v4l2-common.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-contig.h>
#include <media/videobuf2-v4l2.h>

#include "mtk-isp7.h"

#define CAMSV_FBC_ENQUEUE		0x0014
#define CAMSV_FBC_INCREMENT		BIT(0)
#define CAMSV_MODULE_EN			0x0040
#define CAMSV_TG_ENABLE			BIT(0)
#define CAMSV_PACK_ENABLE		BIT(2)
#define CAMSV_IMGO_ENABLE		BIT(4)
#define CAMSV_DB_LOAD_SRC		GENMASK(29, 28)
#define CAMSV_DB_LOAD_SUB_SOF		2
#define CAMSV_DB_ENABLE			BIT(30)
#define CAMSV_FORMAT			0x0044
#define CAMSV_FORMAT_RAW10		1
#define CAMSV_INT_ENABLE		0x0048
#define CAMSV_INT_STATUS		0x004c
#define CAMSV_INT_TG_ERROR		(BIT(4) | BIT(5))
#define CAMSV_INT_DMA_ERROR		(BIT(16) | BIT(17))
#define CAMSV_INT_IMGO_DONE		BIT(20)
#define CAMSV_INT_MASK			(CAMSV_INT_TG_ERROR | CAMSV_INT_DMA_ERROR | \
					 CAMSV_INT_IMGO_DONE)
#define CAMSV_SW_CTL			0x0050
#define CAMSV_SW_RESET			BIT(0)
#define CAMSV_RESET_ACK			BIT(1)
#define CAMSV_HW_RESET			BIT(2)
#define CAMSV_CLK_ENABLE		0x0060
#define CAMSV_PIPE_CLOCKS		(BIT(0) | BIT(1) | BIT(2) | BIT(15))
#define CAMSV_DCIF_SET			0x0074
#define CAMSV_PACK			0x007c
#define CAMSV_PACK_RAW10_CSI2		143
#define CAMSV_PACK_PIX_MODE		GENMASK(9, 8)
#define CAMSV_TG_SEN_MODE		0x0100
#define CAMSV_TG_CMOS_ENABLE		BIT(0)
#define CAMSV_TG_PIX_MODE		GENMASK(5, 4)
#define CAMSV_TG_TIMESTAMP		BIT(16)
#define CAMSV_TG_VF_CON			0x0104
#define CAMSV_TG_VFDATA_ENABLE		BIT(0)
#define CAMSV_TG_GRAB_WIDTH		0x0108
#define CAMSV_TG_GRAB_HEIGHT		0x010c
#define CAMSV_TG_PATH_CFG		0x0110
#define CAMSV_TG_DB_LOAD_DISABLE	BIT(8)
#define CAMSV_TG_FRAME_SIZE		0x0138
#define CAMSV_TG_STATUS			0x013c
#define CAMSV_TG_STATE			GENMASK(13, 8)
#define CAMSV_TG_IDLE			BIT(8)
#define CAMSV_PACK_CON			0x01c0
#define CAMSV_PACK_INPUT_BITS		GENMASK(20, 16)
#define CAMSV_IMGO_FBC_CTL		0x0240
#define CAMSV_IMGO_FBC_ENABLE		BIT(15)
#define CAMSV_IMGO_FBC_STATUS		0x0244
#define CAMSV_DMA_FUNCTION		0x0600
#define CAMSV_DMA_DCM			BIT(26)
#define CAMSV_IMGO_ADDR			0x0700
#define CAMSV_IMGO_ADDR_HIGH		0x0704
#define CAMSV_IMGO_OFFSET		0x0708
#define CAMSV_IMGO_OFFSET_HIGH		0x070c
#define CAMSV_IMGO_WIDTH		0x0710
#define CAMSV_IMGO_HEIGHT		0x0714
#define CAMSV_IMGO_STRIDE		0x0718
#define CAMSV_IMGO_CON0			0x0720
#define CAMSV_IMGO_CON1			0x0724
#define CAMSV_IMGO_CON2			0x0728
#define CAMSV_IMGO_CON3			0x072c
#define CAMSV_IMGO_CON4			0x0730
#define CAMSV_IMGO_ERR			0x0734
#define CAMSV_IMGO_CROP			0x074c
#define CAMSV_FRAME_SEQ			0x075c

#define CAMSV_A_MUX			3
#define CAMSV_PIXEL_MODE		1 /* Two pixels per clock cycle */
#define CAMSV_STRIDE_ALIGN		4
#define CAMSV_MAX_STRIDE		round_down(U16_MAX, CAMSV_STRIDE_ALIGN)

struct camsv_input {
	struct v4l2_subdev *sensor;
	struct media_link *link;
	unsigned int port;
	unsigned int pad;
};

struct camsv_connection {
	struct v4l2_async_connection asc;
	unsigned int index;
};

struct camsv_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head queue;
};

struct mtk_camsv {
	struct device *dev;
	void __iomem *base;
	struct mtk_seninf *seninf;
	struct clk_bulk_data *clks;
	unsigned int num_clks;
	int irq;

	struct media_device mdev;
	struct media_pad pad;
	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct v4l2_async_notifier notifier;
	struct vb2_queue queue;
	struct mutex lock; /* ioctls, queue ownership and sensor binding */
	struct camsv_input inputs[SENINF_NUM_PORTS];
	unsigned int num_inputs;
	unsigned int input;
	struct v4l2_pix_format format;
	bool switching_input; /* protected by mdev.graph_mutex */

	/* Serialize FBC buffer submission and completion with the ISP IRQ. */
	spinlock_t dma_lock;
	struct list_head pending;
	struct camsv_buffer *active;
	u32 sequence;
	bool running;
	bool frame_error;
};

static u32 camsv_fourcc(u32 mbus_code)
{
	switch (mbus_code) {
	case MEDIA_BUS_FMT_SBGGR10_1X10:
		return V4L2_PIX_FMT_SBGGR10P;
	case MEDIA_BUS_FMT_SGBRG10_1X10:
		return V4L2_PIX_FMT_SGBRG10P;
	case MEDIA_BUS_FMT_SGRBG10_1X10:
		return V4L2_PIX_FMT_SGRBG10P;
	case MEDIA_BUS_FMT_SRGGB10_1X10:
		return V4L2_PIX_FMT_SRGGB10P;
	default:
		return 0;
	}
}

static unsigned int camsv_raw10_line_bytes(unsigned int width)
{
	return ALIGN(width * 5 / 4, CAMSV_STRIDE_ALIGN);
}

static int camsv_fill_pix(struct v4l2_pix_format *pix,
			  const struct v4l2_mbus_framefmt *mbus, unsigned int stride)
{
	u32 fourcc = camsv_fourcc(mbus->code);
	unsigned int min_stride;

	if (!fourcc || mbus->width > 8192 || mbus->height > 8192 ||
	    !mbus->width || !mbus->height || mbus->width % 4)
		return -EINVAL;

	min_stride = camsv_raw10_line_bytes(mbus->width);
	stride = clamp_t(unsigned int, stride, min_stride, CAMSV_MAX_STRIDE);
	*pix = (struct v4l2_pix_format) {
		.width = mbus->width,
		.height = mbus->height,
		.pixelformat = fourcc,
		.field = V4L2_FIELD_NONE,
		.bytesperline = ALIGN(stride, CAMSV_STRIDE_ALIGN),
		.colorspace = V4L2_COLORSPACE_RAW,
		.xfer_func = V4L2_XFER_FUNC_NONE,
		.quantization = V4L2_QUANTIZATION_FULL_RANGE,
	};
	pix->sizeimage = pix->bytesperline * pix->height;
	return 0;
}

static int camsv_sensor_format(const struct camsv_input *input,
			       struct v4l2_pix_format *pix)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = input->pad,
	};
	int ret;

	if (!input->sensor)
		return -ENOLINK;
	ret = v4l2_subdev_call_state_active(input->sensor, pad, get_fmt, &fmt);
	return ret ? ret : camsv_fill_pix(pix, &fmt.format, 0);
}

static int camsv_reset(struct mtk_camsv *cam)
{
	void __iomem *base = cam->base;
	u32 val;
	int ret;

	writel(0, base + CAMSV_SW_CTL);
	writel(CAMSV_SW_RESET, base + CAMSV_SW_CTL);
	ret = readl_poll_timeout(base + CAMSV_SW_CTL, val,
				 val & CAMSV_RESET_ACK, 10, 100000);
	writel(CAMSV_HW_RESET, base + CAMSV_SW_CTL);
	writel(0, base + CAMSV_SW_CTL);
	return ret;
}

static int camsv_config(struct mtk_camsv *cam)
{
	void __iomem *base = cam->base;
	const struct v4l2_pix_format *pix = &cam->format;
	u32 sen_mode = CAMSV_TG_TIMESTAMP | FIELD_PREP(CAMSV_TG_PIX_MODE, CAMSV_PIXEL_MODE);
	u32 modules = CAMSV_TG_ENABLE | CAMSV_PACK_ENABLE | CAMSV_IMGO_ENABLE |
		      FIELD_PREP(CAMSV_DB_LOAD_SRC, CAMSV_DB_LOAD_SUB_SOF);
	int ret;

	writel(CAMSV_PIPE_CLOCKS, base + CAMSV_CLK_ENABLE);
	ret = camsv_reset(cam);
	if (ret)
		return ret;

	writel(0, base + CAMSV_INT_ENABLE);
	readl(base + CAMSV_INT_STATUS);
	writel(CAMSV_PIPE_CLOCKS, base + CAMSV_CLK_ENABLE);
	writel(modules, base + CAMSV_MODULE_EN);
	writel(CAMSV_FORMAT_RAW10, base + CAMSV_FORMAT);
	writel(0, base + CAMSV_DCIF_SET);
	writel(CAMSV_PACK_RAW10_CSI2 |
	       FIELD_PREP(CAMSV_PACK_PIX_MODE, CAMSV_PIXEL_MODE), base + CAMSV_PACK);
	writel(FIELD_PREP(CAMSV_PACK_INPUT_BITS, 14), base + CAMSV_PACK_CON);
	writel(sen_mode, base + CAMSV_TG_SEN_MODE);
	writel(pix->width << 16, base + CAMSV_TG_GRAB_WIDTH);
	writel(pix->height << 16, base + CAMSV_TG_GRAB_HEIGHT);
	writel(CAMSV_TG_DB_LOAD_DISABLE, base + CAMSV_TG_PATH_CFG);
	writel(CAMSV_DMA_DCM, base + CAMSV_DMA_FUNCTION);
	writel(0, base + CAMSV_IMGO_CROP);
	writel(0, base + CAMSV_IMGO_OFFSET);
	writel(0, base + CAMSV_IMGO_OFFSET_HIGH);
	writel(camsv_raw10_line_bytes(pix->width) - 1, base + CAMSV_IMGO_WIDTH);
	writel(pix->height - 1, base + CAMSV_IMGO_HEIGHT);
	writel(pix->bytesperline, base + CAMSV_IMGO_STRIDE);

	/* FIFO size and thresholds for the large CAMSV A DMA channel. */
	writel(0x10000300, base + CAMSV_IMGO_CON0);
	writel(0x00c00060, base + CAMSV_IMGO_CON1);
	writel(0x01800120, base + CAMSV_IMGO_CON2);
	writel(0x820001a0, base + CAMSV_IMGO_CON3);
	writel(0x812000c0, base + CAMSV_IMGO_CON4);

	writel(CAMSV_IMGO_FBC_ENABLE, base + CAMSV_IMGO_FBC_CTL);
	writel(modules | CAMSV_DB_ENABLE, base + CAMSV_MODULE_EN);
	writel(sen_mode | CAMSV_TG_CMOS_ENABLE, base + CAMSV_TG_SEN_MODE);
	return 0;
}

static void camsv_disable(struct mtk_camsv *cam)
{
	void __iomem *base = cam->base;
	u32 status;
	int ret;

	writel(0, base + CAMSV_TG_VF_CON);
	ret = readl_poll_timeout(base + CAMSV_TG_STATUS, status,
				 (status & CAMSV_TG_STATE) == CAMSV_TG_IDLE,
				 10, 100000);
	if (ret)
		dev_warn(cam->dev, "timing generator did not go idle: %#x\n", status);
	dev_dbg(cam->dev, "stream stopped: IRQ %08x, TG %08x, frame %08x, FBC %08x, DMA %08x\n",
		readl(base + CAMSV_INT_STATUS), status, readl(base + CAMSV_TG_FRAME_SIZE),
		readl(base + CAMSV_IMGO_FBC_STATUS), readl(base + CAMSV_IMGO_ERR));
	ret = camsv_reset(cam);
	if (ret)
		dev_warn(cam->dev, "DMA reset timed out\n");
	writel(0, base + CAMSV_MODULE_EN);
	writel(0, base + CAMSV_IMGO_FBC_CTL);
	writel(0, base + CAMSV_TG_SEN_MODE);
	writel(0, base + CAMSV_CLK_ENABLE);
}

static void camsv_submit_locked(struct mtk_camsv *cam)
{
	void __iomem *base = cam->base;
	struct camsv_buffer *buf;
	dma_addr_t addr;

	if (!cam->running || cam->active || list_empty(&cam->pending))
		return;
	buf = list_first_entry(&cam->pending, struct camsv_buffer, queue);
	list_del(&buf->queue);
	cam->active = buf;
	cam->frame_error = false;
	addr = vb2_dma_contig_plane_dma_addr(&buf->vb.vb2_buf, 0);
	writel(cam->sequence + 1, base + CAMSV_FRAME_SEQ);
	writel(lower_32_bits(addr), base + CAMSV_IMGO_ADDR);
	writel(upper_32_bits(addr), base + CAMSV_IMGO_ADDR_HIGH);
	writel(CAMSV_FBC_INCREMENT, base + CAMSV_FBC_ENQUEUE);
}

static irqreturn_t camsv_irq(int irq, void *data)
{
	struct mtk_camsv *cam = data;
	struct camsv_buffer *done = NULL;
	enum vb2_buffer_state result = VB2_BUF_STATE_DONE;
	u32 status = readl(cam->base + CAMSV_INT_STATUS);

	if (!status)
		return IRQ_NONE;

	spin_lock(&cam->dma_lock);
	if (status & (CAMSV_INT_DMA_ERROR | CAMSV_INT_TG_ERROR)) {
		cam->frame_error = true;
		dev_dbg_ratelimited(cam->dev, "status %08x, frame %08x, FBC %08x, DMA %08x\n",
				    status, readl(cam->base + CAMSV_TG_FRAME_SIZE),
				    readl(cam->base + CAMSV_IMGO_FBC_STATUS),
				    readl(cam->base + CAMSV_IMGO_ERR));
	}
	if (cam->running && cam->active && status & CAMSV_INT_IMGO_DONE) {
		done = cam->active;
		cam->active = NULL;
		done->vb.sequence = cam->sequence++;
		done->vb.field = V4L2_FIELD_NONE;
		done->vb.vb2_buf.timestamp = ktime_get_ns();
		if (cam->frame_error)
			result = VB2_BUF_STATE_ERROR;
		camsv_submit_locked(cam);
	}
	spin_unlock(&cam->dma_lock);

	if (done)
		vb2_buffer_done(&done->vb.vb2_buf, result);
	return IRQ_HANDLED;
}

static int camsv_queue_setup(struct vb2_queue *q, unsigned int *buffers,
			     unsigned int *planes, unsigned int sizes[],
			     struct device *alloc_devs[])
{
	struct mtk_camsv *cam = vb2_get_drv_priv(q);
	unsigned int size = cam->format.sizeimage;

	if (!size)
		return -ENOLINK;
	if (*planes)
		return *planes == 1 && sizes[0] >= size ? 0 : -EINVAL;
	*planes = 1;
	sizes[0] = size;
	return 0;
}

static int camsv_buffer_prepare(struct vb2_buffer *vb)
{
	struct mtk_camsv *cam = vb2_get_drv_priv(vb->vb2_queue);
	unsigned int size = cam->format.sizeimage;

	if (vb2_plane_size(vb, 0) < size)
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, size);
	return 0;
}

static void camsv_buffer_queue(struct vb2_buffer *vb)
{
	struct mtk_camsv *cam = vb2_get_drv_priv(vb->vb2_queue);
	struct camsv_buffer *buf = container_of(to_vb2_v4l2_buffer(vb),
					      struct camsv_buffer, vb);
	unsigned long flags;

	spin_lock_irqsave(&cam->dma_lock, flags);
	list_add_tail(&buf->queue, &cam->pending);
	camsv_submit_locked(cam);
	spin_unlock_irqrestore(&cam->dma_lock, flags);
}

static void camsv_return_buffers(struct mtk_camsv *cam, enum vb2_buffer_state state)
{
	struct camsv_buffer *buf, *next;
	unsigned long flags;
	LIST_HEAD(pending);

	spin_lock_irqsave(&cam->dma_lock, flags);
	cam->running = false;
	if (cam->active) {
		list_add(&cam->active->queue, &cam->pending);
		cam->active = NULL;
	}
	list_splice_init(&cam->pending, &pending);
	spin_unlock_irqrestore(&cam->dma_lock, flags);

	list_for_each_entry_safe(buf, next, &pending, queue) {
		list_del(&buf->queue);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
}

static int camsv_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct mtk_camsv *cam = vb2_get_drv_priv(q);
	struct camsv_input *input = &cam->inputs[cam->input];
	struct v4l2_subdev *sensor = input->sensor;
	unsigned long flags;
	s64 freq;
	int ret;

	if (!sensor || !(input->link->flags & MEDIA_LNK_FL_ENABLED)) {
		ret = -ENOLINK;
		goto return_buffers;
	}
	freq = v4l2_get_link_freq(&sensor->entity.pads[input->pad], 10, 8);
	if (freq <= 0) {
		ret = freq ? freq : -EINVAL;
		dev_err(cam->dev, "%s link frequency unavailable: %d\n", sensor->name, ret);
		goto return_buffers;
	}

	ret = pm_runtime_resume_and_get(cam->dev);
	if (ret < 0)
		goto return_buffers;
	ret = clk_bulk_prepare_enable(cam->num_clks, cam->clks);
	if (ret)
		goto suspend;
	ret = camsv_config(cam);
	if (ret)
		goto disable_clocks;
	ret = mtk_seninf_start(cam->seninf, input->port, cam->format.width,
			       cam->format.height, CAMSV_PIXEL_MODE, CAMSV_A_MUX, freq);
	if (ret)
		goto disable_camsv;

	spin_lock_irqsave(&cam->dma_lock, flags);
	cam->sequence = 0;
	cam->running = true;
	camsv_submit_locked(cam);
	spin_unlock_irqrestore(&cam->dma_lock, flags);
	writel(CAMSV_INT_MASK, cam->base + CAMSV_INT_ENABLE);
	enable_irq(cam->irq);
	writel(CAMSV_TG_VFDATA_ENABLE, cam->base + CAMSV_TG_VF_CON);
	writel(0, cam->base + CAMSV_TG_PATH_CFG);
	ret = v4l2_subdev_enable_streams(sensor, input->pad, BIT_ULL(0));
	if (!ret)
		return 0;
	dev_err(cam->dev, "%s stream start failed: %d\n", sensor->name, ret);

	disable_irq(cam->irq);
	writel(0, cam->base + CAMSV_INT_ENABLE);
	spin_lock_irqsave(&cam->dma_lock, flags);
	cam->running = false;
	spin_unlock_irqrestore(&cam->dma_lock, flags);
	camsv_disable(cam);
	mtk_seninf_stop(cam->seninf, input->port, CAMSV_A_MUX);
	goto disable_clocks;

disable_camsv:
	camsv_disable(cam);
disable_clocks:
	clk_bulk_disable_unprepare(cam->num_clks, cam->clks);
suspend:
	pm_runtime_put(cam->dev);
return_buffers:
	camsv_return_buffers(cam, VB2_BUF_STATE_QUEUED);
	return ret;
}

static void camsv_stop_streaming(struct vb2_queue *q)
{
	struct mtk_camsv *cam = vb2_get_drv_priv(q);
	struct camsv_input *input = &cam->inputs[cam->input];
	unsigned long flags;

	disable_irq(cam->irq);
	writel(0, cam->base + CAMSV_INT_ENABLE);
	spin_lock_irqsave(&cam->dma_lock, flags);
	cam->running = false;
	spin_unlock_irqrestore(&cam->dma_lock, flags);
	camsv_disable(cam);
	v4l2_subdev_disable_streams(input->sensor, input->pad, BIT_ULL(0));
	mtk_seninf_stop(cam->seninf, input->port, CAMSV_A_MUX);
	clk_bulk_disable_unprepare(cam->num_clks, cam->clks);
	pm_runtime_put(cam->dev);
	camsv_return_buffers(cam, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops camsv_queue_ops = {
	.queue_setup = camsv_queue_setup,
	.buf_prepare = camsv_buffer_prepare,
	.buf_queue = camsv_buffer_queue,
	.start_streaming = camsv_start_streaming,
	.stop_streaming = camsv_stop_streaming,
};

static int camsv_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	strscpy(cap->driver, "mtk-isp7", sizeof(cap->driver));
	strscpy(cap->card, "MT6983 CAMSV", sizeof(cap->card));
	return 0;
}

static int camsv_enum_input(struct file *file, void *priv, struct v4l2_input *info)
{
	struct mtk_camsv *cam = video_drvdata(file);
	const struct camsv_input *input;

	if (info->index >= cam->num_inputs)
		return -EINVAL;
	input = &cam->inputs[info->index];
	info->type = V4L2_INPUT_TYPE_CAMERA;
	if (input->sensor) {
		strscpy(info->name, input->sensor->name, sizeof(info->name));
	} else {
		snprintf(info->name, sizeof(info->name), "CSI-%u", input->port);
		info->status = V4L2_IN_ST_NO_SIGNAL;
	}
	return 0;
}

static int camsv_g_input(struct file *file, void *priv, unsigned int *index)
{
	struct mtk_camsv *cam = video_drvdata(file);

	*index = cam->input;
	return 0;
}

static int camsv_s_input(struct file *file, void *priv, unsigned int index)
{
	struct mtk_camsv *cam = video_drvdata(file);
	struct media_link *previous = cam->inputs[cam->input].link;
	struct media_link *next;
	int ret;

	if (index >= cam->num_inputs)
		return -EINVAL;
	next = cam->inputs[index].link;
	if (!next)
		return -ENOLINK;
	if (next->flags & MEDIA_LNK_FL_ENABLED)
		return 0;
	if (vb2_is_busy(&cam->queue))
		return -EBUSY;

	mutex_lock(&cam->mdev.graph_mutex);
	cam->switching_input = true;
	if (previous && previous->flags & MEDIA_LNK_FL_ENABLED) {
		ret = __media_entity_setup_link(previous, previous->flags & ~MEDIA_LNK_FL_ENABLED);
		if (ret)
			goto unlock;
	} else {
		previous = NULL;
	}

	ret = __media_entity_setup_link(next, next->flags | MEDIA_LNK_FL_ENABLED);
	if (ret && previous)
		__media_entity_setup_link(previous, previous->flags | MEDIA_LNK_FL_ENABLED);

unlock:
	cam->switching_input = false;
	mutex_unlock(&cam->mdev.graph_mutex);
	return ret;
}

static int camsv_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *fmt)
{
	struct mtk_camsv *cam = video_drvdata(file);

	if (fmt->index || !cam->format.pixelformat)
		return -EINVAL;
	fmt->pixelformat = cam->format.pixelformat;
	return 0;
}

static int camsv_g_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct mtk_camsv *cam = video_drvdata(file);

	if (!cam->format.sizeimage)
		return -ENOLINK;
	fmt->fmt.pix = cam->format;
	return 0;
}

static int camsv_set_fmt(struct mtk_camsv *cam, struct v4l2_pix_format *pix, bool active)
{
	struct camsv_input *input = &cam->inputs[cam->input];
	static struct lock_class_key key;
	struct v4l2_subdev_state *state;
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = input->pad,
	};
	int ret;

	if (!input->sensor)
		return -ENOLINK;
	ret = v4l2_subdev_call_state_active(input->sensor, pad, get_fmt, &fmt);
	if (ret)
		return ret;
	fmt.which = active ? V4L2_SUBDEV_FORMAT_ACTIVE : V4L2_SUBDEV_FORMAT_TRY;
	fmt.format.width = pix->width;
	fmt.format.height = pix->height;
	if (active) {
		state = v4l2_subdev_get_unlocked_active_state(input->sensor);
	} else {
		state = __v4l2_subdev_state_alloc(input->sensor, "mtk-camsv:try", &key);
		if (IS_ERR(state))
			return PTR_ERR(state);
	}
	if (state)
		v4l2_subdev_lock_state(state);
	ret = v4l2_subdev_call(input->sensor, pad, set_fmt, NULL, state, &fmt);
	if (state)
		v4l2_subdev_unlock_state(state);
	if (!active)
		__v4l2_subdev_state_free(state);
	return ret ? ret : camsv_fill_pix(pix, &fmt.format, pix->bytesperline);
}

static int camsv_try_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	return camsv_set_fmt(video_drvdata(file), &fmt->fmt.pix, false);
}

static int camsv_s_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct mtk_camsv *cam = video_drvdata(file);
	int ret;

	if (vb2_is_busy(&cam->queue))
		return -EBUSY;
	ret = camsv_set_fmt(cam, &fmt->fmt.pix, true);
	if (!ret)
		cam->format = fmt->fmt.pix;
	return ret;
}

static int camsv_enum_framesizes(struct file *file, void *priv,
				 struct v4l2_frmsizeenum *fsize)
{
	struct mtk_camsv *cam = video_drvdata(file);
	struct camsv_input *input = &cam->inputs[cam->input];
	struct v4l2_subdev_format fmt = { .which = V4L2_SUBDEV_FORMAT_ACTIVE };
	struct v4l2_subdev_frame_size_enum size = {
		.index = fsize->index,
		.pad = input->pad,
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
	};
	int ret;

	if (!input->sensor || fsize->pixel_format != cam->format.pixelformat)
		return -EINVAL;
	fmt.pad = input->pad;
	ret = v4l2_subdev_call_state_active(input->sensor, pad, get_fmt, &fmt);
	if (ret)
		return ret;
	size.code = fmt.format.code;
	ret = v4l2_subdev_call_state_active(input->sensor, pad, enum_frame_size, &size);
	if (ret)
		return ret;
	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = size.max_width;
	fsize->discrete.height = size.max_height;
	return 0;
}

static const struct v4l2_ioctl_ops camsv_ioctl_ops = {
	.vidioc_querycap = camsv_querycap,
	.vidioc_enum_input = camsv_enum_input,
	.vidioc_g_input = camsv_g_input,
	.vidioc_s_input = camsv_s_input,
	.vidioc_enum_fmt_vid_cap = camsv_enum_fmt,
	.vidioc_g_fmt_vid_cap = camsv_g_fmt,
	.vidioc_s_fmt_vid_cap = camsv_s_fmt,
	.vidioc_try_fmt_vid_cap = camsv_try_fmt,
	.vidioc_enum_framesizes = camsv_enum_framesizes,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
};

static const struct v4l2_file_operations camsv_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

static int camsv_link_notify(struct media_link *link, u32 flags, unsigned int notification)
{
	struct mtk_camsv *cam = container_of(link->graph_obj.mdev, struct mtk_camsv, mdev);

	/* VIDIOC_S_INPUT already holds the video lock. */
	if (cam->switching_input)
		return 0;

	/*
	 * V4L2 ioctls can take the graph mutex under the video lock.
	 * An MC link change holds the graph mutex first.
	 */
	if (notification == MEDIA_DEV_NOTIFY_PRE_LINK_CH)
		return mutex_trylock(&cam->lock) ? 0 : -EBUSY;

	mutex_unlock(&cam->lock);
	return 0;
}

static const struct media_device_ops camsv_media_ops = {
	.link_notify = camsv_link_notify,
};

static int camsv_link_setup(struct media_entity *entity, const struct media_pad *local,
			    const struct media_pad *remote, u32 flags)
{
	struct mtk_camsv *cam = video_get_drvdata(media_entity_to_video_device(entity));
	unsigned int i;
	int ret;

	lockdep_assert_held(&cam->lock);
	lockdep_assert_held(&cam->mdev.graph_mutex);

	if (vb2_is_busy(&cam->queue))
		return -EBUSY;
	if (!(flags & MEDIA_LNK_FL_ENABLED))
		return 0;
	if (media_pad_remote_pad_first(local))
		return -EBUSY;

	for (i = 0; i < cam->num_inputs; i++) {
		struct camsv_input *input = &cam->inputs[i];

		if (!input->sensor || remote != &input->sensor->entity.pads[input->pad])
			continue;
		ret = camsv_sensor_format(input, &cam->format);
		if (!ret)
			cam->input = i;
		return ret;
	}

	return -ENOLINK;
}

static const struct media_entity_operations camsv_entity_ops = {
	.link_setup = camsv_link_setup,
};

static int camsv_bound(struct v4l2_async_notifier *notifier,
		       struct v4l2_subdev *sd, struct v4l2_async_connection *asc)
{
	struct mtk_camsv *cam = container_of(notifier, struct mtk_camsv, notifier);
	struct camsv_connection *conn = container_of(asc, struct camsv_connection, asc);
	struct camsv_input *input = &cam->inputs[conn->index];
	u32 flags = 0;
	int pad, ret = 0;

	pad = media_entity_get_fwnode_pad(&sd->entity, asc->match.fwnode, MEDIA_PAD_FL_SOURCE);
	if (pad < 0)
		return pad;
	mutex_lock(&cam->lock);
	mutex_lock(&cam->mdev.graph_mutex);
	input->sensor = sd;
	input->pad = pad;
	if (conn->index == cam->input && !vb2_is_busy(&cam->queue)) {
		ret = camsv_sensor_format(input, &cam->format);
		flags = MEDIA_LNK_FL_ENABLED;
	}
	if (!ret)
		ret = media_create_pad_link(&sd->entity, pad, &cam->vdev.entity, 0, flags);
	if (ret)
		input->sensor = NULL;
	else
		input->link = media_entity_find_link(&sd->entity.pads[pad], &cam->pad);
	mutex_unlock(&cam->mdev.graph_mutex);
	mutex_unlock(&cam->lock);
	return ret;
}

static void camsv_unbind(struct v4l2_async_notifier *notifier,
			 struct v4l2_subdev *sd, struct v4l2_async_connection *asc)
{
	struct mtk_camsv *cam = container_of(notifier, struct mtk_camsv, notifier);
	struct camsv_connection *conn = container_of(asc, struct camsv_connection, asc);
	struct camsv_input *input = &cam->inputs[conn->index];

	mutex_lock(&cam->lock);
	if (conn->index == cam->input && vb2_is_streaming(&cam->queue))
		vb2_streamoff(&cam->queue, cam->queue.type);
	input->sensor = NULL;
	input->link = NULL;
	mutex_unlock(&cam->lock);
}

static int camsv_complete(struct v4l2_async_notifier *notifier)
{
	struct mtk_camsv *cam = container_of(notifier, struct mtk_camsv, notifier);
	int ret;

	ret = v4l2_device_register_subdev_nodes(&cam->v4l2_dev);
	if (ret || cam->mdev.devnode)
		return ret;

	return media_device_register(&cam->mdev);
}

static const struct v4l2_async_notifier_operations camsv_notify_ops = {
	.bound = camsv_bound,
	.unbind = camsv_unbind,
	.complete = camsv_complete,
};

static int camsv_add_sensors(struct mtk_camsv *cam)
{
	struct device *seninf = mtk_seninf_dev(cam->seninf);
	struct fwnode_handle *endpoint;
	unsigned int port;

	/* Enumerate CSI inputs in port order regardless of DT source order. */
	for (port = 0; port < SENINF_NUM_PORTS; port++) {
		struct v4l2_fwnode_endpoint local = { .bus_type = V4L2_MBUS_CSI2_DPHY };
		struct camsv_connection *conn;
		int ret;

		endpoint = fwnode_graph_get_endpoint_by_id(dev_fwnode(seninf), port, 0, 0);
		if (!endpoint)
			continue;
		ret = v4l2_fwnode_endpoint_parse(endpoint, &local);
		if (ret || local.bus.mipi_csi2.num_data_lanes != 4) {
			fwnode_handle_put(endpoint);
			return ret ? ret : -EINVAL;
		}
		conn = v4l2_async_nf_add_fwnode_remote(&cam->notifier, endpoint,
						       struct camsv_connection);
		fwnode_handle_put(endpoint);
		if (IS_ERR(conn))
			return PTR_ERR(conn);
		conn->index = cam->num_inputs;
		cam->inputs[cam->num_inputs++].port = port;
	}
	return cam->num_inputs ? 0 : -ENODEV;
}

static void camsv_release(struct v4l2_device *v4l2_dev)
{
	struct mtk_camsv *cam = container_of(v4l2_dev, struct mtk_camsv, v4l2_dev);

	media_entity_cleanup(&cam->vdev.entity);
	media_device_cleanup(&cam->mdev);
	mutex_destroy(&cam->lock);
	kfree(cam);
}

static int camsv_register(struct mtk_camsv *cam)
{
	int ret;

	v4l2_async_nf_init(&cam->notifier, &cam->v4l2_dev);
	cam->notifier.ops = &camsv_notify_ops;
	ret = camsv_add_sensors(cam);
	if (ret)
		goto cleanup_notifier;
	cam->queue = (struct vb2_queue) {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.io_modes = VB2_MMAP | VB2_DMABUF,
		.drv_priv = cam,
		.buf_struct_size = sizeof(struct camsv_buffer),
		.ops = &camsv_queue_ops,
		.mem_ops = &vb2_dma_contig_memops,
		.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC,
		.lock = &cam->lock,
		.min_queued_buffers = 1,
		.dev = cam->dev,
	};
	ret = vb2_queue_init(&cam->queue);
	if (ret)
		goto cleanup_notifier;
	cam->vdev = (struct video_device) {
		.name = "mtk-camsv",
		.v4l2_dev = &cam->v4l2_dev,
		.fops = &camsv_fops,
		.ioctl_ops = &camsv_ioctl_ops,
		.release = video_device_release_empty,
		.lock = &cam->lock,
		.queue = &cam->queue,
		.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING,
	};
	cam->vdev.entity.ops = &camsv_entity_ops;
	cam->pad.flags = MEDIA_PAD_FL_SINK | MEDIA_PAD_FL_MUST_CONNECT;
	ret = media_entity_pads_init(&cam->vdev.entity, 1, &cam->pad);
	if (ret)
		goto release_queue;

	video_set_drvdata(&cam->vdev, cam);
	ret = video_register_device(&cam->vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto release_queue;

	ret = v4l2_async_nf_register(&cam->notifier);
	if (!ret)
		return 0;

	vb2_video_unregister_device(&cam->vdev);
	goto cleanup_notifier;
release_queue:
	vb2_queue_release(&cam->queue);
cleanup_notifier:
	v4l2_async_nf_cleanup(&cam->notifier);
	return ret;
}

static int camsv_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_camsv *cam;
	int ret;

	cam = kzalloc_obj(*cam);
	if (!cam)
		return -ENOMEM;
	cam->dev = dev;
	cam->v4l2_dev.release = camsv_release;
	cam->v4l2_dev.mdev = &cam->mdev;
	cam->mdev.dev = dev;
	cam->mdev.ops = &camsv_media_ops;
	strscpy(cam->mdev.driver_name, "mtk-isp7", sizeof(cam->mdev.driver_name));
	strscpy(cam->mdev.model, "MT6983 CAMSV", sizeof(cam->mdev.model));
	media_device_init(&cam->mdev);
	mutex_init(&cam->lock);
	spin_lock_init(&cam->dma_lock);
	INIT_LIST_HEAD(&cam->pending);
	cam->seninf = mtk_seninf_get(dev);
	if (IS_ERR(cam->seninf)) {
		ret = PTR_ERR(cam->seninf);
		goto free_cam;
	}
	cam->base = devm_platform_ioremap_resource_byname(pdev, "camsv");
	if (IS_ERR(cam->base)) {
		ret = PTR_ERR(cam->base);
		goto free_cam;
	}
	ret = devm_clk_bulk_get_all(dev, &cam->clks);
	if (ret < 0)
		goto free_cam;
	cam->num_clks = ret;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(34));
	if (ret)
		goto free_cam;
	cam->irq = platform_get_irq(pdev, 0);
	if (cam->irq < 0) {
		ret = cam->irq;
		goto free_cam;
	}
	ret = devm_request_irq(dev, cam->irq, camsv_irq, IRQF_NO_AUTOEN, dev_name(dev), cam);
	if (ret)
		goto free_cam;
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		goto free_cam;
	ret = v4l2_device_register(dev, &cam->v4l2_dev);
	if (ret)
		goto free_cam;
	ret = camsv_register(cam);
	if (ret) {
		v4l2_device_unregister(&cam->v4l2_dev);
		v4l2_device_put(&cam->v4l2_dev);
		return dev_err_probe(dev, ret, "failed to register CAMSV\n");
	}
	platform_set_drvdata(pdev, cam);
	return 0;

free_cam:
	camsv_release(&cam->v4l2_dev);
	return dev_err_probe(dev, ret, "failed to register CAMSV\n");
}

static void camsv_remove(struct platform_device *pdev)
{
	struct mtk_camsv *cam = platform_get_drvdata(pdev);

	vb2_video_unregister_device(&cam->vdev);
	v4l2_async_nf_unregister(&cam->notifier);
	v4l2_async_nf_cleanup(&cam->notifier);
	media_device_unregister(&cam->mdev);
	v4l2_device_unregister(&cam->v4l2_dev);
	v4l2_device_put(&cam->v4l2_dev);
}

static const struct of_device_id camsv_of_match[] = {
	{ .compatible = "mediatek,mt6983-camsv" },
	{ }
};
MODULE_DEVICE_TABLE(of, camsv_of_match);

static struct platform_driver mtk_camsv_driver = {
	.probe = camsv_probe,
	.remove = camsv_remove,
	.driver = {
		.name = "mtk-isp7-camsv",
		.of_match_table = camsv_of_match,
	},
};

static struct platform_driver * const mtk_isp7_drivers[] = {
	&mtk_seninf_driver,
	&mtk_camsv_driver,
};

static int __init mtk_isp7_init(void)
{
	return platform_register_drivers(mtk_isp7_drivers, ARRAY_SIZE(mtk_isp7_drivers));
}
module_init(mtk_isp7_init);

static void __exit mtk_isp7_exit(void)
{
	platform_unregister_drivers(mtk_isp7_drivers, ARRAY_SIZE(mtk_isp7_drivers));
}
module_exit(mtk_isp7_exit);

MODULE_DESCRIPTION("MediaTek MT6983 SENINF and CAMSV camera capture");
MODULE_LICENSE("GPL");
