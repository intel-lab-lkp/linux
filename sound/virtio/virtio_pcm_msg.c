// SPDX-License-Identifier: GPL-2.0+
/*
 * virtio-snd: Virtio sound device
 * Copyright (C) 2021 OpenSynergy GmbH
 */
#include <linux/compiler.h>
#include <linux/gcd.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/vmalloc.h>
#include <sound/pcm_params.h>

#include "virtio_card.h"

/**
 * struct virtio_pcm_msg - VirtIO I/O message.
 * @substream: VirtIO PCM substream.
 * @xfer: Request header payload.
 * @status: Response header payload.
 * @length: Data length in bytes.
 * @data: Message-owned payload for NOMMU playback requests.
 * @capture_pages: Direct-map-backed pages owned by a capture request.
 * @capture_npages: Number of allocated capture pages.
 * @data_offset: Offset of the fixed PCM ring slice for ordinary I/O.
 * @capture_sequence: Submission order for capture stream data.
 * @capture_audio_bytes: Validated audio bytes returned by the device.
 * @capture_latency_bytes: Latency returned with the capture completion.
 * @capture_complete: Completion waits for preceding request sequences.
 * @capture_valid: Response length and status passed protocol validation.
 * @capture_discard: RESET observed this completed payload before its commit.
 * @sgs: Payload scatter-gather table.
 */
struct virtio_pcm_msg {
	struct virtio_pcm_substream *substream;
	struct virtio_snd_pcm_xfer *xfer;
	struct virtio_snd_pcm_status *status;
	size_t length;
	u8 *data;
	struct page **capture_pages;
	unsigned int capture_npages;
	size_t data_offset;
	u64 capture_sequence;
	size_t capture_audio_bytes;
	u32 capture_latency_bytes;
	bool capture_complete;
	bool capture_valid;
	bool capture_discard;
	struct scatterlist sgs[];
};

/**
 * enum pcm_msg_sg_index - Index values for the virtio_pcm_msg->sgs field in
 *                         an I/O message.
 * @PCM_MSG_SG_XFER: Element containing a virtio_snd_pcm_xfer structure.
 * @PCM_MSG_SG_STATUS: Element containing a virtio_snd_pcm_status structure.
 * @PCM_MSG_SG_DATA: The first element containing a data buffer.
 */
enum pcm_msg_sg_index {
	PCM_MSG_SG_XFER = 0,
	PCM_MSG_SG_STATUS,
	PCM_MSG_SG_DATA
};

/**
 * virtsnd_pcm_sg_num() - Count the sg-elements for a page-backed buffer.
 * @data: Pointer to the page-backed buffer.
 * @length: Buffer size.
 *
 * Context: Any context.
 * Return: Number of physically contiguous parts in the @data.
 */
static int virtsnd_pcm_sg_num(u8 *data, unsigned int length)
{
	phys_addr_t sg_address = 0;
	unsigned int sg_length = 0;
	int num = 0;

	while (length) {
		struct page *pg = vmalloc_to_page(data);
		phys_addr_t pg_address;
		size_t pg_length;

		if (!pg)
			return -EINVAL;
		pg_address = page_to_phys(pg);

		pg_length = PAGE_SIZE - offset_in_page(data);
		if (pg_length > length)
			pg_length = length;

		if (!num || sg_address + sg_length != pg_address) {
			sg_address = pg_address;
			sg_length = pg_length;
			num++;
		} else {
			sg_length += pg_length;
		}

		data += pg_length;
		length -= pg_length;
	}

	return num;
}

#ifdef CONFIG_MMU
/**
 * virtsnd_pcm_dma_pages_put() - Release retained PCM buffer pages.
 * @vss: VirtIO PCM substream.
 *
 * Context: Process context.
 */
static void virtsnd_pcm_dma_pages_put(struct virtio_pcm_substream *vss)
{
	while (vss->ndma_pages)
		put_page(vss->dma_pages[--vss->ndma_pages]);
	kvfree(vss->dma_pages);
	vss->dma_pages = NULL;
}

/**
 * virtsnd_pcm_dma_pages_get() - Retain the pages backing the PCM buffer.
 * @vss: VirtIO PCM substream.
 * @data: PCM buffer address.
 * @length: PCM buffer size.
 *
 * Keep the backing pages alive while virtqueue descriptors can still refer to
 * them, even if ALSA releases the vmalloc mapping after a failed drain.
 *
 * Context: Process context.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_pcm_dma_pages_get(struct virtio_pcm_substream *vss,
				     u8 *data, size_t length)
{
	size_t i;
	size_t npages;
	size_t span;

	if (!data || !length || !is_vmalloc_addr(data))
		return -EINVAL;
	if (vss->dma_pages || vss->ndma_pages)
		return -EBUSY;

	if (check_add_overflow(length, (size_t)offset_in_page(data), &span))
		return -EOVERFLOW;

	npages = span / PAGE_SIZE + !!(span % PAGE_SIZE);
	if (npages > UINT_MAX)
		return -EOVERFLOW;

	vss->dma_pages = kvcalloc(npages, sizeof(*vss->dma_pages), GFP_KERNEL);
	if (!vss->dma_pages)
		return -ENOMEM;

	for (i = 0; i < npages; i++) {
		struct page *page = vmalloc_to_page(data + i * PAGE_SIZE);

		if (!page)
			goto err_put_pages;

		get_page(page);
		vss->dma_pages[vss->ndma_pages++] = page;
	}

	return 0;

err_put_pages:
	virtsnd_pcm_dma_pages_put(vss);

	return -EINVAL;
}
#endif

/**
 * virtsnd_pcm_sg_from() - Build an sg-list from a page-backed buffer.
 * @sgs: Preallocated sg-list to populate.
 * @nsgs: The maximum number of elements in the @sgs.
 * @data: Pointer to the page-backed buffer.
 * @length: Buffer size.
 *
 * Splits the buffer into physically contiguous parts and makes an sg-list of
 * such parts.
 *
 * Context: Any context.
 */
