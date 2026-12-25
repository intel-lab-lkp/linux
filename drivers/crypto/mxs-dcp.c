// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Freescale i.MX23/i.MX28 Data Co-Processor driver
 *
 * Copyright (C) 2013 Marek Vasut <marex@denx.de>
 */

#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/stmp_device.h>
#include <linux/clk.h>
#include <linux/timer.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <soc/fsl/dcp.h>

#include <crypto/aes.h>
#include <crypto/sha1.h>
#include <crypto/sha2.h>
#include <crypto/internal/hash.h>
#include <crypto/internal/skcipher.h>
#include <crypto/scatterwalk.h>

#define DCP_MAX_CHANS	4
#define DCP_BUF_SZ	PAGE_SIZE
#define DCP_SHA_PAY_SZ  64

/* Number of transfers prepared in advance for each channel. */
#define DCP_NR_SLOTS	2

#define DCP_TIMEOUT_MS	1000

/* DCP DMA descriptor. */
struct dcp_dma_desc {
	uint32_t	next_cmd_addr;
	uint32_t	control0;
	uint32_t	control1;
	uint32_t	source;
	uint32_t	destination;
	uint32_t	size;
	uint32_t	payload;
	uint32_t	status;
};

/*
 * Context of a channel, which the hardware restores from memory before and
 * saves to memory after each transfer. The words of the hash state are
 * stored in reverse order, the length is the number of bytes hashed so far.
 */
struct dcp_context {
	uint32_t	cipher[4];
	struct_group(hash_state,
		uint32_t	hash[8];
		uint32_t	length;
	);
};

/* Descriptor and payload of a transfer. */
struct dcp_hw_slot {
	struct dcp_dma_desc	desc;
	uint8_t			payload[DCP_SHA_PAY_SZ];
};

/* Coherent aligned block for bounce buffering. */
struct dcp_coherent_block {
	uint8_t			aes_in_buf[DCP_NR_SLOTS][DCP_BUF_SZ];
	uint8_t			sha_in_buf[DCP_NR_SLOTS][DCP_BUF_SZ];

	/* The contexts of the channels are stored in reverse order. */
	struct dcp_context	context[DCP_MAX_CHANS];

	struct dcp_hw_slot	hw[DCP_MAX_CHANS][DCP_NR_SLOTS];
};

/* Transfer of a chunk of a request. */
struct dcp_slot {
	struct dcp_hw_slot		*hw;
	uint8_t				*in_buf;
	uint8_t				*out_buf;
	dma_addr_t			out_phys;
	struct crypto_async_request	*req;
	unsigned int			len;
	bool				init;
	bool				last;
};

struct dcp;

struct dcp_chan_ops {
	/* Prepare the next chunk of the request in the slot. */
	void (*prepare)(struct dcp *sdcp, struct dcp_slot *slot);
	/* Optional, called right before the hardware starts the slot. */
	void (*load)(struct dcp *sdcp, struct dcp_slot *slot);
	/* Optional, called right after the hardware finished the slot. */
	void (*save)(struct dcp *sdcp, struct dcp_slot *slot);
	/* Process the result, return the result of the request if last. */
	int (*finish)(struct dcp *sdcp, struct dcp_slot *slot);
};

struct dcp_channel {
	const struct dcp_chan_ops	*ops;
	struct crypto_queue		queue;
	/* Request with chunks that have not been prepared yet. */
	struct crypto_async_request	*req;
	/* Prepared slots, the first one is processed by the hardware if busy. */
	struct dcp_slot			slot[DCP_NR_SLOTS];
	unsigned int			first;
	unsigned int			count;
	bool				busy;
	unsigned long			started;
	struct timer_list		timer;
};

struct dcp {
	struct device			*dev;
	void __iomem			*base;

	uint32_t			caps;

	struct dcp_coherent_block	*coh;
	dma_addr_t			coh_phys;
	uint8_t				*aes_out_buf;
	dma_addr_t			aes_out_phys;

	/* Protects the channels and the hardware. */
	spinlock_t			lock;
	struct dcp_channel		chan[DCP_MAX_CHANS];
	/* The block could not be reset, its channels are disabled. */
	bool				reset_failed;
	/* Set when the device is going away, no requests are accepted. */
	bool				dead;

	/* Protects the status of the interrupts, taken inside the lock. */
	spinlock_t			irq_lock;
	uint32_t			irq_stat;
	int				irq[2];
	struct work_struct		done_work;

	struct clk			*dcp_clk;
};

enum dcp_chan {
	DCP_CHAN_HASH_SHA	= 0,
	DCP_CHAN_CRYPTO		= 2,
};

struct dcp_async_ctx {
	/* Crypto-specific context */
	struct crypto_skcipher		*fallback;
	unsigned int			key_len;
	uint8_t				key[AES_KEYSIZE_128];
	bool				key_referenced;
};

struct dcp_aes_req_ctx {
	unsigned int	enc:1;
	unsigned int	ecb:1;
	unsigned int		prepared;
	struct scatter_walk	src_walk;
	struct scatter_walk	dst_walk;
	struct skcipher_request fallback_req;	// keep at the end
};

struct dcp_sha_req_ctx {
	uint32_t		state[SHA256_DIGEST_SIZE / 4];
	uint64_t		count;
	unsigned int		nbytes;
	unsigned int		prepared;
	bool			fini;
	struct scatter_walk	walk;
};

/* Requests to complete after the lock has been released. */
#define DCP_MAX_DONE	(DCP_MAX_CHANS * (2 * DCP_NR_SLOTS + 1))

struct dcp_done {
	unsigned int			n;
	struct {
		struct crypto_async_request	*req;
		int				err;
	} r[DCP_MAX_DONE];
};

/*
 * There can even be only one instance of the MXS DCP due to the
 * design of Linux Crypto API.
 */
static struct dcp *global_sdcp;

/* DCP register layout. */
#define MXS_DCP_CTRL				0x00
#define MXS_DCP_CTRL_GATHER_RESIDUAL_WRITES	(1 << 23)
#define MXS_DCP_CTRL_ENABLE_CONTEXT_CACHING	(1 << 22)
#define MXS_DCP_CTRL_ENABLE_CONTEXT_SWITCHING	(1 << 21)

#define MXS_DCP_STAT				0x10
#define MXS_DCP_STAT_CLR			0x18
#define MXS_DCP_STAT_IRQ_MASK			0xf
#define MXS_DCP_STAT_CUR_CHANNEL_MASK		(0xf << 24)

#define MXS_DCP_CHANNELCTRL			0x20
#define MXS_DCP_CHANNELCTRL_ENABLE_CHANNEL_MASK	0xff

#define MXS_DCP_CAPABILITY1			0x40
#define MXS_DCP_CAPABILITY1_SHA256		(4 << 16)
#define MXS_DCP_CAPABILITY1_SHA1		(1 << 16)
#define MXS_DCP_CAPABILITY1_AES128		(1 << 0)

#define DCP_CAPS_SHA	(MXS_DCP_CAPABILITY1_SHA1 | MXS_DCP_CAPABILITY1_SHA256)

