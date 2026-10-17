// SPDX-License-Identifier: GPL-2.0+
/*
 * virtio-snd: Virtio sound device
 * Copyright (C) 2021 OpenSynergy GmbH
 */
#include <linux/device.h>
#include <linux/limits.h>
#include <linux/moduleparam.h>
#include <linux/virtio_config.h>

#include "virtio_card.h"

#define CREATE_TRACE_POINTS
#include "virtio_ctl_msg_trace.h"

/**
 * struct virtio_snd_msg - Control message.
 * @sg_request: Scattergather list containing a device request (header).
 * @sg_response: Scattergather list containing a device response (status).
 * @list: Pending message list entry.
 * @notify: Request completed notification.
 * @ref_count: Reference count used to manage a message lifetime.
 * @trace_id: Stable identifier for tracing this request lifecycle.
 * @trace_opcode: Decoded request opcode for tracing.
 * @trace_stream_id: Decoded PCM stream identifier for tracing.
 * @trace_response_capacity: Cached capacity of writable response buffers.
 * @trace_opcode_valid: Whether @trace_opcode was decoded from the request.
 * @trace_stream_id_valid: Whether @trace_stream_id was decoded safely.
 * @trace_canceled: Whether teardown canceled this request.
 */
struct virtio_snd_msg {
	struct scatterlist sg_request;
	struct scatterlist sg_response;
	struct list_head list;
	struct completion notify;
	refcount_t ref_count;
	u64 trace_id;
	u32 trace_opcode;
	u32 trace_stream_id;
	u32 trace_response_capacity;
	bool trace_opcode_valid;
	bool trace_stream_id_valid;
	bool trace_canceled;
};

static atomic64_t virtsnd_ctl_msg_trace_id = ATOMIC64_INIT(0);

/* Per-event values; request-lifetime metadata stays in virtio_snd_msg. */
struct virtsnd_ctl_event {
	u8 phase;
	u8 outcome;
	u8 flags;
	int result;
	u32 used_len;
	u32 status;
};

static inline void virtsnd_ctl_msg_trace(struct virtio_snd *snd,
					 struct virtio_snd_msg *msg,
					 const struct virtsnd_ctl_event *event)
{
	u8 flags;

	if (!msg->trace_id)
		return;

	flags = event->flags;
	if (msg->trace_opcode_valid)
		flags |= VIRTSND_CTL_TRACE_VALID_OPCODE;
	if (msg->trace_stream_id_valid)
		flags |= VIRTSND_CTL_TRACE_VALID_STREAM_ID;

	trace_virtio_snd_ctl_msg(dev_name(&snd->vdev->dev), msg->trace_id,
				 event->phase, event->outcome, flags,
				 msg->trace_opcode, msg->trace_stream_id,
				 event->result, event->used_len, event->status);
}

static u32 virtsnd_ctl_msg_trace_capacity(struct virtio_snd_msg *msg,
					  struct scatterlist *in_sgs)
{
	struct scatterlist *sg;
	u32 capacity = msg->sg_response.length;

	for (sg = in_sgs; sg; sg = sg_next(sg)) {
		if (capacity > U32_MAX - sg->length)
			return U32_MAX;

		capacity += sg->length;
	}

	return capacity;
}

static void virtsnd_ctl_msg_trace_prepare(struct virtio_snd_msg *msg,
					  struct virtio_snd_hdr *request,
					  struct scatterlist *in_sgs)
{
	struct virtio_snd_pcm_hdr *pcm_request = (void *)request;
	size_t request_size;
	u32 opcode;

	msg->trace_id = 0;
	msg->trace_canceled = false;

	if (!trace_virtio_snd_ctl_msg_enabled())
		return;

	request_size = msg->sg_request.length;
	msg->trace_opcode = 0;
	msg->trace_stream_id = 0;
	msg->trace_response_capacity =
		virtsnd_ctl_msg_trace_capacity(msg, in_sgs);
	msg->trace_opcode_valid = false;
	msg->trace_stream_id_valid = false;

	msg->trace_id = atomic64_inc_return(&virtsnd_ctl_msg_trace_id);
	if (request_size < sizeof(*request))
		return;

	opcode = le32_to_cpu(request->code);
	msg->trace_opcode = opcode;
	msg->trace_opcode_valid = true;