static void virtsnd_pcm_sg_from(struct scatterlist *sgs, int nsgs, u8 *data,
				unsigned int length)
{
	int idx = -1;

	while (length) {
		struct page *pg = vmalloc_to_page(data);
		size_t pg_length;

		pg_length = PAGE_SIZE - offset_in_page(data);
		if (pg_length > length)
			pg_length = length;

		if (idx == -1 ||
		    sg_phys(&sgs[idx]) + sgs[idx].length != page_to_phys(pg)) {
			if (idx + 1 == nsgs)
				break;
			sg_set_page(&sgs[++idx], pg, pg_length,
				    offset_in_page(data));
		} else {
			sgs[idx].length += pg_length;
		}

		data += pg_length;
		length -= pg_length;
	}

	sg_mark_end(&sgs[idx]);
}

/* Capture DMA pages have no vmalloc alias, including on noncoherent hosts. */
static void virtsnd_pcm_capture_copy(const struct virtio_pcm_msg *msg,
				     void *dst, size_t offset, size_t bytes)
{
	u8 *output = dst;

	while (bytes) {
		size_t index = offset / PAGE_SIZE;
		size_t in_page = offset_in_page(offset);
		size_t chunk = min(bytes, PAGE_SIZE - in_page);

		memcpy(output, (u8 *)page_address(msg->capture_pages[index]) +
		       in_page,
		       chunk);
		output += chunk;
		offset += chunk;
		bytes -= chunk;
	}
}

static void virtsnd_pcm_capture_clear(const struct virtio_pcm_msg *msg,
				      size_t bytes)
{
	unsigned int i;

	for (i = 0; i < msg->capture_npages; i++) {
		size_t chunk = min_t(size_t, bytes, PAGE_SIZE);

		memset(page_address(msg->capture_pages[i]), 0, chunk);
		bytes -= chunk;
	}
}

/**
 * virtsnd_pcm_msg_alloc() - Allocate I/O messages.
 * @vss: VirtIO PCM substream.
 * @periods: Current number of periods.
 * @period_bytes: Current period size in bytes.
 *
 * The function slices the buffer into @periods parts (each with the size of
 * @period_bytes), and creates @periods corresponding I/O messages.
 *
 * Context: Any context that permits to sleep.
 * Return: 0 on success, -ENOMEM on failure.
 */
int virtsnd_pcm_msg_alloc(struct virtio_pcm_substream *vss,
			  unsigned int periods, unsigned int period_bytes)
{
	struct snd_pcm_runtime *runtime;
	size_t buffer_bytes;
	unsigned int i;
	bool request_owned;
	bool playback_shadow;
	int rc;

	if (vss->msgs || vss->nmsgs || vss->dma_pages || vss->ndma_pages)
		return -EBUSY;
	if (!periods || !period_bytes)
		return -EINVAL;
	request_owned = vss->direction == SNDRV_PCM_STREAM_CAPTURE;
	playback_shadow = !request_owned && !IS_ENABLED(CONFIG_MMU);

	if (check_mul_overflow((size_t)periods, (size_t)period_bytes,
			       &buffer_bytes))
		return -EOVERFLOW;
	if (request_owned && periods < 2)
		return -EINVAL;

	if (!vss->substream || !vss->substream->runtime)
		return -EINVAL;
	runtime = vss->substream->runtime;
	if (!runtime->dma_area || buffer_bytes > runtime->dma_bytes)
		return -EINVAL;

#ifdef CONFIG_MMU
	if (!request_owned) {
		rc = virtsnd_pcm_dma_pages_get(vss, runtime->dma_area,
					       buffer_bytes);
		if (rc)
			return rc;
	}
#endif

	vss->msgs = kzalloc_objs(*vss->msgs, periods);
	if (!vss->msgs) {
		rc = -ENOMEM;
		goto err_free_pages;
	}

	vss->nmsgs = periods;

	for (i = 0; i < periods; ++i) {
		struct virtio_pcm_msg *msg;
		u8 *data = NULL;
		unsigned int page_count = 0;
		unsigned int j;
		int sg_num;

		if (request_owned) {
			page_count = period_bytes / PAGE_SIZE +
				     !!(period_bytes % PAGE_SIZE);
			sg_num = page_count;
		} else {
			if (playback_shadow)
				data = vzalloc(period_bytes);
			else
				data = runtime->dma_area + (size_t)period_bytes * i;
			if (!data) {
				rc = -ENOMEM;
				goto err_free_msgs;
			}
			sg_num = virtsnd_pcm_sg_num(data, period_bytes);
			if (sg_num < 0) {
				if (playback_shadow)
					vfree(data);
				rc = sg_num;
				goto err_free_msgs;
			}
		}

		msg = kzalloc_flex(*msg, sgs, sg_num + 2);
		if (!msg) {
			if (playback_shadow)
				vfree(data);
			rc = -ENOMEM;
			goto err_free_msgs;
		}

		sg_init_table(msg->sgs, sg_num + 2);
		msg->substream = vss;
		msg->data = playback_shadow ? data : NULL;
		vss->msgs[i] = msg;
		if (request_owned) {
			msg->capture_pages = kvcalloc(page_count,
						       sizeof(*msg->capture_pages),
						       GFP_KERNEL);
			if (!msg->capture_pages) {
				rc = -ENOMEM;
				goto err_free_msgs;
			}
			for (j = 0; j < page_count; j++) {
				unsigned int bytes = min_t(unsigned int, PAGE_SIZE,
							  period_bytes - j * PAGE_SIZE);

				msg->capture_pages[j] = alloc_page(GFP_KERNEL | __GFP_ZERO);
				if (!msg->capture_pages[j]) {
					rc = -ENOMEM;
					goto err_free_msgs;
				}
				msg->capture_npages++;
				sg_set_page(&msg->sgs[PCM_MSG_SG_DATA + j],
					    msg->capture_pages[j], bytes, 0);
			}
			sg_mark_end(&msg->sgs[PCM_MSG_SG_DATA + page_count - 1]);
		} else {
			virtsnd_pcm_sg_from(&msg->sgs[PCM_MSG_SG_DATA], sg_num,
					    data, period_bytes);
		}
		/* DMA payloads must not share cachelines with CPU-owned fields. */
		msg->xfer = kzalloc(sizeof(*msg->xfer), GFP_KERNEL);
		msg->status = kzalloc(sizeof(*msg->status), GFP_KERNEL);
		if (!msg->xfer || !msg->status) {
			rc = -ENOMEM;
			goto err_free_msgs;
		}
		sg_init_one(&msg->sgs[PCM_MSG_SG_XFER], msg->xfer,
			    sizeof(*msg->xfer));
		sg_init_one(&msg->sgs[PCM_MSG_SG_STATUS], msg->status,
			    sizeof(*msg->status));
		msg->data_offset = (size_t)period_bytes * i;
	}

	return 0;

err_free_msgs:
	virtsnd_pcm_msg_free(vss);
	return rc;

err_free_pages:
#ifdef CONFIG_MMU
	virtsnd_pcm_dma_pages_put(vss);
#endif

	return rc;
}