#define MXS_DCP_CONTEXT				0x50

#define MXS_DCP_CH_N_CMDPTR(n)			(0x100 + ((n) * 0x40))

#define MXS_DCP_CH_N_SEMA(n)			(0x110 + ((n) * 0x40))

#define MXS_DCP_CH_N_STAT(n)			(0x120 + ((n) * 0x40))
#define MXS_DCP_CH_N_STAT_CLR(n)		(0x128 + ((n) * 0x40))

/* DMA descriptor bits. */
#define MXS_DCP_CONTROL0_HASH_TERM		(1 << 13)
#define MXS_DCP_CONTROL0_HASH_INIT		(1 << 12)
#define MXS_DCP_CONTROL0_PAYLOAD_KEY		(1 << 11)
#define MXS_DCP_CONTROL0_OTP_KEY		(1 << 10)
#define MXS_DCP_CONTROL0_CIPHER_ENCRYPT		(1 << 8)
#define MXS_DCP_CONTROL0_CIPHER_INIT		(1 << 9)
#define MXS_DCP_CONTROL0_ENABLE_HASH		(1 << 6)
#define MXS_DCP_CONTROL0_ENABLE_CIPHER		(1 << 5)
#define MXS_DCP_CONTROL0_DECR_SEMAPHORE		(1 << 1)
#define MXS_DCP_CONTROL0_INTERRUPT		(1 << 0)

#define MXS_DCP_CONTROL1_HASH_SELECT_SHA256	(2 << 16)
#define MXS_DCP_CONTROL1_HASH_SELECT_SHA1	(0 << 16)
#define MXS_DCP_CONTROL1_CIPHER_MODE_CBC	(1 << 4)
#define MXS_DCP_CONTROL1_CIPHER_MODE_ECB	(0 << 4)
#define MXS_DCP_CONTROL1_CIPHER_SELECT_AES128	(0 << 0)

#define MXS_DCP_CONTROL1_KEY_SELECT_SHIFT	8

static void dcp_done_add(struct dcp_done *done,
			 struct crypto_async_request *req, int err)
{
	if (WARN_ON_ONCE(done->n == DCP_MAX_DONE))
		return;

	done->r[done->n].req = req;
	done->r[done->n].err = err;
	done->n++;
}

static void dcp_done_complete(struct dcp_done *done)
{
	unsigned int i;

	for (i = 0; i < done->n; i++)
		crypto_request_complete(done->r[i].req, done->r[i].err);
}

static struct dcp_context *dcp_chan_context(struct dcp *sdcp, int chan)
{
	return &sdcp->coh->context[DCP_MAX_CHANS - 1 - chan];
}

/* DMA address of a member of the coherent block. */
static dma_addr_t dcp_phys(struct dcp *sdcp, void *p)
{
	return sdcp->coh_phys + ((uint8_t *)p - (uint8_t *)sdcp->coh);
}

/* Start the first prepared slot, called with the lock held. */
static void dcp_chan_start(struct dcp *sdcp, int chan)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct dcp_slot *slot = &ch->slot[ch->first];

	if (ch->ops->load)
		ch->ops->load(sdcp, slot);

	/* After hibernation, the address set by another kernel can be here. */
	writel(dcp_phys(sdcp, sdcp->coh->context), sdcp->base + MXS_DCP_CONTEXT);

	/* Load the DMA descriptor. */
	writel(dcp_phys(sdcp, &slot->hw->desc),
	       sdcp->base + MXS_DCP_CH_N_CMDPTR(chan));

	/* Increment the semaphore to start the DMA transfer. */
	writel(1, sdcp->base + MXS_DCP_CH_N_SEMA(chan));

	ch->busy = true;
	ch->started = jiffies;

	/* The timer is rearmed by the BH work while the channel is busy. */
	if (!timer_pending(&ch->timer))
		mod_timer(&ch->timer, ch->started +
			  msecs_to_jiffies(DCP_TIMEOUT_MS));
}

/*
 * Prepare the chunks of the current request and of the queued requests in the
 * free slots and start the hardware if it is idle. Called with the lock held.
 * Without @done, no requests are taken from the queue.
 */
static void dcp_chan_fill(struct dcp *sdcp, int chan, struct dcp_done *done)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct crypto_async_request *backlog;
	struct dcp_slot *slot;

	while (ch->count < DCP_NR_SLOTS) {
		if (!ch->req) {
			if (!done)
				break;

			backlog = crypto_get_backlog(&ch->queue);
			ch->req = crypto_dequeue_request(&ch->queue);
			if (backlog)
				dcp_done_add(done, backlog, -EINPROGRESS);
			if (!ch->req)
				break;
		}

		slot = &ch->slot[(ch->first + ch->count) % DCP_NR_SLOTS];
		slot->req = ch->req;
		ch->ops->prepare(sdcp, slot);
		ch->count++;

		if (slot->last)
			ch->req = NULL;

		/* Let the hardware work while the next slot is prepared. */
		if (!ch->busy)
			dcp_chan_start(sdcp, chan);
	}
}

/*
 * Check the transfer of the first slot of a busy channel, called with the
 * lock held. Returns -EINPROGRESS if the hardware has not finished it yet.
 */
static int dcp_chan_check(struct dcp *sdcp, int chan, uint32_t irq_stat)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	uint32_t stat;

	if (!(irq_stat & BIT(chan))) {
		if (time_before(jiffies, ch->started +
				msecs_to_jiffies(DCP_TIMEOUT_MS)))
			return -EINPROGRESS;

		dev_err(sdcp->dev, "Channel %i timeout (DCP_STAT=0x%08x)\n",
			chan, readl(sdcp->base + MXS_DCP_STAT));
		return -ETIMEDOUT;
	}

	stat = readl(sdcp->base + MXS_DCP_CH_N_STAT(chan));
	if (stat & 0xff) {
		dev_err(sdcp->dev, "Channel %i error (CH_STAT=0x%08x)\n",
			chan, stat);
		/*
		 * The channel has cleared its semaphore and does nothing
		 * until its error status is cleared.
		 */
		writel(0xffffffff, sdcp->base + MXS_DCP_CH_N_STAT_CLR(chan));
		return -EIO;
	}

	return 0;
}

/* The hardware finished the first slot, called with the lock held. */
static void dcp_chan_done(struct dcp *sdcp, int chan, struct dcp_done *done)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct dcp_slot *slot = &ch->slot[ch->first];
	int ret;

	ch->busy = false;
	ch->first = (ch->first + 1) % DCP_NR_SLOTS;
	ch->count--;

	if (ch->ops->save)
		ch->ops->save(sdcp, slot);

	/* Keep the hardware busy while the result is processed. */
	if (ch->count)
		dcp_chan_start(sdcp, chan);

	ret = ch->ops->finish(sdcp, slot);
	if (slot->last)
		dcp_done_add(done, slot->req, ret);
}