	if (request_size < sizeof(struct virtio_snd_pcm_hdr))
		return;

	switch (opcode) {
	case VIRTIO_SND_R_PCM_SET_PARAMS:
	case VIRTIO_SND_R_PCM_PREPARE:
	case VIRTIO_SND_R_PCM_RELEASE:
	case VIRTIO_SND_R_PCM_START:
	case VIRTIO_SND_R_PCM_STOP:
		msg->trace_stream_id = le32_to_cpu(pcm_request->stream_id);
		msg->trace_stream_id_valid = true;
		break;
	default:
		break;
	}
}

/**
 * virtsnd_ctl_msg_ref() - Increment reference counter for the message.
 * @msg: Control message.
 *
 * Context: Any context.
 */
void virtsnd_ctl_msg_ref(struct virtio_snd_msg *msg)
{
	refcount_inc(&msg->ref_count);
}

/**
 * virtsnd_ctl_msg_unref() - Decrement reference counter for the message.
 * @msg: Control message.
 *
 * The message will be freed when the ref_count value is 0.
 *
 * Context: Any context.
 */
void virtsnd_ctl_msg_unref(struct virtio_snd_msg *msg)
{
	if (refcount_dec_and_test(&msg->ref_count))
		kfree(msg);
}

/**
 * virtsnd_ctl_msg_request() - Get a pointer to the request header.
 * @msg: Control message.
 *
 * Context: Any context.
 */
void *virtsnd_ctl_msg_request(struct virtio_snd_msg *msg)
{
	return sg_virt(&msg->sg_request);
}

/**
 * virtsnd_ctl_msg_response() - Get a pointer to the response header.
 * @msg: Control message.
 *
 * Context: Any context.
 */
void *virtsnd_ctl_msg_response(struct virtio_snd_msg *msg)
{
	return sg_virt(&msg->sg_response);
}

/**
 * virtsnd_ctl_msg_alloc() - Allocate and initialize a control message.
 * @request_size: Size of request header.
 * @response_size: Size of response header.
 * @gfp: Kernel flags for memory allocation.
 *
 * The message will be automatically freed when the ref_count value is 0.
 *
 * Context: Any context. May sleep if @gfp flags permit.
 * Return: Allocated message on success, NULL on failure.
 */
struct virtio_snd_msg *virtsnd_ctl_msg_alloc(size_t request_size,
					     size_t response_size, gfp_t gfp)
{
	struct virtio_snd_msg *msg;

	if (!request_size || !response_size)
		return NULL;

	msg = kzalloc(sizeof(*msg) + request_size + response_size, gfp);
	if (!msg)
		return NULL;

	sg_init_one(&msg->sg_request, (u8 *)msg + sizeof(*msg), request_size);
	sg_init_one(&msg->sg_response, (u8 *)msg + sizeof(*msg) + request_size,
		    response_size);

	INIT_LIST_HEAD(&msg->list);
	init_completion(&msg->notify);
	/* This reference is dropped in virtsnd_ctl_msg_complete(). */
	refcount_set(&msg->ref_count, 1);

	return msg;
}

/**
 * virtsnd_ctl_msg_send() - Send a control message.
 * @snd: VirtIO sound device.
 * @msg: Control message.
 * @out_sgs: Additional sg-list to attach to the request header (may be NULL).
 * @in_sgs: Additional sg-list to attach to the response header (may be NULL).
 * @nowait: Flag indicating whether to wait for completion.
 *
 * Context: Any context. Takes and releases the control queue spinlock.
 *          May sleep if @nowait is false.
 * Return: 0 on success, -errno on failure.
 */
int virtsnd_ctl_msg_send(struct virtio_snd *snd, struct virtio_snd_msg *msg,
			 struct scatterlist *out_sgs,
			 struct scatterlist *in_sgs, bool nowait)
{
	struct virtio_device *vdev = snd->vdev;
	struct virtio_snd_queue *queue = virtsnd_control_queue(snd);
	unsigned int js = msecs_to_jiffies(virtsnd_msg_timeout_ms);
	struct virtio_snd_hdr *request = virtsnd_ctl_msg_request(msg);
	struct virtio_snd_hdr *response = virtsnd_ctl_msg_response(msg);
	unsigned int nouts = 0;
	unsigned int nins = 0;
	struct scatterlist *psgs[4];
	bool notify = false;
	int rc;