/**
 * virtsnd_pcm_msg_free() - Free all allocated I/O messages.
 * @vss: VirtIO PCM substream.
 *
 * Context: Any context.
 */
void virtsnd_pcm_msg_free(struct virtio_pcm_substream *vss)
{
	unsigned int i;

	for (i = 0; vss->msgs && i < vss->nmsgs; ++i) {
		if (vss->msgs[i]) {
			vfree(vss->msgs[i]->data);
			while (vss->msgs[i]->capture_npages)
				__free_page(vss->msgs[i]->capture_pages[
					--vss->msgs[i]->capture_npages]);
			kvfree(vss->msgs[i]->capture_pages);
			kfree(vss->msgs[i]->xfer);
			kfree(vss->msgs[i]->status);
			kfree(vss->msgs[i]);
		}
	}
	kfree(vss->msgs);
#ifdef CONFIG_MMU
	virtsnd_pcm_dma_pages_put(vss);
#endif

	vss->msgs = NULL;
	vss->nmsgs = 0;
}

/**
 * virtsnd_pcm_msg_reset() - Reset the fill level of all I/O messages.
 * @vss: VirtIO PCM substream.
 *
 * Messages that were only partially filled by the application when the
 * substream was stopped are never sent to the device, so their length must be
 * cleared before the substream is started again.
 *
 * Context: Caller holds the VirtIO substream spinlock.
 */
void virtsnd_pcm_msg_reset(struct virtio_pcm_substream *vss)
{
	unsigned int i;

	lockdep_assert_held(&vss->lock);
	for (i = 0; vss->msgs && i < vss->nmsgs; ++i)
		vss->msgs[i]->length = 0;
	for (i = 0; vss->msgs && i < vss->nmsgs; ++i) {
		vss->msgs[i]->capture_sequence = 0;
		vss->msgs[i]->capture_audio_bytes = 0;
		vss->msgs[i]->capture_latency_bytes = 0;
		vss->msgs[i]->capture_complete = false;
		vss->msgs[i]->capture_valid = false;
		vss->msgs[i]->capture_discard = false;
	}
	vss->capture_ready = 0;
	vss->capture_copied_total = 0;
	vss->capture_acked_total = 0;
	vss->capture_pointer_seen_total = 0;
	vss->capture_submit_sequence = 0;
	vss->capture_commit_sequence = 0;
	vss->capture_quiet_sequence = 0;
	vss->capture_notified_periods = 0;
	vss->capture_callback_snapshot = 0;
	vss->capture_callback_snapshot_active = false;
	vss->capture_boundary = 0;
	vss->capture_free_running = false;
	vss->capture_empty = 0;
	vss->capture_started = false;
	vss->capture_stopping = false;
}

/**
 * virtsnd_pcm_msg_send() - Send asynchronous I/O messages.
 * @vss: VirtIO PCM substream.
 * @offset: starting position that has been updated
 * @bytes: number of bytes that has been updated
 *
 * All messages are organized in an ordered circular list. Each time the
 * function is called, all currently non-enqueued messages are added to the
 * virtqueue. For this, the function uses offset and bytes to calculate the
 * messages that need to be added.
 *
 * Context: Any context. Expects the tx/rx queue and the VirtIO substream
 *          spinlocks to be held by caller.
 * Return: 0 on success, -errno on failure.
 */
