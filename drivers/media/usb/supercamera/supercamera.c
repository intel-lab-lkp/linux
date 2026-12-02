// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * supercamera_v4l2.c - V4L2 driver for "Geek szitman supercamera" USB
 *  endoscope
 *
 * This driver supports USB cameras that use the proprietary
 *  "com.useeplus.protocol". The camera shows up as a standard V4L2 video
 *  device.
 *
 * The camera uses a basic protocol where JPEG frames are split across
 *  multiple USB packets.
 * Each USB packet has a 5-byte header (magic 0xBBAA + camera ID + length)
 *  followed by a camera frame with a 7-byte header
 *  (frame ID + camera number + flags) and then JPEG data.
 *  We accumulate the JPEG data until the frame ID changes, then deliver
 *  the complete frame.
 *
 * Currently, the driver only supports the following hardware:
 *   Name: Geek szitman supercamera (from USB descriptors)
 *   USB ID: 2ce3:3828
 *   Resolution: 640x480 JPEG only
 *   Frame rate: chosen by the camera, about 11-14 FPS
 *
 * This driver is based on patterns from usbtv and gspca drivers.
 */

#include <linux/module.h>
#include <linux/usb.h>
#include <linux/videodev2.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-vmalloc.h>

#define DRIVER_NAME "supercamera"

#define USB_VENDOR_ID_SUPERCAMERA 0x2ce3
#define USB_PRODUCT_ID_SUPERCAMERA 0x3828

#define VIDEO_INTERFACE_NUMBER 1
#define VIDEO_INTERFACE_ALTERNATE_SETTING 1

#define ENDPOINT_1_IN 0x81
#define ENDPOINT_1_OUT 0x01
#define ENDPOINT_2_OUT 0x02

#define URB_BUFFER_SIZE 0x1000
#define MAX_URBS 4
#define SYNC_BOUNDARIES 3 /* first packet, then two frame boundaries */

#define UPP_USB_MAGIC 0xBBAA
#define UPP_CAMID_7 7

#define CAMERA_WIDTH 640
#define CAMERA_HEIGHT 480
#define CAMERA_FRAME_SIZE (CAMERA_WIDTH * CAMERA_HEIGHT * 3)
#define CAMERA_FPS 20 /* varies,can drop to ~10 w/ low-light */

/* ======================= DATA MODELS ======================= */

/* USB frame header (5 bytes) */
struct upp_usb_frame {
	__le16 magic;
	__u8 cid;      /* camera id */
	__le16 length; /* does not include the 5-bytes header length */
} __packed;

/* Camera frame header (7 bytes) */
struct upp_cam_frame {
	__u8 fid;     /* frame id */
	__u8 cam_num; /* camera number */
	__u8 flags;   /* bit 1: button press */
	__le32 unused_C;
} __packed;

/* Buffer wrapper for our buffer list */
struct supercamera_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct supercamera_dev {
	struct usb_device *udev;
	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct vb2_queue vb_queue;
	struct mutex vb_queue_mutex; /* Protects vb_queue */

	struct usb_interface *intf;
	struct urb *urbs[MAX_URBS];

	spinlock_t buffer_list_lock; /* Protects buffer list */
	struct list_head buffer_list;

	/* Protocol handling */
	struct {
		/* Buffer for accumulating JPEG data */
		struct supercamera_buffer *buf;
		size_t jpeg_data_size;
		bool overflow;
		bool data_lost;

		u8 current_fid;
		unsigned int boundaries; /* frame boundaries seen, up to SYNC_BOUNDARIES */
		u32 sequence;
	} protocol;
};

/* ======================= DEVICE INFRASTRUCTURE ======================= */

/*
 * Deliver the frame being filled; drop overflowed frames, flag frames with
 * lost data as errors
 */