	virtsnd_ctl_msg_ref(msg);
	virtsnd_ctl_msg_trace_prepare(msg, request, in_sgs);

	/* Set the default status in case the message was canceled. */
	response->code = cpu_to_le32(VIRTIO_SND_S_IO_ERR);

	psgs[nouts++] = &msg->sg_request;
	if (out_sgs)
		psgs[nouts++] = out_sgs;

	psgs[nouts + nins++] = &msg->sg_response;
	if (in_sgs)
		psgs[nouts + nins++] = in_sgs;

	scoped_guard(spinlock_irqsave, &queue->lock) {
		rc = virtqueue_add_sgs(queue->vqueue, psgs, nouts, nins, msg,
				       GFP_ATOMIC);
		if (!rc) {
			notify = virtqueue_kick_prepare(queue->vqueue);

			list_add_tail(&msg->list, &snd->ctl_msgs);
		}

		virtsnd_ctl_msg_trace(snd, msg, &(const struct virtsnd_ctl_event) {
			.phase = VIRTSND_CTL_TRACE_ENQUEUE,
			.outcome = VIRTSND_CTL_TRACE_OUTCOME_NONE,
			.flags = VIRTSND_CTL_TRACE_VALID_RESULT,
			.result = rc,
		});
		if (!rc && nowait)
			virtsnd_ctl_msg_trace(snd, msg, &(const struct virtsnd_ctl_event) {
				.phase = VIRTSND_CTL_TRACE_WAIT,
				.outcome = VIRTSND_CTL_TRACE_OUTCOME_ASYNC,
			});
	}

	if (rc) {
		dev_err(&vdev->dev, "failed to send control message (0x%08x)\n",
			le32_to_cpu(request->code));

		/*
		 * Since in this case virtsnd_ctl_msg_complete() will not be
		 * called, it is necessary to decrement the reference count.
		 */
		virtsnd_ctl_msg_unref(msg);

		goto on_exit;
	}

	if (notify)
		virtqueue_notify(queue->vqueue);

	if (nowait)
		goto on_exit;

	rc = wait_for_completion_interruptible_timeout(&msg->notify, js);
	if (rc <= 0) {
		if (!rc) {
			dev_err(&vdev->dev,
				"control message (0x%08x) timeout\n",
				le32_to_cpu(request->code));
			rc = -ETIMEDOUT;
			virtsnd_ctl_msg_trace(snd, msg, &(const struct virtsnd_ctl_event) {
				.phase = VIRTSND_CTL_TRACE_WAIT,
				.outcome = VIRTSND_CTL_TRACE_OUTCOME_TIMEOUT,
				.flags = VIRTSND_CTL_TRACE_VALID_RESULT,
				.result = rc,
			});
		} else {
			virtsnd_ctl_msg_trace(snd, msg, &(const struct virtsnd_ctl_event) {
				.phase = VIRTSND_CTL_TRACE_WAIT,
				.outcome = VIRTSND_CTL_TRACE_OUTCOME_SIGNAL,
				.flags = VIRTSND_CTL_TRACE_VALID_RESULT,
				.result = rc,
			});
		}

		goto on_exit;
	}

	switch (le32_to_cpu(response->code)) {
	case VIRTIO_SND_S_OK:
		rc = 0;
		break;
	case VIRTIO_SND_S_NOT_SUPP:
		rc = -EOPNOTSUPP;
		break;
	case VIRTIO_SND_S_IO_ERR:
		rc = -EIO;
		break;
	default:
		rc = -EINVAL;
		break;
	}

	virtsnd_ctl_msg_trace(snd, msg, &(const struct virtsnd_ctl_event) {
		.phase = VIRTSND_CTL_TRACE_WAIT,
		.outcome = READ_ONCE(msg->trace_canceled) ?
			VIRTSND_CTL_TRACE_OUTCOME_CANCEL :
			VIRTSND_CTL_TRACE_OUTCOME_RESPONSE,
		.flags = VIRTSND_CTL_TRACE_VALID_RESULT,
		.result = rc,
	});

on_exit:
	virtsnd_ctl_msg_unref(msg);

	return rc;
}