int virtsnd_pcm_msg_send(struct virtio_pcm_substream *vss, unsigned long offset,
			 unsigned long bytes)
{
	struct virtio_snd *snd = vss->snd;
	struct virtio_device *vdev = snd->vdev;
	struct virtqueue *vqueue = virtsnd_pcm_queue(vss)->vqueue;
	unsigned long period_bytes = snd_pcm_lib_period_bytes(vss->substream);
	unsigned long start, end, i;
	unsigned int msg_count = vss->msg_count;
	bool notify = false;
	int rc;

	if (!vqueue || !vss->prepared || vss->suspended)
		return -EBADFD;
	if (!bytes)
		return 0;
	if (!period_bytes || !vss->msgs || offset >= vss->buffer_bytes ||
	    bytes > vss->buffer_bytes - offset)
		return -EINVAL;
	start = offset / period_bytes;
	end = (offset + bytes - 1) / period_bytes;
	if (end >= vss->nmsgs)
		return -EINVAL;

	for (i = start; i <= end; i++) {
		struct virtio_pcm_msg *msg = vss->msgs[i];
		struct scatterlist *psgs[] = {
			&msg->sgs[PCM_MSG_SG_XFER],
			&msg->sgs[PCM_MSG_SG_DATA],
			&msg->sgs[PCM_MSG_SG_STATUS]
		};
		unsigned long n;

		n = period_bytes - (offset % period_bytes);
		if (n > bytes)
			n = bytes;

		msg->length += n;
		if (msg->length == period_bytes) {
			msg->xfer->stream_id = cpu_to_le32(vss->sid);
			memset(msg->status, 0, sizeof(*msg->status));

#ifndef CONFIG_MMU
		if (vss->direction == SNDRV_PCM_STREAM_PLAYBACK) {
			struct snd_pcm_runtime *runtime =
				vss->substream ? vss->substream->runtime : NULL;
			size_t data_bytes = msg->length;

			if (!runtime || !runtime->dma_area || !msg->data ||
			    msg->data_offset > runtime->dma_bytes ||
			    data_bytes > runtime->dma_bytes - msg->data_offset ||
			    data_bytes > period_bytes) {
				dev_err_ratelimited(&vdev->dev,
						    "SID %u: invalid playback buffer for I/O message\n",
					vss->sid);
				msg->length -= n;
				if (msg_count != vss->msg_count &&
				    !(vss->features &
				      (1U << VIRTIO_SND_PCM_F_MSG_POLLING)) &&
				    virtqueue_kick_prepare(vqueue))
					virtqueue_notify(vqueue);
				return -EINVAL;
			}
			memcpy(msg->data,
			       runtime->dma_area + msg->data_offset, data_bytes);
		}
#endif

			if (vss->direction == SNDRV_PCM_STREAM_PLAYBACK)
				rc = virtqueue_add_sgs(vqueue, psgs, 2, 1, msg,
						       GFP_ATOMIC);
			else
				rc = virtqueue_add_sgs(vqueue, psgs, 1, 2, msg,
						       GFP_ATOMIC);

			if (rc) {
				dev_err(&vdev->dev,
					"SID %u: failed to send I/O message\n",
					vss->sid);
				msg->length -= n;

				/*
				 * Do not leave earlier messages queued without notifying
				 * the device when a later message could not be added.
				 */
				if (msg_count != vss->msg_count &&
				    !(vss->features &
				      (1U << VIRTIO_SND_PCM_F_MSG_POLLING)) &&
				    virtqueue_kick_prepare(vqueue))
					virtqueue_notify(vqueue);

				return rc;
			}

			vss->msg_count++;
		}

		offset = 0;
		bytes -= n;
	}

	if (msg_count == vss->msg_count)
		return 0;

	if (!(vss->features & (1U << VIRTIO_SND_PCM_F_MSG_POLLING)))
		notify = virtqueue_kick_prepare(vqueue);

	if (notify)
		virtqueue_notify(vqueue);

	return 0;
}

/* Caller holds vss->lock. */
int virtsnd_pcm_capture_refresh_mode_locked(struct virtio_pcm_substream *vss,
					    bool *free_running)
{
	struct snd_pcm_runtime *runtime;
	snd_pcm_uframes_t stop_threshold;
	u64 outstanding;
	bool new_free_running;

	if (!vss->runtime_active || !vss->substream)
		return -EBADFD;

	runtime = vss->substream->runtime;
	if (!runtime || !vss->buffer_bytes || !vss->capture_boundary)
		return -EBADFD;

	/* Validate the currently committed policy before observing a transition. */
	if (!virtsnd_pcm_capture_counters_valid(vss))
		return -EIO;

	stop_threshold = READ_ONCE(runtime->stop_threshold);
	new_free_running = stop_threshold >= vss->capture_boundary;
	if (new_free_running != vss->capture_free_running) {
		outstanding = vss->capture_copied_total -
			      vss->capture_acked_total;
		if (new_free_running) {
			vss->capture_ready = 0;
		} else {
			if (outstanding > vss->buffer_bytes)
				return -EPIPE;
			vss->capture_ready = outstanding;
		}
		vss->capture_free_running = new_free_running;
	}

	*free_running = new_free_running;
	return 0;
}

/* Queue zero-inflight streams before refills without overtaking older waiters. */
static void virtsnd_pcm_capture_wait(struct virtio_pcm_substream *vss)
{
	struct virtio_pcm_substream *peer;
	struct list_head *waiters = &vss->snd->capture_refills;

	list_del_init(&vss->capture_refill_entry);
	if (!vss->msg_count) {
		list_for_each_entry(peer, waiters, capture_refill_entry) {
			if (READ_ONCE(peer->msg_count)) {
				list_add_tail(&vss->capture_refill_entry,
					      &peer->capture_refill_entry);
				return;
			}
		}
	}
	list_add_tail(&vss->capture_refill_entry, waiters);
}