/* Fail the requests of the channel, called with the lock held. */
static void dcp_chan_fail(struct dcp *sdcp, int chan, int err,
			  struct dcp_done *done)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct dcp_slot *slot;
	unsigned int i;

	for (i = 0; i < ch->count; i++) {
		slot = &ch->slot[(ch->first + i) % DCP_NR_SLOTS];
		if (slot->last)
			dcp_done_add(done, slot->req, err);
	}
	if (ch->req)
		dcp_done_add(done, ch->req, err);

	ch->req = NULL;
	ch->count = 0;
	ch->busy = false;
}

/*
 * Disable the channels and let the hardware finish the transfer in progress,
 * as a reset during a transfer can lock up the bus.
 */
static int dcp_wait_idle(struct dcp *sdcp)
{
	uint32_t stat;
	int ret;

	/* Do not let the hardware start the transfers that are waiting. */
	writel(MXS_DCP_CHANNELCTRL_ENABLE_CHANNEL_MASK,
	       sdcp->base + MXS_DCP_CHANNELCTRL + STMP_OFFSET_REG_CLR);

	ret = readl_poll_timeout_atomic(sdcp->base + MXS_DCP_STAT, stat,
					!(stat & MXS_DCP_STAT_CUR_CHANNEL_MASK),
					1, 1000);
	if (ret)
		dev_err(sdcp->dev, "Transfer still in progress (DCP_STAT=0x%08x)\n",
			stat);

	return ret;
}

static int dcp_init_hw(struct dcp *sdcp)
{
	uint32_t mode = MXS_DCP_CTRL_ENABLE_CONTEXT_CACHING;
	int i, ret;

	/* Restart the DCP block. */
	ret = stmp_reset_block(sdcp->base);
	if (ret)
		return ret;

	/*
	 * Initialize control register. For the hashes, the hardware has to save
	 * and restore the contexts of the channels in memory, so that the state
	 * of the hash can be saved and restored by the driver.
	 */
	if (sdcp->caps & DCP_CAPS_SHA)
		mode = MXS_DCP_CTRL_ENABLE_CONTEXT_SWITCHING;
	writel(MXS_DCP_CTRL_GATHER_RESIDUAL_WRITES | mode | 0xf,
	       sdcp->base + MXS_DCP_CTRL);

	/* Enable all DCP DMA channels. */
	writel(MXS_DCP_CHANNELCTRL_ENABLE_CHANNEL_MASK,
	       sdcp->base + MXS_DCP_CHANNELCTRL);

	for (i = 0; i < DCP_MAX_CHANS; i++)
		writel(0xffffffff, sdcp->base + MXS_DCP_CH_N_STAT_CLR(i));
	writel(0xffffffff, sdcp->base + MXS_DCP_STAT_CLR);

	return 0;
}

/*
 * Fail all requests being processed and reset the hardware after a transfer
 * has not finished in time. Called with the lock held.
 */
static void dcp_recover(struct dcp *sdcp, int err, struct dcp_done *done)
{
	int chan, ret;

	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		if (sdcp->chan[chan].ops)
			dcp_chan_fail(sdcp, chan, err, done);
	}

	ret = dcp_wait_idle(sdcp);

	/*
	 * The interrupt handler must not report a transfer finished before
	 * the reset to the BH work after it. Without a successful reset, the
	 * channels stay disabled, the next transfers fail and it is tried
	 * again.
	 */
	spin_lock_irq(&sdcp->irq_lock);
	if (!ret)
		ret = dcp_init_hw(sdcp);
	sdcp->reset_failed = ret;
	sdcp->irq_stat = 0;
	spin_unlock_irq(&sdcp->irq_lock);

	if (ret)
		dev_err(sdcp->dev, "Failed reset\n");
}

static void mxs_dcp_done_work(struct work_struct *work)
{
	struct dcp *sdcp = container_of(work, struct dcp, done_work);
	struct dcp_done done = { };
	struct dcp_channel *ch;
	unsigned int finished = 0;
	uint32_t stat;
	int chan, ret, err = 0;

	spin_lock(&sdcp->lock);

	spin_lock_irq(&sdcp->irq_lock);
	stat = sdcp->irq_stat;
	sdcp->irq_stat = 0;
	spin_unlock_irq(&sdcp->irq_lock);

	/* No transfer is started before all channels have been checked. */
	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		if (!sdcp->chan[chan].busy)
			continue;

		ret = dcp_chan_check(sdcp, chan, stat);
		if (!ret)
			finished |= BIT(chan);
		else if (ret == -EIO)
			dcp_chan_fail(sdcp, chan, ret, &done);
		else if (ret != -EINPROGRESS)
			err = ret;
	}

	/* After a failed reset, the status can only belong to an old transfer. */
	if (!err && sdcp->reset_failed)
		err = -EIO;

	if (err) {
		dcp_recover(sdcp, err, &done);
	} else {
		for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
			if (finished & BIT(chan))
				dcp_chan_done(sdcp, chan, &done);
		}
	}

	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		ch = &sdcp->chan[chan];
		if (!ch->ops)
			continue;

		dcp_chan_fill(sdcp, chan, &done);

		if (ch->busy && !timer_pending(&ch->timer))
			mod_timer(&ch->timer, ch->started +
				  msecs_to_jiffies(DCP_TIMEOUT_MS));
	}

	spin_unlock(&sdcp->lock);

	dcp_done_complete(&done);
}

static void mxs_dcp_timeout(struct timer_list *t)
{
	queue_work(system_bh_wq, &global_sdcp->done_work);
}

static int dcp_enqueue(struct dcp *sdcp, int chan,
		       struct crypto_async_request *req)
{
	struct dcp_channel *ch;
	int ret = -EINPROGRESS;

	/* A transform can still exist after a failed probe. */
	if (unlikely(!sdcp))
		return -ENODEV;

	ch = &sdcp->chan[chan];

	spin_lock_bh(&sdcp->lock);

	if (unlikely(sdcp->dead)) {
		ret = -ENODEV;
	} else if (ch->req || ch->queue.qlen || ch->count == DCP_NR_SLOTS) {
		ret = crypto_enqueue_request(&ch->queue, req);
		if (!ch->req && ch->count < DCP_NR_SLOTS)
			queue_work(system_bh_wq, &sdcp->done_work);
	} else {
		/* Start the request directly from the context of the caller. */
		ch->req = req;
		dcp_chan_fill(sdcp, chan, NULL);
	}

	spin_unlock_bh(&sdcp->lock);

	return ret;
}

/*
 * Encryption (AES128)
 */