/**
 * virtsnd_ctl_msg_complete() - Complete a control message.
 * @msg: Control message.
 *
 * Context: Any context. Expects the control queue spinlock to be held by
 *          caller.
 */
void virtsnd_ctl_msg_complete(struct virtio_snd_msg *msg)
{
	list_del(&msg->list);
	complete(&msg->notify);

	virtsnd_ctl_msg_unref(msg);
}

/**
 * virtsnd_ctl_msg_cancel_all() - Cancel all pending control messages.
 * @snd: VirtIO sound device.
 *
 * Context: Any context.
 */
void virtsnd_ctl_msg_cancel_all(struct virtio_snd *snd)
{
	struct virtio_snd_queue *queue = virtsnd_control_queue(snd);

	guard(spinlock_irqsave)(&queue->lock);
	while (!list_empty(&snd->ctl_msgs)) {
		struct virtio_snd_msg *msg =
			list_first_entry(&snd->ctl_msgs, struct virtio_snd_msg,
					 list);

		WRITE_ONCE(msg->trace_canceled, true);
		virtsnd_ctl_msg_trace(snd, msg, &(const struct virtsnd_ctl_event) {
			.phase = VIRTSND_CTL_TRACE_CANCEL,
			.outcome = VIRTSND_CTL_TRACE_OUTCOME_CANCEL,
		});
		virtsnd_ctl_msg_complete(msg);
	}
}

/**
 * virtsnd_ctl_query_info() - Query the item configuration from the device.
 * @snd: VirtIO sound device.
 * @command: Control request code (VIRTIO_SND_R_XXX_INFO).
 * @start_id: Item start identifier.
 * @count: Item count to query.
 * @size: Item information size in bytes.
 * @info: Buffer for storing item information.
 *
 * Context: Any context that permits to sleep.
 * Return: 0 on success, -errno on failure.
 */
int virtsnd_ctl_query_info(struct virtio_snd *snd, int command, int start_id,
			   int count, size_t size, void *info)
{
	struct virtio_snd_msg *msg;
	struct virtio_snd_query_info *query;
	struct scatterlist sg;

	msg = virtsnd_ctl_msg_alloc(sizeof(*query),
				    sizeof(struct virtio_snd_hdr), GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	query = virtsnd_ctl_msg_request(msg);
	query->hdr.code = cpu_to_le32(command);
	query->start_id = cpu_to_le32(start_id);
	query->count = cpu_to_le32(count);
	query->size = cpu_to_le32(size);

	sg_init_one(&sg, info, count * size);

	return virtsnd_ctl_msg_send(snd, msg, NULL, &sg, false);
}

/**
 * virtsnd_ctl_notify_cb() - Process all completed control messages.
 * @vqueue: Underlying control virtqueue.
 *
 * This callback function is called upon a vring interrupt request from the
 * device.
 *
 * Context: Interrupt context. Takes and releases the control queue spinlock.
 */
void virtsnd_ctl_notify_cb(struct virtqueue *vqueue)
{
	struct virtio_snd *snd = vqueue->vdev->priv;
	struct virtio_snd_queue *queue = virtsnd_control_queue(snd);
	struct virtio_snd_msg *msg;
	u32 length;

	guard(spinlock_irqsave)(&queue->lock);
	do {
		virtqueue_disable_cb(vqueue);
		while ((msg = virtqueue_get_buf(vqueue, &length))) {
			struct virtio_snd_hdr *response =
				virtsnd_ctl_msg_response(msg);

			if (trace_virtio_snd_ctl_msg_enabled() && msg->trace_id) {
				bool status_valid =
					msg->sg_response.length >= sizeof(*response) &&
					length >= sizeof(*response) &&
					length <= msg->trace_response_capacity;
				u32 status = status_valid ?
					le32_to_cpu(response->code) : 0;

				virtsnd_ctl_msg_trace(snd, msg, &(const struct virtsnd_ctl_event) {
					.phase = VIRTSND_CTL_TRACE_RESPONSE,
					.outcome = VIRTSND_CTL_TRACE_OUTCOME_NONE,
					.flags = status_valid ?
						VIRTSND_CTL_TRACE_VALID_STATUS : 0,
					.used_len = length,
					.status = status,
				});
			}
			virtsnd_ctl_msg_complete(msg);
		}
	} while (!virtqueue_enable_cb(vqueue));
}