/* Caller holds the RX queue and vss locks and has sampled the policy. */
static int virtsnd_pcm_capture_enqueue(struct virtio_pcm_substream *vss,
				       bool free_running, bool *notify,
				       unsigned int quota, bool *queued,
				       bool *wanted)
{
	struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);
	struct virtqueue *vqueue = queue->vqueue;
	unsigned long period_bytes;
	size_t free_bytes;
	size_t request_limit;
	u64 outstanding;
	unsigned int i;
	unsigned int sent = 0;

	if (!vqueue || !vss->prepared || vss->suspended ||
	    !vss->runtime_active)
		return -EBADFD;

	period_bytes = snd_pcm_lib_period_bytes(vss->substream);
	if (!period_bytes || !vss->buffer_bytes ||
	    period_bytes >= vss->buffer_bytes ||
	    free_running != vss->capture_free_running ||
	    !virtsnd_pcm_capture_counters_valid(vss) ||
	    vss->msg_count > vss->nmsgs)
		return -EIO;

	outstanding = vss->capture_submit_sequence - vss->capture_commit_sequence;
	if (free_running) {
		u64 unobserved = vss->capture_copied_total -
				 vss->capture_pointer_seen_total;

		if (unobserved > vss->buffer_bytes)
			return -EIO;

		/* Reserve space for in-flight and out-of-order completions. */
		request_limit = (vss->buffer_bytes - unobserved) / period_bytes;
	} else {
		free_bytes = vss->buffer_bytes - vss->capture_ready;
		request_limit = DIV_ROUND_UP(free_bytes, period_bytes);
	}
	request_limit = min_t(size_t, request_limit, vss->nmsgs);

	for (i = 0; i < vss->nmsgs && outstanding < request_limit &&
	     sent < quota; ++i) {
		struct virtio_pcm_msg *msg = vss->msgs[i];
		struct scatterlist *sgs[] = {
			&msg->sgs[PCM_MSG_SG_XFER],
			&msg->sgs[PCM_MSG_SG_DATA],
			&msg->sgs[PCM_MSG_SG_STATUS]
		};
		int rc;

		if (msg->length || msg->capture_complete)
			continue;
		if (vss->capture_submit_sequence == U64_MAX)
			return -EOVERFLOW;

		msg->xfer->stream_id = cpu_to_le32(vss->sid);
		/* A packed trailer may occupy the payload buffer. */
		if (virtsnd_capture_packed_status)
			virtsnd_pcm_capture_clear(msg, period_bytes);
		memset(msg->status, 0, sizeof(*msg->status));
		msg->status->status = cpu_to_le32(VIRTIO_SND_S_BAD_MSG);
		rc = virtqueue_add_sgs(vqueue, sgs, 1, 2, msg, GFP_ATOMIC);
		if (rc == -ENOSPC &&
		    vqueue->num_free < virtqueue_get_vring_size(vqueue)) {
			/* Retry when any stream returns descriptors to this RX queue. */
			virtsnd_pcm_capture_wait(vss);
			break;
		}
		if (rc)
			return rc;

		msg->length = period_bytes;
		msg->capture_sequence = vss->capture_submit_sequence++;
		msg->capture_audio_bytes = 0;
		msg->capture_latency_bytes = 0;
		msg->capture_valid = false;
		msg->capture_discard = false;
		vss->msg_count++;
		outstanding++;
		sent++;
		if (!(vss->features & (1U << VIRTIO_SND_PCM_F_MSG_POLLING)))
			*notify = true;
	}
	if (queued)
		*queued = sent != 0;
	if (wanted) {
		*wanted = false;
		if (outstanding < request_limit) {
			for (i = 0; i < vss->nmsgs; i++) {
				if (!vss->msgs[i]->length &&
				    !vss->msgs[i]->capture_complete) {
					*wanted = true;
					break;
				}
			}
		}
	}

	return 0;
}

/* The RX lock also serializes updates to the refill list. */
static int virtsnd_pcm_capture_queue(struct virtio_pcm_substream *vss,
				     bool *notify, unsigned int quota,
				     bool *queued, bool *wanted)
{
	bool free_running;
	int rc;

	list_del_init(&vss->capture_refill_entry);
	rc = virtsnd_pcm_capture_refresh_mode_locked(vss, &free_running);
	if (rc)
		return rc;

	return virtsnd_pcm_capture_enqueue(vss, free_running, notify, quota,
					  queued, wanted);
}

/**
 * virtsnd_pcm_capture_send() - Refresh policy and queue staged requests.
 * @vss: VirtIO PCM substream.
 *
 * Context: Expects the RX queue and substream spinlocks to be held by caller.
 * Return: 0 on success, -errno on failure.
 */
int virtsnd_pcm_capture_send(struct virtio_pcm_substream *vss)
{
	struct virtqueue *vqueue = virtsnd_pcm_queue(vss)->vqueue;
	bool notify = false;
	bool wanted = false;
	unsigned int quota = vss->nmsgs;
	int rc;

	if (!list_empty(&vss->snd->capture_refills)) {
		/* Share returned descriptors before refilling an older stream. */
		if (!list_is_first(&vss->capture_refill_entry,
				   &vss->snd->capture_refills))
			quota = 0;
		else if (!list_is_singular(&vss->snd->capture_refills))
			quota = 1;
	}

	rc = virtsnd_pcm_capture_queue(vss, &notify, quota, NULL,
				       quota == vss->nmsgs ? NULL : &wanted);
	if (!rc && wanted)
		virtsnd_pcm_capture_wait(vss);
	if (notify && virtqueue_kick_prepare(vqueue))
		virtqueue_notify(vqueue);

	return rc;
}

static int virtsnd_pcm_capture_status(const struct virtio_pcm_msg *msg,
				      size_t written_bytes,
				      size_t frame_bytes,
				      size_t *audio_bytes,
				      u32 *latency_bytes)
{
	struct virtio_snd_pcm_status status;
	size_t max_written;
	size_t first;

	if (!frame_bytes ||
	    check_add_overflow(msg->length, sizeof(status), &max_written) ||
	    written_bytes < sizeof(status) || written_bytes > max_written)
		return -EIO;

	*audio_bytes = written_bytes - sizeof(status);
	if (*audio_bytes > msg->length || *audio_bytes % frame_bytes)
		return -EIO;

	if (virtsnd_capture_packed_status) {
		first = min_t(size_t, sizeof(status),
			      msg->length - *audio_bytes);
		if (first)
			virtsnd_pcm_capture_copy(msg, &status, *audio_bytes, first);
		if (first < sizeof(status))
			memcpy((u8 *)&status + first, msg->status,
			       sizeof(status) - first);
	} else {
		status = *msg->status;
	}

	if (le32_to_cpu(status.status) != VIRTIO_SND_S_OK)
		return -EIO;

	*latency_bytes = le32_to_cpu(status.latency_bytes);
	return 0;
}

