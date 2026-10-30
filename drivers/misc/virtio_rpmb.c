// SPDX-License-Identifier: GPL-2.0
/*
 * Virtio RPMB driver
 *
 * Copyright (c) 2018-2019 Intel Corporation.
 * Copyright (c) 2021-2022 Linaro Ltd.
 *
 * Based on the virtio-rpmb driver in Alex Bennée's RPMB series.
 */

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rpmb.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_rpmb.h>

#define VIRTIO_RPMB_FRAME_SIZE	sizeof(struct virtio_rpmb_frame)
static_assert(VIRTIO_RPMB_FRAME_SIZE == 512);

/*
 * This device has no identifier on its own.
 * This value is used as input when OP-TEE is deriving the RPMB
 * key, so it shall stay stable.
 */
static const u8 virtio_rpmb_dev_id[16] = "virtio-rpmb";

/**
 * struct virtio_rpmb - virtio RPMB device state
 * @vdev: virtio device
 * @vq: request queue, NULL while the device is gone or frozen
 * @lock: serializes requests and protects @vq
 * @vq_lock: serializes virtqueue operations with the completion callback
 * @rdev: RPMB device
 * @max_wr: maximum number of blocks in one write request, 0 if unlimited
 * @max_rd: maximum number of blocks in one read request, 0 if unlimited
 */
struct virtio_rpmb {
	struct virtio_device *vdev;
	struct virtqueue *vq;
	struct mutex lock;
	spinlock_t vq_lock;
	struct rpmb_dev *rdev;
	u8 max_wr;
	u8 max_rd;
};

struct virtio_rpmb_req {
	struct completion done;
	unsigned int len;
};

static void virtio_rpmb_done(struct virtqueue *vq)
{
	struct virtio_rpmb *vr = vq->vdev->priv;
	struct virtio_rpmb_req *req;
	unsigned int len;

	guard(spinlock_irqsave)(&vr->vq_lock);
	while ((req = virtqueue_get_buf(vq, &len))) {
		req->len = len;
		complete(&req->done);
	}
}

static int virtio_rpmb_xfer(struct virtio_rpmb *vr, void *out,
			    unsigned int out_len, void *in, unsigned int in_len)
{
	struct scatterlist out_sg, in_sg, *sgs[2] = { &out_sg, &in_sg };
	struct virtio_rpmb_req req;
	int ret;

	sg_init_one(&out_sg, out, out_len);
	sg_init_one(&in_sg, in, in_len);
	init_completion(&req.done);

	guard(mutex)(&vr->lock);
	if (!vr->vq)
		return -ENODEV;

	scoped_guard(spinlock_irqsave, &vr->vq_lock) {
		ret = virtqueue_add_sgs(vr->vq, sgs, 1, 1, &req, GFP_ATOMIC);
		if (ret)
			return ret;
		virtqueue_kick(vr->vq);
	}

	wait_for_completion(&req.done);

	return req.len == in_len ? 0 : -EIO;
}