static void mxs_dcp_aes_prepare(struct dcp *sdcp, struct dcp_slot *slot)
{
	struct skcipher_request *req = skcipher_request_cast(slot->req);
	struct dcp_async_ctx *actx = crypto_tfm_ctx(req->base.tfm);
	struct dcp_aes_req_ctx *rctx = skcipher_request_ctx(req);
	struct dcp_dma_desc *desc = &slot->hw->desc;
	uint8_t *iv = slot->hw->payload;
	unsigned int len;

	slot->init = !rctx->prepared;
	if (slot->init) {
		scatterwalk_start(&rctx->src_walk, req->src);
		scatterwalk_start(&rctx->dst_walk, req->dst);
	}

	len = min_t(unsigned int, req->cryptlen - rctx->prepared, DCP_BUF_SZ);
	memcpy_from_scatterwalk(slot->in_buf, &rctx->src_walk, len);
	dma_sync_single_for_device(sdcp->dev, slot->out_phys, len,
				   DMA_FROM_DEVICE);

	slot->len = len;
	rctx->prepared += len;
	slot->last = rctx->prepared == req->cryptlen;

	/* Fill in the DMA descriptor. */
	desc->control0 = MXS_DCP_CONTROL0_DECR_SEMAPHORE |
		    MXS_DCP_CONTROL0_INTERRUPT |
		    MXS_DCP_CONTROL0_ENABLE_CIPHER;

	if (!actx->key_referenced)
		/* Payload contains the key. */
		desc->control0 |= MXS_DCP_CONTROL0_PAYLOAD_KEY;
	else if (actx->key[0] == DCP_PAES_KEY_OTP)
		/* Set OTP key bit to select the key via KEY_SELECT. */
		desc->control0 |= MXS_DCP_CONTROL0_OTP_KEY;

	if (rctx->enc)
		desc->control0 |= MXS_DCP_CONTROL0_CIPHER_ENCRYPT;

	desc->control1 = MXS_DCP_CONTROL1_CIPHER_SELECT_AES128;

	if (rctx->ecb)
		desc->control1 |= MXS_DCP_CONTROL1_CIPHER_MODE_ECB;
	else
		desc->control1 |= MXS_DCP_CONTROL1_CIPHER_MODE_CBC;

	if (actx->key_referenced) {
		/* Payload contains only the IV. */
		desc->control1 |= actx->key[0] <<
				  MXS_DCP_CONTROL1_KEY_SELECT_SHIFT;
	} else {
		/* Payload contains the key followed by the IV. */
		memcpy(iv, actx->key, AES_KEYSIZE_128);
		iv += AES_KEYSIZE_128;
	}

	/*
	 * The IV is passed with the first chunk only, the hardware continues
	 * with the IV saved in the context for the following chunks.
	 */
	if (slot->init && !rctx->ecb) {
		desc->control0 |= MXS_DCP_CONTROL0_CIPHER_INIT;
		memcpy(iv, req->iv, AES_BLOCK_SIZE);
	} else {
		memset(iv, 0, AES_BLOCK_SIZE);
	}

	desc->next_cmd_addr = 0;
	desc->source = dcp_phys(sdcp, slot->in_buf);
	desc->destination = slot->out_phys;
	desc->size = len;
	desc->payload = dcp_phys(sdcp, slot->hw->payload);
	desc->status = 0;
}

static int mxs_dcp_aes_finish(struct dcp *sdcp, struct dcp_slot *slot)
{
	struct skcipher_request *req = skcipher_request_cast(slot->req);
	struct dcp_aes_req_ctx *rctx = skcipher_request_ctx(req);

	dma_sync_single_for_cpu(sdcp->dev, slot->out_phys, slot->len,
				DMA_FROM_DEVICE);
	memcpy_to_scatterwalk(&rctx->dst_walk, slot->out_buf, slot->len);

	/* Copy the IV for CBC for chaining */
	if (slot->last && !rctx->ecb) {
		if (rctx->enc)
			memcpy(req->iv,
			       slot->out_buf + slot->len - AES_BLOCK_SIZE,
			       AES_BLOCK_SIZE);
		else
			memcpy(req->iv,
			       slot->in_buf + slot->len - AES_BLOCK_SIZE,
			       AES_BLOCK_SIZE);
	}

	return 0;
}

static const struct dcp_chan_ops mxs_dcp_aes_ops = {
	.prepare	= mxs_dcp_aes_prepare,
	.finish		= mxs_dcp_aes_finish,
};

static int mxs_dcp_block_fallback(struct skcipher_request *req, int enc)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct dcp_aes_req_ctx *rctx = skcipher_request_ctx(req);
	struct dcp_async_ctx *ctx = crypto_skcipher_ctx(tfm);
	int ret;

	skcipher_request_set_tfm(&rctx->fallback_req, ctx->fallback);
	skcipher_request_set_callback(&rctx->fallback_req, req->base.flags,
				      req->base.complete, req->base.data);
	skcipher_request_set_crypt(&rctx->fallback_req, req->src, req->dst,
				   req->cryptlen, req->iv);

	if (enc)
		ret = crypto_skcipher_encrypt(&rctx->fallback_req);
	else
		ret = crypto_skcipher_decrypt(&rctx->fallback_req);

	return ret;
}

static int mxs_dcp_aes_enqueue(struct skcipher_request *req, int enc, int ecb)
{
	struct dcp *sdcp = global_sdcp;
	struct crypto_async_request *arq = &req->base;
	struct dcp_async_ctx *actx = crypto_tfm_ctx(arq->tfm);
	struct dcp_aes_req_ctx *rctx = skcipher_request_ctx(req);

	if (!req->cryptlen)
		return 0;

	if (unlikely(actx->key_len != AES_KEYSIZE_128 && !actx->key_referenced))
		return mxs_dcp_block_fallback(req, enc);

	if (req->cryptlen % AES_BLOCK_SIZE)
		return -EINVAL;

	rctx->enc = enc;
	rctx->ecb = ecb;
	rctx->prepared = 0;

	return dcp_enqueue(sdcp, DCP_CHAN_CRYPTO, arq);
}

static int mxs_dcp_aes_ecb_decrypt(struct skcipher_request *req)
{
	return mxs_dcp_aes_enqueue(req, 0, 1);
}

static int mxs_dcp_aes_ecb_encrypt(struct skcipher_request *req)
{
	return mxs_dcp_aes_enqueue(req, 1, 1);
}

static int mxs_dcp_aes_cbc_decrypt(struct skcipher_request *req)
{
	return mxs_dcp_aes_enqueue(req, 0, 0);
}

static int mxs_dcp_aes_cbc_encrypt(struct skcipher_request *req)
{
	return mxs_dcp_aes_enqueue(req, 1, 0);
}

static int mxs_dcp_aes_setkey(struct crypto_skcipher *tfm, const u8 *key,
			      unsigned int len)
{
	struct dcp_async_ctx *actx = crypto_skcipher_ctx(tfm);

	/*
	 * AES 128 is supposed by the hardware, store key into temporary
	 * buffer and exit. We must use the temporary buffer here, since
	 * there can still be an operation in progress.
	 */
	actx->key_len = len;
	actx->key_referenced = false;
	if (len == AES_KEYSIZE_128) {
		memcpy(actx->key, key, len);
		return 0;
	}

	/*
	 * If the requested AES key size is not supported by the hardware,
	 * but is supported by in-kernel software implementation, we use
	 * software fallback.
	 */
	crypto_skcipher_clear_flags(actx->fallback, CRYPTO_TFM_REQ_MASK);
	crypto_skcipher_set_flags(actx->fallback,
				  tfm->base.crt_flags & CRYPTO_TFM_REQ_MASK);
	return crypto_skcipher_setkey(actx->fallback, key, len);
}