static void virtsnd_pcm_capture_xrun_locked(struct virtio_pcm_substream *vss)
{
	if (!vss->xfer_xrun) {
		vss->xfer_xrun = true;
		virtsnd_pcm_schedule_period_elapsed(vss);
	}
}

/* Refill when a free-running reader makes progress without an ACK. */
void virtsnd_pcm_capture_refill(struct virtio_pcm_substream *vss)
{
	struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);

	guard(spinlock_irqsave)(&queue->lock);
	guard(spinlock)(&vss->lock);
	if (vss->runtime_active && vss->xfer_enabled && !vss->xfer_xrun &&
	    vss->capture_free_running && virtsnd_pcm_capture_send(vss))
		virtsnd_pcm_capture_xrun_locked(vss);
}

/* Keep ordered placeholders for completed payloads observed by RESET. */
void virtsnd_pcm_capture_discard_completed(struct virtio_pcm_substream *vss)
{
	unsigned int i;

	lockdep_assert_held(&vss->lock);
	for (i = 0; i < vss->nmsgs; i++) {
		struct virtio_pcm_msg *msg = vss->msgs[i];

		if (msg->capture_complete && msg->capture_valid)
			msg->capture_discard = true;
	}
}

/* Discard returned buffers only; transport-owned requests keep their length. */
static void virtsnd_pcm_capture_drop_completed(struct virtio_pcm_substream *vss)
{
	unsigned int i;

	lockdep_assert_held(&vss->lock);
	for (i = 0; i < vss->nmsgs; i++) {
		struct virtio_pcm_msg *msg = vss->msgs[i];

		if (msg->capture_complete) {
			msg->capture_complete = false;
			msg->capture_discard = false;
			msg->length = 0;
		}
	}
}

/* Caller holds vss->lock; append only once every older request is complete. */
static bool virtsnd_pcm_capture_commit_one_locked(
	struct virtio_pcm_substream *vss, struct virtio_pcm_msg *msg)
{
	struct snd_pcm_runtime *runtime = vss->substream->runtime;
	size_t audio_bytes = msg->capture_audio_bytes;
	size_t next_ready = 0;
	u64 next_copied_total;
	bool free_running;
	const char *invalid_reason = NULL;
	size_t ring_ptr, first;
	unsigned int limit;

	if (!msg->capture_valid)
		invalid_reason = "status";
	else if (!runtime || !runtime->dma_area)
		invalid_reason = "runtime";
	else if (virtsnd_pcm_capture_refresh_mode_locked(vss, &free_running))
		invalid_reason = "policy";
	else if (!virtsnd_pcm_capture_counters_valid(vss))
		invalid_reason = "counters";
	else if (vss->hw_ptr != virtsnd_pcm_ring_offset(
			vss->capture_copied_total, vss->buffer_bytes))
		invalid_reason = "hw_ptr";
	else if (check_add_overflow(vss->capture_copied_total,
				    (u64)audio_bytes, &next_copied_total))
		invalid_reason = "total_overflow";
	else if (!audio_bytes)
		goto empty;
	else if (free_running && audio_bytes >= vss->buffer_bytes)
		invalid_reason = "payload_exceeds_ring";
	else if (!free_running &&
		 audio_bytes > vss->buffer_bytes - vss->capture_ready)
		invalid_reason = "ring_capacity";
	else if (!free_running &&
		 check_add_overflow(vss->capture_ready, audio_bytes, &next_ready))
		invalid_reason = "ready_overflow";
	else if (!free_running && next_ready > vss->buffer_bytes)
		invalid_reason = "ring_full";
	else if (free_running &&
		 (next_copied_total < vss->capture_pointer_seen_total ||
		  next_copied_total - vss->capture_pointer_seen_total >
			vss->buffer_bytes))
		invalid_reason = "pointer_window";
	else if (free_running)
		next_ready = 0;

	if (invalid_reason)
		goto invalid;

	ring_ptr = virtsnd_pcm_ring_offset(vss->capture_copied_total,
						  vss->buffer_bytes);
	first = min(audio_bytes, vss->buffer_bytes - ring_ptr);
	virtsnd_pcm_capture_copy(msg, runtime->dma_area + ring_ptr, 0, first);
	if (audio_bytes > first)
		virtsnd_pcm_capture_copy(msg, runtime->dma_area, first,
					 audio_bytes - first);
	vss->capture_copied_total = next_copied_total;
	vss->hw_ptr = virtsnd_pcm_ring_offset(next_copied_total,
						      vss->buffer_bytes);
	vss->capture_ready = next_ready;
	if (msg->capture_sequence >= vss->capture_quiet_sequence) {
		vss->capture_started = true;
		vss->capture_empty = 0;
	}
	runtime->delay = bytes_to_frames(runtime,
					 msg->capture_latency_bytes);
	return true;

empty:
	if (msg->capture_sequence >= vss->capture_quiet_sequence) {
		limit = min_t(unsigned int, vss->nmsgs, UINT_MAX / 2) * 2;
		if (vss->capture_started || vss->capture_empty >= limit)
			goto invalid;
		vss->capture_empty++;
	}
	runtime->delay = bytes_to_frames(runtime, msg->capture_latency_bytes);
	return false;

invalid:
	virtsnd_pcm_capture_xrun_locked(vss);
	dev_warn_ratelimited(&vss->snd->vdev->dev,
			     "SID %u: capture completion rejected (%s)\n",
			     vss->sid, invalid_reason ?: "empty_limit");
	return false;
}

/* Caller holds vss->lock. */
static bool virtsnd_pcm_capture_commit_ready_locked(
	struct virtio_pcm_substream *vss)
{
	bool got_audio = false;
	unsigned int i;