static void supercamera_complete_frame(struct supercamera_dev *sc_dev)
{
	struct supercamera_buffer *buf = sc_dev->protocol.buf;

	if (buf && !sc_dev->protocol.overflow) {
		vb2_set_plane_payload(&buf->vb.vb2_buf, 0, sc_dev->protocol.jpeg_data_size);
		buf->vb.vb2_buf.timestamp = ktime_get_ns();
		buf->vb.sequence = sc_dev->protocol.sequence;
		buf->vb.field = V4L2_FIELD_NONE;
		if (sc_dev->protocol.data_lost)
			dev_dbg(&sc_dev->intf->dev, "frame %u: data lost\n",
				sc_dev->protocol.sequence);
		vb2_buffer_done(&buf->vb.vb2_buf, sc_dev->protocol.data_lost ?
				VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
		sc_dev->protocol.buf = NULL;
	}

	sc_dev->protocol.sequence++;
}

static void supercamera_start_frame(struct supercamera_dev *sc_dev)
{
	/* The buffer of a dropped frame is reused */
	if (!sc_dev->protocol.buf) {
		guard(spinlock_irqsave)(&sc_dev->buffer_list_lock);
		sc_dev->protocol.buf = list_first_entry_or_null(&sc_dev->buffer_list,
								struct supercamera_buffer, list);
		if (sc_dev->protocol.buf)
			list_del(&sc_dev->protocol.buf->list);
	}

	sc_dev->protocol.jpeg_data_size = 0;
	sc_dev->protocol.overflow = false;
	sc_dev->protocol.data_lost = false;
}

static void supercamera_handle_upp_frame(struct supercamera_dev *sc_dev,
					 const struct upp_usb_frame *frame,
					 const char *data, size_t length)
{
	const struct upp_cam_frame *cam_frame;
	size_t cam_header_len = sizeof(struct upp_cam_frame);
	u8 new_fid;

	if (length < cam_header_len)
		return;

	cam_frame = (const struct upp_cam_frame *)data;
	new_fid = cam_frame->fid;

	/*
	 * The stream may start mid-frame, and data left in the device from a
	 * previous stream can make the first frame lose a packet: skip data
	 * until the second frame boundary.
	 */
	if (!sc_dev->protocol.boundaries || sc_dev->protocol.current_fid != new_fid) {
		if (sc_dev->protocol.boundaries == SYNC_BOUNDARIES)
			supercamera_complete_frame(sc_dev);
		else
			sc_dev->protocol.boundaries++;
		if (sc_dev->protocol.boundaries == SYNC_BOUNDARIES)
			supercamera_start_frame(sc_dev);
		sc_dev->protocol.current_fid = new_fid;
	}

	if (sc_dev->protocol.boundaries != SYNC_BOUNDARIES || !sc_dev->protocol.buf ||
	    sc_dev->protocol.overflow)
		return;

	if (length > cam_header_len) {
		size_t data_len = length - cam_header_len;
		struct vb2_buffer *vb = &sc_dev->protocol.buf->vb.vb2_buf;

		if (sc_dev->protocol.jpeg_data_size + data_len > vb2_plane_size(vb, 0)) {
			sc_dev->protocol.overflow = true;
			return;
		}

		memcpy(vb2_plane_vaddr(vb, 0) + sc_dev->protocol.jpeg_data_size,
		       data + cam_header_len, data_len);
		sc_dev->protocol.jpeg_data_size += data_len;
	}
}

static void supercamera_return_all_buffers(struct supercamera_dev *sc_dev,
					   enum vb2_buffer_state state)
{
	struct supercamera_buffer *buf, *tmp;

	if (sc_dev->protocol.buf) {
		vb2_buffer_done(&sc_dev->protocol.buf->vb.vb2_buf, state);
		sc_dev->protocol.buf = NULL;
	}

	guard(spinlock_irqsave)(&sc_dev->buffer_list_lock);
	list_for_each_entry_safe(buf, tmp, &sc_dev->buffer_list, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
}

static int supercamera_send_cmd(struct supercamera_dev *sc_dev, unsigned int ep,
				const u8 *cmd, size_t len)
{
	u8 *buf;
	int ret;

	/*
	 * USB transfer buffers must be DMA-able, see "What memory is DMA'able?"
	 * in Documentation/core-api/dma-api-howto.rst
	 */
	buf = kmemdup(cmd, len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = usb_bulk_msg(sc_dev->udev, usb_sndbulkpipe(sc_dev->udev, ep),
			   buf, len, NULL, 1000);
	kfree(buf);

	return ret;
}

static int supercamera_send_initial_commands(struct supercamera_dev *sc_dev)
{
	struct device *dev = &sc_dev->intf->dev;
	int ret;

	/* Device initialization command for endpoint 2 */
	static const u8 ep2_cmd[] = {0xFF, 0x55, 0xFF, 0x55, 0xEE, 0x10};

	ret = supercamera_send_cmd(sc_dev, ENDPOINT_2_OUT, ep2_cmd, sizeof(ep2_cmd));
	if (ret) {
		dev_err(dev, "Failed to send EP2 command: %d\n", ret);
		return ret;
	}

	/* Start streaming command (same header as the data packets) */
	static const u8 start_stream_cmd[] = {0xBB, 0xAA, 5, 0, 0};

	ret = supercamera_send_cmd(sc_dev, ENDPOINT_1_OUT, start_stream_cmd,
				   sizeof(start_stream_cmd));
	if (ret)
		dev_err(dev, "Failed to send start stream command: %d\n", ret);

	return ret;
}

static void supercamera_urb_complete(struct urb *urb)
{
	struct supercamera_dev *sc_dev = urb->context;
	struct device *dev = &sc_dev->intf->dev;
	const char *data = urb->transfer_buffer;
	size_t len = urb->actual_length;
	size_t offset = 0;
	int ret;

	switch (urb->status) {
	case 0:
		break;
	case -ECONNRESET:
	case -ENOENT:
	case -ESHUTDOWN:
		return;
	default:
		sc_dev->protocol.data_lost = true;
		usb_submit_urb(urb, GFP_ATOMIC);
		return;
	}

	while (offset + sizeof(struct upp_usb_frame) <= len) {
		const struct upp_usb_frame *frame =
			(const struct upp_usb_frame *)(data + offset);
		size_t frame_len =
			sizeof(struct upp_usb_frame) + le16_to_cpu(frame->length);

		if (le16_to_cpu(frame->magic) != UPP_USB_MAGIC) {
			sc_dev->protocol.data_lost = true;
			offset++;
			continue;
		}

		if (offset + frame_len > len) {
			sc_dev->protocol.data_lost = true;
			break;
		}

		if (frame->cid != UPP_CAMID_7) {
			offset += frame_len;
			continue;
		}

		supercamera_handle_upp_frame(sc_dev, frame,
					     data + offset + sizeof(*frame),
					     le16_to_cpu(frame->length));

		offset += frame_len;
	}

	ret = usb_submit_urb(urb, GFP_ATOMIC);
	/* -EPERM means the URB is being killed */
	if (ret && ret != -EPERM)
		dev_err(dev, "Failed to resubmit URB: %d\n", ret);
}

static void supercamera_free_urbs(struct supercamera_dev *sc_dev)
{
	unsigned int i;

	for (i = 0; i < MAX_URBS; i++)
		usb_kill_urb(sc_dev->urbs[i]);

	for (i = 0; i < MAX_URBS; i++) {
		usb_free_urb(sc_dev->urbs[i]);
		sc_dev->urbs[i] = NULL;
	}
}

static int supercamera_start_streaming(struct supercamera_dev *sc_dev)
{
	struct device *dev = &sc_dev->intf->dev;
	unsigned int i;
	int ret;

	sc_dev->protocol.buf = NULL;
	sc_dev->protocol.boundaries = 0;
	sc_dev->protocol.sequence = 0;

	usb_clear_halt(sc_dev->udev, usb_sndbulkpipe(sc_dev->udev, ENDPOINT_1_OUT));

	ret = supercamera_send_initial_commands(sc_dev);
	if (ret)
		return ret;

	for (i = 0; i < MAX_URBS; i++) {
		void *buf;

		sc_dev->urbs[i] = usb_alloc_urb(0, GFP_KERNEL);
		if (!sc_dev->urbs[i]) {
			ret = -ENOMEM;
			goto error;
		}

		buf = kmalloc(URB_BUFFER_SIZE, GFP_KERNEL);
		if (!buf) {
			ret = -ENOMEM;
			goto error;
		}

		usb_fill_bulk_urb(sc_dev->urbs[i], sc_dev->udev,
				  usb_rcvbulkpipe(sc_dev->udev, ENDPOINT_1_IN),
				  buf, URB_BUFFER_SIZE, supercamera_urb_complete, sc_dev);
		/* The buffer is freed with the URB */
		sc_dev->urbs[i]->transfer_flags |= URB_FREE_BUFFER;
	}

	for (i = 0; i < MAX_URBS; i++) {
		ret = usb_submit_urb(sc_dev->urbs[i], GFP_KERNEL);
		if (ret) {
			dev_err(dev, "Failed to submit URB %d: %d\n", i, ret);
			goto error;
		}
	}

	return 0;

error:
	supercamera_free_urbs(sc_dev);

	return ret;
}

/* VB2 operations */
static int supercamera_vb2_queue_setup(struct vb2_queue *vq,
				       unsigned int *nbuffers, unsigned int *nplanes,
				       unsigned int sizes[], struct device *alloc_devs[])
{
	if (*nplanes) {
		if (sizes[0] < CAMERA_FRAME_SIZE)
			return -EINVAL;
	} else {
		sizes[0] = CAMERA_FRAME_SIZE;
		*nplanes = 1;
	}

	return 0;
}

static void supercamera_vb2_buf_queue(struct vb2_buffer *vb)
{
	struct supercamera_dev *sc_dev = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct supercamera_buffer *buf = container_of(vbuf, struct supercamera_buffer, vb);

	guard(spinlock_irqsave)(&sc_dev->buffer_list_lock);
	list_add_tail(&buf->list, &sc_dev->buffer_list);
}

static int supercamera_vb2_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct supercamera_dev *sc_dev = vb2_get_drv_priv(vq);
	int ret;

	ret = supercamera_start_streaming(sc_dev);
	if (ret)
		supercamera_return_all_buffers(sc_dev, VB2_BUF_STATE_QUEUED);

	return ret;
}

static void supercamera_vb2_stop_streaming(struct vb2_queue *vq)
{
	struct supercamera_dev *sc_dev = vb2_get_drv_priv(vq);

	supercamera_free_urbs(sc_dev);
	supercamera_return_all_buffers(sc_dev, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops supercamera_vb2_ops = {
	.queue_setup = supercamera_vb2_queue_setup,
	.buf_queue = supercamera_vb2_buf_queue,
	.start_streaming = supercamera_vb2_start_streaming,
	.stop_streaming = supercamera_vb2_stop_streaming,
};

static const struct v4l2_file_operations supercamera_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

/* V4L2 ioctl operations */
static int supercamera_v4l2_ioctl_querycap(struct file *file, void *fh, struct v4l2_capability *cap)
{
	struct supercamera_dev *sc_dev = video_drvdata(file);

	strscpy(cap->driver, DRIVER_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Geek szitman supercamera", sizeof(cap->card));
	usb_make_path(sc_dev->udev, cap->bus_info, sizeof(cap->bus_info));

	return 0;
}

static int supercamera_v4l2_ioctl_g_input(struct file *file, void *fh, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int supercamera_v4l2_ioctl_s_input(struct file *file, void *fh, unsigned int i)
{
	if (i > 0)
		return -EINVAL;
	return 0;
}

static int supercamera_v4l2_ioctl_enum_input(struct file *file, void *fh, struct v4l2_input *input)
{
	if (input->index > 0)
		return -EINVAL;

	strscpy(input->name, "Camera", sizeof(input->name));
	input->type = V4L2_INPUT_TYPE_CAMERA;

	return 0;
}

static int supercamera_v4l2_ioctl_enum_fmt_vid_cap(struct file *file, void *fh,
						   struct v4l2_fmtdesc *f)
{
	if (f->index != 0)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_JPEG;
	return 0;
}

static int supercamera_v4l2_ioctl_g_fmt_vid_cap(struct file *file, void *fh, struct v4l2_format *f)
{
	f->fmt.pix.width = CAMERA_WIDTH;
	f->fmt.pix.height = CAMERA_HEIGHT;
	f->fmt.pix.pixelformat = V4L2_PIX_FMT_JPEG;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.bytesperline = 0;
	f->fmt.pix.sizeimage = CAMERA_FRAME_SIZE;
	f->fmt.pix.colorspace = V4L2_COLORSPACE_JPEG;
	f->fmt.pix.priv = 0;

	return 0;
}

static int supercamera_v4l2_ioctl_enum_framesizes(struct file *file, void *fh,
						  struct v4l2_frmsizeenum *fsize)
{
	if (fsize->index != 0 || fsize->pixel_format != V4L2_PIX_FMT_JPEG)
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = CAMERA_WIDTH;
	fsize->discrete.height = CAMERA_HEIGHT;

	return 0;
}

static int supercamera_v4l2_ioctl_enum_frameintervals(struct file *file, void *fh,
						      struct v4l2_frmivalenum *fival)
{
	if (fival->index != 0 || fival->pixel_format != V4L2_PIX_FMT_JPEG ||
	    fival->width != CAMERA_WIDTH || fival->height != CAMERA_HEIGHT)
		return -EINVAL;

	fival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	fival->discrete.numerator = 1;
	fival->discrete.denominator = CAMERA_FPS;

	return 0;
}

static int supercamera_v4l2_ioctl_g_parm(struct file *file, void *fh, struct v4l2_streamparm *a)
{
	if (a->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	a->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	a->parm.capture.capturemode = 0;
	a->parm.capture.timeperframe.numerator = 1;
	a->parm.capture.timeperframe.denominator = CAMERA_FPS;
	a->parm.capture.extendedmode = 0;
	a->parm.capture.readbuffers = 2;

	return 0;
}

static const struct v4l2_ioctl_ops supercamera_ioctl_ops = {
	.vidioc_querycap = supercamera_v4l2_ioctl_querycap,
	.vidioc_g_input = supercamera_v4l2_ioctl_g_input,
	.vidioc_s_input = supercamera_v4l2_ioctl_s_input,
	.vidioc_enum_input = supercamera_v4l2_ioctl_enum_input,
	.vidioc_enum_fmt_vid_cap = supercamera_v4l2_ioctl_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_cap = supercamera_v4l2_ioctl_g_fmt_vid_cap,
	.vidioc_s_fmt_vid_cap = supercamera_v4l2_ioctl_g_fmt_vid_cap,
	.vidioc_try_fmt_vid_cap = supercamera_v4l2_ioctl_g_fmt_vid_cap,
	.vidioc_enum_framesizes = supercamera_v4l2_ioctl_enum_framesizes,
	.vidioc_enum_frameintervals = supercamera_v4l2_ioctl_enum_frameintervals,
	.vidioc_g_parm = supercamera_v4l2_ioctl_g_parm,
	.vidioc_s_parm = supercamera_v4l2_ioctl_g_parm,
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

static void supercamera_release(struct v4l2_device *v4l2_dev)
{
	struct supercamera_dev *sc_dev =
		container_of(v4l2_dev, struct supercamera_dev, v4l2_dev);

	v4l2_device_unregister(&sc_dev->v4l2_dev);
	kfree(sc_dev);
}

/* USB probe/disconnect */
static int supercamera_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct supercamera_dev *sc_dev;
	struct device *dev = &intf->dev;
	struct usb_device *udev;
	int retval;

	if (intf->cur_altsetting->desc.bAlternateSetting != VIDEO_INTERFACE_ALTERNATE_SETTING) {
		retval = usb_set_interface(interface_to_usbdev(intf), VIDEO_INTERFACE_NUMBER,
					   VIDEO_INTERFACE_ALTERNATE_SETTING);
		if (retval) {
			dev_err(dev, "Failed to set interface: %d\n", retval);
			return retval;
		}
	}

	sc_dev = kzalloc(sizeof(*sc_dev), GFP_KERNEL);
	if (!sc_dev)
		return -ENOMEM;

	udev = interface_to_usbdev(intf);
	sc_dev->udev = udev;
	sc_dev->intf = intf;

	mutex_init(&sc_dev->vb_queue_mutex);

	spin_lock_init(&sc_dev->buffer_list_lock);
	INIT_LIST_HEAD(&sc_dev->buffer_list);

	sc_dev->vb_queue.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	sc_dev->vb_queue.io_modes = VB2_MMAP | VB2_USERPTR | VB2_DMABUF | VB2_READ;
	sc_dev->vb_queue.buf_struct_size = sizeof(struct supercamera_buffer);
	sc_dev->vb_queue.ops = &supercamera_vb2_ops;
	sc_dev->vb_queue.mem_ops = &vb2_vmalloc_memops;
	sc_dev->vb_queue.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	sc_dev->vb_queue.dev = dev;
	sc_dev->vb_queue.lock = &sc_dev->vb_queue_mutex;
	sc_dev->vb_queue.drv_priv = sc_dev;
	sc_dev->vb_queue.min_reqbufs_allocation = 2;

	retval = vb2_queue_init(&sc_dev->vb_queue);
	if (retval) {
		dev_err(dev, "Failed to initialize VB2 queue: %d\n", retval);
		goto error_free;
	}

	sc_dev->v4l2_dev.release = supercamera_release;
	retval = v4l2_device_register(dev, &sc_dev->v4l2_dev);
	if (retval) {
		dev_err(dev, "Failed to register v4l2 device: %d\n", retval);
		goto error_free;
	}

	sc_dev->vdev = (struct video_device) {
		.name = DRIVER_NAME,
		.fops = &supercamera_fops,
		.ioctl_ops = &supercamera_ioctl_ops,
		.release = video_device_release_empty,
		.v4l2_dev = &sc_dev->v4l2_dev,
		.queue = &sc_dev->vb_queue,
		.lock = &sc_dev->vb_queue_mutex,
		.vfl_dir = VFL_DIR_RX,
		.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_READWRITE | V4L2_CAP_STREAMING,
	};

	video_set_drvdata(&sc_dev->vdev, sc_dev);
	retval = video_register_device(&sc_dev->vdev, VFL_TYPE_VIDEO, -1);
	if (retval) {
		dev_err(dev, "Failed to register video device: %d\n", retval);
		goto error_video;
	}

	usb_set_intfdata(intf, sc_dev);

	return 0;

error_video:
	v4l2_device_unregister(&sc_dev->v4l2_dev);
error_free:
	kfree(sc_dev);
	return retval;
}

static void supercamera_disconnect(struct usb_interface *intf)
{
	struct supercamera_dev *sc_dev = usb_get_intfdata(intf);

	v4l2_device_disconnect(&sc_dev->v4l2_dev);
	vb2_video_unregister_device(&sc_dev->vdev);
	v4l2_device_put(&sc_dev->v4l2_dev);
}

static const struct usb_device_id supercamera_table[] = {
	{USB_DEVICE_INTERFACE_NUMBER(USB_VENDOR_ID_SUPERCAMERA, USB_PRODUCT_ID_SUPERCAMERA,
				     VIDEO_INTERFACE_NUMBER)}, {}
};
MODULE_DEVICE_TABLE(usb, supercamera_table);

static struct usb_driver supercamera_driver = {
	.name = DRIVER_NAME,
	.id_table = supercamera_table,
	.probe = supercamera_probe,
	.disconnect = supercamera_disconnect,
};

module_usb_driver(supercamera_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Amaury Barral <useeplus.l4qli@passmail.net>, Hadrien Barral <hadrien.barral@univ-eiffel.fr>");
MODULE_DESCRIPTION("Driver for 'Geek szitman supercamera' ('com.useeplus.protocol' protocol)");