static int mxs_dcp_aes_setrefkey(struct crypto_skcipher *tfm, const u8 *key,
				 unsigned int len)
{
	struct dcp_async_ctx *actx = crypto_skcipher_ctx(tfm);

	if (len != DCP_PAES_KEYSIZE)
		return -EINVAL;

	switch (key[0]) {
	case DCP_PAES_KEY_SLOT0:
	case DCP_PAES_KEY_SLOT1:
	case DCP_PAES_KEY_SLOT2:
	case DCP_PAES_KEY_SLOT3:
	case DCP_PAES_KEY_UNIQUE:
	case DCP_PAES_KEY_OTP:
		memcpy(actx->key, key, len);
		actx->key_len = len;
		actx->key_referenced = true;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int mxs_dcp_aes_fallback_init_tfm(struct crypto_skcipher *tfm)
{
	const char *name = crypto_tfm_alg_name(crypto_skcipher_tfm(tfm));
	struct dcp_async_ctx *actx = crypto_skcipher_ctx(tfm);
	struct crypto_skcipher *blk;

	blk = crypto_alloc_skcipher(name, 0, CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(blk))
		return PTR_ERR(blk);

	actx->fallback = blk;
	crypto_skcipher_set_reqsize(tfm, sizeof(struct dcp_aes_req_ctx) +
					 crypto_skcipher_reqsize(blk));
	return 0;
}

static void mxs_dcp_aes_fallback_exit_tfm(struct crypto_skcipher *tfm)
{
	struct dcp_async_ctx *actx = crypto_skcipher_ctx(tfm);

	crypto_free_skcipher(actx->fallback);
}

static int mxs_dcp_paes_init_tfm(struct crypto_skcipher *tfm)
{
	crypto_skcipher_set_reqsize(tfm, sizeof(struct dcp_aes_req_ctx));

	return 0;
}

/*
 * Hashing (SHA1/SHA256)
 *
 * The state of the hash is kept in the request and loaded to the context of
 * the channel before each transfer, so the hashes of several requests can be
 * calculated at the same time and the state can be exported and imported.
 * The core takes care of partial blocks, the hardware gets only whole blocks
 * except for the last transfer.
 */
static unsigned int dcp_sha_words(struct ahash_request *req)
{
	return crypto_ahash_digestsize(crypto_ahash_reqtfm(req)) / 4;
}

static void mxs_dcp_sha_prepare(struct dcp *sdcp, struct dcp_slot *slot)
{
	struct ahash_request *req = ahash_request_cast(slot->req);
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);
	struct dcp_dma_desc *desc = &slot->hw->desc;
	unsigned int len;

	if (!rctx->prepared && rctx->nbytes)
		scatterwalk_start(&rctx->walk, req->src);

	len = min_t(unsigned int, rctx->nbytes - rctx->prepared, DCP_BUF_SZ);
	if (len)
		memcpy_from_scatterwalk(slot->in_buf, &rctx->walk, len);

	slot->init = !rctx->count && !rctx->prepared;
	slot->len = len;
	rctx->prepared += len;
	slot->last = rctx->prepared == rctx->nbytes;

	/* Fill in the DMA descriptor. */
	desc->control0 = MXS_DCP_CONTROL0_DECR_SEMAPHORE |
		    MXS_DCP_CONTROL0_INTERRUPT |
		    MXS_DCP_CONTROL0_ENABLE_HASH;
	if (slot->init)
		desc->control0 |= MXS_DCP_CONTROL0_HASH_INIT;

	if (dcp_sha_words(req) == SHA1_DIGEST_SIZE / 4)
		desc->control1 = MXS_DCP_CONTROL1_HASH_SELECT_SHA1;
	else
		desc->control1 = MXS_DCP_CONTROL1_HASH_SELECT_SHA256;

	desc->next_cmd_addr = 0;
	desc->source = dcp_phys(sdcp, slot->in_buf);
	desc->destination = 0;
	desc->size = len;
	desc->payload = 0;
	desc->status = 0;

	/* Set HASH_TERM bit for last transfer block. */
	if (slot->last && rctx->fini) {
		desc->control0 |= MXS_DCP_CONTROL0_HASH_TERM;
		desc->payload = dcp_phys(sdcp, slot->hw->payload);
	}
}

/*
 * The context is in uncached memory, so it is copied at once to and from a
 * temporary buffer.
 */
static void mxs_dcp_sha_load(struct dcp *sdcp, struct dcp_slot *slot)
{
	struct ahash_request *req = ahash_request_cast(slot->req);
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);
	struct dcp_context *ctx = dcp_chan_context(sdcp, DCP_CHAN_HASH_SHA);
	unsigned int i, n = dcp_sha_words(req);
	uint32_t hash[ARRAY_SIZE(ctx->hash) + 1];

	if (slot->init)
		return;

	for (i = 0; i < ARRAY_SIZE(ctx->hash); i++)
		hash[i] = i < n ? rctx->state[n - 1 - i] : 0;
	hash[i] = rctx->count;
	memcpy(&ctx->hash_state, hash, sizeof(ctx->hash_state));
	memzero_explicit(hash, sizeof(hash));
}

static void mxs_dcp_sha_save(struct dcp *sdcp, struct dcp_slot *slot)
{
	struct ahash_request *req = ahash_request_cast(slot->req);
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);
	struct dcp_context *ctx = dcp_chan_context(sdcp, DCP_CHAN_HASH_SHA);
	unsigned int i, n = dcp_sha_words(req);
	uint32_t hash[ARRAY_SIZE(ctx->hash)];

	if (slot->last && rctx->fini)
		return;

	memcpy(hash, ctx->hash, sizeof(hash));
	for (i = 0; i < n; i++)
		rctx->state[i] = hash[n - 1 - i];
	rctx->count += slot->len;
	memzero_explicit(hash, sizeof(hash));
}

static int mxs_dcp_sha_finish(struct dcp *sdcp, struct dcp_slot *slot)
{
	struct ahash_request *req = ahash_request_cast(slot->req);
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);
	unsigned int i, ds = crypto_ahash_digestsize(crypto_ahash_reqtfm(req));
	uint8_t digest[SHA256_DIGEST_SIZE];

	if (!slot->last)
		return 0;

	/* Return the number of bytes left for the core. */
	if (!rctx->fini)
		return req->nbytes - rctx->nbytes;

	/* For some reason the result is flipped */
	memcpy(digest, slot->hw->payload, ds);
	for (i = 0; i < ds; i++)
		req->result[i] = digest[ds - i - 1];
	memzero_explicit(digest, sizeof(digest));

	return 0;
}

static const struct dcp_chan_ops mxs_dcp_sha_ops = {
	.prepare	= mxs_dcp_sha_prepare,
	.load		= mxs_dcp_sha_load,
	.save		= mxs_dcp_sha_save,
	.finish		= mxs_dcp_sha_finish,
};

/*
 * The state is exported in the format of the generic implementation, so that
 * it can be imported by the fallback.
 */