	while (!vss->xfer_xrun) {
		struct virtio_pcm_msg *next = NULL;

		for (i = 0; i < vss->nmsgs; i++) {
			struct virtio_pcm_msg *msg = vss->msgs[i];

			if (msg->capture_complete &&
			    msg->capture_sequence == vss->capture_commit_sequence) {
				next = msg;
				break;
			}
		}
		if (!next)
			break;
		if (!next->capture_discard)
			got_audio |= virtsnd_pcm_capture_commit_one_locked(vss, next);
		if (vss->xfer_xrun)
			break;
		next->capture_complete = false;
		next->capture_discard = false;
		next->length = 0;
		vss->capture_commit_sequence++;
	}

	if (vss->xfer_xrun)
		virtsnd_pcm_capture_drop_completed(vss);

	return got_audio;
}

static void virtsnd_pcm_capture_complete(struct virtio_pcm_msg *msg,
					 size_t written_bytes)
{
	struct virtio_pcm_substream *vss = msg->substream;
	struct snd_pcm_runtime *runtime;
	size_t audio_bytes = 0;
	u32 latency_bytes = 0;
	size_t frame_bytes;
	bool got_audio = false;
	bool accept_completion;
	bool wanted = false;
	bool notify = false;

	guard(spinlock)(&vss->lock);
	vss->msg_count--;
	accept_completion = vss->runtime_active && vss->prepared &&
		(!vss->stopped || vss->capture_stopping) && !vss->xfer_xrun;
	if (accept_completion) {
		runtime = vss->substream->runtime;
		if (runtime && runtime->dma_area) {
			frame_bytes = runtime->frame_bits /
				gcd(runtime->frame_bits, 8);
			msg->capture_valid = !virtsnd_pcm_capture_status(
				msg, written_bytes, frame_bytes, &audio_bytes,
				&latency_bytes);
			msg->capture_audio_bytes = audio_bytes;
			msg->capture_latency_bytes = latency_bytes;
			msg->capture_complete = true;
			got_audio = virtsnd_pcm_capture_commit_ready_locked(vss);
		} else {
			msg->length = 0;
			msg->capture_complete = false;
			virtsnd_pcm_capture_drop_completed(vss);
		}
	} else {
		msg->length = 0;
		msg->capture_complete = false;
		virtsnd_pcm_capture_drop_completed(vss);
	}

	if (vss->runtime_active && vss->xfer_enabled && !vss->xfer_xrun) {
		if (virtsnd_pcm_capture_queue(vss, &notify, 0, NULL, &wanted))
			virtsnd_pcm_capture_xrun_locked(vss);
		else if (wanted)
			virtsnd_pcm_capture_wait(vss);
	}
	if (!vss->msg_count) {
		wake_up_all(&vss->msg_empty);
	}
	if (got_audio && !vss->xfer_xrun)
		virtsnd_pcm_schedule_period_elapsed(vss);
}

/**
 * virtsnd_pcm_msg_pending_num() - Returns the number of pending I/O messages.
 * @vss: VirtIO substream.
 *
 * Context: Any context.
 * Return: Number of messages.
 */
unsigned int virtsnd_pcm_msg_pending_num(struct virtio_pcm_substream *vss)
{
	guard(spinlock_irqsave)(&vss->lock);
	return vss->msg_count;
}

/**
 * virtsnd_pcm_msg_cancel() - Cancel a message detached during device reset.
 * @msg: Message returned by virtqueue_detach_unused_buf().
 *
 * Reset cancellation retires the queue token without treating it as a device
 * completion. In particular, it does not advance the PCM hardware pointer or
 * schedule period work.
 *
 * Context: Process context after the queue is unpublished.
 */
void virtsnd_pcm_msg_cancel(struct virtio_pcm_msg *msg)
{
	struct virtio_pcm_substream *vss = msg->substream;
	bool wake;

	scoped_guard(spinlock_irqsave, &vss->lock) {
		msg->length = 0;
		vss->xfer_enabled = false;
		if (WARN_ON_ONCE(!vss->msg_count))
			return;
		vss->msg_count--;
		wake = !vss->msg_count;
	}

	if (wake)
		wake_up_all(&vss->msg_empty);
}

/**
 * virtsnd_pcm_msg_complete() - Complete an I/O message.
 * @msg: I/O message.
 * @written_bytes: Number of bytes written to the message.
 *
 * Completion of the message means the elapsed period. If transmission is
 * allowed, then each completed message is immediately placed back at the end
 * of the queue.
 *
 * For the playback substream, @written_bytes is equal to sizeof(*msg->status).
 *
 * For the capture substream, @written_bytes is equal to sizeof(*msg->status)
 * plus the number of captured bytes.
 *
 * Context: Interrupt context. Takes and releases the VirtIO substream spinlock.
 */
static void virtsnd_pcm_msg_complete(struct virtio_pcm_msg *msg,
				     size_t written_bytes)
{
	struct virtio_pcm_substream *vss = msg->substream;
	size_t completed_bytes;
	u32 latency_bytes;

	if (vss->direction == SNDRV_PCM_STREAM_CAPTURE) {
		virtsnd_pcm_capture_complete(msg, written_bytes);
		return;
	}

	/* Playback requests point directly at the ALSA ring. */
	guard(spinlock)(&vss->lock);
	if (written_bytes != sizeof(*msg->status) ||
	    le32_to_cpu(msg->status->status) != VIRTIO_SND_S_OK) {
		vss->xfer_xrun = true;
		msg->length = 0;
		vss->msg_count--;
		if (!vss->msg_count)
			wake_up_all(&vss->msg_empty);
		if (vss->prepared && !vss->preparing)
			virtsnd_pcm_schedule_period_elapsed(vss);
		return;
	}
	completed_bytes = msg->length;
	latency_bytes = le32_to_cpu(msg->status->latency_bytes);
	if (completed_bytes > vss->buffer_bytes - vss->playback_pending_bytes)
		vss->xfer_xrun = true;
	else {
		vss->playback_pending_bytes += completed_bytes;
		vss->playback_period_pending = true;
	}

	msg->length = 0;

	/* Keep latched errors until prepare establishes a fresh epoch. */
	vss->msg_count--;

	/* A queued request can outlive the ALSA runtime after hw_free. */
	vss->playback_latency_bytes = latency_bytes;
	if (vss->prepared && !vss->preparing)
		virtsnd_pcm_schedule_period_elapsed(vss);
	if (!vss->msg_count)
		wake_up_all(&vss->msg_empty);
}