static int virtio_rpmb_route_frames(struct device *dev, u8 *req,
				    unsigned int req_len, u8 *resp,
				    unsigned int resp_len)
{
	struct virtio_rpmb *vr = dev_to_virtio(dev)->priv;
	struct virtio_rpmb_frame *frm = (struct virtio_rpmb_frame *)req;
	struct virtio_rpmb_frame *result;
	unsigned int out_len = req_len;
	bool result_read = false;
	void *out, *in;
	int ret;

	if (req_len < VIRTIO_RPMB_FRAME_SIZE)
		return -EINVAL;

	switch (be16_to_cpu(frm->req_resp)) {
	case VIRTIO_RPMB_REQ_PROGRAM_KEY:
		if (req_len != VIRTIO_RPMB_FRAME_SIZE ||
		    resp_len != VIRTIO_RPMB_FRAME_SIZE)
			return -EINVAL;
		result_read = true;
		break;
	case VIRTIO_RPMB_REQ_GET_WRITE_COUNTER:
		if (req_len != VIRTIO_RPMB_FRAME_SIZE ||
		    resp_len != VIRTIO_RPMB_FRAME_SIZE)
			return -EINVAL;
		break;
	case VIRTIO_RPMB_REQ_DATA_WRITE:
		if (req_len % VIRTIO_RPMB_FRAME_SIZE ||
		    resp_len != VIRTIO_RPMB_FRAME_SIZE)
			return -EINVAL;
		if (vr->max_wr && req_len / VIRTIO_RPMB_FRAME_SIZE > vr->max_wr)
			return -EINVAL;
		result_read = true;
		break;
	case VIRTIO_RPMB_REQ_DATA_READ:
		if (req_len != VIRTIO_RPMB_FRAME_SIZE ||
		    !resp_len || resp_len % VIRTIO_RPMB_FRAME_SIZE)
			return -EINVAL;
		if (vr->max_rd && resp_len / VIRTIO_RPMB_FRAME_SIZE > vr->max_rd)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	/*
	 * The caller's buffers may be unsuitable for DMA, so
	 * copy the frames.  Writes are followed by result read
	 * request in the same rpmb xfer, which makes the
	 * device return the result.
	 */
	if (result_read)
		out_len += VIRTIO_RPMB_FRAME_SIZE;

	out = kmalloc(out_len, GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	in = kzalloc(resp_len, GFP_KERNEL);
	if (!in) {
		kfree(out);
		return -ENOMEM;
	}

	memcpy(out, req, req_len);
	if (result_read) {
		result = out + req_len;
		memset(result, 0, sizeof(*result));
		result->block_count = cpu_to_be16(1);
		result->req_resp = cpu_to_be16(VIRTIO_RPMB_REQ_RESULT_READ);
	}

	ret = virtio_rpmb_xfer(vr, out, out_len, in, resp_len);
	if (!ret)
		memcpy(resp, in, resp_len);

	kfree(in);
	kfree(out);
	return ret;
}

static int virtio_rpmb_init_vq(struct virtio_rpmb *vr)
{
	struct virtqueue *vq;

	vq = virtio_find_single_vq(vr->vdev, virtio_rpmb_done, "request");
	if (IS_ERR(vq))
		return PTR_ERR(vq);

	virtio_device_ready(vr->vdev);

	scoped_guard(mutex, &vr->lock)
		vr->vq = vq;
	return 0;
}

static void virtio_rpmb_del_vq(struct virtio_rpmb *vr)
{
	struct virtio_device *vdev = vr->vdev;

	scoped_guard(mutex, &vr->lock) {
		if (!vr->vq)
			return;
		vr->vq = NULL;
	}

	virtio_reset_device(vdev);
	vdev->config->del_vqs(vdev);
}

static int virtio_rpmb_probe(struct virtio_device *vdev)
{
	struct rpmb_descr descr = {
		/* Frames and their semantics are that of eMMC */
		.type = RPMB_TYPE_EMMC,
		.route_frames = virtio_rpmb_route_frames,
		.dev_id = (u8 *)virtio_rpmb_dev_id,
		.dev_id_len = sizeof(virtio_rpmb_dev_id),
	};
	struct virtio_rpmb *vr;
	u8 capacity;
	int ret;

	capacity = virtio_cread8(vdev, offsetof(struct virtio_rpmb_config,
						capacity));
	if (!capacity || capacity > 0x80)
		return dev_err_probe(&vdev->dev, -EINVAL,
				     "invalid capacity %u\n", capacity);

	vr = devm_kzalloc(&vdev->dev, sizeof(*vr), GFP_KERNEL);
	if (!vr)
		return -ENOMEM;

	vdev->priv = vr;
	vr->vdev = vdev;
	mutex_init(&vr->lock);
	spin_lock_init(&vr->vq_lock);
	vr->max_wr = virtio_cread8(vdev, offsetof(struct virtio_rpmb_config,
						  max_wr_cnt));
	vr->max_rd = virtio_cread8(vdev, offsetof(struct virtio_rpmb_config,
						  max_rd_cnt));

	ret = virtio_rpmb_init_vq(vr);
	if (ret)
		return ret;

	/*
	 * reliable_wr_count is in 512 byte sectors, as defined in
	 * struct rpmb_descr. But OP-TEE turns that back into 256 byte
	 * frames for eMMC. So halve max_wr here.
	 *
	 * With max_wr of 1 this is 0, which makes OP-TEE write one frame
	 * at a time.
	 */
	descr.capacity = capacity;
	descr.reliable_wr_count = (vr->max_wr ?: U8_MAX) / 2;

	vr->rdev = rpmb_dev_register(&vdev->dev, &descr);
	if (IS_ERR(vr->rdev)) {
		virtio_rpmb_del_vq(vr);
		return PTR_ERR(vr->rdev);
	}

	return 0;
}

static void virtio_rpmb_remove(struct virtio_device *vdev)
{
	struct virtio_rpmb *vr = vdev->priv;

	rpmb_dev_unregister(vr->rdev);
	virtio_rpmb_del_vq(vr);
}

static int virtio_rpmb_freeze(struct virtio_device *vdev)
{
	virtio_rpmb_del_vq(vdev->priv);
	return 0;
}

static int virtio_rpmb_restore(struct virtio_device *vdev)
{
	return virtio_rpmb_init_vq(vdev->priv);
}

static const struct virtio_device_id id_table[] = {
	{ VIRTIO_ID_RPMB, VIRTIO_DEV_ANY_ID },
	{}
};
MODULE_DEVICE_TABLE(virtio, id_table);

static struct virtio_driver virtio_rpmb_driver = {
	.driver.name	= KBUILD_MODNAME,
	.id_table	= id_table,
	.probe		= virtio_rpmb_probe,
	.remove		= virtio_rpmb_remove,
	.freeze		= pm_sleep_ptr(virtio_rpmb_freeze),
	.restore	= pm_sleep_ptr(virtio_rpmb_restore),
};
module_virtio_driver(virtio_rpmb_driver);

MODULE_DESCRIPTION("Virtio RPMB driver");
MODULE_LICENSE("GPL");