static unsigned int dcp_sha_count_offset(struct ahash_request *req)
{
	if (dcp_sha_words(req) == SHA1_DIGEST_SIZE / 4)
		return offsetof(struct sha1_ctx, bytecount);

	return offsetof(struct __sha256_ctx, bytecount);
}

static int dcp_sha_export(struct ahash_request *req, void *out)
{
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);
	unsigned int off = dcp_sha_count_offset(req);

	memset(out, 0, off);
	memcpy(out, rctx->state, dcp_sha_words(req) * 4);
	put_unaligned(rctx->count, (u64 *)(out + off));

	return 0;
}

static int dcp_sha_import(struct ahash_request *req, const void *in)
{
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);

	memcpy(rctx->state, in, dcp_sha_words(req) * 4);
	rctx->count = get_unaligned((const u64 *)(in +
						 dcp_sha_count_offset(req)));

	return 0;
}

/* Process the request by the software fallback of the core. */
static noinline int dcp_sha_fallback(struct ahash_request *req,
				     unsigned int nbytes, bool fini)
{
	HASH_FBREQ_ON_STACK(fbreq, req);
	/* The state of SHA-1 is smaller. */
	u8 state[offsetof(struct __sha256_ctx, buf)];
	int ret;

	BUILD_BUG_ON(offsetof(struct sha1_ctx, buf) > sizeof(state));

	ahash_request_set_crypt(fbreq, req->src, req->result, nbytes);

	ret = dcp_sha_export(req, state) ?:
	      crypto_ahash_import_core(fbreq, state);

	if (fini)
		ret = ret ?: crypto_ahash_finup(fbreq);
	else
		ret = ret ?: crypto_ahash_update(fbreq) ?:
			     crypto_ahash_export_core(fbreq, state) ?:
			     dcp_sha_import(req, state);

	HASH_REQUEST_ZERO(fbreq);
	memzero_explicit(state, sizeof(state));

	/* Return the number of bytes left for the core. */
	if (!ret && !fini)
		ret = req->nbytes - nbytes;

	return ret;
}

static int dcp_sha_enqueue(struct ahash_request *req, unsigned int nbytes,
			   bool fini)
{
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);

	/*
	 * The hardware pads the message with its length in bits, which it
	 * keeps in 32 bits only.
	 */
	if (unlikely(rctx->count + nbytes > U32_MAX / 8))
		return dcp_sha_fallback(req, nbytes, fini);

	rctx->nbytes = nbytes;
	rctx->prepared = 0;
	rctx->fini = fini;

	return dcp_enqueue(global_sdcp, DCP_CHAN_HASH_SHA, &req->base);
}

static int dcp_sha_init(struct ahash_request *req)
{
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);

	if (dcp_sha_words(req) == SHA1_DIGEST_SIZE / 4) {
		rctx->state[0] = SHA1_H0;
		rctx->state[1] = SHA1_H1;
		rctx->state[2] = SHA1_H2;
		rctx->state[3] = SHA1_H3;
		rctx->state[4] = SHA1_H4;
	} else {
		rctx->state[0] = SHA256_H0;
		rctx->state[1] = SHA256_H1;
		rctx->state[2] = SHA256_H2;
		rctx->state[3] = SHA256_H3;
		rctx->state[4] = SHA256_H4;
		rctx->state[5] = SHA256_H5;
		rctx->state[6] = SHA256_H6;
		rctx->state[7] = SHA256_H7;
	}
	rctx->count = 0;

	return 0;
}

static int dcp_sha_update(struct ahash_request *req)
{
	unsigned int bs = crypto_ahash_blocksize(crypto_ahash_reqtfm(req));

	return dcp_sha_enqueue(req, round_down(req->nbytes, bs), false);
}

static int dcp_sha_finup(struct ahash_request *req)
{
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);

	if (!req->result)
		return -EINVAL;

	/*
	 * The hardware cannot hash an empty message, it can only finish a
	 * hash without any more data.
	 */
	if (!rctx->count && !req->nbytes)
		return dcp_sha_fallback(req, 0, true);

	return dcp_sha_enqueue(req, req->nbytes, true);
}

static int dcp_sha_digest(struct ahash_request *req)
{
	return dcp_sha_init(req) ?: dcp_sha_finup(req);
}

/* AES 128 ECB and AES 128 CBC */
static struct skcipher_alg dcp_aes_algs[] = {
	{
		.base.cra_name		= "ecb(aes)",
		.base.cra_driver_name	= "ecb-aes-dcp",
		.base.cra_priority	= 400,
		.base.cra_alignmask	= 15,
		.base.cra_flags		= CRYPTO_ALG_ASYNC |
					  CRYPTO_ALG_NEED_FALLBACK,
		.base.cra_blocksize	= AES_BLOCK_SIZE,
		.base.cra_ctxsize	= sizeof(struct dcp_async_ctx),
		.base.cra_module	= THIS_MODULE,

		.min_keysize		= AES_MIN_KEY_SIZE,
		.max_keysize		= AES_MAX_KEY_SIZE,
		.setkey			= mxs_dcp_aes_setkey,
		.encrypt		= mxs_dcp_aes_ecb_encrypt,
		.decrypt		= mxs_dcp_aes_ecb_decrypt,
		.init			= mxs_dcp_aes_fallback_init_tfm,
		.exit			= mxs_dcp_aes_fallback_exit_tfm,
	}, {
		.base.cra_name		= "cbc(aes)",
		.base.cra_driver_name	= "cbc-aes-dcp",
		.base.cra_priority	= 400,
		.base.cra_alignmask	= 15,
		.base.cra_flags		= CRYPTO_ALG_ASYNC |
					  CRYPTO_ALG_NEED_FALLBACK,
		.base.cra_blocksize	= AES_BLOCK_SIZE,
		.base.cra_ctxsize	= sizeof(struct dcp_async_ctx),
		.base.cra_module	= THIS_MODULE,

		.min_keysize		= AES_MIN_KEY_SIZE,
		.max_keysize		= AES_MAX_KEY_SIZE,
		.setkey			= mxs_dcp_aes_setkey,
		.encrypt		= mxs_dcp_aes_cbc_encrypt,
		.decrypt		= mxs_dcp_aes_cbc_decrypt,
		.ivsize			= AES_BLOCK_SIZE,
		.init			= mxs_dcp_aes_fallback_init_tfm,
		.exit			= mxs_dcp_aes_fallback_exit_tfm,
	}, {
		.base.cra_name		= "ecb(paes)",
		.base.cra_driver_name	= "ecb-paes-dcp",
		.base.cra_priority	= 401,
		.base.cra_alignmask	= 15,
		.base.cra_flags		= CRYPTO_ALG_ASYNC | CRYPTO_ALG_INTERNAL,
		.base.cra_blocksize	= AES_BLOCK_SIZE,
		.base.cra_ctxsize	= sizeof(struct dcp_async_ctx),
		.base.cra_module	= THIS_MODULE,

		.min_keysize		= DCP_PAES_KEYSIZE,
		.max_keysize		= DCP_PAES_KEYSIZE,
		.setkey			= mxs_dcp_aes_setrefkey,
		.encrypt		= mxs_dcp_aes_ecb_encrypt,
		.decrypt		= mxs_dcp_aes_ecb_decrypt,
		.init			= mxs_dcp_paes_init_tfm,
	}, {
		.base.cra_name		= "cbc(paes)",
		.base.cra_driver_name	= "cbc-paes-dcp",
		.base.cra_priority	= 401,
		.base.cra_alignmask	= 15,
		.base.cra_flags		= CRYPTO_ALG_ASYNC | CRYPTO_ALG_INTERNAL,
		.base.cra_blocksize	= AES_BLOCK_SIZE,
		.base.cra_ctxsize	= sizeof(struct dcp_async_ctx),
		.base.cra_module	= THIS_MODULE,

		.min_keysize		= DCP_PAES_KEYSIZE,
		.max_keysize		= DCP_PAES_KEYSIZE,
		.setkey			= mxs_dcp_aes_setrefkey,
		.encrypt		= mxs_dcp_aes_cbc_encrypt,
		.decrypt		= mxs_dcp_aes_cbc_decrypt,
		.ivsize			= AES_BLOCK_SIZE,
		.init			= mxs_dcp_paes_init_tfm,
	},
};