/* Refill once per stream after returning all used descriptors. */
static void virtsnd_pcm_rx_refill(struct virtio_snd *snd,
				  struct virtqueue *vqueue)
{
	bool notify = false;

	while (!list_empty(&snd->capture_refills)) {
		struct virtio_pcm_substream *vss;
		bool queued = false;
		bool wanted = false;
		int rc;

		vss = list_first_entry(&snd->capture_refills,
				       struct virtio_pcm_substream,
				       capture_refill_entry);
		list_del_init(&vss->capture_refill_entry);
		guard(spinlock)(&vss->lock);
		if (!vss->runtime_active || !vss->xfer_enabled || vss->xfer_xrun)
			continue;
		rc = virtsnd_pcm_capture_queue(vss, &notify, 1, &queued,
					       &wanted);
		if (rc) {
			dev_warn_ratelimited(&snd->vdev->dev,
					     "SID %u: failed to refill capture queue\n",
					     vss->sid);
			virtsnd_pcm_capture_xrun_locked(vss);
			continue;
		}
		if (queued && wanted &&
		    list_empty(&vss->capture_refill_entry)) {
			/* Give each waiting stream one request per round. */
			virtsnd_pcm_capture_wait(vss);
		} else if (!queued && !list_empty(&vss->capture_refill_entry)) {
			/* Wait for another completion without disturbing waiter order. */
			break;
		}
	}
	if (notify && virtqueue_kick_prepare(vqueue))
		virtqueue_notify(vqueue);
}

/**
 * virtsnd_pcm_notify_cb() - Process all completed I/O messages.
 * @queue: Underlying tx/rx queue wrapper.
 * @vqueue: Queue that raised this callback.
 *
 * Context: Interrupt context. Takes and releases the tx/rx queue spinlock.
 */
static inline void
virtsnd_pcm_notify_cb(struct virtio_snd_queue *queue, struct virtqueue *vqueue)
{
	struct virtio_snd *snd = vqueue->vdev->priv;
	struct virtio_pcm_msg *msg;
	u32 written_bytes;

	guard(spinlock_irqsave)(&queue->lock);
	/* Reset can detach the queue before the transport drains its IRQs. */
	if (queue->vqueue != vqueue)
		return;
	do {
		virtqueue_disable_cb(queue->vqueue);
		while ((msg = virtqueue_get_buf(queue->vqueue, &written_bytes)))
			virtsnd_pcm_msg_complete(msg, written_bytes);
	} while (!virtqueue_enable_cb(queue->vqueue));

	if (queue == virtsnd_rx_queue(snd))
		virtsnd_pcm_rx_refill(snd, vqueue);
}

/**
 * virtsnd_pcm_tx_notify_cb() - Process all completed TX messages.
 * @vqueue: Underlying tx virtqueue.
 *
 * Context: Interrupt context.
 */
void virtsnd_pcm_tx_notify_cb(struct virtqueue *vqueue)
{
	struct virtio_snd *snd = vqueue->vdev->priv;

	virtsnd_pcm_notify_cb(virtsnd_tx_queue(snd), vqueue);
}

/**
 * virtsnd_pcm_rx_notify_cb() - Process all completed RX messages.
 * @vqueue: Underlying rx virtqueue.
 *
 * Context: Interrupt context.
 */
void virtsnd_pcm_rx_notify_cb(struct virtqueue *vqueue)
{
	struct virtio_snd *snd = vqueue->vdev->priv;

	virtsnd_pcm_notify_cb(virtsnd_rx_queue(snd), vqueue);
}

/**
 * virtsnd_pcm_ctl_msg_alloc() - Allocate and initialize the PCM device control
 *                               message for the specified substream.
 * @vss: VirtIO PCM substream.
 * @epoch: Operation generation captured before allocation.
 * @command: Control request code (VIRTIO_SND_R_PCM_XXX).
 * @gfp: Kernel flags for memory allocation.
 *
 * Context: Any context. May sleep if @gfp flags permit.
 * Return: Allocated message on success, NULL on failure.
 */
struct virtio_snd_msg *
virtsnd_pcm_ctl_msg_alloc(struct virtio_pcm_substream *vss,
			  unsigned int command, gfp_t gfp, u64 epoch)
{
	size_t request_size = sizeof(struct virtio_snd_pcm_hdr);
	size_t response_size = sizeof(struct virtio_snd_hdr);
	struct virtio_snd_msg *msg;

	switch (command) {
	case VIRTIO_SND_R_PCM_SET_PARAMS:
		request_size = sizeof(struct virtio_snd_pcm_set_params);
		break;
	}

	msg = virtsnd_ctl_msg_alloc(request_size, response_size, 0, 0, gfp);
	if (msg) {
		struct virtio_snd_pcm_hdr *hdr = virtsnd_ctl_msg_request(msg);

		hdr->hdr.code = cpu_to_le32(command);
		hdr->stream_id = cpu_to_le32(vss->sid);
		virtsnd_ctl_msg_bind_pcm(msg, vss, epoch);
	}

	return msg;
}