/* SHA1 */
static struct ahash_alg dcp_sha1_alg = {
	.init	= dcp_sha_init,
	.update	= dcp_sha_update,
	.finup	= dcp_sha_finup,
	.digest	= dcp_sha_digest,
	.import = dcp_sha_import,
	.export = dcp_sha_export,
	.halg	= {
		.digestsize	= SHA1_DIGEST_SIZE,
		.statesize	= offsetof(struct sha1_ctx, buf),
		.base		= {
			.cra_name		= "sha1",
			.cra_driver_name	= "sha1-dcp",
			.cra_priority		= 400,
			.cra_flags		= CRYPTO_ALG_ASYNC |
						  CRYPTO_AHASH_ALG_BLOCK_ONLY,
			.cra_blocksize		= SHA1_BLOCK_SIZE,
			.cra_reqsize		= sizeof(struct dcp_sha_req_ctx),
			.cra_module		= THIS_MODULE,
		},
	},
};

/* SHA256 */
static struct ahash_alg dcp_sha256_alg = {
	.init	= dcp_sha_init,
	.update	= dcp_sha_update,
	.finup	= dcp_sha_finup,
	.digest	= dcp_sha_digest,
	.import = dcp_sha_import,
	.export = dcp_sha_export,
	.halg	= {
		.digestsize	= SHA256_DIGEST_SIZE,
		.statesize	= offsetof(struct __sha256_ctx, buf),
		.base		= {
			.cra_name		= "sha256",
			.cra_driver_name	= "sha256-dcp",
			.cra_priority		= 400,
			.cra_flags		= CRYPTO_ALG_ASYNC |
						  CRYPTO_AHASH_ALG_BLOCK_ONLY,
			.cra_blocksize		= SHA256_BLOCK_SIZE,
			.cra_reqsize		= sizeof(struct dcp_sha_req_ctx),
			.cra_module		= THIS_MODULE,
		},
	},
};

static irqreturn_t mxs_dcp_irq(int irq, void *context)
{
	struct dcp *sdcp = context;
	unsigned long flags;
	uint32_t stat;

	/*
	 * The status is shared by both interrupt lines, a finished transfer
	 * must be reported to the BH work exactly once.
	 */
	spin_lock_irqsave(&sdcp->irq_lock, flags);

	stat = readl(sdcp->base + MXS_DCP_STAT);
	stat &= MXS_DCP_STAT_IRQ_MASK;

	/* Clear the interrupts. */
	if (stat)
		writel(stat, sdcp->base + MXS_DCP_STAT_CLR);

	sdcp->irq_stat |= stat;

	spin_unlock_irqrestore(&sdcp->irq_lock, flags);

	if (!stat)
		return IRQ_NONE;

	/* Let the BH work process the finished transfers. */
	queue_work(system_bh_wq, &sdcp->done_work);

	return IRQ_HANDLED;
}

/* Fail the requests in the queue of the channel. */
static void dcp_chan_drain(struct dcp_channel *ch, int err)
{
	struct crypto_async_request *backlog, *req;

	for (;;) {
		backlog = crypto_get_backlog(&ch->queue);
		req = crypto_dequeue_request(&ch->queue);
		if (!req)
			break;

		if (backlog)
			crypto_request_complete(backlog, -EINPROGRESS);
		crypto_request_complete(req, err);
	}
}

/*
 * Stop the deferred processing of the transfers and the hardware and fail
 * the requests that have not been finished.
 */
static void mxs_dcp_quiesce(struct dcp *sdcp)
{
	struct dcp_done done = { };
	int chan;

	/* Do not accept new requests. */
	spin_lock_bh(&sdcp->lock);
	sdcp->dead = true;
	spin_unlock_bh(&sdcp->lock);

	/* Nothing else uses the channels and the hardware after this. */
	disable_irq(sdcp->irq[0]);
	disable_irq(sdcp->irq[1]);
	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		if (sdcp->chan[chan].ops)
			timer_shutdown_sync(&sdcp->chan[chan].timer);
	}
	cancel_work_sync(&sdcp->done_work);

	spin_lock_bh(&sdcp->lock);

	/* The memory is going to be freed, so reset the block in any case. */
	dcp_wait_idle(sdcp);
	stmp_reset_block(sdcp->base);

	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		if (sdcp->chan[chan].ops)
			dcp_chan_fail(sdcp, chan, -ENODEV, &done);
	}

	spin_unlock_bh(&sdcp->lock);

	local_bh_disable();
	dcp_done_complete(&done);
	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		if (sdcp->chan[chan].ops)
			dcp_chan_drain(&sdcp->chan[chan], -ENODEV);
	}
	local_bh_enable();
}

static void mxs_dcp_free_out_buf(void *data)
{
	struct dcp *sdcp = data;

	dma_free_noncoherent(sdcp->dev, DCP_NR_SLOTS * DCP_BUF_SZ,
			     sdcp->aes_out_buf, sdcp->aes_out_phys,
			     DMA_FROM_DEVICE);
}

static void mxs_dcp_init_chan(struct dcp *sdcp, int chan,
			      const struct dcp_chan_ops *ops)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct dcp_slot *slot;
	int i;

	ch->ops = ops;
	crypto_init_queue(&ch->queue, 50);
	timer_setup(&ch->timer, mxs_dcp_timeout, 0);

	for (i = 0; i < DCP_NR_SLOTS; i++) {
		slot = &ch->slot[i];
		slot->hw = &sdcp->coh->hw[chan][i];
		if (chan == DCP_CHAN_HASH_SHA) {
			slot->in_buf = sdcp->coh->sha_in_buf[i];
		} else {
			slot->in_buf = sdcp->coh->aes_in_buf[i];
			slot->out_buf = sdcp->aes_out_buf + i * DCP_BUF_SZ;
			slot->out_phys = sdcp->aes_out_phys + i * DCP_BUF_SZ;
		}
	}
}

static int mxs_dcp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct dcp *sdcp = NULL;
	int ret;
	int dcp_vmi_irq, dcp_irq;

	if (global_sdcp) {
		dev_err(dev, "Only one DCP instance allowed!\n");
		return -ENODEV;
	}

	dcp_vmi_irq = platform_get_irq(pdev, 0);
	if (dcp_vmi_irq < 0)
		return dcp_vmi_irq;

	dcp_irq = platform_get_irq(pdev, 1);
	if (dcp_irq < 0)
		return dcp_irq;

	sdcp = devm_kzalloc(dev, sizeof(*sdcp), GFP_KERNEL);
	if (!sdcp)
		return -ENOMEM;

	sdcp->dev = dev;
	sdcp->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(sdcp->base))
		return PTR_ERR(sdcp->base);

	spin_lock_init(&sdcp->lock);
	spin_lock_init(&sdcp->irq_lock);
	INIT_WORK(&sdcp->done_work, mxs_dcp_done_work);
	sdcp->irq[0] = dcp_vmi_irq;
	sdcp->irq[1] = dcp_irq;

	/* Allocate coherent helper block. */
	sdcp->coh = dmam_alloc_coherent(dev, sizeof(*sdcp->coh),
					&sdcp->coh_phys, GFP_KERNEL);
	if (!sdcp->coh)
		return -ENOMEM;

	/* The output buffer is synchronized for each transfer. */
	sdcp->aes_out_buf = dma_alloc_noncoherent(dev, DCP_NR_SLOTS * DCP_BUF_SZ,
						  &sdcp->aes_out_phys,
						  DMA_FROM_DEVICE, GFP_KERNEL);
	if (!sdcp->aes_out_buf)
		return -ENOMEM;

	ret = devm_add_action_or_reset(dev, mxs_dcp_free_out_buf, sdcp);
	if (ret)
		return ret;

	mxs_dcp_init_chan(sdcp, DCP_CHAN_HASH_SHA, &mxs_dcp_sha_ops);
	mxs_dcp_init_chan(sdcp, DCP_CHAN_CRYPTO, &mxs_dcp_aes_ops);

	/* DCP clock is optional, only used on some SOCs */
	sdcp->dcp_clk = devm_clk_get_optional_enabled(dev, "dcp");
	if (IS_ERR(sdcp->dcp_clk))
		return PTR_ERR(sdcp->dcp_clk);

	ret = dcp_init_hw(sdcp);
	if (ret) {
		dev_err(dev, "Failed reset\n");
		return ret;
	}

	/* No interrupt can be pending after the reset of the block. */
	ret = devm_request_irq(dev, dcp_vmi_irq, mxs_dcp_irq, 0,
			       "dcp-vmi-irq", sdcp);
	if (ret)
		return ret;

	ret = devm_request_irq(dev, dcp_irq, mxs_dcp_irq, 0,
			       "dcp-irq", sdcp);
	if (ret)
		return ret;

	global_sdcp = sdcp;

	platform_set_drvdata(pdev, sdcp);

	/* Register the various crypto algorithms. */
	sdcp->caps = readl(sdcp->base + MXS_DCP_CAPABILITY1);

	/*
	 * The hashes do not support the layout of the context on i.MX23. Old
	 * device trees of i.MX28 list both compatible strings.
	 */
	if (!of_device_is_compatible(dev->of_node, "fsl,imx28-dcp"))
		sdcp->caps &= ~DCP_CAPS_SHA;

	/* The core needs a software fallback for each hash. */
	if (!IS_ENABLED(CONFIG_CRYPTO_SHA1))
		sdcp->caps &= ~MXS_DCP_CAPABILITY1_SHA1;
	if (!IS_ENABLED(CONFIG_CRYPTO_SHA256))
		sdcp->caps &= ~MXS_DCP_CAPABILITY1_SHA256;

	/* The setup of the hardware depends on the hashes. */
	if (sdcp->caps & DCP_CAPS_SHA) {
		ret = dcp_init_hw(sdcp);
		if (ret) {
			dev_err(dev, "Failed reset\n");
			goto err_clear_global;
		}
	}

	if (sdcp->caps & MXS_DCP_CAPABILITY1_AES128) {
		ret = crypto_register_skciphers(dcp_aes_algs,
						ARRAY_SIZE(dcp_aes_algs));
		if (ret) {
			/* Failed to register algorithm. */
			dev_err(dev, "Failed to register AES crypto!\n");
			goto err_clear_global;
		}
	}

	if (sdcp->caps & MXS_DCP_CAPABILITY1_SHA1) {
		ret = crypto_register_ahash(&dcp_sha1_alg);
		if (ret) {
			dev_err(dev, "Failed to register %s hash!\n",
				dcp_sha1_alg.halg.base.cra_name);
			sdcp->caps &= ~MXS_DCP_CAPABILITY1_SHA1;
		}
	}

	if (sdcp->caps & MXS_DCP_CAPABILITY1_SHA256) {
		ret = crypto_register_ahash(&dcp_sha256_alg);
		if (ret) {
			dev_err(dev, "Failed to register %s hash!\n",
				dcp_sha256_alg.halg.base.cra_name);
			sdcp->caps &= ~MXS_DCP_CAPABILITY1_SHA256;
		}
	}

	return 0;

err_clear_global:
	mxs_dcp_quiesce(sdcp);
	global_sdcp = NULL;

	return ret;
}

static void mxs_dcp_remove(struct platform_device *pdev)
{
	struct dcp *sdcp = platform_get_drvdata(pdev);

	if (sdcp->caps & MXS_DCP_CAPABILITY1_SHA256)
		crypto_unregister_ahash(&dcp_sha256_alg);

	if (sdcp->caps & MXS_DCP_CAPABILITY1_SHA1)
		crypto_unregister_ahash(&dcp_sha1_alg);

	if (sdcp->caps & MXS_DCP_CAPABILITY1_AES128)
		crypto_unregister_skciphers(dcp_aes_algs, ARRAY_SIZE(dcp_aes_algs));

	mxs_dcp_quiesce(sdcp);

	platform_set_drvdata(pdev, NULL);

	global_sdcp = NULL;
}

static const struct of_device_id mxs_dcp_dt_ids[] = {
	{ .compatible = "fsl,imx23-dcp", .data = NULL, },
	{ .compatible = "fsl,imx28-dcp", .data = NULL, },
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, mxs_dcp_dt_ids);

static struct platform_driver mxs_dcp_driver = {
	.probe	= mxs_dcp_probe,
	.remove = mxs_dcp_remove,
	.driver	= {
		.name		= "mxs-dcp",
		.of_match_table	= mxs_dcp_dt_ids,
		.suppress_bind_attrs = true,
	},
};

module_platform_driver(mxs_dcp_driver);

MODULE_AUTHOR("Marek Vasut <marex@denx.de>");
MODULE_DESCRIPTION("Freescale MXS DCP Driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:mxs-dcp");
